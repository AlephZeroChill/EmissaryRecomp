#pragma once

// Reading a Wii disc image's game partition without extracting it.
//
// PartitionData is the game (DATA) partition's decrypted data address space, the space boot.bin, the FST and the
// files' offsets are expressed in. Raw-disc containers (ISO, CISO, WBFS, GCZ) are decrypted cluster by cluster; WIA
// and RVZ store the partition already decrypted, so their data is read straight out of the groups.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace DiscImage {

enum class Format { Iso, Ciso, Wbfs, Gcz, Wia, Rvz };
const char* FormatName(Format format);

enum class OpenError {
    None,
    Io,           // the file can't be opened or read
    NotADisc,     // not a Wii disc image this reader knows
    Unsupported,  // a known format with a feature this build can't read (bzip2/LZMA, another common key...)
    Damaged,      // the image's structures are inconsistent
};
const char* OpenErrorName(OpenError error);

// A file, or the parts of a split WBFS taken as one, read at 64-bit offsets.
class HostFile {
public:
    HostFile() = default;
    ~HostFile();
    HostFile(const HostFile&) = delete;
    HostFile& operator=(const HostFile&) = delete;

    bool Open(const std::vector<std::filesystem::path>& parts);
    uint64_t Size() const { return m_size; }
    bool ReadAt(uint64_t offset, size_t length, void* dst) const;

private:
    struct Part {
        intptr_t handle = -1;
        uint64_t base = 0;
        uint64_t size = 0;
    };
    std::vector<Part> m_parts;
    uint64_t m_size = 0;
};

class PartitionData {
public:
    virtual ~PartitionData() = default;
    // Exactly `length` bytes at `offset` or false. Not thread-safe: open one instance per thread.
    virtual bool Read(uint64_t offset, size_t length, uint8_t* dst) = 0;
    virtual uint64_t Size() const = 0;
    // These bytes are likely to be read next: a reader that decodes may start on them in the background.
    virtual void ReadAhead(uint64_t offset, uint64_t length) { (void)offset, (void)length; }
    // Whether decoding may use worker threads (on by default; a background reader keeps it on its own thread).
    virtual void AllowWorkers(bool allow) { (void)allow; }
};

struct OpenResult {
    std::unique_ptr<PartitionData> data;
    Format format = Format::Iso;
    OpenError error = OpenError::None;
    std::string message;
};

OpenResult Open(const std::filesystem::path& path);

}  // namespace DiscImage
