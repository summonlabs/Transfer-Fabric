#include "internal.hpp"

#include <algorithm>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include "../platform/file_io.hpp"
#include "transfer_fabric/platform/cuda.hpp"
#include "transfer_fabric/integrity.hpp"

namespace transfer_fabric {

namespace {
struct Loc {
    void*         ptr{nullptr};
    std::uint64_t obj{0};
    byte_offset   off{0};
    MemoryDomain  domain{MemoryDomain::unknown};
    device_id_t   device{0};
    EndpointKind  kind{EndpointKind::unknown};
};

bool is_storage(EndpointKind k) noexcept {
    // mmap regions are CPU-addressable via a mapped pointer (host backend), so
    // only true file/object storage uses the storage object+offset path.
    return k == EndpointKind::file;
}
bool is_memory_addr(MemoryDomain d) noexcept {
    return d == MemoryDomain::host_pageable || d == MemoryDomain::host_pinned
        || d == MemoryDomain::shared || d == MemoryDomain::mmap;
}

// Incremental digest in the requested mode.
class Digest {
public:
    explicit Digest(VerificationMode mode) : crc_mode_(mode == VerificationMode::crc32c) {}
    void update(const void* data, byte_count n) {
        if (crc_mode_) crc_.update(data, n); else sha_.update(data, n);
    }
    void finish(std::array<std::uint8_t, 32>& out) {
        if (!crc_mode_) { out = sha_.digest(); return; }
        const std::uint32_t v = crc_.value();
        for (int i = 0; i < 4; ++i) out[static_cast<std::size_t>(i)] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
    }
private:
    bool crc_mode_;
    Crc32c crc_;
    Sha256 sha_;
};

// Streams of one transfer. Destroying a stream waits for what was submitted to
// it, so when this object is gone no copy uses the staging buffers any more.
class StreamSet {
public:
    explicit StreamSet(IStreamBackend* backend) : backend_(backend) {}
    ~StreamSet() { clear(); }
    StreamSet(const StreamSet&) = delete;
    StreamSet& operator=(const StreamSet&) = delete;

    bool create(std::size_t n, device_id_t device) {
        streams_.reserve(n);
        for (std::size_t k = 0; k < n; ++k) {
            void* s = nullptr;
            if (!backend_->create_stream_on(device, s).ok()) { clear(); return false; }
            streams_.push_back(s);
        }
        return true;
    }
    void* operator[](std::size_t i) const { return streams_[i]; }
    const std::vector<void*>& all() const noexcept { return streams_; }
private:
    void clear() {
        for (void* s : streams_) backend_->destroy_stream(s);
        streams_.clear();
    }
    IStreamBackend* backend_;
    std::vector<void*> streams_;
};

Error cancelled() { return Error(ErrorCategory::cancellation, "cancelled during transfer"); }
} // namespace

// Hash a region of an endpoint in the requested integrity mode.
Error hash_endpoint_region(std::shared_ptr<EndpointRecord> ep, byte_offset offset,
                           byte_count len, VerificationMode mode,
                           std::array<std::uint8_t, 32>& digest_out) {
    digest_out.fill(0);
    if (mode == VerificationMode::none || len == 0) return Error();
    Digest digest(mode);

    const bool device = ep->desc.kind == EndpointKind::device;
    if (!device && !is_storage(ep->desc.kind)) {
        // CPU-addressable host / shared / mmap region
        digest.update(static_cast<const std::uint8_t*>(ep->desc.base) + offset, len);
        digest.finish(digest_out);
        return Error();
    }

    // Read the content back piece by piece. A failed read must not be hashed as
    // if it had succeeded.
    const byte_count step = std::min<byte_count>(len, device ? 16u << 20 : 1u << 20);
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(step));
    for (byte_count done = 0; done < len;) {
        const byte_count n = std::min(step, len - done);
        Error e;
        if (device) {
            const char* at = static_cast<const char*>(ep->desc.base) + offset + done;
            e = platform::cuda::device_copy(at, buf.data(), n, MemoryDomain::device, MemoryDomain::host_pageable,
                                            static_cast<int>(ep->caps.device_id), 0);
        } else {
            e = fileio::read_at(ep->file_handle, ep->desc.offset + offset + done, buf.data(), n);
        }
        if (!e.ok()) return Error(e.category, e.backend_code, "verification cannot read the content: " + e.message);
        digest.update(buf.data(), n);
        done += n;
    }
    digest.finish(digest_out);
    return Error();
}

VerificationMode verification_mode(const TransferOptions& opts) noexcept {
    return opts.verification_override ? opts.verification_mode : opts.policy.integrity_mode;
}

namespace {
void build_spec(const Loc& src, const Loc& dst, byte_count bytes, byte_count align, CopySpec& out) {
    out.src_ptr = src.ptr;
    out.dst_ptr = dst.ptr;
    out.bytes = bytes;
    out.alignment = align;
    out.src_domain = src.domain;
    out.dst_domain = dst.domain;
    out.src_device = src.device;
    out.dst_device = dst.device;
    out.src_kind = src.kind;
    out.dst_kind = dst.kind;
    out.src_object = src.obj;
    out.dst_object = dst.obj;
    out.src_obj_offset = src.off;
    out.dst_obj_offset = dst.off;
}

// Compares source and destination of one range (offsets relative to the regions).
Error verify_range(RunContext& ctx, byte_offset src_off, byte_offset dst_off, byte_count len, VerificationMode mode) {
    const auto t0 = std::chrono::steady_clock::now();
    std::array<std::uint8_t, 32> sd{};
    std::array<std::uint8_t, 32> dd{};
    Error e = hash_endpoint_region(ctx.record->src_ep, src_off, len, mode, sd);
    if (e.ok()) e = hash_endpoint_region(ctx.record->dst_ep, dst_off, len, mode, dd);
    if (e.ok() && sd != dd) e = Error(ErrorCategory::integrity_failure, "destination content differs from source");
    if (ctx.telemetry) {
        ctx.telemetry->add_verification_time(static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()));
    }
    return e;
}
} // namespace

Error run_transfer(RunContext& ctx) {
    auto& rec = ctx.record;
    auto& route = rec->route;
    auto& plan = rec->chunk_plan;
    const std::size_t nlegs = route.legs.size();
    const VerificationMode mode = verification_mode(rec->opts);
    const bool per_chunk = mode != VerificationMode::none && rec->opts.policy.per_chunk_integrity;

    auto enter_verifying = [&] {
        std::lock_guard<std::mutex> g(rec->mtx);
        rec->status.state = TransferState::verifying;
    };

    if (route.empty() || plan.chunk_count() == 0) {
        // zero-byte / empty request completes immediately.
        enter_verifying();
        return Error();
    }

    // Build node chain: nodes[0]=src, nodes[n]=dst. Intermediate staging nodes
    // are 1..nnodes-2. Their buffers were reserved at queue time, are stored on
    // the record, and go back to the pools when the transfer is retired: after
    // this function has returned, so after its streams are finished.
    const std::vector<MemoryDomain> nodes = route_domains(route);
    const std::size_t nnodes = nodes.size(); // == nlegs+1
    const std::size_t depth = ctx.pipeline_depth;
    for (std::size_t j = 1; j + 1 < nnodes; ++j) {
        if (j >= rec->staging_bufs.size() || rec->staging_bufs[j].size() != depth) {
            return Error(ErrorCategory::resource_exhausted, "staging buffers not reserved");
        }
    }

    std::vector<Backend*> backends;
    backends.reserve(nlegs);
    for (const Leg& leg : route.legs) {
        auto it = ctx.backends->find(leg.backend);
        if (it == ctx.backends->end()) return Error(ErrorCategory::unsupported_path, "unknown backend");
        backends.push_back(it->second.get());
    }

    // Decide whether to use an async, overlap-capable pipeline. Verifying each
    // chunk before the next one leaves nothing to overlap.
    auto* stream_backend = dynamic_cast<IStreamBackend*>(backends.back());
    const Leg& last = route.legs.back();
    bool use_async = stream_backend != nullptr && nlegs >= 2 && !per_chunk
                  && (is_memory_addr(last.source_domain) || is_memory_addr(last.dest_domain));
    StreamSet streams(stream_backend);
    if (use_async) {
        const auto& dev_ep = last.dest_domain == MemoryDomain::device ? rec->dst_ep : rec->src_ep;
        use_async = streams.create(depth, dev_ep->caps.device_id);
    }

    // Build a location for node j and chunk c.
    auto loc_at = [&](std::size_t j, const Chunk& c) -> Loc {
        Loc out;
        if (j == 0 || j + 1 == nnodes) {
            const auto& ep = j == 0 ? rec->src_ep : rec->dst_ep;
            const byte_offset at = j == 0 ? c.source_offset : c.dest_offset;   // relative to the region
            out.domain = ep->caps.memory_domain;
            out.device = ep->caps.device_id;
            out.kind = ep->desc.kind;
            if (is_storage(ep->desc.kind)) {
                out.obj = ep->file_handle;
                out.off = ep->desc.offset + at;
            } else {
                out.ptr = static_cast<char*>(ep->desc.base) + at;
            }
        } else {
            out.ptr = rec->staging_bufs[j][static_cast<std::size_t>(c.index % depth)].data;
            out.domain = nodes[j];
            out.kind = EndpointKind::host;
        }
        return out;
    };

    auto spec_for = [&](std::size_t li, const Chunk& c) {
        CopySpec spec;
        build_spec(loc_at(li, c), loc_at(li + 1, c), c.length, route.legs[li].alignment, spec);
        return spec;
    };

    // Runs one copy, and again after a failure that may pass. A copy puts the
    // same bytes in the same place every time, so repeating it is safe.
    auto with_retry = [&](const auto& copy) -> Error {
        for (std::uint32_t tries = 0;; ++tries) {
            Error e = copy();
            if (e.ok() || !retryable(e.category) || tries >= rec->opts.policy.retry_limit) return e;
            if (rec->cancel.load(std::memory_order_relaxed)) return cancelled();
            {
                std::lock_guard<std::mutex> g(rec->mtx);
                if (rec->status.retries++ == 0 && ctx.telemetry) ctx.telemetry->transfer_retried();
                rec->status.attempt = 1 + rec->status.retries;
            }
            if (ctx.telemetry) ctx.telemetry->retry();
            std::this_thread::sleep_for(std::chrono::milliseconds(1u << std::min<std::uint32_t>(tries, 6)));
        }
    };

    auto run_leg = [&](std::size_t li, const Chunk& c) -> Error {
        const CopySpec spec = spec_for(li, c);
        if (!backends[li]->can_copy(spec)) return Error(ErrorCategory::unsupported_path, "backend cannot copy leg");
        return with_retry([&] { return backends[li]->copy(spec); });
    };

    const std::size_t count = static_cast<std::size_t>(plan.chunk_count());
    byte_count submitted = 0;
    for (std::size_t ci = 0; ci < count; ++ci) {
        if (rec->cancel.load(std::memory_order_relaxed)) return cancelled();
        Chunk c;
        Error e = plan.chunk_at(static_cast<byte_count>(ci), c);
        if (!e.ok()) return e;
        const std::size_t slot = ci % depth;
        // The copy of `depth` chunks ago has to be done before its buffer is filled again.
        if (use_async && ci >= depth) {
            e = stream_backend->sync(streams[slot]);
            if (!e.ok()) return e;
        }
        for (std::size_t li = 0; li + 1 < nlegs; ++li) {
            e = run_leg(li, c);
            if (!e.ok()) return e;
        }
        if (use_async) {
            const CopySpec spec = spec_for(nlegs - 1, c);
            if (!backends.back()->can_copy(spec)) return Error(ErrorCategory::unsupported_path, "backend cannot copy leg");
            e = with_retry([&] { return stream_backend->async_copy(spec, streams[slot]); });
        } else {
            e = run_leg(nlegs - 1, c);
        }
        if (e.ok() && per_chunk) e = verify_range(ctx, c.source_offset, c.dest_offset, c.length, mode);
        if (!e.ok()) return e;
        submitted += c.length;
        // Of an overlapped pipeline only the chunks before the last `depth` are known to be done.
        const std::size_t done = use_async ? (ci + 1 > depth ? ci + 1 - depth : 0) : ci + 1;
        std::lock_guard<std::mutex> g(rec->mtx);
        rec->status.bytes_submitted = submitted;
        rec->status.bytes_completed = done == count ? plan.total() : static_cast<byte_count>(done) * plan.chunk_size();
        rec->status.chunks_done = done;
        if (per_chunk) rec->status.bytes_verified = submitted;
    }

    // Drain outstanding async copies.
    if (use_async) {
        for (void* s : streams.all()) {
            Error e = stream_backend->sync(s);
            if (!e.ok()) return e;
        }
    }
    // Written to storage is not stored yet.
    if (is_storage(rec->dst_ep->desc.kind)) {
        Error e = backends.back()->flush(rec->dst_ep->file_handle);
        if (!e.ok()) return e;
    }
    {
        std::lock_guard<std::mutex> g(rec->mtx);
        rec->status.bytes_completed = plan.total();
        rec->status.chunks_done = plan.chunk_count();
    }
    if (rec->cancel.load(std::memory_order_relaxed)) return cancelled();

    // ---- Verification -------------------------------------------------
    enter_verifying();
    if (mode != VerificationMode::none && !per_chunk) {
        Error e = verify_range(ctx, plan.source_offset(), plan.dest_offset(), plan.total(), mode);
        if (!e.ok()) return e;
        std::lock_guard<std::mutex> g(rec->mtx);
        rec->status.bytes_verified = plan.total();
    }
    return Error();
}

} // namespace transfer_fabric
