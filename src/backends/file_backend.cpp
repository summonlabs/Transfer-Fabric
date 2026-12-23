#include "transfer_fabric/backends/file.hpp"

#include <vector>

#include "../platform/file_io.hpp"

namespace transfer_fabric {

namespace {
// Only a file is addressed by handle and offset. A mapped file is memory.
bool is_file(EndpointKind k) noexcept { return k == EndpointKind::file; }
} // namespace

CapabilitySet FileBackend::capabilities() const {
    CapabilitySet c;
    c.set(Capability::readable);
    c.set(Capability::writable);
    c.set(Capability::persistent);
    c.set(Capability::direct_copy);
    return c;
}

bool FileBackend::can_copy(const CopySpec& spec) const {
    if (!is_file(spec.src_kind) && !is_file(spec.dst_kind)) return false;
    // Neither side may be a device; storage reaches a device through host
    // staging, which is a leg of its own.
    return spec.src_kind != EndpointKind::device && spec.dst_kind != EndpointKind::device;
}

Error FileBackend::copy(const CopySpec& spec) {
    if (!can_copy(spec)) return Error(ErrorCategory::unsupported_path, "file can_copy=false");
    if (spec.bytes == 0) return Error();

    if (is_file(spec.src_kind) && is_file(spec.dst_kind)) {
        // file -> file: stream through a bounded heap buffer.
        const byte_count step = 1u << 20;
        std::vector<char> tmp(static_cast<std::size_t>(spec.bytes < step ? spec.bytes : step));
        for (byte_count done = 0; done < spec.bytes;) {
            const byte_count left = spec.bytes - done;
            const byte_count n = left < tmp.size() ? left : static_cast<byte_count>(tmp.size());
            Error e = fileio::read_at(spec.src_object, spec.src_obj_offset + done, tmp.data(), n);
            if (e.ok()) e = fileio::write_at(spec.dst_object, spec.dst_obj_offset + done, tmp.data(), n);
            if (!e.ok()) return e;
            done += n;
        }
        return Error();
    }
    if (is_file(spec.src_kind)) {
        if (spec.dst_ptr == nullptr) return Error(ErrorCategory::invalid_request, "file copy requires a destination address");
        return fileio::read_at(spec.src_object, spec.src_obj_offset, spec.dst_ptr, spec.bytes);
    }
    if (spec.src_ptr == nullptr) return Error(ErrorCategory::invalid_request, "file copy requires a source address");
    return fileio::write_at(spec.dst_object, spec.dst_obj_offset, spec.src_ptr, spec.bytes);
}

Error FileBackend::flush(std::uint64_t object) { return fileio::flush(object); }

} // namespace transfer_fabric
