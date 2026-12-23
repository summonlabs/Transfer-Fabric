#include "transfer_fabric/runtime.hpp"
#include "transfer_fabric/telemetry.hpp"
#include "transfer_fabric/platform/cuda_detect.hpp"
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>
#include "transfer_fabric/export.hpp"
#if TF_ENABLE_CUDA
#include <cuda_runtime.h>
#endif

using namespace transfer_fabric;
using clock_type = std::chrono::steady_clock;
static std::uint64_t now_ns2() { return (std::uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(clock_type::now().time_since_epoch()).count(); }
static double gibps(std::uint64_t bytes, std::uint64_t nsec) { return nsec ? (double(bytes)/(1024.0*1024.0*1024.0))/(double(nsec)/1e9) : 0.0; }

// Every benchmark returns whether the content arrived; a number for a transfer
// that did not is worthless.
static bool report(const char* what, std::uint64_t sz, std::uint64_t bytes, std::uint64_t nsec, bool ok) {
    std::printf("%-12s %8llu B   %8.3f GiB/s   ok=%d\n", what, (unsigned long long)sz, gibps(bytes, nsec), ok);
    return ok;
}
static std::vector<std::uint8_t> pattern(std::uint64_t sz) {
    std::vector<std::uint8_t> a((size_t)sz);
    for (size_t i=0;i<a.size();++i) a[i]=(std::uint8_t)(i&0xFF);
    return a;
}
static bool move(Runtime& rt, const EndpointHandle& s, const EndpointHandle& d) {
    TransferOptions o; o.source=s; o.destination=d; Error e;
    TransferHandle h = rt.submit(o, e);
    return e.ok() && rt.wait(h);
}

static bool bench_host_to_host(std::uint64_t sz) {
    std::vector<std::uint8_t> a = pattern(sz);
    const int n = 8;   // each transfer has its own destination
    std::vector<std::vector<std::uint8_t>> b((size_t)n, std::vector<std::uint8_t>((size_t)sz, 0));
    Runtime rt({}); EndpointHandle se;
    rt.register_endpoint(EndpointDescriptor::host_memory(a.data(), sz), se);
    std::vector<EndpointHandle> de((size_t)n);
    for (int r=0;r<n;++r) rt.register_endpoint(EndpointDescriptor::host_memory(b[(size_t)r].data(), sz), de[(size_t)r]);
    bool ok = true;
    for (auto& d : de) ok = move(rt, se, d) && ok;   // warm-up
    std::uint64_t t0=now_ns2();
    std::vector<TransferHandle> hs;
    for (auto& d : de) { TransferOptions o; o.source=se; o.destination=d; Error e;
        TransferHandle h = rt.submit(o,e); ok = ok && e.ok(); hs.push_back(h); }
    for (auto& h : hs) ok = rt.wait(h) && ok;   // measure to completion, not just submit
    std::uint64_t t1=now_ns2();
    for (auto& x : b) ok = ok && x == a;
    rt.shutdown();
    return report("host->host", sz, sz*(std::uint64_t)n, t1-t0, ok);
}

static bool bench_file(std::uint64_t sz) {
    const std::filesystem::path p = std::filesystem::temp_directory_path() / ("tf_bench_" + TransferId::generate().to_string() + ".bin");
    std::vector<std::uint8_t> a = pattern(sz), b((size_t)sz, 0);
    { std::ofstream f(p, std::ios::binary); f.write(reinterpret_cast<const char*>(a.data()), (std::streamsize)a.size()); }
    bool ok = false; std::uint64_t t0 = 0, t1 = 0;
    {
        const auto u = p.u8string();
        Runtime rt({}); EndpointHandle fe, he;
        ok = rt.register_endpoint(EndpointDescriptor::file_region(std::string(u.begin(), u.end()), 0, sz), fe).ok()
          && rt.register_endpoint(EndpointDescriptor::host_memory(b.data(), sz), he).ok();
        t0=now_ns2(); ok = ok && move(rt, fe, he); t1=now_ns2();
        ok = ok && a == b;
        rt.shutdown();
    }
    std::error_code ec; std::filesystem::remove(p, ec);
    return report("file->host", sz, sz, t1-t0, ok);
}

static bool bench_cuda(std::uint64_t sz) {
#if TF_ENABLE_CUDA
    if (!cuda_available()) { std::printf("cuda: unavailable\n"); return true; }
    std::vector<std::uint8_t> a = pattern(sz), rb((size_t)sz, 0);
    void* dev=nullptr; if (cudaMalloc(&dev, sz) != cudaSuccess) { std::printf("cuda: no device memory\n"); return false; }
    bool ok = false; std::uint64_t t0 = 0, t1 = 0;
    {
        Runtime rt({}); EndpointHandle he, de;
        ok = rt.register_endpoint(EndpointDescriptor::host_memory(a.data(), sz), he).ok()
          && rt.register_endpoint(EndpointDescriptor::device_memory(0, dev, sz), de).ok();
        t0=now_ns2(); ok = ok && move(rt, he, de); t1=now_ns2();
        ok = ok && cudaMemcpy(rb.data(), dev, sz, cudaMemcpyDeviceToHost) == cudaSuccess && a == rb;
        rt.shutdown();
    }
    cudaFree(dev);
    return report("pageable H2D", sz, sz, t1-t0, ok);
#else
    (void)sz;
    std::printf("cuda: built without the CUDA backend\n");
    return true;
#endif
}

static bool bench_planner(std::uint64_t sz) {
    Runtime rt({}); std::vector<std::uint8_t> a((size_t)sz), b((size_t)sz,0);
    EndpointHandle se, de; rt.register_endpoint(EndpointDescriptor::host_memory(a.data(), sz), se);
    rt.register_endpoint(EndpointDescriptor::host_memory(b.data(), sz), de);
    bool ok = true;
    std::uint64_t t0=now_ns2(); for (int i=0;i<1000;++i) { TransferPolicy p; ok = rt.plan(se, de, sz, p).found && ok; } std::uint64_t t1=now_ns2();
    std::printf("planner overhead: %.3f us/plan   ok=%d\n", double(t1-t0)/1000.0/1000.0, ok);
    rt.shutdown();
    return ok;
}

int main() {
    std::printf("Transfer Fabric benchmarks\n");
    bool ok = bench_host_to_host((std::uint64_t)64u * 1024u * 1024u);
    ok = bench_host_to_host((std::uint64_t)64u * 1024u) && ok;
    ok = bench_file((std::uint64_t)64u * 1024u * 1024u) && ok;
    ok = bench_cuda((std::uint64_t)64u * 1024u * 1024u) && ok;
    ok = bench_planner((std::uint64_t)1024u * 1024u) && ok;
    return ok ? 0 : 1;
}
