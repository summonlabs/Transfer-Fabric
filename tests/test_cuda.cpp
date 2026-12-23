#include "tf_test.hpp"
#include "transfer_fabric/runtime.hpp"
#include "transfer_fabric/platform/cuda.hpp"
#include "transfer_fabric/platform/cuda_detect.hpp"
#include "transfer_fabric/staging.hpp"
#include <cuda_runtime.h>
#include <vector>
#include <cstring>
#include <cstdio>
#include <string>

using namespace transfer_fabric;

static int g_device = 0;

TF_TEST(cuda_detect) {
    // Real host/toolkit detection, not a hard-coded assumption.
    TF_CHECK(cuda_available() == (platform::cuda::device_count() > 0));
    auto devs = cuda_devices();
    if (cuda_available()) {
        TF_REQUIRE(!devs.empty());
        TF_CHECK(devs[0].compute_major >= 5);
        TF_CHECK(devs[0].vram_bytes > 0);
        std::printf("  device: %s vram=%llu compute=%d.%d\n", devs[0].name.c_str(),
                    (unsigned long long)devs[0].vram_bytes, devs[0].compute_major, devs[0].compute_minor);
    }
}

TF_TEST(cuda_pageable_h2d_d2h) {
    if (!cuda_available()) { TF_CHECK(true); return; }
    const std::size_t n = 1u << 20;
    std::vector<std::uint8_t> host(n);
    for (std::size_t i=0;i<n;++i) host[i] = (std::uint8_t)((i*13+5)&0xFF);
    void* dev = nullptr;
    TF_REQUIRE(cudaMalloc(&dev, n) == cudaSuccess);
    std::vector<std::uint8_t> readback(n, 0);
    Runtime rt({});
    EndpointHandle he, de;
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::host_memory(host.data(), n), he).ok());
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::device_memory(g_device, dev, n), de).ok());
    // H2D
    TransferOptions opts; opts.source=he; opts.destination=de;
    opts.policy.integrity_mode = VerificationMode::sha256;
    Error err; TransferHandle h = rt.submit(opts, err);
    TF_REQUIRE(err.ok());
    TF_REQUIRE(rt.wait(h));
    // verify on device by reading back
    TF_REQUIRE(cudaMemcpy(readback.data(), dev, n, cudaMemcpyDeviceToHost) == cudaSuccess);
    TF_REQUIRE(cudaDeviceSynchronize() == cudaSuccess);
    TF_CHECK(std::memcmp(host.data(), readback.data(), n)==0);
    // D2H
    EndpointHandle he2;
    rt.register_endpoint(EndpointDescriptor::host_memory(readback.data(), n), he2);
    TransferOptions d2h; d2h.source=de; d2h.destination=he2;
    TransferHandle h2 = rt.submit(d2h, err);
    TF_REQUIRE(err.ok());
    TF_REQUIRE(rt.wait(h2));
    TF_CHECK(std::memcmp(host.data(), readback.data(), n)==0);
    rt.shutdown();
    TF_REQUIRE(cudaFree(dev) == cudaSuccess);
    TF_REQUIRE(cudaGetLastError() == cudaSuccess);
}

TF_TEST(cuda_pinned_h2d) {
    if (!cuda_available()) { TF_CHECK(true); return; }
    const std::size_t n = 1u << 20;
    void* pinned = nullptr;
    TF_REQUIRE(cudaMallocHost(&pinned, n) == cudaSuccess);
    std::uint8_t* phost = static_cast<std::uint8_t*>(pinned);
    for (std::size_t i=0;i<n;++i) phost[i] = (std::uint8_t)(i&0xFF);
    void* dev = nullptr;
    TF_REQUIRE(cudaMalloc(&dev, n) == cudaSuccess);
    std::vector<std::uint8_t> readback(n, 0);
    Runtime rt({});
    EndpointHandle pe, de;
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::host_memory(pinned, n, /*pinned=*/true), pe).ok());
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::device_memory(g_device, dev, n), de).ok());
    TransferOptions opts; opts.source=pe; opts.destination=de;
    Error err; TransferHandle h = rt.submit(opts, err);
    TF_REQUIRE(err.ok()); TF_REQUIRE(rt.wait(h));
    TF_REQUIRE(cudaMemcpy(readback.data(), dev, n, cudaMemcpyDeviceToHost) == cudaSuccess);
    TF_REQUIRE(cudaDeviceSynchronize() == cudaSuccess);
    TF_CHECK(std::memcmp(phost, readback.data(), n)==0);
    rt.shutdown();
    TF_REQUIRE(cudaFree(dev)==cudaSuccess);
    TF_REQUIRE(cudaFreeHost(pinned)==cudaSuccess);
    TF_REQUIRE(cudaGetLastError()==cudaSuccess);
}

TF_TEST(cuda_device_to_device) {
    if (!cuda_available()) { TF_CHECK(true); return; }
    const std::size_t n = 1u << 20;
    void* dsrc = nullptr; void* ddst = nullptr;
    TF_REQUIRE(cudaMalloc(&dsrc, n)==cudaSuccess);
    TF_REQUIRE(cudaMalloc(&ddst, n)==cudaSuccess);
    std::vector<std::uint8_t> host(n); for (size_t i=0;i<n;++i) host[i]=(std::uint8_t)((i*3+9)&0xFF);
    TF_REQUIRE(cudaMemcpy(dsrc, host.data(), n, cudaMemcpyHostToDevice)==cudaSuccess);
    Runtime rt({});
    EndpointHandle sdev, ddev;
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::device_memory(g_device, dsrc, n), sdev).ok());
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::device_memory(g_device, ddst, n), ddev).ok());
    TransferOptions opts; opts.source=sdev; opts.destination=ddev;
    Error err; TransferHandle h = rt.submit(opts, err);
    TF_REQUIRE(err.ok()); TF_REQUIRE(rt.wait(h));
    std::vector<std::uint8_t> rb(n,0);
    TF_REQUIRE(cudaMemcpy(rb.data(), ddst, n, cudaMemcpyDeviceToHost)==cudaSuccess);
    TF_REQUIRE(cudaDeviceSynchronize()==cudaSuccess);
    TF_CHECK(std::memcmp(host.data(), rb.data(), n)==0);
    rt.shutdown();
    TF_REQUIRE(cudaFree(dsrc)==cudaSuccess);
    TF_REQUIRE(cudaFree(ddst)==cudaSuccess);
    TF_REQUIRE(cudaGetLastError()==cudaSuccess);
}

TF_TEST(cuda_cleanup_zero) {
    if (!cuda_available()) { TF_CHECK(true); return; }
    // After the above transfers, the runtime should have released everything.
    // We verify by querying device memory usage before/after (best effort).
    size_t free0=0, total0=0; size_t free1=0, total1=0;
    cudaMemGetInfo(&free0, &total0);
    // allocate nothing extra; just ensure no runtime leak by doing a small transfer pool
    Runtime rt({});
    {
        std::vector<std::uint8_t> a(4096), b(4096,0);
        EndpointHandle sa, da;
        rt.register_endpoint(EndpointDescriptor::host_memory(a.data(), 4096), sa);
        rt.register_endpoint(EndpointDescriptor::host_memory(b.data(), 4096), da);
        TransferOptions o; o.source=sa; o.destination=da; Error e;
        TransferHandle h = rt.submit(o, e); TF_REQUIRE(e.ok()); TF_REQUIRE(rt.wait(h));
    }
    rt.shutdown();
    cudaDeviceSynchronize();
    cudaMemGetInfo(&free1, &total1);
    TF_CHECK(free1 >= free0 - (size_t)(4u<<20));   // no large leak (allow small slack)
}

#if defined(_WIN32)
// file -> pinned staging -> device: the asynchronous pipeline, several
// transfers at a time, on staging buffers that earlier transfers gave back.
TF_TEST(cuda_staged_file_to_device) {
    if (!cuda_available()) { TF_CHECK(true); return; }
    const int N = 4;
    const std::size_t n = 1u << 20;
    char dir[MAX_PATH + 1];
    DWORD dn = GetTempPathA(sizeof(dir), dir);
    const std::string tmp(dn != 0 && dn <= sizeof(dir) ? dir : "");
    std::vector<std::vector<std::uint8_t>> host(N, std::vector<std::uint8_t>(n));
    std::vector<std::string> paths(N);
    std::vector<void*> dev(N, nullptr);
    for (int i=0;i<N;++i) {
        for (std::size_t j=0;j<n;++j) host[i][j] = (std::uint8_t)((j*5 + (j>>10) + (std::size_t)i*61) & 0xFF);
        paths[i] = tmp + "tf_cuda_stage_" + std::to_string(i) + ".bin";
        HANDLE f = CreateFileA(paths[i].c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        TF_REQUIRE(f != INVALID_HANDLE_VALUE);
        DWORD w = 0;
        const BOOL wrote = WriteFile(f, host[i].data(), (DWORD)n, &w, nullptr);
        CloseHandle(f);
        TF_REQUIRE(wrote && w == (DWORD)n);
        TF_REQUIRE(cudaMalloc(&dev[i], n) == cudaSuccess);
    }
    int unfinished = 0, wrong = 0;
    {
        Runtime rt({});
        std::vector<EndpointHandle> fe(N), de(N);
        for (int i=0;i<N;++i) {
            TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::file_region(paths[i], 0, n), fe[i]).ok());
            TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::device_memory(g_device, dev[i], n), de[i]).ok());
        }
        PlanResult pr = rt.plan(fe[0], de[0], n, TransferPolicy{});
        TF_REQUIRE(pr.found);
        TF_CHECK(!pr.best.is_direct());
        std::vector<std::uint8_t> readback(n, 0);
        for (int round=0; round<4; ++round) {
            for (int i=0;i<N;++i) TF_REQUIRE(cudaMemset(dev[i], 0, n) == cudaSuccess);
            std::vector<TransferHandle> hs(N);
            for (int i=0;i<N;++i) {
                TransferOptions o; o.source=fe[i]; o.destination=de[i];
                o.policy.integrity_mode = VerificationMode::crc32c;
                Error e; hs[i] = rt.submit(o, e);
                TF_REQUIRE(e.ok());
            }
            for (int i=0;i<N;++i) {
                if (!rt.wait(hs[i])) { ++unfinished; continue; }
                TF_REQUIRE(cudaMemcpy(readback.data(), dev[i], n, cudaMemcpyDeviceToHost) == cudaSuccess);
                if (std::memcmp(host[i].data(), readback.data(), n)!=0) ++wrong;
            }
        }
        rt.shutdown();
    }
    TF_EQ(unfinished, 0);
    TF_EQ(wrong, 0);
    for (int i=0;i<N;++i) { TF_CHECK(cudaFree(dev[i]) == cudaSuccess); DeleteFileA(paths[i].c_str()); }
    TF_CHECK(cudaGetLastError() == cudaSuccess);
}

// A transfer that breaks off in the middle of the overlapped pipeline gives its
// buffers back, and the ones after it are not disturbed.
TF_TEST(cuda_pipeline_recovers_after_a_failure) {
    if (!cuda_available()) { TF_CHECK(true); return; }
    const std::size_t n = 1u << 20;
    std::vector<std::uint8_t> data(n), readback(n, 0);
    for (std::size_t i=0;i<n;++i) data[i] = (std::uint8_t)((i*37+(i>>12)*11+3)>>1);
    char dir[MAX_PATH + 1];
    TF_REQUIRE(GetTempPathA(sizeof(dir), dir) != 0);
    const std::string path = std::string(dir) + "tf_cuda_break_" + std::to_string(GetCurrentProcessId()) + ".bin";
    auto store = [&](std::size_t size) {
        HANDLE h = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        DWORD w = 0;
        const bool ok = h != INVALID_HANDLE_VALUE && WriteFile(h, data.data(), (DWORD)size, &w, nullptr) && w == size && SetEndOfFile(h);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        return ok;
    };
    TF_REQUIRE(store(n));
    void* dev = nullptr;
    TF_REQUIRE(cudaMalloc(&dev, n) == cudaSuccess);
    {
        Runtime rt({});
        EndpointHandle fe, de;
        TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::file_region(path, 0, n), fe).ok());
        TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::device_memory(g_device, dev, n), de).ok());
        TransferOptions o; o.source=fe; o.destination=de;
        o.policy.integrity_mode = VerificationMode::sha256;
        o.policy.retry_limit = 1;
        for (int round=0; round<20; ++round) {
            TF_REQUIRE(store(n / 2 + 100));
            Error e; TransferHandle h = rt.submit(o, e);
            TF_REQUIRE(e.ok());
            TF_CHECK(!rt.wait(h));
            TF_EQ(rt.status(h).retries, 1u);
            TF_EQ(rt.telemetry().staging_usage, 0u);
            TF_REQUIRE(store(n));
            TF_REQUIRE(cudaMemset(dev, 0, n) == cudaSuccess);
            h = rt.submit(o, e);
            TF_REQUIRE(e.ok());
            TF_CHECK(rt.wait(h));
            TF_REQUIRE(cudaMemcpy(readback.data(), dev, n, cudaMemcpyDeviceToHost) == cudaSuccess);
            TF_CHECK(readback == data);
        }
        TF_CHECK(rt.telemetry().staging_pool_hit_rate > 0.9);   // the first two buffers serve all
        rt.shutdown();
    }
    TF_CHECK(cudaFree(dev) == cudaSuccess);
    DeleteFileA(path.c_str());
}
#endif

// The runtime keeps the last failure of a thread until somebody asks for it. A
// copy that works must not report what went wrong before it.
TF_TEST(cuda_old_error_does_not_fail_a_copy) {
    if (!cuda_available()) { TF_CHECK(true); return; }
    std::vector<std::uint8_t> a(4096, 0x3C), b(4096, 0);
    void* dev = nullptr;
    TF_REQUIRE(cudaMalloc(&dev, a.size()) == cudaSuccess);
    TF_CHECK(cudaSetDevice(9999) != cudaSuccess);
    TF_CHECK(platform::cuda::device_copy(a.data(), dev, a.size(), MemoryDomain::host_pageable, MemoryDomain::device, 0, g_device).ok());
    TF_CHECK(platform::cuda::device_copy(dev, b.data(), b.size(), MemoryDomain::device, MemoryDomain::host_pageable, g_device, 0).ok());
    TF_CHECK(a == b);
    // A copy that fails reports it and leaves nothing behind.
    (void)cudaGetLastError();
    TF_CHECK(!platform::cuda::device_copy(a.data(), dev, a.size(), MemoryDomain::host_pageable, MemoryDomain::device, 0, 9999).ok());
    TF_CHECK(cudaGetLastError() == cudaSuccess);
    TF_CHECK(cudaFree(dev) == cudaSuccess);
}

// A copy to the device is over when device_copy() returns: nothing of it is left
// on the stream it used.
TF_TEST(cuda_copy_has_arrived_when_it_returns) {
    if (!cuda_available()) { TF_CHECK(true); return; }
    const std::size_t most = 16u << 20;
    std::vector<std::uint8_t> a(most, 0x5A);
    void* dev = nullptr;
    TF_REQUIRE(cudaMalloc(&dev, most) == cudaSuccess);
    int early = 0;
    for (std::size_t n : {std::size_t(64u << 10), std::size_t(1u << 20), most}) {
        for (int round=0; round<100; ++round) {
            TF_REQUIRE(platform::cuda::device_copy(a.data(), dev, n, MemoryDomain::host_pageable, MemoryDomain::device, 0, g_device).ok());
            if (cudaStreamQuery(nullptr) != cudaSuccess) ++early;
            TF_REQUIRE(cudaStreamSynchronize(nullptr) == cudaSuccess);
        }
    }
    TF_EQ(early, 0);
    (void)cudaGetLastError();
    TF_CHECK(cudaFree(dev) == cudaSuccess);
}

TF_TEST(cuda_endpoint_names_its_device) {
    if (!cuda_available()) { TF_CHECK(true); return; }
    std::vector<std::uint8_t> a(4096, 1);
    void* dev = nullptr;
    TF_REQUIRE(cudaMalloc(&dev, a.size()) == cudaSuccess);
    {
        Runtime rt({});
        EndpointHandle he, de;
        TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::host_memory(a.data(), a.size()), he).ok());
        // A device this machine does not have is not silently replaced by device 0.
        Error e = rt.register_endpoint(EndpointDescriptor::device_memory(9999, dev, a.size()), de);
        if (e.ok()) {
            TransferOptions o; o.source=he; o.destination=de;
            TransferHandle h = rt.submit(o, e);
            if (e.ok()) TF_CHECK(!rt.wait(h));
        }
        rt.shutdown();
    }
    TF_CHECK(cudaFree(dev) == cudaSuccess);
}

TF_TEST(cuda_pinned_staging_only_with_a_device) {
    PinnedAllocator off(false), on(true);
    TF_CHECK(!off.actually_pinned());
    TF_CHECK(on.actually_pinned() == cuda_available());
    for (PinnedAllocator* p : {&off, &on}) {
        void* m = p->alloc(4096);
        TF_REQUIRE(m != nullptr);
        cudaMemoryType kind = cudaMemoryTypeUnregistered;
        cudaPointerAttributes at{};
        if (cuda_available() && cudaPointerGetAttributes(&at, m) == cudaSuccess) kind = at.type;
        TF_CHECK((kind == cudaMemoryTypeHost) == p->actually_pinned());
        p->free(m, 4096);
    }
}

TF_TEST_MAIN()
