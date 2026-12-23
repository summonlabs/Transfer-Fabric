// Failure, concurrency and boundary behaviour. Each case can be run alone:
//   test_resilience <name>
#include "tf_test.hpp"

#include "transfer_fabric/planner.hpp"
#include "transfer_fabric/runtime.hpp"
#include "transfer_fabric/scheduler.hpp"
#include "transfer_fabric/staging.hpp"
#include "transfer_fabric/telemetry.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <locale>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using namespace transfer_fabric;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

std::vector<std::uint8_t> pattern(std::size_t n, unsigned seed = 1) {
    std::vector<std::uint8_t> v(n);
    std::uint32_t x = seed * 2654435761u + 1;
    for (auto& b : v) { x = x * 1664525u + 1013904223u; b = static_cast<std::uint8_t>(x >> 24); }
    return v;
}

std::string utf8(const fs::path& p) { const auto u = p.u8string(); return std::string(u.begin(), u.end()); }

// A directory of its own that is removed at the end.
struct TempDir {
    fs::path path;
    TempDir() : path(fs::temp_directory_path() / ("tf_res_" + TransferId::generate().to_string())) { fs::create_directories(path); }
    ~TempDir() { std::error_code ec; fs::remove_all(path, ec); }
    fs::path file(const fs::path& name, const std::vector<std::uint8_t>& data) const {
        std::ofstream f(path / name, std::ios::binary);
        f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        return path / name;
    }
};

std::vector<std::uint8_t> content(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

EndpointHandle add(Runtime& rt, const EndpointDescriptor& d) {
    EndpointHandle h;
    TF_REQUIRE(rt.register_endpoint(d, h).ok());
    return h;
}
EndpointHandle host(Runtime& rt, std::vector<std::uint8_t>& v) { return add(rt, EndpointDescriptor::host_memory(v.data(), v.size())); }

TransferOptions options(const EndpointHandle& s, const EndpointHandle& d) {
    TransferOptions o;
    o.source = s;
    o.destination = d;
    return o;
}

TransferHandle start(Runtime& rt, const TransferOptions& o) {
    Error e;
    TransferHandle h = rt.submit(o, e);
    if (!e.ok()) std::printf("  submit: %s\n", e.message.c_str());
    TF_REQUIRE(e.ok());
    return h;
}

// A transfer that is held until open(): its source file is cut short, so the
// first read keeps failing and is repeated.
struct Gate {
    TempDir dir;
    std::vector<std::uint8_t> data, got;
    fs::path path;
    TransferHandle handle;

    Gate(Runtime& rt, std::uint32_t retries = 40, std::size_t size = 100000)
        : data(pattern(size, 7)), got(size, 0), path(dir.file("gate.bin", data)) {
        TransferOptions o = options(add(rt, EndpointDescriptor::file_region(utf8(path), 0, size)), host(rt, got));
        fs::resize_file(path, 0);
        o.policy.retry_limit = retries;
        handle = start(rt, o);
    }
    void open() {
        std::fstream f(path, std::ios::binary | std::ios::in | std::ios::out);
        f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        TF_REQUIRE(f.good());
    }
};

bool terminal(Runtime& rt, const TransferHandle& h) { return is_terminal(rt.status(h).state); }

template <class F> bool eventually(F&& f, std::chrono::milliseconds limit = 5000ms) {
    for (const auto end = std::chrono::steady_clock::now() + limit; std::chrono::steady_clock::now() < end; std::this_thread::sleep_for(1ms))
        if (f()) return true;
    return f();
}

// Counts what it hands out and what comes back.
class CountingAllocator : public BufferAllocator {
public:
    void* alloc(std::size_t n) override { largest = std::max(largest, n); ++live; return inner.alloc(n); }
    void free(void* p, std::size_t n) override { --live; inner.free(p, n); }
    std::string name() const override { return "counting"; }
    HostAllocator inner;
    std::size_t largest{0};
    int live{0};
};

PlannerInput file_to_device(byte_count bytes, byte_count chunk) {
    PlannerInput in;
    in.src.memory_domain = MemoryDomain::storage;
    in.dst.memory_domain = MemoryDomain::device;
    for (EndpointCapabilities* c : {&in.src, &in.dst}) {
        c->capabilities.set(Capability::readable);
        c->capabilities.set(Capability::writable);
        c->capabilities.set(Capability::persistent);
    }
    in.bytes = bytes;
    in.policy.preferred_chunk_size = chunk;
    in.host_staging_capacity = in.pinned_staging_capacity = 64u << 20;
    in.available_backends = {"host", "file", "shm", "cuda"};
    return in;
}

} // namespace

// ---- Retries --------------------------------------------------------------
TF_TEST(retry_until_the_source_is_readable) {
    Runtime rt({});
    Gate g(rt);
    TF_CHECK(eventually([&] { return rt.status(g.handle).retries >= 3; }));
    g.open();
    TF_REQUIRE(rt.wait(g.handle));
    TF_CHECK(g.got == g.data);
    const TransferStatus st = rt.status(g.handle);
    TF_EQ(st.attempt, st.retries + 1);
    const TelemetrySnapshot s = rt.telemetry();
    TF_EQ(s.transfers_retried, 1u);
    TF_EQ(s.retry_count, static_cast<std::uint64_t>(st.retries));
    TF_EQ(s.backend_failures, 0u);
}

TF_TEST(retry_stops_at_the_limit) {
    Runtime rt({});
    for (std::uint32_t limit : {0u, 2u}) {
        Gate g(rt, limit);
        TF_CHECK(!rt.wait(g.handle));
        const TransferStatus st = rt.status(g.handle);
        TF_CHECK(st.state == TransferState::failed);
        TF_CHECK(st.error.category == ErrorCategory::backend_failure);
        TF_EQ(static_cast<std::uint32_t>(st.retries), limit);
    }
}

// ---- Cancellation ---------------------------------------------------------
TF_TEST(cancel_success_is_final) {
    Runtime rt({});
    auto a = pattern(1u << 18);
    std::vector<std::uint8_t> b(a.size());
    TransferOptions o = options(host(rt, a), host(rt, b));
    o.policy.integrity_mode = VerificationMode::sha256;
    int accepted = 0, wrong = 0;
    for (int i = 0; i < 400; ++i) {
        const TransferHandle h = start(rt, o);
        // Reach every phase of the transfer.
        for (const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(i * 8); std::chrono::steady_clock::now() < until;) {}
        const bool ok = rt.cancel(h).ok();
        rt.wait(h);
        const TransferState end = rt.status(h).state;
        accepted += ok;
        if (end != (ok ? TransferState::cancelled : TransferState::completed)) ++wrong;
    }
    TF_CHECK(accepted > 0);
    TF_EQ(wrong, 0);
}

// ---- Dependencies ---------------------------------------------------------
TF_TEST(dependent_submit_returns_at_once) {
    Runtime rt({});
    Gate g(rt);
    std::vector<std::uint8_t> copy(g.got.size());
    TransferOptions o = options(host(rt, g.got), host(rt, copy));
    o.dependencies.push_back(g.handle.id);
    const TransferHandle h = start(rt, o);
    TF_CHECK(!terminal(rt, g.handle));
    TF_CHECK(!terminal(rt, h));
    g.open();
    TF_REQUIRE(rt.wait(h));
    TF_CHECK(rt.status(g.handle).state == TransferState::completed);
    TF_CHECK(copy == g.data);   // it ran after the transfer that filled its source
}

TF_TEST(dependent_fails_with_its_dependency) {
    Runtime rt({});
    Gate g(rt, 6);
    std::vector<std::uint8_t> b(g.got.size()), c(g.got.size());
    TransferOptions o = options(host(rt, g.got), host(rt, b));
    o.dependencies.push_back(g.handle.id);
    const TransferHandle second = start(rt, o);
    TransferOptions p = options(host(rt, b), host(rt, c));
    p.dependencies = {g.handle.id, second.id};
    const TransferHandle third = start(rt, p);
    TF_CHECK(!rt.wait(third));
    TF_CHECK(!rt.wait(second));
    TF_CHECK(rt.status(second).error.category == ErrorCategory::permanent_failure);
    TF_CHECK(rt.status(third).error.category == ErrorCategory::permanent_failure);
    // A dependency that has failed is refused right away.
    Error e;
    rt.submit(o, e);
    TF_CHECK(e.category == ErrorCategory::permanent_failure);
    TF_EQ(rt.telemetry().transfers_failed, 3u);
}

TF_TEST(cancel_reaches_a_waiting_transfer) {
    Runtime rt({});
    Gate g(rt);
    std::vector<std::uint8_t> b(g.got.size(), 9);
    TransferOptions o = options(host(rt, g.got), host(rt, b));
    o.dependencies.push_back(g.handle.id);
    const TransferHandle h = start(rt, o);
    TF_CHECK(rt.cancel(h).ok());
    TF_CHECK(rt.status(h).state == TransferState::cancelled);   // no need to wait for the dependency
    TF_CHECK(!terminal(rt, g.handle));
    g.open();
    TF_CHECK(rt.wait(g.handle));
    TF_CHECK(b == std::vector<std::uint8_t>(b.size(), 9));
}

TF_TEST(waiting_transfers_are_bounded) {
    Runtime::Config cfg;
    cfg.max_queued_transfers = 2;
    Runtime rt(cfg);
    Gate g(rt);
    std::vector<std::uint8_t> b(g.got.size());
    TransferOptions o = options(host(rt, g.got), host(rt, b));
    o.dependencies.push_back(g.handle.id);
    std::vector<TransferHandle> hs;
    for (int i = 0; i < 3; ++i) hs.push_back(start(rt, o));
    TF_CHECK(rt.status(hs[2]).state == TransferState::failed);
    TF_CHECK(rt.status(hs[2]).error.category == ErrorCategory::resource_exhausted);
    g.open();
    TF_CHECK(rt.wait(hs[0]) && rt.wait(hs[1]));
}

// ---- Shutdown -------------------------------------------------------------
TF_TEST(shutdown_runs_what_was_accepted) {
    Runtime rt({});
    Gate g(rt);
    std::vector<std::uint8_t> b(g.got.size());
    TransferOptions o = options(host(rt, g.got), host(rt, b));
    o.dependencies.push_back(g.handle.id);
    const TransferHandle h = start(rt, o);
    // Every caller returns only when the work is done, not just the first.
    std::atomic<int> early{0};
    std::vector<std::thread> callers;
    for (int i = 0; i < 3; ++i) callers.emplace_back([&] { rt.shutdown(); if (!terminal(rt, h)) ++early; });
    std::this_thread::sleep_for(50ms);
    g.open();
    for (auto& t : callers) t.join();
    TF_EQ(early.load(), 0);
    TF_CHECK(rt.status(h).state == TransferState::completed);
    TF_CHECK(b == g.data);
    Error e;
    rt.submit(o, e);
    TF_CHECK(!e.ok());
}

TF_TEST(finished_transfers_are_forgotten) {
    Runtime::Config cfg;
    cfg.max_finished_transfers = 4;
    Runtime rt(cfg);
    auto a = pattern(64);
    std::vector<std::uint8_t> b(64);
    const TransferOptions o = options(host(rt, a), host(rt, b));
    std::vector<TransferHandle> hs;
    for (int i = 0; i < 10; ++i) { hs.push_back(start(rt, o)); TF_CHECK(rt.wait(hs.back())); }
    TF_CHECK(eventually([&] { return rt.status(hs[0]).error.category == ErrorCategory::stale_generation; }));
    TF_CHECK(rt.status(hs.back()).state == TransferState::completed);
}

// ---- Scheduler and limits -------------------------------------------------
TF_TEST(scheduler_outlives_a_throwing_task) {
    Scheduler s(1, 8);
    std::atomic<bool> ran{false};
    Scheduler::Task bad, good;
    bad.body = [] { throw std::runtime_error("task"); };
    good.body = [&] { ran = true; };
    TF_CHECK(s.submit(std::move(bad)));
    TF_CHECK(s.submit(std::move(good)));
    s.shutdown();
    TF_CHECK(ran.load());
}

TF_TEST(limit_of_active_transfers) {
    Runtime::Config cfg;
    cfg.worker_threads = 4;
    cfg.max_active_transfers = 1;
    Runtime rt(cfg);
    Gate g(rt);
    auto a = pattern(64);
    std::vector<std::uint8_t> b(64);
    const TransferHandle h = start(rt, options(host(rt, a), host(rt, b)));
    std::this_thread::sleep_for(50ms);
    TF_CHECK(!terminal(rt, h));   // the gate holds the only place
    g.open();
    TF_CHECK(rt.wait(h));
}

TF_TEST(policy_priority_orders_the_queue) {
    Runtime::Config cfg;
    cfg.worker_threads = 1;
    Runtime rt(cfg);
    Gate g(rt);
    TF_REQUIRE(eventually([&] { return rt.status(g.handle).state == TransferState::active; }));
    auto a = pattern(64);
    std::vector<std::uint8_t> b(64);
    TransferOptions o = options(host(rt, a), host(rt, b));
    o.policy.queue_priority = 1;
    const TransferHandle low = start(rt, o);
    o.policy.queue_priority = 8;
    const TransferHandle high = start(rt, o);
    g.open();
    TF_CHECK(rt.wait(low) && rt.wait(high));
    TF_CHECK(rt.status(high).done_ns < rt.status(low).done_ns);
}

// ---- Staging --------------------------------------------------------------
TF_TEST(pool_accounts_for_buffers_across_drain) {
    auto alloc = std::make_shared<CountingAllocator>();
    {
        StagingPool pool(PoolKind::host, alloc, 1u << 20, 64);
        auto a = pool.allocate(4096), b = pool.allocate(4096);
        TF_REQUIRE(a && b);
        pool.release(*b);
        pool.drain();   // one buffer is still out
        TF_EQ(pool.allocated_bytes(), 4096u);
        pool.release(*a);
        TF_EQ(pool.usage(), 0u);
        TF_EQ(pool.allocated_bytes(), 4096u);
    }
    TF_EQ(alloc->live, 0);
}

TF_TEST(pool_refuses_what_never_fits) {
    auto alloc = std::make_shared<CountingAllocator>();
    StagingPool pool(PoolKind::host, alloc, 1u << 20, 64);
    auto held = pool.allocate(4096);
    TF_REQUIRE(held);
    TF_CHECK(!pool.allocate(~byte_count(0) - 100));   // allocated + bytes overflows
    TF_EQ(alloc->largest, std::size_t(4096));
    std::atomic<bool> cancel{false};
    auto waiting = std::async(std::launch::async, [&] { return pool.allocate_blocking(2u << 20, cancel).data == nullptr; });
    TF_CHECK(waiting.wait_for(2s) == std::future_status::ready);   // waiting would not help
    cancel = true;
    TF_CHECK(waiting.get());
    pool.release(*held);
}

// ---- Planning -------------------------------------------------------------
TF_TEST(planner_counts_each_staging_step_once) {
    PlannerInput in = file_to_device(1u << 20, 64u << 10);
    in.pinned_staging_capacity = 2 * (64u << 10);   // exactly the ring of one step
    in.host_staging_capacity = 0;
    const DefaultRoutePlanner planner;
    TF_CHECK(planner.plan(in).found);
    in.pinned_staging_capacity -= 1;
    TF_CHECK(!planner.plan(in).found);
}

TF_TEST(planner_keeps_to_the_staging_limit) {
    PlannerInput in = file_to_device(1u << 20, 64u << 10);
    const DefaultRoutePlanner planner;
    auto longest = [&] {
        std::size_t legs = 0;
        for (const Route& r : planner.plan(in).candidates) legs = std::max(legs, r.legs.size());
        return legs;
    };
    TF_EQ(longest(), std::size_t(3));   // by way of pageable and pinned memory
    in.policy.max_staging_bytes = 128u << 10;   // the ring of one staging step
    TF_EQ(longest(), std::size_t(2));
}

TF_TEST(planner_stages_in_allowed_host_memory) {
    PlannerInput in = file_to_device(1u << 20, 64u << 10);
    const DefaultRoutePlanner planner;
    const PlanResult all = planner.plan(in);
    TF_REQUIRE(all.found);
    for (const Route& r : all.candidates)
        for (std::size_t i = 0; i + 1 < r.legs.size(); ++i)
            TF_CHECK(r.legs[i].dest_domain == MemoryDomain::host_pageable || r.legs[i].dest_domain == MemoryDomain::host_pinned);
    // Only the pageable domain may be passed.
    in.policy.domain_allowlist = {MemoryDomain::storage, MemoryDomain::device, MemoryDomain::host_pageable};
    const PlanResult some = planner.plan(in);
    TF_REQUIRE(some.found);
    for (const Route& r : some.candidates)
        for (std::size_t i = 0; i + 1 < r.legs.size(); ++i) TF_CHECK(r.legs[i].dest_domain == MemoryDomain::host_pageable);
}

TF_TEST(chunk_sizes_follow_policy_and_config) {
    Runtime::Config cfg;
    cfg.default_chunk_size = 32u << 10;
    Runtime rt(cfg);
    auto a = pattern(4u << 20);
    std::vector<std::uint8_t> b(a.size());
    TransferOptions o = options(host(rt, a), host(rt, b));
    struct { byte_count preferred, max, chunks; } const cases[] = {
        {1u << 20, 16u << 20, 4}, {0, 16u << 20, 128}, {64u << 10, 1024, 4096}};
    for (const auto& c : cases) {
        std::fill(b.begin(), b.end(), std::uint8_t(0));
        o.policy.preferred_chunk_size = c.preferred;
        o.policy.max_chunk_size = c.max;
        const TransferHandle h = start(rt, o);
        TF_CHECK(rt.wait(h));
        TF_EQ(rt.status(h).chunk_count, c.chunks);
        TF_CHECK(a == b);
    }
}

TF_TEST(plan_of_options_covers_the_whole_region) {
    Runtime rt({});
    auto a = pattern(8u << 20);
    std::vector<std::uint8_t> b(a.size());
    const TransferOptions o = options(host(rt, a), host(rt, b));
    const PlanResult whole = rt.plan(o), sized = rt.plan(o.source, o.destination, a.size(), o.policy);
    TF_REQUIRE(whole.found && sized.found);
    TF_CHECK(whole.best.cost.total == sized.best.cost.total);
    TF_CHECK(whole.best.cost.total > rt.plan(o.source, o.destination, 0, o.policy).best.cost.total);
}

// ---- Endpoints ------------------------------------------------------------
TF_TEST(read_only_file_is_a_source) {
    TempDir dir;
    auto data = pattern(10000);
    const fs::path p = dir.file("ro.bin", data);
    fs::permissions(p, fs::perms::owner_write | fs::perms::group_write | fs::perms::others_write, fs::perm_options::remove);
    {
        Runtime rt({});
        for (const EndpointDescriptor& d : {EndpointDescriptor::file_region(utf8(p), 0, data.size()),
                                            EndpointDescriptor::mmap_region(utf8(p), 0, data.size())}) {
            const EndpointHandle e = add(rt, d);
            std::vector<std::uint8_t> got(data.size());
            const EndpointHandle h = host(rt, got);
            TF_CHECK(rt.wait(start(rt, options(e, h))));
            TF_CHECK(got == data);
            Error err;
            rt.submit(options(h, e), err);
            TF_CHECK(!err.ok());   // not a destination
        }
    }
    fs::permissions(p, fs::perms::owner_write, fs::perm_options::add);
}

TF_TEST(paths_are_utf8) {
    TempDir dir;
    auto data = pattern(5000);
    const std::string p = utf8(dir.file(fs::path(u8"w\u00f6rk-\u4fdd\u5b58.bin"), data));
    Runtime rt({});
    std::vector<std::uint8_t> got(data.size()), again(data.size());
    TF_CHECK(rt.wait(start(rt, options(add(rt, EndpointDescriptor::file_region(p, 0, data.size())), host(rt, got)))));
    // Size 0: up to the end of the file.
    TF_CHECK(rt.wait(start(rt, options(add(rt, EndpointDescriptor::mmap_region(p, 0, 0)), host(rt, again)))));
    TF_CHECK(got == data);
    TF_CHECK(again == data);
}

TF_TEST(inconsistent_endpoints_are_refused) {
    Runtime rt({});
    std::vector<std::uint8_t> v(64);
    EndpointHandle h;
    EndpointDescriptor d = EndpointDescriptor::host_memory(v.data(), v.size());
    d.domain = MemoryDomain::device;
    TF_CHECK(!rt.register_endpoint(d, h).ok());
    TF_CHECK(!rt.register_endpoint(EndpointDescriptor::shared_region("", 0, 64), h).ok());
    TempDir dir;
    std::string cut = utf8(dir.file("name", v));
    cut += std::string("\0.txt", 5);   // the system would open what is before the zero
    TF_CHECK(!rt.register_endpoint(EndpointDescriptor::file_region(cut, 0, 64), h).ok());
}

TF_TEST(overlapping_ranges_are_refused) {
    TempDir dir;
    auto data = pattern(300000);
    const std::string p = utf8(dir.file("o.bin", data));
    const std::string shm = "tf_overlap_" + TransferId::generate().to_string();
    std::vector<std::uint8_t> mem = data;
    const EndpointDescriptor kinds[] = {EndpointDescriptor::host_memory(mem.data(), mem.size()),
                                        EndpointDescriptor::file_region(p, 0, data.size()),
                                        EndpointDescriptor::mmap_region(p, 0, data.size()),
                                        EndpointDescriptor::shared_region(shm, 0, data.size())};
    Runtime rt({});
    for (const EndpointDescriptor& d : kinds) {
        // Two endpoints that name the same bytes.
        TransferOptions o = options(add(rt, d), add(rt, d));
        o.source_range = ByteRange{0, 200000};
        o.destination_range = ByteRange{100, 200000};
        Error e;
        const TransferHandle h = rt.submit(o, e);
        TF_CHECK(e.category == ErrorCategory::invalid_request);
        if (e.ok()) rt.wait(h);
        o.source_range = ByteRange{0, 100000};
        o.destination_range = ByteRange{100000, 100000};   // side by side
        TF_CHECK(rt.wait(start(rt, o)));
    }
    std::copy(data.begin(), data.begin() + 100000, data.begin() + 100000);
    TF_CHECK(mem == data);
    TF_CHECK(content(dir.path / "o.bin") == data);
}

#if defined(_WIN32)
// "x" and "Local\x" are the same region.
TF_TEST(overlap_is_seen_through_both_names_of_a_region) {
    auto data = pattern(300000);
    std::vector<std::uint8_t> back(data.size(), 0);
    const std::string name = "tf_alias_" + TransferId::generate().to_string();
    Runtime rt({});
    const EndpointHandle plain = add(rt, EndpointDescriptor::shared_region(name, 0, data.size()));
    const EndpointHandle local = add(rt, EndpointDescriptor::shared_region("Local\\" + name, 0, data.size()));
    TF_REQUIRE(rt.wait(start(rt, options(add(rt, EndpointDescriptor::host_memory(data.data(), data.size())), plain))));
    TransferOptions o = options(plain, local);
    o.source_range = ByteRange{0, 200000};
    o.destination_range = ByteRange{100, 200000};
    Error e;
    const TransferHandle h = rt.submit(o, e);
    TF_CHECK(e.category == ErrorCategory::invalid_request);
    if (e.ok()) rt.wait(h);
    TF_REQUIRE(rt.wait(start(rt, options(local, add(rt, EndpointDescriptor::host_memory(back.data(), back.size()))))));
    TF_CHECK(back == data);
}
#endif

// ---- Verification and status ----------------------------------------------
TF_TEST(chunks_are_verified_one_by_one) {
    TempDir dir;
    auto data = pattern(4 * 65536);
    const fs::path p = dir.file("half.bin", data);
    Runtime rt({});
    std::vector<std::uint8_t> got(data.size());
    TransferOptions o = options(add(rt, EndpointDescriptor::file_region(utf8(p), 0, data.size())), host(rt, got));
    fs::resize_file(p, 2 * 65536);   // the third chunk cannot be read
    o.policy.integrity_mode = VerificationMode::crc32c;
    o.policy.per_chunk_integrity = true;
    o.policy.retry_limit = 0;
    const TransferHandle h = start(rt, o);
    TF_CHECK(!rt.wait(h));
    TF_EQ(rt.status(h).bytes_verified, byte_count(2 * 65536));
}

TF_TEST(status_and_telemetry_are_filled) {
    Runtime rt({});
    auto a = pattern(1u << 20);
    std::vector<std::uint8_t> b(a.size());
    TransferOptions o = options(host(rt, a), host(rt, b));
    o.policy.integrity_mode = VerificationMode::sha256;
    const TransferHandle h = start(rt, o);
    TF_REQUIRE(rt.wait(h));
    const TransferStatus st = rt.status(h);
    TF_CHECK(st.created_ns != 0 && st.created_ns <= st.queued_ns && st.queued_ns <= st.started_ns && st.started_ns < st.done_ns);
    TF_EQ(st.bytes_submitted, byte_count(a.size()));
    const TelemetrySnapshot s = rt.telemetry();
    TF_EQ(s.transfers_planned, 1u);
    TF_EQ(s.planner_route_selections, 1u);
    TF_CHECK(s.planner_time_ns > 0);
    TF_CHECK(s.verification_time_ns > 0);
    TF_EQ(s.active_byte_high_water, std::uint64_t(a.size()));
    TF_EQ(s.per_domain_bytes[static_cast<std::size_t>(MemoryDomain::host_pageable)], std::uint64_t(a.size()));
}

TF_TEST(json_does_not_depend_on_the_locale) {
    struct Grouped : std::numpunct<char> {
        char do_thousands_sep() const override { return '.'; }
        char do_decimal_point() const override { return ','; }
        std::string do_grouping() const override { return "\3"; }
    };
    TelemetrySnapshot s;
    s.bytes_moved = 1234567;
    s.staging_pool_hit_rate = 0.5;
    const std::locale before = std::locale::global(std::locale(std::locale::classic(), new Grouped));
    const std::string json = s.to_json();
    std::locale::global(before);
    TF_CHECK(json.find("\"bytes_moved\":1234567,") != std::string::npos);
    TF_CHECK(json.find("\"staging_pool_hit_rate\":0.5,") != std::string::npos);
}

TF_TEST_MAIN()
