#include "file_io.hpp"

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#endif

namespace transfer_fabric::fileio {

bool has_parent_component(const std::string& path) {
    if (path.find('\0') != std::string::npos) return true;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= path.size(); ++i) {
        const bool end = i == path.size() || path[i] == '/'
#if defined(_WIN32)
            || path[i] == '\\' || path[i] == ':'
#endif
            ;
        if (!end) continue;
        const std::string part = path.substr(start, i - start);
        start = i + 1;
        if (part.empty()) continue;
#if defined(_WIN32)
        // Windows drops trailing dots and spaces, so ".. " is ".." as well.
        if (part.find_first_not_of(". ") == std::string::npos) return true;
#else
        if (part == "." || part == "..") return true;
#endif
    }
    return false;
}

#if defined(_WIN32)

namespace {

HANDLE as_handle(std::uint64_t h) noexcept {
    return reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(h));
}

Error io_error(DWORD code, const char* what) {
    return Error(ErrorCategory::backend_failure, code, what);
}

// The file position of one read or write, carried by the request itself.
OVERLAPPED at(byte_offset pos) noexcept {
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(pos & 0xFFFFFFFFu);
    ov.OffsetHigh = static_cast<DWORD>(pos >> 32);
    return ov;
}

DWORD piece(byte_count left) noexcept {
    return static_cast<DWORD>(left > (1u << 30) ? (1u << 30) : left);
}

} // namespace

std::wstring widen(const std::string& text) {
    if (text.empty()) return {};
    const int len = static_cast<int>(text.size());
    UINT page = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    int n = MultiByteToWideChar(page, flags, text.data(), len, nullptr, 0);
    if (n <= 0) {
        page = CP_ACP;
        flags = 0;
        n = MultiByteToWideChar(page, flags, text.data(), len, nullptr, 0);
    }
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(page, flags, text.data(), len, out.data(), n);
    return out;
}

Error read_at(std::uint64_t handle, byte_offset off, void* buf, byte_count n) {
    byte_count total = 0;
    while (total < n) {
        OVERLAPPED ov = at(off + total);
        DWORD got = 0;
        if (!ReadFile(as_handle(handle), static_cast<char*>(buf) + total, piece(n - total), &got, &ov)) {
            const DWORD code = GetLastError();
            if (code != ERROR_HANDLE_EOF) return io_error(code, "file read failed");
            got = 0;
        }
        if (got == 0) return io_error(ERROR_HANDLE_EOF, "short read: the file ends before the region does");
        total += got;
    }
    return Error();
}

Error write_at(std::uint64_t handle, byte_offset off, const void* buf, byte_count n) {
    byte_count total = 0;
    while (total < n) {
        OVERLAPPED ov = at(off + total);
        DWORD put = 0;
        if (!WriteFile(as_handle(handle), static_cast<const char*>(buf) + total, piece(n - total), &put, &ov))
            return io_error(GetLastError(), "file write failed");
        if (put == 0) return io_error(ERROR_WRITE_FAULT, "short write");
        total += put;
    }
    return Error();
}

Error flush(std::uint64_t handle) {
    if (!FlushFileBuffers(as_handle(handle))) return io_error(GetLastError(), "file flush failed");
    return Error();
}

Error replace_file(const std::string& from, const std::string& to) {
    const std::wstring src = widen(from), dst = widen(to);
    for (int tries = 0;; ++tries) {
        if (MoveFileExW(src.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            return Error();
        const DWORD code = GetLastError();
        const DWORD attrs = GetFileAttributesW(dst.c_str());
        const bool fixed = attrs != INVALID_FILE_ATTRIBUTES
                        && (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY)) != 0;
        const bool busy = code == ERROR_ACCESS_DENIED || code == ERROR_SHARING_VIOLATION
                       || code == ERROR_LOCK_VIOLATION;
        if (!busy || fixed || tries >= 100) return io_error(code, "cannot replace the destination file");
        Sleep(20);
    }
}

#else

namespace {
Error unsupported() {
    return Error(ErrorCategory::unsupported_path, "file endpoints are implemented on Windows only");
}
} // namespace

Error read_at(std::uint64_t, byte_offset, void*, byte_count) { return unsupported(); }
Error write_at(std::uint64_t, byte_offset, const void*, byte_count) { return unsupported(); }
Error flush(std::uint64_t) { return unsupported(); }
Error replace_file(const std::string&, const std::string&) { return unsupported(); }

#endif

} // namespace transfer_fabric::fileio
