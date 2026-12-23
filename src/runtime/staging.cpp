#include "transfer_fabric/staging.hpp"
#include "transfer_fabric/platform/cuda.hpp"

#include <cstdlib>
#include <cstring>
#include <chrono>

#if defined(_WIN32)
#  include <malloc.h>
#endif

#if TF_ENABLE_CUDA
#  include <cuda_runtime.h>
#endif

namespace transfer_fabric {

namespace {
void* aligned_alloc_64(std::size_t bytes) {
#if defined(_WIN32)
    return _aligned_malloc(bytes, 64);
#else
    void* p = nullptr;
    if (posix_memalign(&p, 64, bytes) != 0) return nullptr;
    return p;
#endif
}
void aligned_free(void* ptr) {
#if defined(_WIN32)
    _aligned_free(ptr);
#else
    std::free(ptr);
#endif
}
} // namespace

// ---- HostAllocator ----------------------------------------------------
void* HostAllocator::alloc(std::size_t bytes) { return bytes == 0 ? nullptr : aligned_alloc_64(bytes); }
void HostAllocator::free(void* ptr, std::size_t) { aligned_free(ptr); }

// ---- PinnedAllocator --------------------------------------------------
PinnedAllocator::PinnedAllocator(bool use_cuda)
    : pinned_(use_cuda && platform::cuda::device_count() > 0) {}

void* PinnedAllocator::alloc(std::size_t bytes) {
    if (bytes == 0) return nullptr;
#if TF_ENABLE_CUDA
    if (pinned_) {
        void* p = nullptr;
        if (cudaMallocHost(&p, bytes) != cudaSuccess) {
            (void)cudaGetLastError();   // reported by the return value
            return nullptr;
        }
        return p;
    }
#endif
    return aligned_alloc_64(bytes);
}
void PinnedAllocator::free(void* ptr, std::size_t) {
#if TF_ENABLE_CUDA
    if (pinned_) {
        if (cudaFreeHost(ptr) != cudaSuccess) (void)cudaGetLastError();
        return;
    }
#endif
    aligned_free(ptr);
}

// ---- StagingPool ------------------------------------------------------
StagingPool::StagingPool(PoolKind kind, std::shared_ptr<BufferAllocator> alloc,
                         byte_count capacity_bytes, byte_count alignment)
    : kind_(kind), allocator_(std::move(alloc)),
      capacity_bytes_(capacity_bytes), alignment_(alignment ? alignment : 16) {}

StagingPool::~StagingPool() { drain(); }

void* StagingPool::do_allocate(byte_count bytes) {
    return allocator_->alloc(static_cast<std::size_t>(bytes));
}
void StagingPool::do_free(void* ptr, byte_count bytes) {
    allocator_->free(ptr, static_cast<std::size_t>(bytes));
}

void StagingPool::adjust_high_water() noexcept {
    if (allocated_bytes_ > high_water_) high_water_ = allocated_bytes_.load();
}

// Cached buffers count against the capacity but can only serve a request of
// their own size. Left alone they would exhaust the pool while nothing is in
// use, so they are given back when a request of another size needs the room.
void StagingPool::trim_idle(byte_count bytes) {
    if (bytes > capacity_bytes_) return;   // can never fit: keep the cache
    byte_count idle_bytes = 0;
    for (const auto& f : free_list_) idle_bytes += f.first;
    // What is in use already leaves no room: giving the cache up would not help.
    if (idle_bytes > allocated_bytes_ || allocated_bytes_ - idle_bytes > capacity_bytes_ - bytes) return;
    while (!free_list_.empty() && allocated_bytes_ > capacity_bytes_ - bytes) {
        auto idle = free_list_.back();
        free_list_.pop_back();
        do_free(idle.second, idle.first);
        allocated_bytes_ -= idle.first;
    }
}

StagingPool::Take StagingPool::take(byte_count bytes, StagingBuffer& out) {
    // exact-size reuse
    for (auto it = free_list_.begin(); it != free_list_.end(); ++it) {
        if (it->first != bytes) continue;
        out.data = it->second;
        out.size = bytes;
        out.token = 0;
        out.reused = true;
        free_list_.erase(it);
        in_use_.fetch_add(bytes, std::memory_order_relaxed);
        ++reuse_count_;
        return Take::ok;
    }
    trim_idle(bytes);
    if (bytes > capacity_bytes_ || allocated_bytes_ > capacity_bytes_ - bytes) return Take::full;
    void* p = do_allocate(bytes);
    if (p == nullptr) return Take::failed;
    allocated_bytes_ += bytes;
    adjust_high_water();
    ++total_allocs_;
    in_use_.fetch_add(bytes, std::memory_order_relaxed);
    out.data = p;
    out.size = bytes;
    out.token = allocated_bytes_;
    out.reused = false;
    return Take::ok;
}

std::optional<StagingBuffer> StagingPool::allocate(byte_count bytes, bool nowait) {
    (void)nowait;   // see the header: waiting is allocate_blocking()
    StagingBuffer b;
    if (bytes == 0) return b;
    std::lock_guard<std::mutex> g(mu_);
    if (take(bytes, b) != Take::ok) return std::nullopt;
    return b;
}

StagingBuffer StagingPool::allocate_blocking(byte_count bytes, const std::atomic<bool>& cancel) {
    if (bytes == 0 || bytes > capacity_bytes_) return StagingBuffer{};
    std::unique_lock<std::mutex> l(mu_);
    while (!cancel.load(std::memory_order_relaxed)) {
        StagingBuffer b;
        const Take t = take(bytes, b);
        if (t == Take::ok) return b;
        if (t == Take::failed) break;
        // Backpressure. A release wakes this up; the limit is for the caller's
        // cancel flag, which nothing announces.
        cv_.wait_for(l, std::chrono::milliseconds(1));
    }
    return StagingBuffer{};
}

void StagingPool::release(StagingBuffer buf) {
    if (buf.data == nullptr || buf.size == 0) return;
    std::lock_guard<std::mutex> g(mu_);
    in_use_.fetch_sub(buf.size, std::memory_order_relaxed);
    free_list_.push_back({buf.size, buf.data});
    cv_.notify_all();
}

void StagingPool::drain() {
    std::lock_guard<std::mutex> g(mu_);
    for (auto& f : free_list_) {
        do_free(f.second, f.first);
        allocated_bytes_ -= f.first;
    }
    free_list_.clear();
    cv_.notify_all();
}

void StagingPool::wait_idle() {
    std::unique_lock<std::mutex> l(mu_);
    cv_.wait(l, [&] { return in_use_.load(std::memory_order_relaxed) == 0; });
}

} // namespace transfer_fabric
