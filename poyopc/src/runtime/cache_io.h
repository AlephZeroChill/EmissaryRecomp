// PoyoPC runtime: the few file-system operations the disk cache needs, on POSIX and Windows. Paths are UTF-8.
//   - positional reads / writes (several threads may read one File at once);
//   - advisory whole-file locks that exclude other processes AND other File objects of this process (flock on an
//     open file description; LockFileEx on a handle), shared or exclusive, blocking;
//   - atomic replacement of a file by another (rename / MoveFileExW(REPLACE_EXISTING)); files are opened with full
//     sharing on Windows so a reader never blocks a replacement for long.
// Everything is noexcept and reports failure by return value.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace poyopc::rt::io {

class File {
public:
    // Read-write, created when missing.
    static std::unique_ptr<File> Open(const std::string& path) noexcept;
    ~File();
    File(const File&) = delete;
    File& operator=(const File&) = delete;

    bool ReadAt(uint64_t offset, void* dst, size_t size) const noexcept;  // all `size` bytes or false
    bool WriteAt(uint64_t offset, const void* src, size_t size) noexcept;
    int64_t Size() const noexcept;  // -1 on error
    bool Truncate(uint64_t size) noexcept;
    bool Lock(bool exclusive) noexcept;  // blocks until granted
    void Unlock() noexcept;

private:
    File() noexcept = default;
#if defined(_WIN32)
    void* handle_ = nullptr;
#else
    int fd_ = -1;
#endif
};

bool MakeDirs(const std::string& path) noexcept;
// Atomically makes `to` refer to the contents of `from` (which disappears). False when the OS refuses.
bool ReplaceFileAtomic(const std::string& from, const std::string& to) noexcept;
bool ReadWholeFile(const std::string& path, std::vector<uint8_t>& out, size_t limit) noexcept;
bool WriteWholeFile(const std::string& path, const void* data, size_t size) noexcept;
void RemoveFile(const std::string& path) noexcept;
std::string JoinPath(const std::string& dir, const std::string& name);

// Identity of the binary module (executable or shared library) holding the engine's code: its size and last
// modification time. Rebuilding the engine changes it, which retires every cache directory written by other builds.
struct ModuleIdentity {
    bool ok = false;
    uint64_t size = 0;
    uint64_t mtime = 0;  // nanoseconds (POSIX) / FILETIME (Windows): only compared, never interpreted
};
ModuleIdentity CurrentModuleIdentity() noexcept;

}  // namespace poyopc::rt::io
