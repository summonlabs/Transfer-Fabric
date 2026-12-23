#pragma once
#include "transfer_fabric/runtime.hpp"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>
using namespace transfer_fabric;

// A file in the system's temporary directory that is removed at the end.
class TempFile {
public:
    explicit TempFile(const char* name)
        : path_(std::filesystem::temp_directory_path() / (std::string("tf_example_") + TransferId::generate().to_string().substr(0, 8) + "_" + name)) {}
    ~TempFile() { std::error_code ec; std::filesystem::remove(path_, ec); }
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
    // The path as the library takes it: UTF-8.
    std::string path() const { const auto u = path_.u8string(); return std::string(u.begin(), u.end()); }
    bool write(const std::vector<std::uint8_t>& data) const {
        std::ofstream f(path_, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        return f.good();
    }
    std::vector<std::uint8_t> read() const {
        std::ifstream f(path_, std::ios::binary);
        return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
private:
    std::filesystem::path path_;
};

// Runs one transfer to its end. Prints why, if it does not complete.
inline bool run_transfer_and_wait(Runtime& rt, const TransferOptions& o, TransferHandle* handle = nullptr) {
    Error e;
    TransferHandle h = rt.submit(o, e);
    if (handle) *handle = h;
    if (e.ok() && rt.wait(h)) return true;
    if (e.ok()) e = rt.status(h).error;
    std::printf("transfer failed: %s\n", e.message.c_str());
    return false;
}

// Run a host<->host transfer of sz bytes and report success.
inline bool run_host_to_host(Runtime& rt, std::size_t sz) {
    std::vector<std::uint8_t> a(sz), b(sz, 0);
    for (std::size_t i=0;i<sz;++i) a[i] = (std::uint8_t)(i & 0xFF);
    EndpointHandle se, de;
    if (!rt.register_endpoint(EndpointDescriptor::host_memory(a.data(), sz), se).ok()) return false;
    if (!rt.register_endpoint(EndpointDescriptor::host_memory(b.data(), sz), de).ok()) return false;
    TransferOptions o; o.source=se; o.destination=de; o.policy.integrity_mode = VerificationMode::crc32c;
    return run_transfer_and_wait(rt, o) && std::memcmp(a.data(), b.data(), sz)==0;
}
