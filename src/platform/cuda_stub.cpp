// Transfer Fabric - CUDA primitives for a build without the CUDA backend.
//
// The primitives declared in platform/cuda.hpp are defined in cuda_backend.cu,
// which is built only with TF_ENABLE_CUDA. A build without the backend still
// contains the code that asks how many devices there are, so the primitives are
// defined here: there is no device, and every device operation is refused.
// This file is left out of a build that has the backend.
#include "transfer_fabric/platform/cuda.hpp"

namespace transfer_fabric::platform::cuda {

namespace {

Error no_backend() noexcept {
    return Error(ErrorCategory::unsupported_path, "this build has no CUDA backend");
}

}  // namespace

int device_count() noexcept { return 0; }

bool get_device_info(int, DeviceInfo&) noexcept { return false; }

const char* error_string(int) noexcept { return "this build has no CUDA backend"; }

Error device_copy(const void*, void*, byte_count, MemoryDomain, MemoryDomain, int, int) noexcept {
    return no_backend();
}

Error async_copy(const void*, void*, byte_count, MemoryDomain, MemoryDomain, int, int, void*) noexcept {
    return no_backend();
}

Error stream_create(void** stream, int) noexcept {
    if (stream != nullptr) {
        *stream = nullptr;
    }
    return no_backend();
}

void stream_destroy(void*) noexcept {}

Error stream_sync(void*) noexcept { return no_backend(); }

Error device_to_device(const void*, void*, byte_count, int, int) noexcept { return no_backend(); }

}  // namespace transfer_fabric::platform::cuda
