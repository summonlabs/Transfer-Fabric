#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "transfer_fabric/export.hpp"
#include "transfer_fabric/errors.hpp"
#include "transfer_fabric/types.hpp"
#include "transfer_fabric/transports/transport.hpp"
#include "transfer_fabric/transports/frame.hpp"
#include "transfer_fabric/transfer_id.hpp"

namespace transfer_fabric {

namespace detail { struct TcpSocketState; }

// Framed TCP transport. It is a real, minimal distributed-transfer transport:
// bounded frames, explicit message types, CRC-protected payloads, acks, error
// frames, malformed-frame rejection, and partial-frame handling. It is not a
// replacement for RDMA or a future high-performance transport.
class TF_API TcpTransport : public Transport {
public:
    TcpTransport();
    ~TcpTransport();
    std::string name() const override { return "tcp"; }

    // A host:port endpoint.
    struct Address { std::string host; std::uint16_t port; };

    // Returns the default loopback port for tests/examples.
    static std::uint16_t default_port() noexcept { return Protocol::kDefaultPort; }

    // How long a connected peer may stay silent before a transfer is given up.
    static constexpr std::chrono::milliseconds default_timeout() noexcept { return std::chrono::seconds(30); }
};

// Server side: serves a file region (source) to a single client. It streams the
// region in bounded chunk frames, waits for acks, and commits. Handles protocol
// errors and disconnect cleanly, and tells the client why a request failed.
class TF_API TcpChunkServer {
public:
    TcpChunkServer();
    ~TcpChunkServer();   // close()
    TcpChunkServer(const TcpChunkServer&) = delete;
    TcpChunkServer& operator=(const TcpChunkServer&) = delete;

    // Binds the loopback address and listens. Port 0 takes a free port: see
    // port(). A server that already listens is closed first.
    Error listen(std::uint16_t port);
    // The port in use, 0 when not listening.
    std::uint16_t port() const noexcept;
    void set_timeout(std::chrono::milliseconds peer_silence) noexcept;
    // Accepts and serves exactly one transfer request, then closes the
    // connection. Success means that the client has confirmed the whole region.
    // It waits for a client without a time limit; close() ends the wait. The
    // server reads the file lazily per chunk.
    Error serve_once();
    // Stops listening, and ends a serve_once() that runs on another thread. No
    // call uses the sockets any more when it returns.
    void close();
private:
    std::unique_ptr<detail::TcpSocketState> state_;
};

// Client side: connects to a server and pulls a file region into a local file.
class TF_API TcpChunkClient {
public:
    TcpChunkClient();
    ~TcpChunkClient();   // close()
    TcpChunkClient(const TcpChunkClient&) = delete;
    TcpChunkClient& operator=(const TcpChunkClient&) = delete;

    // `host` is an IPv4 address. An earlier connection is closed first.
    Error connect(const std::string& host, std::uint16_t port);
    void set_timeout(std::chrono::milliseconds peer_silence) noexcept;
    // Request transfer of [offset, offset+length) of server-side src_path into
    // local dst_path. Blocks until complete. Validates every frame and CRC. The
    // bytes are placed at the same offset as in the source. They are collected
    // in a file next to dst_path that replaces it at the end: after a failure
    // dst_path is what it was before. A connection serves one transfer.
    Error transfer(const std::string& src_path, byte_offset offset,
                   byte_count length, const std::string& dst_path,
                   const TransferId& id);
    // Ends a transfer() that runs on another thread as well.
    void close();
private:
    std::unique_ptr<detail::TcpSocketState> state_;
};

} // namespace transfer_fabric
