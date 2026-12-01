// Poyo runtime: file-system primitives of the disk cache (cache_io.h).
#include "runtime/cache_io.h"

#include "runtime/jit_abi.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

namespace poyo::rt::io {

std::string JoinPath(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    const char last = dir.back();
    if (last == '/' || last == '\\') return dir + name;
    return dir + "/" + name;
}

#if defined(_WIN32)

namespace {

std::wstring Wide(const std::string& s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

OVERLAPPED At(uint64_t offset) {
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(offset);
    ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
    return ov;
}

constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

}  // namespace

std::unique_ptr<File> File::Open(const std::string& path) noexcept {
    HANDLE h = CreateFileW(Wide(path).c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    std::unique_ptr<File> f(new File());
    f->handle_ = h;
    return f;
}

File::~File() {
    if (handle_) CloseHandle(static_cast<HANDLE>(handle_));
}

bool File::ReadAt(uint64_t offset, void* dst, size_t size) const noexcept {
    uint8_t* p = static_cast<uint8_t*>(dst);
    while (size > 0) {
        OVERLAPPED ov = At(offset);
        DWORD got = 0;
        const DWORD want = size > 0x40000000u ? 0x40000000u : static_cast<DWORD>(size);
        if (!ReadFile(static_cast<HANDLE>(handle_), p, want, &got, &ov) || got == 0) return false;
        p += got;
        offset += got;
        size -= got;
    }
    return true;
}

bool File::WriteAt(uint64_t offset, const void* src, size_t size) noexcept {
    const uint8_t* p = static_cast<const uint8_t*>(src);
    while (size > 0) {
        OVERLAPPED ov = At(offset);
        DWORD put = 0;
        const DWORD want = size > 0x40000000u ? 0x40000000u : static_cast<DWORD>(size);
        if (!WriteFile(static_cast<HANDLE>(handle_), p, want, &put, &ov) || put == 0) return false;
        p += put;
        offset += put;
        size -= put;
    }
    return true;
}

int64_t File::Size() const noexcept {
    LARGE_INTEGER s;
    if (!GetFileSizeEx(static_cast<HANDLE>(handle_), &s)) return -1;
    return s.QuadPart;
}

bool File::Truncate(uint64_t size) noexcept {
    FILE_END_OF_FILE_INFO info;
    info.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
    return SetFileInformationByHandle(static_cast<HANDLE>(handle_), FileEndOfFileInfo, &info, sizeof info) != 0;
}

bool File::Lock(bool exclusive) noexcept {
    OVERLAPPED ov{};
    return LockFileEx(static_cast<HANDLE>(handle_), exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0, 0, 1, 0, &ov) != 0;
}

void File::Unlock() noexcept {
    OVERLAPPED ov{};
    UnlockFileEx(static_cast<HANDLE>(handle_), 0, 1, 0, &ov);
}

bool MakeDirs(const std::string& path) noexcept {
    if (path.empty()) return false;
    for (size_t i = 1; i <= path.size(); ++i) {
        if (i < path.size() && path[i] != '/' && path[i] != '\\') continue;
        const std::string part = path.substr(0, i);
        if (part.size() == 2 && part[1] == ':') continue;  // drive letter
        if (!CreateDirectoryW(Wide(part).c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
    }
    const DWORD a = GetFileAttributesW(Wide(path).c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool ReplaceFileAtomic(const std::string& from, const std::string& to) noexcept {
    const std::wstring f = Wide(from), t = Wide(to);
    // A reader holding `to` open (with FILE_SHARE_DELETE) does not block this; retry briefly on sharing violations
    // from foreign tools.
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (MoveFileExW(f.c_str(), t.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
        Sleep(1);
    }
    return false;
}

bool ReadWholeFile(const std::string& path, std::vector<uint8_t>& out, size_t limit) noexcept {
    HANDLE h = CreateFileW(Wide(path).c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER s;
    bool ok = GetFileSizeEx(h, &s) && s.QuadPart >= 0 && static_cast<uint64_t>(s.QuadPart) <= limit;
    if (ok) {
        out.resize(static_cast<size_t>(s.QuadPart));
        size_t done = 0;
        while (ok && done < out.size()) {
            DWORD got = 0;
            const size_t left = out.size() - done;
            ok = ReadFile(h, out.data() + done, left > 0x40000000u ? 0x40000000u : static_cast<DWORD>(left), &got,
                          nullptr) &&
                 got > 0;
            done += got;
        }
    }
    CloseHandle(h);
    return ok;
}

bool WriteWholeFile(const std::string& path, const void* data, size_t size) noexcept {
    HANDLE h = CreateFileW(Wide(path).c_str(), GENERIC_WRITE, kShareAll, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    bool ok = true;
    while (ok && size > 0) {
        DWORD put = 0;
        ok = WriteFile(h, p, size > 0x40000000u ? 0x40000000u : static_cast<DWORD>(size), &put, nullptr) && put > 0;
        p += put;
        size -= put;
    }
    CloseHandle(h);
    return ok;
}

void RemoveFile(const std::string& path) noexcept { DeleteFileW(Wide(path).c_str()); }

ModuleIdentity CurrentModuleIdentity() noexcept {
    ModuleIdentity id;
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(reinterpret_cast<uintptr_t>(&PoyoRtLookup)), &module))
        return id;
    wchar_t path[32768];
    const DWORD n = GetModuleFileNameW(module, path, 32768);
    if (n == 0 || n >= 32768) return id;
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(path, GetFileExInfoStandard, &a)) return id;
    id.ok = true;
    id.size = (uint64_t{a.nFileSizeHigh} << 32) | a.nFileSizeLow;
    id.mtime = (uint64_t{a.ftLastWriteTime.dwHighDateTime} << 32) | a.ftLastWriteTime.dwLowDateTime;
    return id;
}

#else  // POSIX

std::unique_ptr<File> File::Open(const std::string& path) noexcept {
    int fd;
    do {
        fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return nullptr;
    std::unique_ptr<File> f(new File());
    f->fd_ = fd;
    return f;
}

File::~File() {
    if (fd_ >= 0) ::close(fd_);
}

bool File::ReadAt(uint64_t offset, void* dst, size_t size) const noexcept {
    uint8_t* p = static_cast<uint8_t*>(dst);
    while (size > 0) {
        const ssize_t got = ::pread(fd_, p, size, static_cast<off_t>(offset));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return false;
        p += got;
        offset += static_cast<uint64_t>(got);
        size -= static_cast<size_t>(got);
    }
    return true;
}

bool File::WriteAt(uint64_t offset, const void* src, size_t size) noexcept {
    const uint8_t* p = static_cast<const uint8_t*>(src);
    while (size > 0) {
        const ssize_t put = ::pwrite(fd_, p, size, static_cast<off_t>(offset));
        if (put < 0 && errno == EINTR) continue;
        if (put <= 0) return false;
        p += put;
        offset += static_cast<uint64_t>(put);
        size -= static_cast<size_t>(put);
    }
    return true;
}

int64_t File::Size() const noexcept {
    struct stat st;
    if (::fstat(fd_, &st) != 0) return -1;
    return static_cast<int64_t>(st.st_size);
}

bool File::Truncate(uint64_t size) noexcept {
    int r;
    do {
        r = ::ftruncate(fd_, static_cast<off_t>(size));
    } while (r != 0 && errno == EINTR);
    return r == 0;
}

bool File::Lock(bool exclusive) noexcept {
    int r;
    do {
        r = ::flock(fd_, exclusive ? LOCK_EX : LOCK_SH);
    } while (r != 0 && errno == EINTR);
    return r == 0;
}

void File::Unlock() noexcept { ::flock(fd_, LOCK_UN); }

bool MakeDirs(const std::string& path) noexcept {
    if (path.empty()) return false;
    for (size_t i = 1; i <= path.size(); ++i) {
        if (i < path.size() && path[i] != '/') continue;
        const std::string part = path.substr(0, i);
        if (::mkdir(part.c_str(), 0700) != 0 && errno != EEXIST) return false;
    }
    struct stat st;
    return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool ReplaceFileAtomic(const std::string& from, const std::string& to) noexcept {
    return ::rename(from.c_str(), to.c_str()) == 0;
}

bool ReadWholeFile(const std::string& path, std::vector<uint8_t>& out, size_t limit) noexcept {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    struct stat st;
    bool ok = ::fstat(fd, &st) == 0 && st.st_size >= 0 && static_cast<uint64_t>(st.st_size) <= limit;
    if (ok) {
        out.resize(static_cast<size_t>(st.st_size));
        size_t done = 0;
        while (ok && done < out.size()) {
            const ssize_t got = ::read(fd, out.data() + done, out.size() - done);
            if (got < 0 && errno == EINTR) continue;
            ok = got > 0;
            if (ok) done += static_cast<size_t>(got);
        }
    }
    ::close(fd);
    return ok;
}

bool WriteWholeFile(const std::string& path, const void* data, size_t size) noexcept {
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    bool ok = true;
    while (ok && size > 0) {
        const ssize_t put = ::write(fd, p, size);
        if (put < 0 && errno == EINTR) continue;
        ok = put > 0;
        if (ok) {
            p += put;
            size -= static_cast<size_t>(put);
        }
    }
    return ::close(fd) == 0 && ok;
}

void RemoveFile(const std::string& path) noexcept { ::unlink(path.c_str()); }

ModuleIdentity CurrentModuleIdentity() noexcept {
    ModuleIdentity id;
    std::string path;
    Dl_info info{};
    if (::dladdr(reinterpret_cast<void*>(&PoyoRtLookup), &info) != 0 && info.dli_fname && info.dli_fname[0] == '/')
        path = info.dli_fname;
#if defined(__linux__)
    if (path.empty()) {
        char buf[4096];
        const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
        if (n > 0) path.assign(buf, static_cast<size_t>(n));
    }
#elif defined(__APPLE__)
    if (path.empty()) {
        uint32_t sz = 0;
        _NSGetExecutablePath(nullptr, &sz);
        if (sz > 1) {
            std::string raw(sz, '\0');
            if (_NSGetExecutablePath(raw.data(), &sz) == 0) {
                char resolved[4096];
                if (::realpath(raw.c_str(), resolved))
                    path = resolved;
                else
                    path = raw.c_str();
            }
        }
    }
#endif
    if (path.empty()) return id;
    struct stat st;
    if (::stat(path.c_str(), &st) != 0) return id;
    id.ok = true;
    id.size = static_cast<uint64_t>(st.st_size);
#if defined(__APPLE__)
    id.mtime = static_cast<uint64_t>(st.st_mtimespec.tv_sec) * 1000000000ull +
               static_cast<uint64_t>(st.st_mtimespec.tv_nsec);
#else
    id.mtime = static_cast<uint64_t>(st.st_mtim.tv_sec) * 1000000000ull + static_cast<uint64_t>(st.st_mtim.tv_nsec);
#endif
    return id;
}

#endif

}  // namespace poyo::rt::io
