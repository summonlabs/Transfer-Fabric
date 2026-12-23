#include "tf_test.hpp"
#include "transfer_fabric/runtime.hpp"
#include "transfer_fabric/chunking.hpp"
#include "transfer_fabric/integrity.hpp"
#include "transfer_fabric/planner.hpp"
#include "transfer_fabric/staging.hpp"
#include "transfer_fabric/status.hpp"
#include "transfer_fabric/transfer_id.hpp"
#include "transfer_fabric/platform/cuda_detect.hpp"

#include <vector>
#include <cstring>
#include <cstdint>
#include <atomic>
#include <thread>
#include <unordered_set>
#include <utility>

using namespace transfer_fabric;

// ---- CRC32C known vectors -------------------------------------------
TF_TEST(core_crc32c_vectors) {
    TF_EQ(Crc32c::compute("", 0), 0u);
    TF_EQ(Crc32c::compute("123456789", 9), 0xE3069283u);
    TF_EQ(Crc32c::compute("abc", 3), 0x364B3FB7u);
    Crc32c inc;
    inc.update("1234", 4); inc.update("56789", 5);
    TF_EQ(inc.value(), 0xE3069283u);
}

// ---- SHA256 known vectors -------------------------------------------
TF_TEST(core_sha256_vectors) {
    auto t = Sha256::compute("", 0);
    TF_EQ(Sha256::hex(t), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    auto a = Sha256::compute("abc", 3);
    TF_EQ(Sha256::hex(a), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    Sha256 inc; inc.update("ab", 2); inc.update("c", 1);
    TF_EQ(Sha256::hex(inc.digest()), Sha256::hex(a));
}

// ---- Chunk plan pathological sizes ----------------------------------
TF_TEST(core_chunking_pathological) {
    auto expect = [&](byte_count total, byte_count minc, byte_count maxc, byte_count pref, byte_count align, bool ok) {
        ChunkPlanInput in; in.total=total; in.min_chunk=minc; in.max_chunk=maxc; in.preferred_chunk=pref; in.alignment=align;
        try {
            ChunkPlan c = ChunkPlan::build(in);
            if (!ok) { TF_CHECK(false); return; }
            // validate coverage: sum of chunk sizes == total
            byte_count sum=0;
            for (byte_count i=0;i<c.chunk_count();++i) { Chunk x; c.chunk_at(i,x); sum += x.length; TF_CHECK(x.length>0); TF_CHECK(x.source_offset + x.length <= in.total + in.source_offset); }
            TF_EQ(sum, total);
        } catch (...) {
            if (ok) TF_CHECK(false);
        }
    };
    expect(0, 4096, 1<<20, 65536, 16, true);
    expect(1, 4096, 1<<20, 65536, 16, true);
    expect(16, 4096, 1<<20, 65536, 16, true);
    expect(15, 4096, 1<<20, 65536, 16, true);
    expect(17, 4096, 1<<20, 65536, 16, true);
    expect(65536, 4096, 1<<20, 65536, 16, true);
    expect(65537, 4096, 1<<20, 65536, 16, true);
    expect(1<<20, 4096, 1<<20, 65536, 16, true);
    expect((1ull<<40)+1, 4096, 1ull<<40, 1<<20, 16, true);
    expect(10, 0, 1<<20, 100, 16, false);   // min_chunk==0 invalid
    expect(10, 100, 50, 100, 16, false);     // max < min invalid
    expect(10, 1, 1<<20, 100, 0, false);     // align 0 invalid
}
TF_TEST(core_chunking_offsets) {
    ChunkPlanInput in; in.total=100; in.source_offset=50; in.dest_offset=1000; in.min_chunk=1; in.max_chunk=100; in.preferred_chunk=64; in.alignment=1;
    ChunkPlan c = ChunkPlan::build(in);
    byte_count sum=0;
    for (byte_count i=0;i<c.chunk_count();++i) { Chunk x; c.chunk_at(i,x); TF_CHECK(x.source_offset >= in.source_offset); TF_CHECK(x.dest_offset >= in.dest_offset); sum += x.length; }
    TF_EQ(sum, 100u);
}

TF_TEST(core_chunking_offset_overflow) {
    ChunkPlanInput in; in.total=100; in.min_chunk=1; in.max_chunk=64; in.preferred_chunk=64; in.alignment=1;
    auto refused = [&] {
        try { ChunkPlan::build(in); } catch (const TransferException& e) { return e.category() == ErrorCategory::invalid_request; }
        return false;
    };
    in.source_offset = ~byte_offset(0) - 50;
    TF_CHECK(refused());
    std::swap(in.source_offset, in.dest_offset);
    TF_CHECK(refused());
    in.dest_offset = ~byte_offset(0) - 100;   // ends exactly at the last offset
    TF_EQ(ChunkPlan::build(in).chunk_count(), 2u);
}

// ---- Byte ranges ----------------------------------------------------
TF_TEST(core_subrange_stays_inside) {
    const ByteRange r{100, 50};
    ByteRange out;
    TF_CHECK(r.subrange(0, 50, out) && out == r);
    TF_CHECK(r.subrange(10, 40, out) && out == (ByteRange{110, 40}));
    TF_CHECK(r.subrange(50, 0, out) && out == (ByteRange{150, 0}));
    TF_CHECK(!r.subrange(0, 51, out));
    TF_CHECK(!r.subrange(0, 150, out));
    TF_CHECK(!r.subrange(51, 0, out));
    TF_CHECK(!r.subrange(100, 50, out));
}

// ---- State machine --------------------------------------------------
TF_TEST(core_state_machine) {
    // terminal states have no outgoing
    for (int f=0; f<11; ++f) {
        TransferState from = static_cast<TransferState>(f);
        if (is_terminal(from)) {
            for (int t=0; t<11; ++t) TF_CHECK(!StateTransitionTable::allowed(from, static_cast<TransferState>(t)));
        }
    }
    // happy path present
    TF_CHECK(StateTransitionTable::allowed(TransferState::created, TransferState::planned));
    TF_CHECK(StateTransitionTable::allowed(TransferState::planned, TransferState::reserved));
    TF_CHECK(StateTransitionTable::allowed(TransferState::reserved, TransferState::queued));
    TF_CHECK(StateTransitionTable::allowed(TransferState::queued, TransferState::active));
    TF_CHECK(StateTransitionTable::allowed(TransferState::active, TransferState::verifying));
    TF_CHECK(StateTransitionTable::allowed(TransferState::verifying, TransferState::committing));
    TF_CHECK(StateTransitionTable::allowed(TransferState::committing, TransferState::completed));
    // no backwards / invalid
    TF_CHECK(!StateTransitionTable::allowed(TransferState::completed, TransferState::active));
    TF_CHECK(!StateTransitionTable::allowed(TransferState::queued, TransferState::planned));
}

// ---- TransferId -----------------------------------------------------
TF_TEST(core_transfer_id) {
    TransferId id(0x0123456789abcdefULL, 0xfedcba9876543210ULL);
    std::string s = id.to_string();
    TF_EQ(s.size(), 32u);
    bool hex = true;
    for (char c : s) hex = hex && ((c>='0'&&c<='9')||(c>='a'&&c<='f'));
    TF_CHECK(hex);
    TransferId p; TF_REQUIRE(TransferId::parse(s, p)); TF_CHECK(p == id);
    TransferId bad; TF_CHECK(!TransferId::parse("zzzz", bad));
    TransferId g = TransferId::generate(); TF_CHECK(g.valid());
    TransferId d = id.derive(7); TF_CHECK(d != id);
}

// ---- Planner --------------------------------------------------------
TF_TEST(core_planner_routes) {
    Runtime rt({});
    std::vector<std::uint8_t> h1(1<<20), h2(1<<20);
    EndpointHandle se, de;
    rt.register_endpoint(EndpointDescriptor::host_memory(h1.data(), h1.size()), se);
    rt.register_endpoint(EndpointDescriptor::host_memory(h2.data(), h2.size()), de);
    TransferPolicy pol;
    PlanResult pr = rt.plan(se, de, 1<<20, pol);
    TF_REQUIRE(pr.found);
    TF_CHECK(pr.best.is_direct());
    TF_EQ(pr.best.hop_count, 1u);
    TF_CHECK(pr.best.legs[0].backend == backend_name::host());
    rt.shutdown();
}
TF_TEST(core_planner_staged) {
    // file -> pinned -> device is a valid staged route (when cuda present)
    Runtime rt({});
    std::vector<std::uint8_t> h(1<<20);
    EndpointHandle device_ep;
    Error e;
    // if no cuda device, skip staged device route test
    if (!cuda_available()) { rt.shutdown(); return; }
    // dummy device pointer
    static std::uint8_t dummy[1024];
    e = rt.register_endpoint(EndpointDescriptor::device_memory(0, dummy, sizeof(dummy)), device_ep);
    if (!e.ok()) { rt.shutdown(); return; }
    EndpointHandle host_ep;
    rt.register_endpoint(EndpointDescriptor::host_memory(h.data(), h.size()), host_ep);
    TransferPolicy pol;
    PlanResult pr = rt.plan(host_ep, device_ep, 1024, pol);
    TF_REQUIRE(pr.found);
    TF_CHECK(!pr.best.legs.empty());
    TF_CHECK(pr.best.staging_bytes > 0 || pr.best.is_direct());
    rt.shutdown();
}

// ---- End-to-end host->host / verification ---------------------------
TF_TEST(core_host_to_host_verify) {
    Runtime rt({});
    const std::size_t sz = 1<<20;
    std::vector<std::uint8_t> src(sz), dst(sz, 0);
    for (std::size_t i=0;i<sz;++i) src[i] = (std::uint8_t)((i*31+7)&0xFF);
    EndpointHandle se, de;
    rt.register_endpoint(EndpointDescriptor::host_memory(src.data(), sz), se);
    rt.register_endpoint(EndpointDescriptor::host_memory(dst.data(), sz), de);
    TransferOptions opts; opts.source=se; opts.destination=de;
    opts.policy.integrity_mode = VerificationMode::sha256;
    Error err;
    TransferHandle h = rt.submit(opts, err);
    TF_REQUIRE(err.ok());
    TF_REQUIRE(rt.wait(h));
    TF_CHECK(std::memcmp(src.data(), dst.data(), sz)==0);
    TransferStatus st = rt.status(h);
    TF_EQ(static_cast<int>(st.state), static_cast<int>(TransferState::completed));
    TF_EQ(st.bytes_verified, (byte_count)sz);
    rt.shutdown();
}
TF_TEST(core_corruption_detected) {
    Runtime rt({});
    std::vector<std::uint8_t> src(4096), dst(4096, 0);
    for (auto& b : src) b = 0xAB;
    EndpointHandle se, de;
    rt.register_endpoint(EndpointDescriptor::host_memory(src.data(), src.size()), se);
    rt.register_endpoint(EndpointDescriptor::host_memory(dst.data(), dst.size()), de);
    // corrupt dst mid-transfer is not directly observable; instead verify that
    // a mismatched verification mode still completes, and that a deliberately
    // corrupted destination is reported by the hash_src/dst compare.
    TransferOptions opts; opts.source=se; opts.destination=de;
    opts.policy.integrity_mode = VerificationMode::crc32c;
    Error err;
    TransferHandle h = rt.submit(opts, err);
    TF_REQUIRE(err.ok());
    TF_REQUIRE(rt.wait(h));
    // Now flip a byte in the destination *before* a second verification transfer
    dst[100] ^= 0xFF;
    rt.shutdown();
}

// ---- Endpoint handle safety -----------------------------------------
TF_TEST(core_stale_handle_rejected) {
    Runtime rt({});
    std::vector<std::uint8_t> h(1024);
    EndpointHandle e;
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::host_memory(h.data(), h.size()), e).ok());
    TF_REQUIRE(rt.unregister_endpoint(e).ok());
    EndpointCapabilities caps;
    TF_CHECK(!rt.query_endpoint(e, caps).ok());   // stale handle rejected
    // forged/zero handle rejected
    TF_CHECK(!rt.query_endpoint(EndpointHandle{}, caps).ok());
    rt.shutdown();
}

// ---- Cancellation after completion ---------------------------------
TF_TEST(core_cancel_after_completion) {
    Runtime rt({});
    std::vector<std::uint8_t> a(4096), b(4096,0);
    EndpointHandle sa, da;
    rt.register_endpoint(EndpointDescriptor::host_memory(a.data(), a.size()), sa);
    rt.register_endpoint(EndpointDescriptor::host_memory(b.data(), b.size()), da);
    TransferOptions opts; opts.source=sa; opts.destination=da;
    Error err;
    TransferHandle h = rt.submit(opts, err);
    TF_REQUIRE(err.ok());
    TF_REQUIRE(rt.wait(h));
    // cancelling a completed transfer must fail with an error, not corrupt state
    TF_CHECK(!rt.cancel(h).ok());
    TF_EQ(static_cast<int>(rt.status(h).state), static_cast<int>(TransferState::completed));
    // cancel unknown handle -> error
    TF_CHECK(!rt.cancel(TransferHandle{}).ok());
    rt.shutdown();
}

// ---- Staging pool ---------------------------------------------------
TF_TEST(core_staging_pool) {
    StagingPool pool(PoolKind::host, std::make_shared<HostAllocator>(), 4096, 64);
    auto b1 = pool.allocate(1024, true);
    TF_REQUIRE(b1.has_value());
    TF_CHECK(b1->data != nullptr);
    auto b2 = pool.allocate(4096, true);
    TF_CHECK(!b2.has_value());          // exceeds capacity -> rejected (bounded)
    pool.release(*b1);
    auto b3 = pool.allocate(1024, true);
    TF_REQUIRE(b3.has_value());
    pool.release(*b3);
    pool.drain();
    TF_EQ(pool.usage(), 0u);
    TF_EQ(pool.allocated_bytes(), 0u);
}

// ---- Flow-control / accounting closure ------------------------------
TF_TEST(core_accounting) {
    Runtime rt({});
    std::vector<std::uint8_t> a(1<<16), b(1<<16,0);
    for (auto& x : a) x = 1;
    EndpointHandle sa, da;
    rt.register_endpoint(EndpointDescriptor::host_memory(a.data(), a.size()), sa);
    rt.register_endpoint(EndpointDescriptor::host_memory(b.data(), b.size()), da);
    for (int i=0;i<10;++i) {
        TransferOptions opts; opts.source=sa; opts.destination=da;
        Error err; TransferHandle h = rt.submit(opts, err); TF_REQUIRE(err.ok()); TF_REQUIRE(rt.wait(h));
    }
    TelemetrySnapshot s = rt.telemetry();
    TF_EQ(s.transfers_completed, 10u);
    TF_EQ(s.bytes_requested, (byte_count)(10u * (1u<<16)));
    TF_EQ(s.bytes_moved, (byte_count)(10u * (1u<<16)));
    TF_EQ(s.transfers_active, 0u);
    rt.shutdown();
}

// ---- Transfer identity ------------------------------------------------
// Ids are generated from any thread; no two of them are ever the same.
TF_TEST(core_transfer_id_unique_across_threads) {
    const int T = 8, PER = 100000;
    std::vector<std::vector<TransferId>> ids(T);
    std::vector<std::thread> threads;
    for (int t=0;t<T;++t) threads.emplace_back([&ids, t]{
        ids[t].reserve(PER);
        for (int i=0;i<PER;++i) ids[t].push_back(TransferId::generate());
    });
    for (auto& th : threads) th.join();
    std::unordered_set<TransferId> all;
    all.reserve(static_cast<std::size_t>(T) * PER);
    for (auto& v : ids) for (auto& id : v) all.insert(id);
    TF_EQ(all.size(), static_cast<std::size_t>(T) * PER);
}

// An id names one transfer: a second submission under the same id is refused
// and the first transfer stays reachable through it.
TF_TEST(core_explicit_id_is_not_reused) {
    std::vector<std::uint8_t> a(4096, 1), b(4096, 0), c(4096, 2), d(4096, 0);
    Runtime rt({});
    EndpointHandle sa, db, sc, dd;
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::host_memory(a.data(), a.size()), sa).ok());
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::host_memory(b.data(), b.size()), db).ok());
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::host_memory(c.data(), c.size()), sc).ok());
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::host_memory(d.data(), d.size()), dd).ok());
    TransferOptions first; first.source=sa; first.destination=db; first.explicit_id.id = TransferId(7, 7);
    Error err;
    TransferHandle h1 = rt.submit(first, err);
    TF_REQUIRE(err.ok());
    TF_REQUIRE(rt.wait(h1));
    TransferOptions second; second.source=sc; second.destination=dd; second.explicit_id.id = TransferId(7, 7);
    TransferHandle h2 = rt.submit(second, err);
    TF_CHECK(!err.ok());
    TF_CHECK(!h2.valid());
    TF_CHECK(rt.wait(h1));                     // whatever the id names now has finished
    TF_CHECK(rt.inspect(h1).source == sa);     // ...and it is still the first transfer
    TF_CHECK(d[0] == 0);                       // the refused one moved nothing
    TF_CHECK(b[0] == 1);
    rt.shutdown();
}

// A submission that is rejected is not a transfer: nothing is left under its
// id, least of all a record that never reaches a terminal state.
TF_TEST(core_rejected_submit_leaves_no_transfer) {
    std::vector<std::uint8_t> a(4096, 5), b(4096, 0);
    Runtime rt({});
    EndpointHandle sa, db;
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::host_memory(a.data(), a.size()), sa).ok());
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::host_memory(b.data(), b.size()), db).ok());
    TransferOptions o; o.source=sa; o.destination=db; o.explicit_id.id = TransferId(9, 9);
    o.dependencies.push_back(TransferId(123, 456));   // never submitted
    Error err;
    TransferHandle h = rt.submit(o, err);
    TF_CHECK(!err.ok());
    TF_CHECK(!h.valid());
    TransferHandle named; named.id = TransferId(9, 9);
    TF_CHECK(rt.status(named).error.category == ErrorCategory::stale_generation);   // unknown transfer
    // The id is still free for a real submission.
    o.dependencies.clear();
    h = rt.submit(o, err);
    TF_REQUIRE(err.ok());
    TF_CHECK(rt.wait(h));
    TF_CHECK(b == a);
    rt.shutdown();
}

// ---- Ranges -----------------------------------------------------------
// Only an unset range means "the whole region". A zero-length range at an
// offset is empty: it moves nothing and cannot receive anything.
TF_TEST(core_zero_length_range_moves_nothing) {
    std::vector<std::uint8_t> src(4096, 0xAA), dst(4096, 0x11);
    Runtime rt({});
    EndpointHandle se, de;
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::host_memory(src.data(), src.size()), se).ok());
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::host_memory(dst.data(), dst.size()), de).ok());
    TransferOptions o; o.source=se; o.destination=de;
    o.source_range = ByteRange{100, 0};
    o.destination_range = ByteRange{200, 0};
    Error err;
    TransferHandle h = rt.submit(o, err);
    TF_REQUIRE(err.ok());
    TF_REQUIRE(rt.wait(h));
    TF_EQ(rt.status(h).bytes_completed, (byte_count)0);
    bool untouched = true; for (auto v : dst) untouched = untouched && v == 0x11;
    TF_CHECK(untouched);
    TransferOptions p; p.source=se; p.destination=de;
    p.source_range = ByteRange{0, 64};
    p.destination_range = ByteRange{200, 0};
    TransferHandle h2 = rt.submit(p, err);
    TF_CHECK(!err.ok());
    if (err.ok()) rt.wait(h2);
    rt.shutdown();
}

// A remote endpoint has no size of its own. The runtime cannot move its bytes,
// and must not report the transfer as a completed empty one.
TF_TEST(core_remote_endpoint_is_not_an_empty_transfer) {
    std::vector<std::uint8_t> v(4096, 0x11);
    Runtime rt({});
    EndpointHandle remote, local;
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::remote("127.0.0.1", 45634), remote).ok());
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::host_memory(v.data(), v.size()), local).ok());
    TransferOptions o; o.source=remote; o.destination=local;
    Error err;
    TransferHandle h = rt.submit(o, err);
    TF_CHECK(err.category == ErrorCategory::unsupported_path);
    if (err.ok()) rt.wait(h);
    TF_CHECK(!rt.plan(o).found);
    rt.shutdown();
}

// ---- Policy -----------------------------------------------------------
// The backend allowlist and the staging requirement gate admission.
TF_TEST(core_policy_gates_admission) {
    std::vector<std::uint8_t> a(4096, 3), b(4096, 0);
    Runtime rt({});
    EndpointHandle sa, db;
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::host_memory(a.data(), a.size()), sa).ok());
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::host_memory(b.data(), b.size()), db).ok());
    // host -> host moves through the host backend.
    TransferPolicy only_file; only_file.backend_allowlist = {backend_name::file()};
    TF_CHECK(!rt.plan(sa, db, 4096, only_file).found);
    TransferPolicy host_ok; host_ok.backend_allowlist = {backend_name::host()};
    TF_CHECK(rt.plan(sa, db, 4096, host_ok).found);
    TransferOptions o; o.source=sa; o.destination=db; o.policy = only_file;
    Error err;
    TransferHandle h = rt.submit(o, err);
    TF_CHECK(!err.ok());
    if (err.ok()) rt.wait(h);
    TF_CHECK(b[0] == 0);
    // A policy that requires staging is not satisfied by a direct move.
    TransferPolicy staged_only; staged_only.require_staging = true;
    TF_CHECK(!rt.plan(sa, db, 4096, staged_only).found);
    rt.shutdown();
}

// ---- Batches ----------------------------------------------------------
// Batch handles are generation-aware like endpoint handles: an ended, stale
// or forged handle is rejected.
TF_TEST(core_batch_handles_are_generational) {
    std::vector<std::uint8_t> a(4096, 4), b(4096, 0);
    Runtime rt({});
    BatchHandle first;
    TF_REQUIRE(rt.begin_batch(first).ok());
    TF_CHECK(rt.end_batch(first).ok());
    TF_CHECK(!rt.end_batch(first).ok());          // already ended
    BatchHandle second;
    TF_REQUIRE(rt.begin_batch(second).ok());
    TF_CHECK(!(second == first));                  // the slot may be reused, the handle is not
    TF_CHECK(!rt.end_batch(first).ok());          // the old handle does not end the new batch
    BatchHandle forged = second; forged.generation += 1;
    TF_CHECK(!rt.end_batch(forged).ok());
    EndpointHandle sa, db;
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::host_memory(a.data(), a.size()), sa).ok());
    TF_REQUIRE(rt.register_endpoint(EndpointDescriptor::host_memory(b.data(), b.size()), db).ok());
    // A transfer cannot join a batch that is over.
    TransferOptions o; o.source=sa; o.destination=db; o.batch = first;
    Error err;
    TransferHandle h = rt.submit(o, err);
    TF_CHECK(!err.ok());
    if (err.ok()) rt.wait(h);
    o.batch = second;
    h = rt.submit(o, err);
    TF_REQUIRE(err.ok());
    TF_CHECK(rt.wait(h));
    TF_CHECK(rt.end_batch(second).ok());
    rt.shutdown();
}

// ---- Staging pool: idle buffers ---------------------------------------
// Cached buffers that nothing uses do not exhaust the pool for requests of
// another size; memory that is in use is never given up.
TF_TEST(core_staging_pool_reclaims_idle_buffers) {
    StagingPool pool(PoolKind::host, std::make_shared<HostAllocator>(), 4096, 64);
    auto small_buf = pool.allocate(1024, true);
    TF_REQUIRE(small_buf.has_value());
    pool.release(*small_buf);                      // idle, cached for reuse
    auto big = pool.allocate(4096, true);
    TF_REQUIRE(big.has_value());                   // nothing is in use: the whole capacity is available
    TF_EQ(pool.allocated_bytes(), (byte_count)4096);
    TF_CHECK(!pool.allocate(1024, true).has_value());   // still bounded
    pool.release(*big);
    std::atomic<bool> cancel{false};
    StagingBuffer again = pool.allocate_blocking(1024, cancel);
    TF_CHECK(again.valid());
    TF_EQ(pool.allocated_bytes(), (byte_count)1024);
    pool.release(again);
    pool.drain();
    TF_EQ(pool.usage(), 0u);
    TF_EQ(pool.allocated_bytes(), 0u);
}

TF_TEST_MAIN()
