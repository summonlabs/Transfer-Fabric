#pragma once

#include <atomic>
#include <cstdint>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "transfer_fabric/export.hpp"
#include "transfer_fabric/types.hpp"
#include "transfer_fabric/errors.hpp"

namespace transfer_fabric {

// Buffer allocation strategy (injected so the pool stays platform-neutral).
class TF_API BufferAllocator {
public:
    virtual ~BufferAllocator() = default;
    virtual void* alloc(std::size_t bytes) = 0;
    virtual void  free(void* ptr, std::size_t bytes) = 0;
    virtual std::string name() const = 0;
};

// Pageable host staging allocator (malloc-backed).
class TF_API HostAllocator : public BufferAllocator {
public:
    void* alloc(std::size_t bytes) override;
    void  free(void* ptr, std::size_t bytes) override;
    std::string name() const override { return "host"; }
};

// Pinned host staging allocator. With CUDA and a device it uses cudaMallocHost /
// cudaFreeHost. Without a device, or with `use_cuda` false, it falls back to
// pageable memory and reports it so the runtime can be honest about capability.
class TF_API PinnedAllocator : public BufferAllocator {
public:
    explicit PinnedAllocator(bool use_cuda = true);
    void* alloc(std::size_t bytes) override;
    void  free(void* ptr, std::size_t bytes) override;
    std::string name() const override { return "pinned"; }
    bool actually_pinned() const noexcept { return pinned_; }
private:
    bool pinned_{false};
};

// A staging buffer handed out to a transfer.
struct TF_API StagingBuffer {
    void*          data{nullptr};
    byte_count     size{0};
    std::uint64_t  token{0};
    bool           reused{false};   // came from the pool's free list
    bool           valid() const noexcept { return data != nullptr; }
};

// Bounded byte pool dedicated to transfer execution. It provides reuse (a free
// list keyed by exact size), strict total-byte bounds, wait/backpressure instead
// of unbounded allocation, high-water/reset telemetry, and clean shutdown.
class TF_API StagingPool {
public:
    // `alignment` states what the allocator gives; the built-in ones give 64.
    StagingPool(PoolKind kind, std::shared_ptr<BufferAllocator> alloc,
                byte_count capacity_bytes, byte_count alignment);
    ~StagingPool();   // frees the idle buffers
    StagingPool(const StagingPool&) = delete;
    StagingPool& operator=(const StagingPool&) = delete;

    // Never waits, whatever `nowait` says. Returns nullopt if the request does
    // not fit the capacity now or the memory cannot be had.
    std::optional<StagingBuffer> allocate(byte_count bytes, bool nowait = false);

    // Waits until capacity frees up. Returns an invalid buffer on cancellation,
    // for a request larger than the pool, and when the memory cannot be had.
    StagingBuffer allocate_blocking(byte_count bytes, const std::atomic<bool>& cancel);

    void release(StagingBuffer buf);

    PoolKind kind() const noexcept { return kind_; }
    byte_count capacity() const noexcept { return capacity_bytes_; }
    byte_count usage() const noexcept { return in_use_.load(std::memory_order_relaxed); }
    byte_count allocated_bytes() const noexcept { return allocated_bytes_.load(std::memory_order_relaxed); }
    byte_count high_water() const noexcept { return high_water_.load(std::memory_order_relaxed); }
    std::uint64_t reuse_count() const noexcept { return reuse_count_.load(std::memory_order_relaxed); }
    std::uint64_t total_allocs() const noexcept { return total_allocs_.load(std::memory_order_relaxed); }

    // Frees every idle buffer. A buffer that is still in use stays accounted for
    // until it is released.
    void drain();

    // Waits until the pool is completely idle (no in-use buffers).
    void wait_idle();

private:
    enum class Take { ok, full, failed };
    // One attempt to serve a request. Caller holds mu_.
    Take take(byte_count bytes, StagingBuffer& out);
    void adjust_high_water() noexcept;
    // Frees idle (cached, not in use) buffers until a new allocation of `bytes`
    // fits the capacity. Caller holds mu_.
    void trim_idle(byte_count bytes);
    void* do_allocate(byte_count bytes);
    void  do_free(void* ptr, byte_count bytes);

    PoolKind kind_;
    std::shared_ptr<BufferAllocator> allocator_;
    byte_count capacity_bytes_;
    byte_count alignment_;
    std::atomic<byte_count> in_use_{0};
    // Changed under mu_; atomic because they are read without it.
    std::atomic<byte_count> allocated_bytes_{0};
    std::atomic<std::uint64_t> high_water_{0};
    std::atomic<std::uint64_t> reuse_count_{0};
    std::atomic<std::uint64_t> total_allocs_{0};

    mutable std::mutex mu_;
    std::condition_variable cv_;
    // free list keyed by size, then vector of pointers
    std::vector<std::pair<byte_count, void*>> free_list_;
};

} // namespace transfer_fabric
