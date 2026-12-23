// The TCP transport against peers that misbehave, stay silent or leave. Each
// case can be run alone:  test_tcp <name>
#if defined(_WIN32)   // before windows.h, which tf_test.hpp includes
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include "tf_test.hpp"

#include "transfer_fabric/transports/frame.hpp"
#include "transfer_fabric/transports/tcp.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <string>
#include <thread>
#include <vector>

using namespace transfer_fabric;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

#if defined(_WIN32)
namespace {
using Bytes = std::vector<std::uint8_t>;

Bytes pattern(std::size_t n) {
    Bytes v(n);
    std::uint32_t x = 12345;
    for (auto& b : v) { x = x * 1664525u + 1013904223u; b = static_cast<std::uint8_t>(x >> 24); }
    return v;
}
std::string utf8(const fs::path& p) { const auto u = p.u8string(); return std::string(u.begin(), u.end()); }

struct TempDir {
    fs::path path;
    TempDir() : path(fs::temp_directory_path() / ("tf_tcp_" + TransferId::generate().to_string())) { fs::create_directories(path); }
    ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
    std::string file(const fs::path& name, const Bytes& data) const {
        std::ofstream f(path / name, std::ios::binary);
        f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        return utf8(path / name);
    }
    Bytes read(const fs::path& name) const {
        std::ifstream f(path / name, std::ios::binary);
        return Bytes(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    std::size_t files() const { return static_cast<std::size_t>(std::distance(fs::directory_iterator(path), fs::directory_iterator())); }
};

struct Wsa { Wsa() { WSADATA d; WSAStartup(MAKEWORD(2, 2), &d); } ~Wsa() { WSACleanup(); } } const wsa;

sockaddr_in loopback(std::uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    return a;
}

// A hand-written peer: sends frames as they are given, in one packet if asked.
struct Peer {
    SOCKET s{INVALID_SOCKET};
    FrameDecoder dec;
    ~Peer() { close(); }
    void close() { if (s != INVALID_SOCKET) ::closesocket(s); s = INVALID_SOCKET; }
    static void put(Bytes& out, FrameType t, FrameHeader h = {}, const Bytes& payload = {}) {
        h.type = static_cast<std::uint8_t>(t);
        Bytes one;
        FrameEncoder::encode(h, payload.empty() ? nullptr : payload.data(), payload.size(), one);
        out.insert(out.end(), one.begin(), one.end());
    }
    bool send(const Bytes& b) { return ::send(s, reinterpret_cast<const char*>(b.data()), static_cast<int>(b.size()), 0) == static_cast<int>(b.size()); }
    bool send(FrameType t, const FrameHeader& h = {}, const Bytes& payload = {}) { Bytes b; put(b, t, h, payload); return send(b); }
    // Reads until a frame of the given type; false when the connection ends.
    bool until(FrameType t, DecodedFrame& f) {
        Error e;
        for (;;) {
            if (auto got = dec.feed(nullptr, 0, e)) {
                f = std::move(*got);
                if (f.header.type == static_cast<std::uint8_t>(t)) return true;
                continue;
            }
            char buf[4096];
            const int r = ::recv(s, buf, sizeof(buf), 0);
            if (r <= 0 || !e.ok()) return false;
            if (auto got = dec.feed(reinterpret_cast<const std::uint8_t*>(buf), static_cast<std::size_t>(r), e)) {
                f = std::move(*got);
                if (f.header.type == static_cast<std::uint8_t>(t)) return true;
            }
        }
    }
};

struct FakeClient : Peer {
    explicit FakeClient(std::uint16_t port) {
        s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a = loopback(port);
        if (::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0) close();
    }
};

// A server that runs a script against one client.
struct FakeServer {
    SOCKET listener;
    std::uint16_t port{0};
    std::thread thread;
    explicit FakeServer(std::function<void(Peer&)> script) : listener(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) {
        sockaddr_in a = loopback(0);
        ::bind(listener, reinterpret_cast<sockaddr*>(&a), sizeof(a));
        ::listen(listener, 1);
        int len = sizeof(a);
        ::getsockname(listener, reinterpret_cast<sockaddr*>(&a), &len);
        port = ntohs(a.sin_port);
        thread = std::thread([this, script] { Peer p; p.s = ::accept(listener, nullptr, nullptr); script(p); });
    }
    ~FakeServer() { thread.join(); ::closesocket(listener); }
};

Bytes request_payload(const std::string& path) {
    Bytes p;
    for (int i = 0; i < 4; ++i) p.push_back(static_cast<std::uint8_t>(path.size() >> (8 * i)));
    p.insert(p.end(), path.begin(), path.end());
    return p;
}

// A port that was free a moment ago.
std::uint16_t free_port() {
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a = loopback(0);
    ::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a));
    int len = sizeof(a);
    ::getsockname(s, reinterpret_cast<sockaddr*>(&a), &len);
    ::closesocket(s);
    return ntohs(a.sin_port);
}

struct Serving {
    TcpChunkServer server;
    std::uint16_t port{free_port()};
    std::future<Error> result;
    Serving() {
        TF_REQUIRE(server.listen(port).ok());
        result = std::async(std::launch::async, [this] { return server.serve_once(); });
    }
};

Error pull(std::uint16_t port, const std::string& src, byte_offset off, byte_count n, const std::string& dst) {
    TcpChunkClient c;
    if (Error e = c.connect("127.0.0.1", port); !e.ok()) return e;
    return c.transfer(src, off, n, dst, TransferId::generate());
}
} // namespace

TF_TEST(tcp_sizes_and_names) {
    TempDir dir;
    // Nothing, one chunk, more than one 16 MiB chunk.
    for (std::size_t n : {std::size_t(0), std::size_t(100001), std::size_t((16u << 20) + 77)}) {
        const Bytes data = pattern(n);
        const std::string src = dir.file(fs::path(u8"quelle-\u00f6-\u4fdd.bin"), data);
        Serving s;
        const Error e = pull(s.port, src, 0, n, utf8(dir.path / fs::path(u8"ziel-\u00f6-\u5b58.bin")));
        TF_CHECK(e.ok());
        TF_CHECK(s.result.get().ok());
        TF_CHECK(dir.read(fs::path(u8"ziel-\u00f6-\u5b58.bin")) == data);
        TF_EQ(dir.files(), std::size_t(2));
    }
}

TF_TEST(tcp_refusal_has_a_reason) {
    TempDir dir;
    const Bytes old = pattern(500);
    const std::string dst = dir.file("dst.bin", old), src = dir.file("src.bin", pattern(1000));
    struct { std::string path; byte_count length; const char* reason; } const cases[] = {
        {utf8(dir.path / "missing.bin"), 10, "cannot open source file"},
        {src, 2000, "short read"},
        {utf8(dir.path) + "\\x\\..\\src.bin", 10, "source path refused"},
    };
    for (const auto& c : cases) {
        Serving s;
        const Error e = pull(s.port, c.path, 0, c.length, dst);
        if (e.message.find(c.reason) == std::string::npos) std::printf("  got: %s\n", e.message.c_str());
        TF_CHECK(e.message.find(c.reason) != std::string::npos);
        TF_CHECK(!s.result.get().ok());
        // The file that was there before is still there, and nothing else is.
        TF_CHECK(dir.read("dst.bin") == old);
        TF_EQ(dir.files(), std::size_t(2));
    }
}

TF_TEST(tcp_broken_transfer_keeps_the_destination) {
    TempDir dir;
    const Bytes old = pattern(500), data = pattern(1000);
    const std::string dst = dir.file("dst.bin", old);
    for (bool commit : {false, true}) {   // the server leaves, or commits too early
        bool acked = false;
        Error e;
        {
            FakeServer server([&](Peer& p) {
                DecodedFrame f;
                p.until(FrameType::hello, f);
                p.send(FrameType::hello_ack);
                if (!p.until(FrameType::transfer_req, f)) return;
                FrameHeader h;
                h.transfer_id = f.header.transfer_id;
                h.length = 400;
                p.send(FrameType::chunk, h, Bytes(data.begin(), data.begin() + 400));
                p.until(FrameType::chunk_ack, f);
                if (!commit) return;
                p.send(FrameType::commit, h);
                acked = p.until(FrameType::commit_ack, f);
            });
            e = pull(server.port, "x", 0, data.size(), dst);
        }
        TF_CHECK(!e.ok());
        TF_CHECK(!acked);
        TF_CHECK(dir.read("dst.bin") == old);
        TF_EQ(dir.files(), std::size_t(1));
    }
}

TF_TEST(tcp_silent_server_times_out) {
    TempDir dir;
    std::promise<void> done;
    FakeServer server([&](Peer&) { done.get_future().wait(); });
    TcpChunkClient c;
    c.set_timeout(200ms);
    TF_REQUIRE(c.connect("127.0.0.1", server.port).ok());
    const auto t0 = std::chrono::steady_clock::now();
    const Error e = c.transfer("x", 0, 10, utf8(dir.path / "d"), TransferId(1, 2));
    const auto took = std::chrono::steady_clock::now() - t0;
    done.set_value();
    TF_CHECK(e.category == ErrorCategory::transient_transport);
    TF_CHECK(took >= 190ms && took < 5s);
}

TF_TEST(tcp_silent_client_times_out) {
    TcpChunkServer server;
    server.set_timeout(200ms);
    const std::uint16_t port = free_port();
    TF_REQUIRE(server.listen(port).ok());
    auto result = std::async(std::launch::async, [&] { return server.serve_once(); });
    FakeClient c(port);
    TF_CHECK(result.wait_for(5s) == std::future_status::ready);
    c.close();
    TF_CHECK(!result.get().ok());
}

TF_TEST(tcp_close_ends_the_server) {
    for (bool connected : {false, true}) {
        Serving s;
        std::unique_ptr<FakeClient> c;
        if (connected) {
            c = std::make_unique<FakeClient>(s.port);
            DecodedFrame f;
            TF_CHECK(c->send(FrameType::hello) && c->until(FrameType::hello_ack, f));
        }
        std::this_thread::sleep_for(30ms);
        s.server.close();
        // close() has returned: the call that used the sockets is over.
        TF_CHECK(s.result.wait_for(connected ? 0s : 2s) == std::future_status::ready);
        c.reset();
        TF_CHECK(!s.result.get().ok());
        TF_CHECK(!s.server.serve_once().ok());
    }
}

TF_TEST(tcp_close_ends_the_client) {
    TempDir dir;
    std::promise<void> done;
    FakeServer server([&](Peer&) { done.get_future().wait(); });
    TcpChunkClient c;
    TF_REQUIRE(c.connect("127.0.0.1", server.port).ok());
    auto result = std::async(std::launch::async, [&] { return c.transfer("x", 0, 10, utf8(dir.path / "d"), TransferId(1, 2)); });
    std::this_thread::sleep_for(50ms);
    c.close();
    const bool ready = result.wait_for(0s) == std::future_status::ready;
    done.set_value();
    TF_CHECK(ready);
    TF_CHECK(!result.get().ok());
}

TF_TEST(tcp_frames_in_one_packet) {
    TempDir dir;
    const Bytes data = pattern(3000);
    const std::string src = dir.file("src.bin", data);
    Serving s;
    FakeClient c(s.port);
    FrameHeader h;
    h.transfer_id = TransferId(3, 4);
    h.length = data.size();
    Bytes both;
    Peer::put(both, FrameType::hello);
    Peer::put(both, FrameType::transfer_req, h, request_payload(src));
    TF_REQUIRE(c.send(both));
    DecodedFrame f;
    auto chunk = std::async(std::launch::async, [&] { return c.until(FrameType::chunk, f); });
    const bool came = chunk.wait_for(5s) == std::future_status::ready;
    TF_CHECK(came);
    if (!came) { ::shutdown(c.s, SD_BOTH); c.close(); }
    if (chunk.get()) {
        TF_CHECK(f.payload == data);
        c.send(FrameType::chunk_ack, f.header);
        TF_CHECK(c.until(FrameType::commit, f));
        c.send(FrameType::commit_ack, f.header);
        TF_CHECK(s.result.get().ok());
    }
}

TF_TEST(tcp_success_needs_the_confirmation) {
    TempDir dir;
    const std::string src = dir.file("src.bin", pattern(100));
    Serving s;
    FakeClient c(s.port);
    FrameHeader h;
    h.transfer_id = TransferId(3, 4);
    h.length = 100;
    DecodedFrame f;
    TF_REQUIRE(c.send(FrameType::hello) && c.until(FrameType::hello_ack, f));
    TF_REQUIRE(c.send(FrameType::transfer_req, h, request_payload(src)) && c.until(FrameType::chunk, f));
    TF_REQUIRE(c.send(FrameType::chunk_ack, f.header) && c.until(FrameType::commit, f));
    c.close();   // gone before it said that the file is in place
    TF_CHECK(!s.result.get().ok());
}

// A client that never reads, so the server is stuck in the middle of a chunk.
TF_TEST(tcp_malformed_data_ends_a_blocked_send) {
    TempDir dir;
    const std::string src = dir.file("src.bin", pattern(16u << 20));
    Serving s;
    FakeClient c(s.port);
    FrameHeader h;
    h.transfer_id = TransferId(3, 4);
    h.length = 16u << 20;
    DecodedFrame f;
    TF_REQUIRE(c.send(FrameType::hello) && c.until(FrameType::hello_ack, f));
    TF_REQUIRE(c.send(FrameType::transfer_req, h, request_payload(src)));
    const Bytes junk(1u << 20, 0xEE);
    int taken = 0;
    while (taken < 64 && c.send(junk)) ++taken;
    c.close();
    TF_CHECK(taken < 64);   // it does not go on collecting the junk
    TF_CHECK(s.result.get().category == ErrorCategory::invalid_request);
}

TF_TEST(tcp_half_closed_client_ends_a_blocked_send) {
    TempDir dir;
    const std::string src = dir.file("src.bin", pattern(16u << 20));
    Serving s;
    s.server.set_timeout(200ms);
    FakeClient c(s.port);
    FrameHeader h;
    h.transfer_id = TransferId(3, 4);
    h.length = 16u << 20;
    Bytes all;
    Peer::put(all, FrameType::hello);
    Peer::put(all, FrameType::transfer_req, h, request_payload(src));
    Peer::put(all, FrameType::bye);   // one frame more than the server asks for
    TF_REQUIRE(c.send(all));
    ::shutdown(c.s, SD_SEND);
    TF_CHECK(s.result.wait_for(5s) == std::future_status::ready);
    c.close();
    TF_CHECK(!s.result.get().ok());
}

TF_TEST(tcp_checksum_zero_is_checked) {
    Bytes out;
    Peer::put(out, FrameType::chunk, {}, {'a', 'b', 'c'});
    for (std::size_t i = 0; i < 4; ++i) out[frame_layout::kCrcOff + i] = 0;
    FrameDecoder dec;
    Error e;
    TF_CHECK(!dec.feed(out.data(), out.size(), e).has_value());
    TF_CHECK(e.category == ErrorCategory::integrity_failure);
}

TF_TEST(tcp_port_is_reported_and_exclusive) {
    TcpChunkServer server;
    TF_REQUIRE(server.listen(0).ok());
    const std::uint16_t port = server.port();
    TF_CHECK(port != 0);
    // Another socket cannot share the port and take the clients.
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    BOOL on = TRUE;
    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
    sockaddr_in a = loopback(port);
    TF_CHECK(::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0);
    ::closesocket(s);
    TF_REQUIRE(server.listen(0).ok());   // again: the first socket is given back
    TF_CHECK(server.port() != 0);
    server.close();
    TF_EQ(server.port(), std::uint16_t(0));
}
#else
TF_TEST(tcp_is_windows_only) { TcpChunkServer s; TF_CHECK(!s.listen(0).ok()); }
#endif

TF_TEST_MAIN()
