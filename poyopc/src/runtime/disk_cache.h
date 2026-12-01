// PoyoPC runtime: the local disk cache of compiled regions.
//
// Layout: <root>/<directory>/ where <directory> names the host (x64 / a64, OS) and a 64-bit fingerprint of
// everything compiled code depends on besides the guest words (runtime.cpp, CacheFingerprint). Inside:
//   pack   append-only records. A 32-byte header {"PYPCPAK1", fingerprint, 0...}, then frames
//          {u32 'PYRC', u32 bodySize, u64 Hash64(body, seed = fingerprint)} + body (portable.h) + zero padding to 8.
//   index  {"PYPCIDX1", fingerprint, packEnd, u32 count, u32 0, u64 checksum} + count x {u32 entryPc, u32 bodySize,
//          u64 requestHash, u64 frameOffset}: every valid frame in [32, packEnd). Rewritten whole (index.tmp, then an
//          atomic rename) after every append; an optimization only: frames past packEnd are found by scanning.
//   lock   advisory lock: exclusive while appending + rewriting the index, shared while loading.
// Crash safety without fsync: a frame is trusted only when its checksum matches, a scan stops at the first bad frame,
// and the next writer (under the exclusive lock) truncates the pack to its last good frame before appending. Valid
// frames are immutable, so readers pread them without the lock. Several processes (and several engines of one process)
// may share a directory; each one's in-memory index grows with what its writer sees on disk.
// Crash/corruption safety: the runtime compares a record's guest words with guest memory before use and rejects
// damaged frames. Trust boundary: records store native host machine code protected by a non-cryptographic checksum,
// so the cache directory itself is a trusted native-code execution boundary (created 0700/0600 with O_NOFOLLOW).
#pragma once

#include "runtime/cache_io.h"

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace poyopc::rt {

class DiskCache {
public:
    struct Entry {
        uint64_t requestHash = 0;
        uint64_t offset = 0;  // of the frame
        uint32_t size = 0;    // of the body
    };
    struct Stats {
        uint64_t entries = 0;        // records the in-memory index knows
        uint64_t appended = 0;       // records this object wrote
        uint64_t duplicates = 0;     // Put records already on disk (skipped)
        uint64_t writeFailures = 0;  // batches that could not be written
        uint64_t badFrames = 0;      // frames that failed validation (scan or read)
        uint64_t truncations = 0;    // corrupt / partial tails cut off
    };

    static constexpr uint32_t kMaxBody = 80u << 20;

    // Opens (creating) <root>/<directory>. Null + *error when the directory or its files cannot be created.
    static std::unique_ptr<DiskCache> Open(const std::string& root, const std::string& directory,
                                           uint64_t fingerprint, std::string* error) noexcept;
    ~DiskCache();  // writes what was Put, then stops the writer
    DiskCache(const DiskCache&) = delete;
    DiskCache& operator=(const DiskCache&) = delete;

    bool HasPc(uint32_t pc) const noexcept;
    void Candidates(uint32_t pc, std::vector<Entry>& out) const;
    // Reads and validates (frame header, checksum) one record body.
    bool ReadBody(const Entry& e, std::vector<uint8_t>& body);  // forgets entries that fail
    // Queues a record body for the background writer (records with a known (pc, requestHash) are dropped).
    void Put(uint32_t pc, uint64_t requestHash, std::vector<uint8_t>&& body);
    // Blocks until every queued record is written (or failed).
    void Flush();
    // Picks up records other processes appended since this object last looked (shared lock, tail scan).
    void Refresh();

    Stats stats() const;
    const std::string& path() const noexcept { return dir_; }
    uint64_t fingerprint() const noexcept { return fingerprint_; }

private:
    struct Pending {
        uint32_t pc;
        uint64_t requestHash;
        std::vector<uint8_t> body;
    };
    DiskCache() noexcept = default;

    // ---- file side (callers hold the file lock)
    void LoadIndexFile(std::vector<std::pair<uint32_t, Entry>>& out, uint64_t* packEnd, int64_t packSize) const;
    // Scans frames in [from, size); returns the end of the last valid one, appending their keys.
    uint64_t Scan(uint64_t from, uint64_t size, std::vector<std::pair<uint32_t, Entry>>& out);
    bool HeaderValid(int64_t size) const;
    void WriteIndex();
    bool WriteBatch(std::vector<Pending>& batch, bool writeIndex, bool forceIndex);
    void WriterLoop();
    void AddLocked(uint32_t pc, const Entry& e);
    bool KnownLocked(uint32_t pc, uint64_t requestHash) const;

    std::string dir_;
    uint64_t fingerprint_ = 0;
    std::unique_ptr<io::File> lock_;
    std::unique_ptr<io::File> pack_;

    std::mutex fileMu_;      // serializes this object's holders of the file lock (flock does not exclude threads
                             // sharing one open file); taken before the file lock, which is taken before mu_
    mutable std::mutex mu_;  // map_, knownEnd_, queue_, stats_, writer state
    std::condition_variable wake_, idle_;
    std::unordered_map<uint32_t, std::vector<Entry>> map_;
    uint64_t entries_ = 0;
    uint64_t knownEnd_ = 0;  // every valid frame below this is in map_
    std::vector<Pending> queue_;
    std::unordered_map<uint32_t, std::vector<uint64_t>> queued_;
    bool writing_ = false;
    bool indexDirty_ = false;
    bool flushReq_ = false;
    bool stop_ = false;
    std::thread writer_;
    mutable Stats stats_;
#if defined(_WIN32)
    mutable std::mutex ioMu_;  // positional I/O on one synchronous handle
#endif
};

}  // namespace poyopc::rt
