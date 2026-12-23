#include "transfer_fabric/platform/cuda.hpp"

#include <cuda_runtime.h>
#include <cstring>

namespace transfer_fabric::platform::cuda {

int device_count() noexcept {
    int n = 0;
    cudaError_t e = cudaGetDeviceCount(&n);
    if (e != cudaSuccess) {
        (void)cudaGetLastError();
        return 0;
    }
    return n;
}

const char* error_string(int code) noexcept {
    const char* s = cudaGetErrorString(static_cast<cudaError_t>(code));
    return s ? s : "unknown cuda error";
}

bool get_device_info(int ordinal, DeviceInfo& out) noexcept {
    cudaDeviceProp p;
    cudaError_t e = cudaGetDeviceProperties(&p, ordinal);
    if (e != cudaSuccess) {
        (void)cudaGetLastError();
        return false;
    }
    out.ordinal = ordinal;
    out.name = p.name;
    out.vram_bytes = static_cast<std::uint64_t>(p.totalGlobalMem);
    out.compute_major = p.major;
    out.compute_minor = p.minor;
    out.memory_clock_khz = 0;
    out.memory_bus_width = 0;
    out.pci_link_speed = 0;
    out.peer_supported = false;
    return true;
}

namespace {
cudaMemcpyKind kind_for(MemoryDomain src, MemoryDomain dst) noexcept {
    bool src_dev = src == MemoryDomain::device;
    bool dst_dev = dst == MemoryDomain::device;
    if (src_dev && dst_dev) return cudaMemcpyDeviceToDevice;
    if (src_dev && !dst_dev) return cudaMemcpyDeviceToHost;
    if (!src_dev && dst_dev) return cudaMemcpyHostToDevice;
    return cudaMemcpyHostToHost;
}
// The runtime also keeps the failure as the thread's "last error". It is reported
// here, so it is cleared: a later copy on this thread must not find it again.
Error make_error(cudaError_t e, const char* what) noexcept {
    if (e == cudaSuccess) return Error();
    (void)cudaGetLastError();
    return Error(ErrorCategory::backend_failure, static_cast<std::uint64_t>(e),
                 std::string(what) + ": " + cudaGetErrorString(e));
}

// Selects a device for the calling thread and puts the previous one back. The
// selection is per thread, so every call that depends on it makes its own.
class DeviceScope {
public:
    explicit DeviceScope(int device) noexcept {
        if (device < 0) return;
        error_ = cudaGetDevice(&previous_);
        if (error_ != cudaSuccess || previous_ == device) return;
        error_ = cudaSetDevice(device);
        changed_ = error_ == cudaSuccess;
    }
    ~DeviceScope() { if (changed_) (void)cudaSetDevice(previous_); }
    DeviceScope(const DeviceScope&) = delete;
    DeviceScope& operator=(const DeviceScope&) = delete;
    cudaError_t error() const noexcept { return error_; }
private:
    int previous_{0};
    bool changed_{false};
    cudaError_t error_{cudaSuccess};
};

int device_of(MemoryDomain src, MemoryDomain dst, int src_dev, int dst_dev) noexcept {
    if (dst == MemoryDomain::device) return dst_dev;
    return src == MemoryDomain::device ? src_dev : -1;
}
} // namespace

Error device_copy(const void* src, void* dst, byte_count bytes,
                  MemoryDomain src_domain, MemoryDomain dst_domain,
                  int src_dev, int dst_dev) noexcept {
    if (bytes == 0) return Error();
    if (src == nullptr || dst == nullptr) {
        return Error(ErrorCategory::invalid_request, "cuda copy: null pointer");
    }
    DeviceScope scope(device_of(src_domain, dst_domain, src_dev, dst_dev));
    if (scope.error() != cudaSuccess) return make_error(scope.error(), "cudaSetDevice");
    cudaMemcpyKind kind = kind_for(src_domain, dst_domain);
    cudaError_t e = cudaMemcpy(dst, src, static_cast<std::size_t>(bytes), kind);
    if (e != cudaSuccess) return make_error(e, "cudaMemcpy");
    // cudaMemcpy returns before a copy to device memory is done: one from pageable
    // memory is only staged by then, one between two device regions only queued.
    if (dst_domain == MemoryDomain::device) {
        e = cudaStreamSynchronize(nullptr);
        if (e != cudaSuccess) return make_error(e, "cudaMemcpy");
    }
    return Error();
}

Error async_copy(const void* src, void* dst, byte_count bytes,
                 MemoryDomain src_domain, MemoryDomain dst_domain,
                 int src_dev, int dst_dev, void* stream) noexcept {
    if (bytes == 0) return Error();
    if (src == nullptr || dst == nullptr) {
        return Error(ErrorCategory::invalid_request, "cuda async copy: null pointer");
    }
    DeviceScope scope(device_of(src_domain, dst_domain, src_dev, dst_dev));
    if (scope.error() != cudaSuccess) return make_error(scope.error(), "cudaSetDevice");
    cudaMemcpyKind kind = kind_for(src_domain, dst_domain);
    cudaStream_t s = static_cast<cudaStream_t>(stream);
    cudaError_t e = cudaMemcpyAsync(dst, src, static_cast<std::size_t>(bytes), kind, s);
    if (e != cudaSuccess) return make_error(e, "cudaMemcpyAsync");
    return Error();
}

Error stream_create(void** stream, int device) noexcept {
    *stream = nullptr;
    DeviceScope scope(device);
    if (scope.error() != cudaSuccess) return make_error(scope.error(), "cudaSetDevice");
    cudaStream_t s;
    cudaError_t e = cudaStreamCreate(&s);
    if (e != cudaSuccess) return make_error(e, "cudaStreamCreate");
    *stream = s;
    return Error();
}
void stream_destroy(void* stream) noexcept {
    if (!stream) return;
    cudaStreamSynchronize(static_cast<cudaStream_t>(stream));
    cudaStreamDestroy(static_cast<cudaStream_t>(stream));
}
Error stream_sync(void* stream) noexcept {
    cudaError_t e = cudaStreamSynchronize(static_cast<cudaStream_t>(stream));
    if (e != cudaSuccess) return make_error(e, "cudaStreamSynchronize");
    return Error();
}

Error device_to_device(const void* src, void* dst, byte_count bytes,
                       int src_dev, int dst_dev) noexcept {
    return device_copy(src, dst, bytes, MemoryDomain::device, MemoryDomain::device, src_dev, dst_dev);
}

} // namespace transfer_fabric::platform::cuda
