#include "transfer_fabric/runtime.hpp"
#include "internal.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "../platform/file_io.hpp"
#include "transfer_fabric/backends/host.hpp"
#include "transfer_fabric/backends/file.hpp"
#include "transfer_fabric/backends/shm.hpp"
#include "transfer_fabric/backends/cuda.hpp"
#include "transfer_fabric/platform/cuda_detect.hpp"
#include "transfer_fabric/scheduler.hpp"
#include "transfer_fabric/staging.hpp"

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace transfer_fabric {

EndpointRecord::~EndpointRecord() {
#if defined(_WIN32)
    // The view goes first: while it is mapped the region (and a mapped file)
    // stays held no matter which handles are closed.
    if (shm_map) { UnmapViewOfFile(shm_map); shm_map = nullptr; }
    if (file_handle) { CloseHandle(reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(file_handle))); file_handle = 0; }
    if (shm_handle) { CloseHandle(reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(shm_handle))); shm_handle = 0; }
#endif
}

using clock_type = std::chrono::steady_clock;
std::uint64_t now_ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(clock_type::now().time_since_epoch()).count(); }

namespace {
EndpointCapabilities caps_for_kind(const EndpointDescriptor& desc) {
    EndpointCapabilities c;
    c.memory_domain = desc.domain;
    c.device_id = desc.device_id;
    c.required_alignment = 16;
    c.preferred_transfer_size = 64u * 1024u;
    c.max_transfer_size = desc.size;
    switch (desc.kind) {
        case EndpointKind::host:
            c.capabilities.set(Capability::readable); c.capabilities.set(Capability::writable);
            c.capabilities.set(Capability::cpu_addressable); c.capabilities.set(Capability::direct_copy);
            c.capabilities.set(Capability::staged_copy);
            break;
        case EndpointKind::device:
            c.capabilities.set(Capability::readable); c.capabilities.set(Capability::writable);
            c.capabilities.set(Capability::accelerator_addressable); c.capabilities.set(Capability::direct_copy);
            c.capabilities.set(Capability::staged_copy); c.capabilities.set(Capability::async_copy);
            c.capabilities.set(Capability::overlap); c.capabilities.set(Capability::peer_copy);
            c.capabilities.set(Capability::verification); c.capabilities.set(Capability::cpu_addressable);
            c.preferred_transfer_size = 8u << 20;
            break;
        case EndpointKind::file:
            c.capabilities.set(Capability::readable); c.capabilities.set(Capability::writable);
            c.capabilities.set(Capability::persistent); c.capabilities.set(Capability::direct_copy);
            c.capabilities.set(Capability::staged_copy);
            break;
        case EndpointKind::shared:
            c.capabilities.set(Capability::readable); c.capabilities.set(Capability::writable);
            c.capabilities.set(Capability::cpu_addressable); c.capabilities.set(Capability::multiprocess);
            c.capabilities.set(Capability::direct_copy);
            break;
        case EndpointKind::mmap:
            c.capabilities.set(Capability::readable); c.capabilities.set(Capability::writable);
            c.capabilities.set(Capability::cpu_addressable); c.capabilities.set(Capability::direct_copy);
            c.capabilities.set(Capability::persistent);   // what is written lands in the file
            break;
        case EndpointKind::remote:
            c.capabilities.set(Capability::readable); c.capabilities.set(Capability::writable);
            c.capabilities.set(Capability::multiprocess); c.capabilities.set(Capability::direct_copy);
            break;
        case EndpointKind::unknown:
            break;
    }
    c.is_local = desc.kind != EndpointKind::remote;
    return c;
}

// The planner goes by the domain and the backends by the kind, so a descriptor
// in which the two disagree would be moved by the wrong backend.
bool domain_fits_kind(EndpointKind kind, MemoryDomain domain) noexcept {
    switch (kind) {
        case EndpointKind::host:   return domain == MemoryDomain::host_pageable || domain == MemoryDomain::host_pinned;
        case EndpointKind::device: return domain == MemoryDomain::device;
        case EndpointKind::file:   return domain == MemoryDomain::storage;
        case EndpointKind::shared: return domain == MemoryDomain::shared;
        case EndpointKind::mmap:   return domain == MemoryDomain::mmap;
        case EndpointKind::remote: return domain == MemoryDomain::remote;
        case EndpointKind::unknown: break;
    }
    return false;
}

#if defined(_WIN32)
Error system_error(const char* what) { return Error(ErrorCategory::backend_failure, GetLastError(), what); }

// Opens an existing file for reading and writing, or for reading only where
// writing is not possible: such a file is still a good source.
HANDLE open_endpoint_file(const std::string& path, bool& writable) {
    const std::wstring name = fileio::widen(path);
    const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
    writable = true;
    HANDLE h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) return h;
    const DWORD code = GetLastError();
    if (code != ERROR_ACCESS_DENIED && code != ERROR_SHARING_VIOLATION && code != ERROR_WRITE_PROTECT) return h;
    writable = false;
    return CreateFileW(name.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
}

void note_file_identity(HANDLE h, EndpointRecord& rec) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info)) return;   // identity unknown: 0/0
    rec.volume_id = info.dwVolumeSerialNumber;
    rec.file_id = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
}
#endif

bool ranges_cross(std::uint64_t a, std::uint64_t b, byte_count n) noexcept {
    return a < b ? b - a < n : a - b < n;
}

// "Local\" in front of the name of a shared region only spells out the default.
std::string_view shared_name(const EndpointRecord& r) noexcept {
    std::string_view name = r.desc.path;
    if (name.starts_with("Local\\")) name.remove_prefix(6);
    return name;
}

// Whether the two ranges share bytes without being the same range. Copying one
// over the other piece by piece would read bytes that were already replaced.
bool overlaps(const EndpointRecord& se, byte_offset so, const EndpointRecord& de, byte_offset dst_off, byte_count n) {
    if (n == 0) return false;
    auto crosses = [n](std::uint64_t a, std::uint64_t b) { return a != b && ranges_cross(a, b, n); };
    auto on_file = [](const EndpointRecord& r) { return r.desc.kind == EndpointKind::file || r.desc.kind == EndpointKind::mmap; };
    if (on_file(se) && on_file(de) && se.file_id != 0 && se.file_id == de.file_id && se.volume_id == de.volume_id)
        return crosses(se.desc.offset + so, de.desc.offset + dst_off);
    if (se.desc.kind == EndpointKind::shared && de.desc.kind == EndpointKind::shared && shared_name(se) == shared_name(de))
        return crosses(se.desc.offset + so, de.desc.offset + dst_off);
    if (se.desc.base == nullptr || de.desc.base == nullptr) return false;
    return crosses(reinterpret_cast<std::uintptr_t>(se.desc.base) + so, reinterpret_cast<std::uintptr_t>(de.desc.base) + dst_off);
}
} // namespace

std::vector<MemoryDomain> route_domains(const Route& route) {
    std::vector<MemoryDomain> nodes;
    if (route.legs.empty()) return nodes;
    nodes.reserve(route.legs.size() + 1);
    nodes.push_back(route.legs[0].source_domain);
    for (const auto& L : route.legs) nodes.push_back(L.dest_domain);
    return nodes;
}

// ========================================================================
// Runtime::Impl
// ========================================================================
struct Runtime::Impl {
    using Record = std::shared_ptr<TransferRecord>;

    Config cfg;
    EndpointRegistry endpoints;
    TransferRegistry transfers;
    std::unordered_map<std::string, std::unique_ptr<Backend>> backends;
    std::unique_ptr<StagingPool> host_pool;
    std::unique_ptr<StagingPool> pinned_pool;
    std::unique_ptr<DefaultRoutePlanner> planner;
    Telemetry telemetry;

    // Transfers that wait for a dependency, by the id they wait for.
    std::mutex dep_mtx;
    std::unordered_map<TransferId, std::vector<Record>> dep_waiters;
    std::size_t dep_waiting{0};

    std::mutex batch_mtx;
    std::vector<std::pair<generation_t, std::uint64_t>> batch_slots; // gen, active count
    std::vector<std::size_t> batch_free;

    // Submissions under way plus transfers that are not finished. Shutdown
    // refuses new ones and waits for these.
    std::mutex life_mtx;
    std::condition_variable life_cv;
    bool closing{false};
    std::size_t open{0};
    std::deque<TransferId> finished;   // oldest first

    std::mutex shutdown_mtx;
    bool closed{false};

    // Last: the workers use everything above.
    std::unique_ptr<Scheduler> scheduler;

    explicit Impl(const Config& c) : cfg(c) {
        if (cfg.pipeline_depth == 0) cfg.pipeline_depth = 2;
        if (cfg.default_chunk_size == 0) cfg.default_chunk_size = 64u * 1024u;
        if (cfg.max_queued_transfers == 0) cfg.max_queued_transfers = 1;
        host_pool = std::make_unique<StagingPool>(PoolKind::host,
            std::make_shared<HostAllocator>(), cfg.host_staging_capacity, 64);
        pinned_pool = std::make_unique<StagingPool>(PoolKind::host_pinned,
            std::make_shared<PinnedAllocator>(cfg.enable_cuda), cfg.pinned_staging_capacity, 64);
        backends[backend_name::host()] = std::make_unique<HostBackend>();
        backends[backend_name::file()] = std::make_unique<FileBackend>();
        backends[backend_name::shm()] = std::make_unique<SharedMemoryBackend>();
#if TF_ENABLE_CUDA
        if (cfg.enable_cuda && platform::cuda::device_count() > 0) {
            backends[backend_name::cuda()] = std::make_unique<CudaBackend>();
        }
#endif
        planner = std::make_unique<DefaultRoutePlanner>();
        // A worker runs one transfer at a time, so the number of workers is the
        // number of active transfers.
        std::size_t workers = cfg.worker_threads ? cfg.worker_threads : 4;
        if (cfg.max_active_transfers != 0) workers = std::min(workers, cfg.max_active_transfers);
        scheduler = std::make_unique<Scheduler>(workers, cfg.max_queued_transfers);
        scheduler->start();
    }

    std::vector<std::string> backend_names() const {
        std::vector<std::string> v;
        for (auto& [k, b] : backends) v.push_back(k);
        return v;
    }

    // ---- lifetime --------------------------------------------------
    bool enter() {
        std::lock_guard<std::mutex> g(life_mtx);
        if (closing) return false;
        ++open;
        return true;
    }
    void leave() {
        std::lock_guard<std::mutex> g(life_mtx);
        if (--open == 0) life_cv.notify_all();
    }
    void wait_until_idle() {
        std::unique_lock<std::mutex> l(life_mtx);
        closing = true;
        life_cv.wait(l, [&] { return open == 0; });
    }
    // Remembers a finished transfer, and forgets the oldest ones over the limit.
    void remember(const TransferId& id) {
        if (cfg.max_finished_transfers == 0) return;
        std::vector<TransferId> forget;
        {
            std::lock_guard<std::mutex> g(life_mtx);
            finished.push_back(id);
            while (finished.size() > cfg.max_finished_transfers) {
                forget.push_back(finished.front());
                finished.pop_front();
            }
        }
        for (const TransferId& old : forget) transfers.erase(old);
    }

    // A batch handle is live while its slot is open under the same generation.
    bool batch_open(const BatchHandle& b) {
        std::lock_guard<std::mutex> g(batch_mtx);
        if (b.slot == 0 || b.slot > batch_slots.size()) return false;
        const auto& slot = batch_slots[b.slot - 1];
        return slot.second != 0 && slot.first == b.generation;
    }

    PlannerInput planner_input(const EndpointRecord& se, const EndpointRecord& de,
                               byte_count bytes, const TransferPolicy& policy) const {
        PlannerInput in;
        in.src = se.caps; in.dst = de.caps;
        in.bytes = bytes; in.policy = policy;
        if (in.policy.preferred_chunk_size == 0) in.policy.preferred_chunk_size = cfg.default_chunk_size;
        in.host_staging_capacity = host_pool->capacity();
        in.pinned_staging_capacity = pinned_pool->capacity();
        in.pipeline_depth = cfg.pipeline_depth;
        in.remote_available = false;
        in.available_backends = backend_names();
        return in;
    }

    // ---- helpers ---------------------------------------------------
    void set_state(const Record& rec, TransferState s) {
        std::lock_guard<std::mutex> g(rec->mtx);
        if (!StateTransitionTable::allowed(rec->status.state, s)) {
            // In debug builds, be strict. In release, ignore invalid (shouldn't happen).
            return;
        }
        rec->status.state = s;
        switch (s) {
            case TransferState::queued: rec->queued_ns = now_ns(); break;
            case TransferState::active: rec->started_ns = now_ns(); break;
            default: break;
        }
    }

    StagingPool& pool_for(MemoryDomain d) { return d == MemoryDomain::host_pinned ? *pinned_pool : *host_pool; }

    Error reserve_staging(const Record& rec) {
        const std::vector<MemoryDomain> nodes = route_domains(rec->route);
        const std::size_t nnodes = nodes.size();
        if (nnodes <= 2 || rec->chunk_plan.chunk_count() == 0) return Error();
        const std::size_t depth = cfg.pipeline_depth;
        const byte_count size = staging_buffer_size(rec->chunk_plan.chunk_size(), rec->chunk_plan.total());
        // The policy bounds how much staging one transfer may hold.
        byte_count per_node = 0, need = 0;
        if (!checked_mul(size, static_cast<byte_count>(depth), per_node) ||
            !checked_mul(per_node, static_cast<byte_count>(nnodes - 2), need) ||
            need > rec->opts.policy.max_staging_bytes) {
            return Error(ErrorCategory::quota_exceeded, "staging exceeds the policy limit");
        }
        rec->staging_bufs.assign(nnodes, {});
        for (std::size_t j = 1; j + 1 < nnodes; ++j) {
            for (std::size_t k = 0; k < depth; ++k) {
                auto b = pool_for(nodes[j]).allocate(size, /*nowait=*/true);
                if (!b) {
                    release_staging(rec);
                    return Error(ErrorCategory::resource_exhausted, "staging reservation failed");
                }
                rec->staging_bufs[j].push_back(*b);
                telemetry.staging_allocated(size);
                telemetry.staging_pool_hit(b->reused);
            }
        }
        return Error();
    }

    void release_staging(const Record& rec) {
        if (rec->staging_bufs.empty()) return;
        const std::vector<MemoryDomain> nodes = route_domains(rec->route);
        for (std::size_t j = 1; j + 1 < nodes.size() && j < rec->staging_bufs.size(); ++j) {
            for (auto& b : rec->staging_bufs[j]) {
                pool_for(nodes[j]).release(b);
                telemetry.staging_released(b.size);
            }
        }
        rec->staging_bufs.clear();
    }

    void count_completed(const Record& rec) {
        const byte_count moved = rec->status.bytes_completed;
        telemetry.transfer_completed();
        telemetry.add_bytes_moved(moved);
        if (rec->route.is_direct()) telemetry.add_direct_path_bytes(moved);
        else {
            telemetry.add_staged_path_bytes(moved);
            telemetry.add_bytes_staged(moved);
        }
        for (const auto& L : rec->route.legs) {
            telemetry.add_backend_bytes(L.backend, moved);
            telemetry.add_domain_bytes(L.dest_domain, moved);
        }
        if (rec->src_ep->desc.kind == EndpointKind::device) telemetry.add_device_bytes(rec->src_ep->caps.device_id, moved);
        if (rec->dst_ep->desc.kind == EndpointKind::device) telemetry.add_device_bytes(rec->dst_ep->caps.device_id, moved);
        telemetry.add_route_bytes(rec->route.route_id, moved);
        telemetry.add_route_class_bytes(rec->route.route_class, moved);
        if (rec->status.bytes_verified) telemetry.add_bytes_verified(rec->status.bytes_verified);
    }

    // Ends one transfer. Returns whether it completed.
    bool settle(const Record& rec, Error e) {
        // The outcome is decided here, against cancel(): either the cancellation
        // was accepted before this point and the transfer does not complete, or
        // cancel() is refused from now on.
        {
            std::lock_guard<std::mutex> g(rec->mtx);
            if (e.ok() && rec->cancel.load()) e = Error(ErrorCategory::cancellation, "cancelled before completion");
            if (e.ok()) rec->status.state = TransferState::committing;
            rec->settled = true;
        }
        // The terminal state is published last. Whoever sees it sees a transfer
        // that holds nothing any more (staging, endpoints) and whose accounting
        // is final.
        release_staging(rec);
        if (rec->started.exchange(false, std::memory_order_relaxed)) telemetry.transfer_done(rec->chunk_plan.total());
        if (e.ok()) {
            count_completed(rec);
        } else if (e.category == ErrorCategory::cancellation) {
            telemetry.transfer_cancelled();
            telemetry.cancellation();
        } else {
            telemetry.transfer_failed();
            switch (e.category) {
                case ErrorCategory::integrity_failure: telemetry.integrity_failure(); break;
                case ErrorCategory::backend_failure: telemetry.backend_failure(); break;
                case ErrorCategory::transient_transport: telemetry.transport_failure(); break;
                default: break;
            }
        }
        rec->src_ep.reset();
        rec->dst_ep.reset();

        std::lock_guard<std::mutex> g(rec->mtx);
        rec->status.state = e.ok() ? TransferState::completed
                          : e.category == ErrorCategory::cancellation ? TransferState::cancelled
                          : TransferState::failed;
        rec->status.error = e;
        rec->done_ns = now_ns();
        rec->notified = true;
        rec->cv.notify_all();
        return e.ok();
    }

    // Ends a transfer and lets the ones that depend on it go on: they run when
    // their last dependency has completed, and fail with the first that did not.
    void finalize(const Record& rec, const Error& e) {
        std::vector<Record> ready;
        std::deque<std::pair<Record, Error>> work;
        work.emplace_back(rec, e);
        while (!work.empty()) {
            const auto [r, err] = std::move(work.front());
            work.pop_front();
            const bool completed = settle(r, err);
            {
                std::lock_guard<std::mutex> g(dep_mtx);
                if (auto waiters = dep_waiters.extract(r->handle.id)) {
                    for (const Record& w : waiters.mapped()) {
                        if (!w->waiting) continue;   // listed twice, and failed already
                        if (completed && --w->deps_left != 0) continue;
                        end_wait(w);
                        if (completed) ready.push_back(w);
                        else work.emplace_back(w, Error(ErrorCategory::permanent_failure, "a dependency failed"));
                    }
                }
            }
            remember(r->handle.id);
            leave();
        }
        for (const Record& r : ready) queue_transfer(r, /*admitted=*/true);
    }

    // Puts a new transfer behind the dependencies that have not finished yet.
    // Returns false when there is nothing to wait for: `e` says whether it may run.
    bool wait_for_dependencies(const Record& rec, const std::vector<Record>& deps, Error& e) {
        std::lock_guard<std::mutex> g(dep_mtx);
        std::vector<TransferId> pending;
        for (const Record& dep : deps) {
            // A dependency publishes its end before it takes dep_mtx to look for
            // waiters: what is not terminal here will find this one.
            std::lock_guard<std::mutex> dg(dep->mtx);
            if (!is_terminal(dep->status.state)) pending.push_back(dep->handle.id);
            else if (dep->status.state != TransferState::completed) {
                e = Error(ErrorCategory::permanent_failure, "a dependency failed");
                return false;
            }
        }
        if (pending.empty()) return false;
        if (dep_waiting >= cfg.max_queued_transfers) {
            e = Error(ErrorCategory::resource_exhausted, "too many transfers wait for a dependency");
            return false;
        }
        for (const TransferId& id : pending) dep_waiters[id].push_back(rec);
        rec->deps_left = pending.size();
        rec->waiting = true;
        ++dep_waiting;
        return true;
    }

    // Takes a waiting transfer off every list it is on. Caller holds dep_mtx.
    void end_wait(const Record& rec) {
        rec->waiting = false;
        --dep_waiting;
        for (const TransferId& id : rec->deps) {
            auto it = dep_waiters.find(id);
            if (it == dep_waiters.end()) continue;
            std::erase(it->second, rec);
            if (it->second.empty()) dep_waiters.erase(it);
        }
    }

    // Ends the wait for the dependencies. False if there is none (any more).
    bool stop_waiting(const Record& rec) {
        std::lock_guard<std::mutex> g(dep_mtx);
        if (!rec->waiting) return false;
        end_wait(rec);
        return true;
    }

    void run_driver(const Record& rec) {
        set_state(rec, TransferState::active);
        rec->started.store(true, std::memory_order_relaxed);
        telemetry.transfer_started(rec->chunk_plan.total());
        telemetry.queue_popped();
        telemetry.add_queue_wait_time(rec->started_ns - rec->queued_ns);
        RunContext ctx;
        ctx.record = rec;
        ctx.endpoints = &endpoints;
        ctx.backends = &backends;
        ctx.host_pool = host_pool.get();
        ctx.pinned_pool = pinned_pool.get();
        ctx.telemetry = &telemetry;
        ctx.pipeline_depth = cfg.pipeline_depth;
        const std::uint64_t t0 = now_ns();
        Error result;
        try {
            result = run_transfer(ctx);
        } catch (const std::bad_alloc&) {
            result = Error(ErrorCategory::resource_exhausted, "out of memory during the transfer");
        } catch (const std::exception& ex) {
            result = Error(ErrorCategory::permanent_failure, ex.what());
        }
        telemetry.add_execution_time(now_ns() - t0);
        finalize(rec, result);
    }

    // `admitted`: the transfer was accepted earlier and waited for a dependency.
    void queue_transfer(const Record& rec, bool admitted) {
        Error reserve = rec->cancel.load() ? Error(ErrorCategory::cancellation, "cancelled before it started")
                                           : reserve_staging(rec);
        if (!reserve.ok()) {
            finalize(rec, reserve);
            return;
        }
        set_state(rec, TransferState::reserved);
        set_state(rec, TransferState::queued);
        telemetry.transfer_queued();
        telemetry.queue_pushed();
        Scheduler::Task task;
        task.body = [this, rec]() { run_driver(rec); };
        // The transfer's own priority wins over the policy's.
        task.priority = rec->opts.priority != Priority::normal
            ? rec->opts.priority
            : static_cast<Priority>(std::min<std::uint32_t>(rec->opts.policy.queue_priority, 9));
        task.name = "transfer-";
        if (!scheduler->submit(std::move(task), admitted)) {
            telemetry.queue_popped();
            finalize(rec, Error(ErrorCategory::resource_exhausted, "scheduler queue full"));
        }
    }
};

// ========================================================================
// Runtime
// ========================================================================
Runtime::Runtime(const Config& config) : config_(config), impl_(std::make_unique<Impl>(config)) {}
Runtime::~Runtime() { shutdown(); }


Error Runtime::register_endpoint(const EndpointDescriptor& desc, EndpointHandle& out) {
    if (shutdown_.load()) { out = {}; return Error(ErrorCategory::invalid_request, "runtime shutting down"); }
    if (!desc.valid()) { out = {}; return Error(ErrorCategory::invalid_request, "invalid endpoint descriptor"); }
    if (!domain_fits_kind(desc.kind, desc.domain)) {
        out = {}; return Error(ErrorCategory::invalid_request, "endpoint kind and memory domain do not match");
    }

    if ((desc.kind == EndpointKind::file || desc.kind == EndpointKind::mmap) && fileio::has_parent_component(desc.path)) {
        out = {}; return Error(ErrorCategory::permission_denied, "path traversal in file path");
    }

    auto rec = std::make_shared<EndpointRecord>();
    rec->desc = desc;
    rec->caps = caps_for_kind(desc);
    rec->generation = 0;

#if defined(_WIN32)
    if (desc.kind == EndpointKind::file) {
        bool writable = false;
        HANDLE h = open_endpoint_file(desc.path, writable);
        if (h == INVALID_HANDLE_VALUE) { out = {}; return system_error("cannot open file endpoint"); }
        rec->file_handle = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(h));   // the record closes it
        if (!writable) rec->caps.capabilities.unset(Capability::writable);
        note_file_identity(h, *rec);
        LARGE_INTEGER sz; sz.QuadPart = 0;
        if (!GetFileSizeEx(h, &sz)) { out = {}; return system_error("cannot stat file"); }
        const byte_count file_size = static_cast<byte_count>(sz.QuadPart);
        if (desc.offset > file_size) {
            out = {};
            return Error(ErrorCategory::invalid_request, "file region starts beyond the end of the file");
        }
        // The endpoint is the declared region, bounded by what the file holds
        // (a declared size of zero means "to the end of the file").
        const byte_count remaining = file_size - desc.offset;
        rec->caps.max_transfer_size = (desc.size != 0 && desc.size < remaining) ? desc.size : remaining;
    } else if (desc.kind == EndpointKind::shared) {
        // The named mapping has to cover the region [offset, offset + size).
        byte_count span = 0;
        if (!checked_add(desc.offset, desc.size, span)) {
            out = {}; return Error(ErrorCategory::invalid_request, "shared region overflows");
        }
        if (desc.path.empty() || desc.size == 0) {
            out = {}; return Error(ErrorCategory::invalid_request, "a shared region needs a name and a size");
        }
        HANDLE hMap = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                         static_cast<DWORD>(span >> 32),
                                         static_cast<DWORD>(span & 0xFFFFFFFFu), fileio::widen(desc.path).c_str());
        if (hMap == NULL) { out = {}; return system_error("cannot create shared mapping"); }
        rec->shm_handle = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(hMap));
        void* p = MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(span));
        if (!p) { out = {}; return system_error("cannot map shared memory"); }
        rec->shm_map = p; rec->shm_len = span;
        rec->desc.base = static_cast<char*>(p) + desc.offset; // resolved address of the region
    } else if (desc.kind == EndpointKind::mmap) {
        bool writable = false;
        HANDLE hFile = open_endpoint_file(desc.path, writable);
        if (hFile == INVALID_HANDLE_VALUE) { out = {}; return system_error("cannot open mmap file"); }
        rec->file_handle = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(hFile));
        if (!writable) rec->caps.capabilities.unset(Capability::writable);
        note_file_identity(hFile, *rec);
        LARGE_INTEGER msz; msz.QuadPart = 0;
        if (!GetFileSizeEx(hFile, &msz)) { out = {}; return system_error("cannot stat mmap file"); }
        const byte_count mapped_size = static_cast<byte_count>(msz.QuadPart);
        if (desc.offset > mapped_size) {
            out = {};
            return Error(ErrorCategory::invalid_request, "mmap region starts beyond the end of the file");
        }
        HANDLE hMap = CreateFileMappingW(hFile, nullptr, writable ? PAGE_READWRITE : PAGE_READONLY, 0, 0, nullptr);
        if (hMap == NULL) { out = {}; return system_error("cannot map file"); }
        rec->shm_handle = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(hMap));
        void* p = MapViewOfFile(hMap, writable ? FILE_MAP_ALL_ACCESS : FILE_MAP_READ, 0, 0, 0);
        if (!p) { out = {}; return system_error("cannot map view"); }
        rec->shm_map = p;
        // The endpoint is the declared region, bounded by what is mapped (a
        // declared size of zero means "to the end of the file").
        const byte_count remaining = mapped_size - desc.offset;
        rec->caps.max_transfer_size = (desc.size != 0 && desc.size < remaining) ? desc.size : remaining;
        rec->desc.base = static_cast<char*>(p) + desc.offset;
    }
#else
    if (desc.kind == EndpointKind::file || desc.kind == EndpointKind::shared || desc.kind == EndpointKind::mmap) {
        out = {}; return Error(ErrorCategory::unsupported_path, "file and shared endpoints are implemented on Windows only");
    }
#endif

    if (desc.kind == EndpointKind::device) {
        if (!platform::cuda::device_count() || desc.device_id >= static_cast<device_id_t>(platform::cuda::device_count())) {
            out = {}; return Error(ErrorCategory::unsupported_path, "invalid CUDA device");
        }
    }
    if (desc.kind == EndpointKind::host) {
        if (desc.base == nullptr) { out = {}; return Error(ErrorCategory::invalid_request, "host endpoint needs a non-null base"); }
    }
    if (desc.kind == EndpointKind::device && desc.base == nullptr) {
        out = {}; return Error(ErrorCategory::invalid_request, "device endpoint needs a non-null base pointer");
    }

    return impl_->endpoints.allocate(rec, out);
}

Error Runtime::unregister_endpoint(EndpointHandle handle) {
    return impl_->endpoints.remove(handle);
}

Error Runtime::query_endpoint(EndpointHandle handle, EndpointCapabilities& out) const {
    auto ep = impl_->endpoints.get(handle);
    if (!ep) return Error(ErrorCategory::stale_generation, "invalid endpoint handle");
    out = ep->caps;
    return Error();
}

PlanResult Runtime::plan(const EndpointHandle src, const EndpointHandle dst,
                         byte_count bytes, const TransferPolicy& policy) const {
    auto se = impl_->endpoints.get(src);
    auto de = impl_->endpoints.get(dst);
    PlanResult res;
    if (!se || !de) { res.reason = "invalid endpoint handle"; return res; }
    return impl_->planner->plan(impl_->planner_input(*se, *de, bytes, policy));
}

Error resolve_ranges(const std::shared_ptr<EndpointRecord>& se, const std::shared_ptr<EndpointRecord>& de,
                     ByteRange& srcRange, ByteRange& dstRange, byte_count& bytes) {
    byte_count srcsize = se->caps.max_transfer_size;
    byte_count dstsize = de->caps.max_transfer_size;
    // Only a range that was left unset stands for "the whole region"; a
    // zero-length range at an offset is an empty range and moves nothing.
    if (srcRange == ByteRange{}) srcRange = ByteRange{0, srcsize};
    if (srcRange.offset > srcsize || srcRange.length > (srcsize - srcRange.offset)) {
        return Error(ErrorCategory::invalid_request, "source range out of bounds");
    }
    bytes = srcRange.length;
    if (dstRange == ByteRange{}) dstRange = ByteRange{0, bytes};
    if (dstRange.length < bytes) {
        return Error(ErrorCategory::invalid_request, "destination range too small");
    }
    if (dstRange.offset > dstsize || bytes > (dstsize - dstRange.offset)) {
        return Error(ErrorCategory::invalid_request, "destination range out of bounds");
    }
    return Error();
}

PlanResult Runtime::plan(const TransferOptions& opts) const {
    PlanResult res;
    auto se = impl_->endpoints.get(opts.source);
    auto de = impl_->endpoints.get(opts.destination);
    if (!se || !de) { res.reason = "invalid endpoint handle"; return res; }
    ByteRange src = opts.source_range, dst = opts.destination_range;
    byte_count bytes = 0;
    if (Error e = resolve_ranges(se, de, src, dst, bytes); !e.ok()) { res.reason = e.message; return res; }
    return impl_->planner->plan(impl_->planner_input(*se, *de, bytes, opts.policy));
}

TransferHandle Runtime::submit(const TransferOptions& opts, Error& err) {
    TransferHandle out;
    err = Error();
    if (shutdown_.load() || !impl_->enter()) { err = Error(ErrorCategory::invalid_request, "runtime shutting down"); return out; }
    // Shutdown waits for this call. Once the transfer is registered, its end
    // takes over from here.
    struct Admission {
        Impl* impl;
        ~Admission() { if (impl) impl->leave(); }
    } admission{impl_.get()};

    if (!opts.source.valid() || !opts.destination.valid()) { err = Error(ErrorCategory::invalid_request, "invalid endpoint handle"); return out; }
    auto se = impl_->endpoints.get(opts.source);
    auto de = impl_->endpoints.get(opts.destination);
    if (!se || !de) { err = Error(ErrorCategory::stale_generation, "invalid endpoint handle"); return out; }
    if (opts.batch.valid() && !impl_->batch_open(opts.batch)) {
        err = Error(ErrorCategory::stale_generation, "stale batch handle"); return out;
    }

    // Resolve ranges.
    ByteRange srcRange = opts.source_range;
    ByteRange dstRange = opts.destination_range;
    byte_count bytes = 0;
    err = resolve_ranges(se, de, srcRange, dstRange, bytes);
    if (!err.ok()) return out;
    if (overlaps(*se, srcRange.offset, *de, dstRange.offset, bytes)) {
        err = Error(ErrorCategory::invalid_request, "source and destination overlap"); return out;
    }

    // Plan.
    const PlannerInput pin = impl_->planner_input(*se, *de, bytes, opts.policy);
    const std::uint64_t t0 = now_ns();
    PlanResult pr = impl_->planner->plan(pin);
    impl_->telemetry.add_planner_time(now_ns() - t0);
    if (!pr.found) { err = Error(ErrorCategory::unsupported_path, pr.reason.empty() ? "no route" : pr.reason); return out; }

    // Chunk plan from the most constrained leg.
    byte_count preferred = pin.policy.preferred_chunk_size;
    for (const auto& L : pr.best.legs) if (L.preferred_chunk < preferred) preferred = L.preferred_chunk;
    byte_count maxc = pin.policy.max_chunk_size;
    for (const auto& L : pr.best.legs) if (L.max_chunk < maxc) maxc = L.max_chunk;
    const byte_count minc = std::min<byte_count>(4096, maxc);   // the policy's maximum wins over the default minimum
    byte_count align = 16;
    for (const auto& L : pr.best.legs) if (L.alignment > align) align = L.alignment;
    ChunkPlan cp;
    try {
        cp = ChunkPlan::build(ChunkPlanInput{bytes, srcRange.offset, dstRange.offset, minc, maxc, preferred, align});
    } catch (const TransferException& e) { err = e.error(); return out; }

    // Dependencies must name transfers this runtime knows and that have not
    // failed. They are looked up before the transfer is admitted, so a rejected
    // submission leaves no record behind.
    std::vector<std::shared_ptr<TransferRecord>> deps;
    deps.reserve(opts.dependencies.size());
    for (const TransferId& d : opts.dependencies) {
        auto dep = impl_->transfers.find(d);
        if (!dep) { err = Error(ErrorCategory::invalid_request, "unknown dependency"); return out; }
        {
            std::lock_guard<std::mutex> g(dep->mtx);
            if (is_terminal(dep->status.state) && dep->status.state != TransferState::completed) {
                err = Error(ErrorCategory::permanent_failure, "a dependency failed"); return out;
            }
        }
        deps.push_back(std::move(dep));
    }

    auto rec = std::make_shared<TransferRecord>();
    rec->handle.id = opts.explicit_id.valid() ? opts.explicit_id.id : TransferId::generate();
    rec->opts = opts;
    rec->route = pr.best;
    rec->chunk_plan = cp;
    rec->created_ns = now_ns();
    rec->status.state = TransferState::created;
    rec->status.bytes_scheduled = bytes;
    rec->status.chunk_count = cp.chunk_count();
    rec->src_ep = se;
    rec->dst_ep = de;
    rec->deps = opts.dependencies;
    rec->status.attempt = 1;

    if (!impl_->transfers.insert(rec->handle.id, rec)) {
        err = Error(ErrorCategory::invalid_request, "transfer id already in use");
        return out;
    }
    admission.impl = nullptr;
    out = rec->handle;
    impl_->telemetry.transfer_created();
    impl_->telemetry.transfer_planned();
    impl_->telemetry.planner_selected();
    if (opts.policy.prefer_direct && !pr.best.is_direct()) impl_->telemetry.planner_fallback();
    impl_->telemetry.add_bytes_requested(bytes);
    impl_->telemetry.add_chunks(cp.chunk_count());
    impl_->set_state(rec, TransferState::planned);

    Error dep_error;
    if (!deps.empty() && impl_->wait_for_dependencies(rec, deps, dep_error)) return out;
    if (!dep_error.ok()) impl_->finalize(rec, dep_error);
    else impl_->queue_transfer(rec, /*admitted=*/false);
    return out;
}

Error Runtime::cancel(const TransferHandle& handle) {
    auto rec = impl_->transfers.find(handle.id);
    if (!rec) return Error(ErrorCategory::stale_generation, "unknown transfer");
    {
        std::lock_guard<std::mutex> g(rec->mtx);
        if (rec->settled || is_terminal(rec->status.state)) return Error(ErrorCategory::invalid_request, "transfer already terminal");
        rec->cancel.store(true);
    }
    // One that waits for a dependency is not running anywhere: it ends here.
    if (impl_->stop_waiting(rec)) {
        impl_->finalize(rec, Error(ErrorCategory::cancellation, "cancelled while waiting for a dependency"));
    }
    return Error();
}

TransferStatus Runtime::status(const TransferHandle& handle) const {
    TransferStatus s;
    auto rec = impl_->transfers.find(handle.id);
    if (!rec) { s.state = TransferState::failed; s.error = Error(ErrorCategory::stale_generation, "unknown transfer"); return s; }
    std::lock_guard<std::mutex> g(rec->mtx);
    s = rec->status;
    s.created_ns = rec->created_ns;
    s.queued_ns = rec->queued_ns;
    s.started_ns = rec->started_ns;
    s.done_ns = rec->done_ns;
    return s;
}

TransferInfo Runtime::inspect(const TransferHandle& handle) const {
    TransferInfo info;
    auto rec = impl_->transfers.find(handle.id);
    if (!rec) { info.handle = handle; info.state = TransferState::failed; info.error = Error(ErrorCategory::stale_generation, "unknown transfer"); return info; }
    std::lock_guard<std::mutex> g(rec->mtx);
    info.handle = rec->handle;
    info.state = rec->status.state;
    info.route = rec->route;
    info.chunk_plan = rec->chunk_plan;
    info.bytes = rec->status.bytes_scheduled;
    info.completed = rec->status.bytes_completed;
    info.verified = rec->status.bytes_verified;
    info.name_space = rec->opts.name_space;
    info.principal = rec->opts.principal;
    info.source = rec->opts.source;
    info.destination = rec->opts.destination;
    info.attempt = rec->status.attempt;
    info.retries = rec->status.retries;
    info.error = rec->status.error;
    info.dependencies = rec->deps;
    return info;
}

bool Runtime::wait(const TransferHandle& handle) {
    auto rec = impl_->transfers.find(handle.id);
    if (!rec) return false;
    std::unique_lock<std::mutex> l(rec->mtx);
    rec->cv.wait(l, [&] { return rec->notified && is_terminal(rec->status.state); });
    return rec->status.state == TransferState::completed;
}

Error Runtime::begin_batch(BatchHandle& out) {
    std::lock_guard<std::mutex> g(impl_->batch_mtx);
    std::size_t index;
    if (!impl_->batch_free.empty()) { index = impl_->batch_free.back(); impl_->batch_free.pop_back(); }
    else { index = impl_->batch_slots.size(); impl_->batch_slots.emplace_back(); }
    // The slot's generation changes every time it is handed out, so a handle
    // from an earlier use of the slot no longer matches. `second` marks the
    // batch as open.
    auto& slot = impl_->batch_slots[index];
    if (++slot.first == 0) ++slot.first;
    slot.second = 1;
    out.slot = index + 1;
    out.generation = slot.first;
    impl_->telemetry.add_batch();
    return Error();
}

Error Runtime::end_batch(const BatchHandle& batch) {
    std::lock_guard<std::mutex> g(impl_->batch_mtx);
    if (batch.slot == 0 || batch.slot > impl_->batch_slots.size()) return Error(ErrorCategory::invalid_request, "bad batch");
    auto& slot = impl_->batch_slots[batch.slot - 1];
    if (slot.second == 0 || slot.first != batch.generation) {
        return Error(ErrorCategory::stale_generation, "stale batch handle");
    }
    slot.second = 0;
    impl_->batch_free.push_back(batch.slot - 1);
    return Error();
}

TelemetrySnapshot Runtime::telemetry() const { return impl_->telemetry.snapshot(); }
std::vector<std::string> Runtime::available_backends() const { return impl_->backend_names(); }

void Runtime::shutdown() {
    shutdown_.store(true);
    impl_->wait_until_idle();
    // A second caller returns only when the first one is through.
    std::lock_guard<std::mutex> g(impl_->shutdown_mtx);
    if (impl_->closed) return;
    impl_->scheduler->shutdown();
    impl_->host_pool->drain();
    impl_->pinned_pool->drain();
    impl_->endpoints.clear();
    impl_->closed = true;
}

} // namespace transfer_fabric
