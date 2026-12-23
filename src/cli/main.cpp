#include "transfer_fabric/runtime.hpp"
#include "transfer_fabric/version.hpp"
#include "transfer_fabric/platform/cuda_detect.hpp"
#include "transfer_fabric/telemetry.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <exception>
#include <string>
#include <vector>

using namespace transfer_fabric;

#if defined(_WIN32)
static const char* const kPlatform = "windows";
#elif defined(__linux__)
static const char* const kPlatform = "linux";
#else
static const char* const kPlatform = "other";
#endif

static int fail(const char* what, const std::string& why) {
    std::fprintf(stderr, "transfer-fabric: %s: %s\n", what, why.c_str());
    return 1;
}

static int cmd_version(bool) { std::printf("transfer-fabric %s\n", TRANSFER_FABRIC_VERSION); return 0; }

static int cmd_info(bool json) {
    if (json) {
        std::printf("{\"version\":\"%s\",\"platform\":\"%s\",\"cuda\":%s}\n",
                    TRANSFER_FABRIC_VERSION, kPlatform, cuda_available() ? "true" : "false");
    } else {
        std::printf("Transfer Fabric %s\n", TRANSFER_FABRIC_VERSION);
        std::printf("platform: %s\n", kPlatform);
        std::printf("cuda: %s\n", cuda_available() ? "available" : "unavailable");
        std::printf("devices: %d\n", platform::cuda::device_count());
    }
    return 0;
}

static int cmd_backends(bool json) {
    Runtime rt({});
    auto b = rt.available_backends();
    if (json) {
        std::printf("{\"backends\":[");
        for (size_t i=0;i<b.size();++i) { if(i) std::printf(","); std::printf("\"%s\"", b[i].c_str()); }
        std::printf("]}\n");
    } else { for (auto& x : b) std::printf("  %s\n", x.c_str()); }
    return 0;
}

static int cmd_devices(bool json) {
    auto devs = cuda_devices();
    if (json) {
        std::printf("{\"devices\":[");
        for (size_t i=0;i<devs.size();++i) {
            if (i) std::printf(",");
            std::printf("{\"ordinal\":%d,\"name\":\"%s\",\"vram_bytes\":%llu,\"compute\":\"%d.%d\"}",
                        devs[i].ordinal, devs[i].name.c_str(), (unsigned long long)devs[i].vram_bytes,
                        devs[i].compute_major, devs[i].compute_minor);
        }
        std::printf("]}\n");
    } else {
        if (devs.empty()) std::printf("no CUDA device\n");
        for (auto& d : devs)
            std::printf("  [%d] %s (%llu bytes, compute %d.%d)\n", d.ordinal, d.name.c_str(),
                        (unsigned long long)d.vram_bytes, d.compute_major, d.compute_minor);
    }
    return 0;
}

static int cmd_domains(bool json) {
    const char* names[] = {"host_pageable","host_pinned","device","shared","storage","remote","mmap"};
    bool first = true;
    if (json) std::printf("{\"domains\":[");
    for (const char* n : names) {
        if (json) std::printf("%s\"%s\"", first ? "" : ",", n);
        else std::printf("  %s\n", n);
        first = false;
    }
    if (json) std::printf("]}\n");
    return 0;
}

// The counters of a runtime of this process: they show what is counted.
static int cmd_stats(bool json) {
    Runtime rt({});
    TelemetrySnapshot s = rt.telemetry();
    if (json) std::printf("%s\n", s.to_json().c_str());
    else std::printf("transfers created=%llu completed=%llu bytes_moved=%llu\n",
                     (unsigned long long)s.transfers_created, (unsigned long long)s.transfers_completed,
                     (unsigned long long)s.bytes_moved);
    return 0;
}

// Two host regions registered with a runtime.
struct HostPair {
    std::vector<std::uint8_t> a, b;
    Runtime rt{Runtime::Config{}};
    EndpointHandle src, dst;
    Error error;
    explicit HostPair(std::size_t size) : a(size), b(size, 0) {
        for (std::size_t i = 0; i < size; ++i) a[i] = static_cast<std::uint8_t>(i * 7 & 0xFF);
        error = rt.register_endpoint(EndpointDescriptor::host_memory(a.data(), size), src);
        if (error.ok()) error = rt.register_endpoint(EndpointDescriptor::host_memory(b.data(), size), dst);
    }
    ~HostPair() { rt.shutdown(); }   // before the regions go away
    // Moves a to b. Returns whether the bytes have arrived.
    bool move(VerificationMode mode, TransferHandle& h) {
        if (!error.ok()) return false;
        TransferOptions opts;
        opts.source = src;
        opts.destination = dst;
        opts.policy.integrity_mode = mode;
        h = rt.submit(opts, error);
        if (!error.ok()) return false;
        if (!rt.wait(h)) { error = rt.status(h).error; return false; }
        if (std::memcmp(a.data(), b.data(), a.size()) != 0) { error = Error(ErrorCategory::integrity_failure, "content differs"); return false; }
        return true;
    }
};

static int cmd_plan(bool) {
    HostPair p(1u << 20);
    if (!p.error.ok()) return fail("plan", p.error.message);
    PlanResult pr = p.rt.plan(p.src, p.dst, p.a.size(), TransferPolicy{});
    if (!pr.found) return fail("plan", pr.reason);
    std::printf("best route: %s (class=%s hops=%llu cost=%.3f)\n", pr.best.description.c_str(),
                to_string(pr.best.route_class), (unsigned long long)pr.best.hop_count, pr.best.cost.total);
    std::printf("candidates: %zu\n", pr.candidates.size());
    for (auto& r : pr.candidates) std::printf("  - %s cost=%.3f\n", r.description.c_str(), r.cost.total);
    return 0;
}

static int cmd_transfer(bool) {
    HostPair p(1u << 20);
    TransferHandle h;
    if (!p.move(VerificationMode::crc32c, h)) return fail("transfer", p.error.message);
    auto st = p.rt.status(h);
    std::printf("transfer complete=1 state=%s bytes=%llu verified=%llu\n", to_string(st.state),
                (unsigned long long)st.bytes_completed, (unsigned long long)st.bytes_verified);
    return 0;
}

static int cmd_selftest(bool) {
    HostPair p(1u << 16);
    TransferHandle h;
    const bool ok = p.move(VerificationMode::sha256, h);
    std::printf("selftest: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : fail("selftest", p.error.message);
}

static int cmd_benchmark(bool) {
    HostPair p(64u << 20);
    TransferHandle h;
    if (!p.move(VerificationMode::none, h)) return fail("benchmark", p.error.message);
    const double secs = static_cast<double>(p.rt.telemetry().execution_time_ns) / 1e9;
    const double rate = secs > 0 ? static_cast<double>(p.a.size()) / (1024.0 * 1024.0 * 1024.0) / secs : 0;
    std::printf("host->host %zu bytes in %.5f s = %.3f GiB/s\n", p.a.size(), secs, rate);
    return 0;
}

struct Command {
    const char* name;
    int (*run)(bool json);
    bool json;          // has a JSON form
    const char* what;
};
static const Command kCommands[] = {
    {"info",      cmd_info,      true,  "version, platform and CUDA state"},
    {"backends",  cmd_backends,  true,  "backends of this build on this machine"},
    {"devices",   cmd_devices,   true,  "CUDA devices"},
    {"domains",   cmd_domains,   true,  "memory domains"},
    {"stats",     cmd_stats,     true,  "telemetry counters of a new runtime"},
    {"plan",      cmd_plan,      false, "routes for a 1 MiB host to host transfer"},
    {"transfer",  cmd_transfer,  false, "runs a verified 1 MiB host to host transfer"},
    {"selftest",  cmd_selftest,  false, "runs a transfer and compares the content"},
    {"benchmark", cmd_benchmark, false, "host to host throughput"},
    {"version",   cmd_version,   false, "version"},
};

static void usage(std::FILE* out) {
    std::fprintf(out, "usage: transfer-fabric <command> [--json]\n\ncommands:\n");
    for (const Command& c : kCommands)
        std::fprintf(out, "  %-10s %s%s\n", c.name, c.what, c.json ? " (--json)" : "");
}

int main(int argc, char** argv) {
    if (argc < 2) return cmd_version(false);
    std::string cmd = argv[1];
    if (cmd == "help" || cmd == "--help" || cmd == "-h") { usage(stdout); return 0; }
    if (cmd == "--version") cmd = "version";
    const Command* found = nullptr;
    for (const Command& c : kCommands) if (cmd == c.name) found = &c;
    if (!found) {
        std::fprintf(stderr, "transfer-fabric: unknown command '%s'\n", cmd.c_str());
        usage(stderr);
        return 2;
    }
    bool json = false;
    for (int i = 2; i < argc; ++i) {
        if (found->json && std::string(argv[i]) == "--json") { json = true; continue; }
        std::fprintf(stderr, "transfer-fabric: %s does not take '%s'\n", found->name, argv[i]);
        return 2;
    }
    try {
        const int code = found->run(json);
        // The CUDA driver can end the process on its way out before the C runtime
        // has written its buffer: the command would succeed without any output.
        if (std::fflush(stdout) != 0 && code == 0) return fail(found->name, "cannot write the output");
        return code;
    } catch (const std::exception& e) {
        return fail(found->name, e.what());
    }
}
