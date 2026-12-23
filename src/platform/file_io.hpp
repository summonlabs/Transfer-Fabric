#pragma once

// File access shared by endpoint registration, the storage backend, content
// verification and the TCP transport. Internal: not part of the public headers.

#include <cstdint>
#include <string>

#include "transfer_fabric/errors.hpp"
#include "transfer_fabric/types.hpp"

namespace transfer_fabric::fileio {

// True when a component of the path names the current or a parent directory, or
// when the path contains a zero byte (the system would open what is before it).
bool has_parent_component(const std::string& path);

#if defined(_WIN32)
// Paths and object names are UTF-8. Text that is not valid UTF-8 is read in the
// system code page.
std::wstring widen(const std::string& text);
#endif

// Positional and complete, or an error. The position travels with the request:
// transfers that share an endpoint share its handle, so the file pointer is
// never relied on.
Error read_at(std::uint64_t handle, byte_offset off, void* buf, byte_count n);
Error write_at(std::uint64_t handle, byte_offset off, const void* buf, byte_count n);

// Makes what was written durable.
Error flush(std::uint64_t handle);

// Moves a finished file into place, over an existing one. Waits a moment for
// another program (a scanner, an indexer) that has either file open.
Error replace_file(const std::string& from, const std::string& to);

} // namespace transfer_fabric::fileio
