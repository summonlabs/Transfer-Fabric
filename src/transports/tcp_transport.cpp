#include "transfer_fabric/transports/tcp.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <utility>

#include "../platform/file_io.hpp"
#include "transfer_fabric/chunking.hpp"

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
#endif

namespace transfer_fabric {

#if defined(_WIN32)

namespace detail {
// The socket of a server or a client. Every operation registers as a user. The
// sockets never block, so an operation sees `closing` within one poll interval,
// and close() releases the socket only when nobody uses it any more.
struct TcpSocketState {
    std::mutex mu;
    std::condition_variable idle;
    SOCKET sock{INVALID_SOCKET};
    std::uint16_t port{0};
    int users{0};
    std::atomic<bool> closing{false};
    std::atomic<std::int64_t> timeout_ms{TcpTransport::default_timeout().count()};
};
} // namespace detail

namespace {
using clock = std::chrono::steady_clock;
using detail::TcpSocketState;

constexpr std::chrono::milliseconds kPollInterval{20};

struct WsaGuard {
    WsaGuard() {
        WSADATA d;
        WSAStartup(MAKEWORD(2, 2), &d);
    }
    ~WsaGuard() { WSACleanup(); }
};
void ensure_wsa() { static WsaGuard g; (void)g; }

Error socket_error(const char* what, int code = WSAGetLastError()) {
    return Error(ErrorCategory::transient_transport, code, what);
}
Error protocol_error(std::string what) { return Error(ErrorCategory::invalid_request, std::move(what)); }

class SocketUse {
public:
    explicit SocketUse(TcpSocketState& st) : st_(st) {
        std::lock_guard<std::mutex> g(st_.mu);
        if (st_.closing || st_.sock == INVALID_SOCKET) return;
        ++st_.users;
        sock_ = st_.sock;
    }
    ~SocketUse() {
        if (sock_ == INVALID_SOCKET) return;
        std::lock_guard<std::mutex> g(st_.mu);
        if (--st_.users == 0) st_.idle.notify_all();
    }
    SocketUse(const SocketUse&) = delete;
    SocketUse& operator=(const SocketUse&) = delete;
    SOCKET socket() const noexcept { return sock_; }
private:
    TcpSocketState& st_;
    SOCKET sock_{INVALID_SOCKET};
};

void close_state(TcpSocketState& st) {
    std::unique_lock<std::mutex> l(st.mu);
    st.idle.wait(l, [&] { return !st.closing; });   // another close() is under way
    st.closing = true;
    st.idle.wait(l, [&] { return st.users == 0; });
    if (st.sock != INVALID_SOCKET) ::closesocket(st.sock);
    st.sock = INVALID_SOCKET;
    st.port = 0;
    st.closing = false;
    st.idle.notify_all();
}

void adopt(TcpSocketState& st, SOCKET s, std::uint16_t port) {
    SOCKET old = INVALID_SOCKET;
    {
        std::lock_guard<std::mutex> g(st.mu);
        // Two calls at the same time: a socket that is in use already stays.
        old = st.users == 0 ? std::exchange(st.sock, s) : s;
        if (old != s) st.port = port;
    }
    if (old != INVALID_SOCKET) ::closesocket(old);
}

class SocketOwner {
public:
    explicit SocketOwner(SOCKET s) : sock_(s) {}
    ~SocketOwner() { if (sock_ != INVALID_SOCKET) ::closesocket(sock_); }
    SocketOwner(const SocketOwner&) = delete;
    SocketOwner& operator=(const SocketOwner&) = delete;
    SOCKET get() const noexcept { return sock_; }
    SOCKET release() noexcept { return std::exchange(sock_, INVALID_SOCKET); }
private:
    SOCKET sock_;
};

bool set_nonblocking(SOCKET s) {
    u_long on = 1;
    return ::ioctlsocket(s, FIONBIO, &on) == 0;
}

// One connection: whole frames in and out, with a limit on the peer's silence.
class Channel {
public:
    Channel(SOCKET s, const TcpSocketState& st) : sock_(s), st_(st), timeout_(st.timeout_ms.load()) {}

    Error send(FrameType type, FrameHeader h = {}, const void* payload = nullptr, std::size_t n = 0) {
        h.type = static_cast<std::uint8_t>(type);
        std::vector<std::uint8_t> out;
        if (Error e = FrameEncoder::encode(h, payload, n, out); !e.ok()) return e;
        const char* p = reinterpret_cast<const char*>(out.data());
        for (std::size_t sent = 0; sent < out.size();) {
            const int step = static_cast<int>(std::min<std::size_t>(out.size() - sent, 1u << 20));
            const int r = ::send(sock_, p + sent, step, 0);
            if (r > 0) { sent += static_cast<std::size_t>(r); continue; }
            if (r == 0 || WSAGetLastError() != WSAEWOULDBLOCK) return socket_error("send");
            // Malformed data ends the connection here as well: a peer that sends
            // without reading would fill the decoder for ever. Only the report
            // about it still goes out.
            if (!broken_.ok() && type != FrameType::error) return broken_;
            // The peer does not read. It may have stopped because it reports an
            // error, so what it sends is looked at as well.
            const bool listen = frames_.empty() && broken_.ok();
            short ready = 0;
            if (Error e = wait(static_cast<short>(listen ? POLLWRNORM | POLLRDNORM : POLLWRNORM), ready); !e.ok()) return e;
            if (listen && (ready & ~POLLWRNORM) != 0) {
                if (Error e = receive_some(); !e.ok()) return e;
                for (const DecodedFrame& f : frames_) if (type_of(f) == FrameType::error) return peer_error(f);
            } else if ((ready & POLLWRNORM) == 0) {
                // It has closed its side. The poll reports that at once every
                // time, so waiting for room would never reach the limit.
                return socket_error("the peer closed the connection", WSAECONNRESET);
            }
        }
        return Error();
    }

    // The next frame, which has to be of the given type. An error frame is the
    // peer's reason for giving up.
    Error expect(FrameType type, DecodedFrame& out) {
        if (Error e = next(out); !e.ok()) return e;
        if (type_of(out) == type) return Error();
        if (type_of(out) == FrameType::error) return peer_error(out);
        return protocol_error(std::string("unexpected frame: ") + to_string(type_of(out)) + " instead of " + to_string(type));
    }

    Error next(DecodedFrame& out) {
        while (frames_.empty()) {
            if (!broken_.ok()) return broken_;
            short ready = 0;
            if (Error e = wait(POLLRDNORM, ready); !e.ok()) return e;
            if (Error e = receive_some(); !e.ok()) return e;
        }
        out = std::move(frames_.front());
        frames_.pop_front();
        return Error();
    }

    Error peer_error(const DecodedFrame& f) {
        peer_gave_up_ = true;
        return Error(ErrorCategory::backend_failure, "peer error: " + std::string(f.payload.begin(), f.payload.end()));
    }

    // Reports a failure to the peer and gives it a moment to read that: closing
    // a socket with unread data on it would take the report back.
    void fail(const Error& e) {
        if (!peer_gave_up_) {
            timeout_ = std::min(timeout_, std::chrono::milliseconds(1000));
            const std::string text = e.message.substr(0, 1024);
            if (!send(FrameType::error, {}, text.data(), text.size()).ok()) return;
        }
        ::shutdown(sock_, SD_SEND);
        if (peer_gave_up_) return;
        const auto end = clock::now() + timeout_;
        std::vector<char> sink(1u << 16);
        while (clock::now() < end) {
            short ready = 0;
            if (!wait(POLLRDNORM, ready).ok()) return;
            const int r = ::recv(sock_, sink.data(), static_cast<int>(sink.size()), 0);
            if (r == 0 || (r == SOCKET_ERROR && WSAGetLastError() != WSAEWOULDBLOCK)) return;
        }
    }

    static FrameType type_of(const DecodedFrame& f) noexcept { return static_cast<FrameType>(f.header.type); }

private:
    Error wait(short events, short& ready) {
        const auto end = clock::now() + timeout_;
        for (;;) {
            if (st_.closing.load()) return Error(ErrorCategory::cancellation, "the connection was closed");
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - clock::now());
            if (left.count() <= 0) return socket_error("the peer did not answer in time", WSAETIMEDOUT);
            WSAPOLLFD p{};
            p.fd = sock_;
            p.events = events;
            const int r = ::WSAPoll(&p, 1, static_cast<int>(std::min(left, kPollInterval).count()));
            if (r == SOCKET_ERROR) return socket_error("poll");
            if (r > 0) { ready = p.revents; return Error(); }
        }
    }

    // Takes what has arrived. One packet can carry several frames.
    Error receive_some() {
        buffer_.resize(1u << 16);
        const int r = ::recv(sock_, reinterpret_cast<char*>(buffer_.data()), static_cast<int>(buffer_.size()), 0);
        if (r == 0) return socket_error("the peer closed the connection", WSAECONNRESET);
        if (r == SOCKET_ERROR) {
            const int code = WSAGetLastError();
            return code == WSAEWOULDBLOCK ? Error() : socket_error("recv", code);
        }
        // Malformed data ends the connection, after the good frames before it.
        auto f = decoder_.feed(buffer_.data(), static_cast<std::size_t>(r), broken_);
        while (f) {
            frames_.push_back(std::move(*f));
            f = decoder_.feed(nullptr, 0, broken_);
        }
        return Error();
    }

    SOCKET sock_;
    const TcpSocketState& st_;
    std::chrono::milliseconds timeout_;
    FrameDecoder decoder_;
    std::vector<std::uint8_t> buffer_;
    std::deque<DecodedFrame> frames_;
    Error broken_;
    bool peer_gave_up_{false};
};

// ---- helpers to build/parse a simple binary transfer_req payload ---------
std::vector<std::uint8_t> encode_req_payload(const std::string& path) {
    std::vector<std::uint8_t> out;
    std::uint32_t n = static_cast<std::uint32_t>(path.size());
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>((n >> (8 * i)) & 0xFF));
    out.insert(out.end(), path.begin(), path.end());
    return out;
}
Error decode_req_payload(const std::vector<std::uint8_t>& pl, std::string& path) {
    if (pl.size() < 4) return protocol_error("transfer_req payload truncated");
    std::uint32_t n = static_cast<std::uint32_t>(pl[0]) | (static_cast<std::uint32_t>(pl[1]) << 8)
                    | (static_cast<std::uint32_t>(pl[2]) << 16) | (static_cast<std::uint32_t>(pl[3]) << 24);
    if (static_cast<std::size_t>(n) + 4 > pl.size()) return protocol_error("transfer_req path length invalid");
    path.assign(reinterpret_cast<const char*>(pl.data() + 4), n);
    return Error();
}

Error file_error(const char* what) { return Error(ErrorCategory::backend_failure, GetLastError(), what); }

class File {
public:
    File() = default;
    ~File() { close(); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    bool open(const std::string& path, DWORD access, DWORD share, DWORD how) {
        close();
        h_ = CreateFileW(fileio::widen(path).c_str(), access, share, nullptr, how, FILE_ATTRIBUTE_NORMAL, nullptr);
        return h_ != INVALID_HANDLE_VALUE;
    }
    void close() {
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
    }
    bool on_disk() const { return GetFileType(h_) == FILE_TYPE_DISK; }
    std::uint64_t id() const { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(h_)); }
private:
    HANDLE h_{INVALID_HANDLE_VALUE};
};

// The file a transfer is collected in. It is gone afterwards, unless it took
// the place of the destination.
class PartFile {
public:
    explicit PartFile(const std::string& target)
        : target_(target), path_(target + ".tf" + TransferId::generate().to_string().substr(0, 16)) {}
    ~PartFile() {
        file_.close();
        if (created_ && !placed_) DeleteFileW(fileio::widen(path_).c_str());
    }
    Error create() {
        const DWORD attrs = GetFileAttributesW(fileio::widen(target_).c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0)
            return Error(ErrorCategory::invalid_request, "the destination is a directory");
        created_ = file_.open(path_, GENERIC_WRITE, 0, CREATE_NEW);
        return created_ ? Error() : file_error("cannot create the destination file");
    }
    Error write(byte_offset off, const std::vector<std::uint8_t>& data) {
        return fileio::write_at(file_.id(), off, data.data(), data.size());
    }
    Error place() {
        Error e = fileio::flush(file_.id());
        file_.close();
        if (e.ok()) e = fileio::replace_file(path_, target_);
        placed_ = e.ok();
        return e;
    }
private:
    std::string target_, path_;
    File file_;
    bool created_{false}, placed_{false};
};

Error serve_request(Channel& ch) {
    DecodedFrame f;
    if (Error e = ch.expect(FrameType::hello, f); !e.ok()) return e;
    if (Error e = ch.send(FrameType::hello_ack); !e.ok()) return e;
    if (Error e = ch.expect(FrameType::transfer_req, f); !e.ok()) return e;
    std::string path;
    if (Error e = decode_req_payload(f.payload, path); !e.ok()) return e;
    const byte_offset offset = f.header.offset;
    const byte_count length = f.header.length;
    const TransferId id = f.header.transfer_id;

    // Path and range come from the peer: they are checked before they are used.
    byte_count end = 0;
    if (!checked_add(offset, length, end)) return protocol_error("requested range overflows");
    if (path.empty() || fileio::has_parent_component(path)) return protocol_error("source path refused");
    File file;
    if (!file.open(path, GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING)) return file_error("cannot open source file");
    if (!file.on_disk()) return protocol_error("the source is not a file");

    ChunkPlan plan;
    try {
        plan = ChunkPlan::build(ChunkPlanInput{length, offset, offset, 4096, Protocol::kMaxPayload, Protocol::kMaxPayload, 4096});
    } catch (const TransferException& e) { return e.error(); }

    std::vector<std::uint8_t> payload;
    for (byte_count i = 0; i < plan.chunk_count(); ++i) {
        Chunk c;
        if (Error e = plan.chunk_at(i, c); !e.ok()) return e;
        payload.resize(static_cast<std::size_t>(c.length));
        if (Error e = fileio::read_at(file.id(), c.source_offset, payload.data(), c.length); !e.ok()) return e;
        FrameHeader h;
        h.transfer_id = id;
        h.chunk_id = c.index;
        h.offset = c.source_offset;
        h.length = c.length;
        if (Error e = ch.send(FrameType::chunk, h, payload.data(), payload.size()); !e.ok()) return e;
        if (Error e = ch.expect(FrameType::chunk_ack, f); !e.ok()) return e;
        if (f.header.chunk_id != c.index || f.header.transfer_id != id) return protocol_error("ack for another chunk");
    }
    FrameHeader commit;
    commit.transfer_id = id;
    if (Error e = ch.send(FrameType::commit, commit); !e.ok()) return e;
    // Only the client can say that the bytes are in place.
    if (Error e = ch.expect(FrameType::commit_ack, f); !e.ok()) return e;
    return f.header.transfer_id == id ? Error() : protocol_error("commit_ack for another transfer");
}

Error fetch(Channel& ch, const std::string& src_path, byte_offset offset, byte_count length,
            const std::string& dst_path, const TransferId& id) {
    DecodedFrame f;
    if (Error e = ch.send(FrameType::hello); !e.ok()) return e;
    if (Error e = ch.expect(FrameType::hello_ack, f); !e.ok()) return e;
    PartFile part(dst_path);
    if (Error e = part.create(); !e.ok()) return e;

    FrameHeader req;
    req.transfer_id = id;
    req.offset = offset;
    req.length = length;
    const auto request = encode_req_payload(src_path);
    if (Error e = ch.send(FrameType::transfer_req, req, request.data(), request.size()); !e.ok()) return e;

    byte_count written = 0;
    for (std::uint64_t expected_chunk = 0;; ++expected_chunk) {
        if (Error e = ch.next(f); !e.ok()) return e;
        const FrameType t = Channel::type_of(f);
        if (t == FrameType::error) return ch.peer_error(f);
        if (f.header.transfer_id != id) return protocol_error("frame for another transfer");
        if (t == FrameType::commit) break;
        if (t != FrameType::chunk) return protocol_error(std::string("unexpected frame: ") + to_string(t));
        // Validate ordering, id, and bounds. A chunk is accepted only as the
        // next piece of this transfer: it starts where the previous one ended,
        // carries exactly the bytes it claims, and stays inside the requested
        // range. Anything else would let a peer reach the byte count with the
        // wrong bytes.
        if (f.header.chunk_id != expected_chunk) return protocol_error("out-of-order or duplicate chunk");
        if (f.payload.empty() || f.header.length != f.payload.size() ||
            f.header.offset != offset + written || f.payload.size() > length - written) {
            return protocol_error("chunk outside requested range");
        }
        if (Error e = part.write(f.header.offset, f.payload); !e.ok()) return e;
        written += f.payload.size();
        FrameHeader ack;
        ack.transfer_id = id;
        ack.chunk_id = f.header.chunk_id;
        if (Error e = ch.send(FrameType::chunk_ack, ack); !e.ok()) return e;
    }
    if (written != length) return Error(ErrorCategory::integrity_failure, "received byte count mismatch");
    if (Error e = part.place(); !e.ok()) return e;
    // The transfer is complete, whether or not the server still hears of it.
    FrameHeader ack;
    ack.transfer_id = id;
    (void)ch.send(FrameType::commit_ack, ack);
    return Error();
}
} // namespace

TcpTransport::TcpTransport() { ensure_wsa(); }
TcpTransport::~TcpTransport() { }

// ---- server ---------------------------------------------------------------
TcpChunkServer::TcpChunkServer() : state_(std::make_unique<TcpSocketState>()) {}
TcpChunkServer::~TcpChunkServer() { close(); }
void TcpChunkServer::close() { close_state(*state_); }
void TcpChunkServer::set_timeout(std::chrono::milliseconds t) noexcept { state_->timeout_ms = t.count(); }

std::uint16_t TcpChunkServer::port() const noexcept {
    std::lock_guard<std::mutex> g(state_->mu);
    return state_->port;
}

Error TcpChunkServer::listen(std::uint16_t port) {
    ensure_wsa();
    close();
    SocketOwner s(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (s.get() == INVALID_SOCKET) return socket_error("socket");
    // Without this another program could bind the same port and take the clients.
    BOOL exclusive = TRUE;
    if (::setsockopt(s.get(), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) != 0)
        return socket_error("setsockopt");
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (::bind(s.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) return socket_error("bind");
    if (::listen(s.get(), 1) == SOCKET_ERROR) return socket_error("listen");
    int len = sizeof(addr);
    if (::getsockname(s.get(), reinterpret_cast<sockaddr*>(&addr), &len) == SOCKET_ERROR) return socket_error("getsockname");
    if (!set_nonblocking(s.get())) return socket_error("ioctlsocket");
    adopt(*state_, s.release(), ntohs(addr.sin_port));
    return Error();
}

Error TcpChunkServer::serve_once() {
    SocketUse use(*state_);
    if (use.socket() == INVALID_SOCKET) return Error(ErrorCategory::invalid_request, "server not listening");
    SOCKET accepted = INVALID_SOCKET;
    while (accepted == INVALID_SOCKET) {
        if (state_->closing.load()) return Error(ErrorCategory::cancellation, "the server was closed");
        WSAPOLLFD p{};
        p.fd = use.socket();
        p.events = POLLRDNORM;
        if (::WSAPoll(&p, 1, static_cast<int>(kPollInterval.count())) == SOCKET_ERROR) return socket_error("poll");
        if (p.revents == 0) continue;
        accepted = ::accept(use.socket(), nullptr, nullptr);
        if (accepted != INVALID_SOCKET) break;
        const int code = WSAGetLastError();
        // A client that has left again is not the end of the wait for one.
        if (code != WSAEWOULDBLOCK && code != WSAECONNRESET) return socket_error("accept", code);
    }
    SocketOwner conn(accepted);
    if (!set_nonblocking(conn.get())) return socket_error("ioctlsocket");
    Channel ch(conn.get(), *state_);
    Error e = serve_request(ch);
    if (!e.ok()) ch.fail(e);
    return e;
}

// ---- client ---------------------------------------------------------------
TcpChunkClient::TcpChunkClient() : state_(std::make_unique<TcpSocketState>()) {}
TcpChunkClient::~TcpChunkClient() { close(); }
void TcpChunkClient::close() { close_state(*state_); }
void TcpChunkClient::set_timeout(std::chrono::milliseconds t) noexcept { state_->timeout_ms = t.count(); }

Error TcpChunkClient::connect(const std::string& host, std::uint16_t port) {
    ensure_wsa();
    close();
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1) return Error(ErrorCategory::invalid_request, "bad host");
    SocketOwner s(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
    if (s.get() == INVALID_SOCKET) return socket_error("socket");
    if (!set_nonblocking(s.get())) return socket_error("ioctlsocket");
    if (::connect(s.get(), reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        if (WSAGetLastError() != WSAEWOULDBLOCK) return socket_error("connect");
        const std::int64_t ms = std::max<std::int64_t>(state_->timeout_ms.load(), 0);
        timeval limit{static_cast<long>(ms / 1000), static_cast<long>((ms % 1000) * 1000)};
        fd_set done, failed;
        FD_ZERO(&done);
        FD_ZERO(&failed);
        FD_SET(s.get(), &done);
        FD_SET(s.get(), &failed);
        const int r = ::select(0, nullptr, &done, &failed, &limit);
        if (r == SOCKET_ERROR) return socket_error("connect");
        if (r == 0) return socket_error("connect", WSAETIMEDOUT);
        if (FD_ISSET(s.get(), &failed)) {
            int code = 0, len = sizeof(code);
            ::getsockopt(s.get(), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&code), &len);
            return socket_error("connect", code);
        }
    }
    adopt(*state_, s.release(), port);
    return Error();
}

Error TcpChunkClient::transfer(const std::string& src_path, byte_offset offset,
                               byte_count length, const std::string& dst_path,
                               const TransferId& id) {
    SocketUse use(*state_);
    if (use.socket() == INVALID_SOCKET) return Error(ErrorCategory::invalid_request, "not connected");
    byte_count range_end = 0;
    if (!checked_add(offset, length, range_end)) return protocol_error("requested range overflows");
    if (src_path.empty() || dst_path.empty()) return protocol_error("a transfer needs a source and a destination path");
    Channel ch(use.socket(), *state_);
    Error e = fetch(ch, src_path, offset, length, dst_path, id);
    if (!e.ok()) ch.fail(e);
    return e;
}

#else // not Windows

namespace detail { struct TcpSocketState {}; }

namespace {
Error unsupported() { return Error(ErrorCategory::unsupported_path, "the tcp transport is implemented on Windows only"); }
} // namespace

TcpTransport::TcpTransport() { }
TcpTransport::~TcpTransport() { }
TcpChunkServer::TcpChunkServer() : state_(std::make_unique<detail::TcpSocketState>()) {}
TcpChunkServer::~TcpChunkServer() { }
Error TcpChunkServer::listen(std::uint16_t) { return unsupported(); }
std::uint16_t TcpChunkServer::port() const noexcept { return 0; }
void TcpChunkServer::set_timeout(std::chrono::milliseconds) noexcept { }
Error TcpChunkServer::serve_once() { return unsupported(); }
void TcpChunkServer::close() { }
TcpChunkClient::TcpChunkClient() : state_(std::make_unique<detail::TcpSocketState>()) {}
TcpChunkClient::~TcpChunkClient() { }
Error TcpChunkClient::connect(const std::string&, std::uint16_t) { return unsupported(); }
void TcpChunkClient::set_timeout(std::chrono::milliseconds) noexcept { }
Error TcpChunkClient::transfer(const std::string&, byte_offset, byte_count, const std::string&, const TransferId&) { return unsupported(); }
void TcpChunkClient::close() { }

#endif

} // namespace transfer_fabric
