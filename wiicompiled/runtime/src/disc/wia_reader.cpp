// SPDX-License-Identifier: GPL-2.0-or-later
// WIA and RVZ, read as Dolphin's WIARVZFileReader reads them (Source/Core/DiscIO/WIABlob.cpp, WIACompression.cpp,
// LaggedFibonacciGenerator.cpp; format description in docs/WiaAndRvz.md), reduced to what serving the game
// partition's decrypted data needs: the partition is stored decrypted and without hashes, so it is read straight out
// of the groups, and hash exceptions are skipped rather than applied.

#include "disc_internal.h"

#include <cryptopp/sha.h>

#if defined(DISC_HAVE_ZSTD)
#include <zstd.h>
#endif

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <list>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace DiscImage::Detail {
namespace {

enum Compression : uint32_t { kNone = 0, kPurge = 1, kBzip2 = 2, kLzma = 3, kLzma2 = 4, kZstd = 5 };

constexpr size_t kHeader1Size = 0x48;
constexpr size_t kHeader2MinSize = 0xDC - 7;
constexpr size_t kExceptionSize = 2 + 20;

struct GroupEntry {
    uint64_t fileOffset = 0;
    uint32_t size = 0;
    bool compressed = true;
    uint32_t packedSize = 0;
};

struct DataRange {
    uint64_t offset = 0;  // in the space this range belongs to (disc bytes, or partition data bytes)
    uint64_t size = 0;
    uint32_t groupIndex = 0;
    uint32_t groups = 0;
};

// The padding generator of GameCube and Wii discs (f = xor, j = 32, k = 521), output-ready: each word is kept as the
// four bytes it produces, so Forward's xors work on them unchanged.
class LaggedFibonacci {
public:
    static constexpr size_t kSeedWords = 17;
    static constexpr size_t kK = 521;
    static constexpr size_t kJ = 32;

    void SetSeed(const uint8_t* seed) {
        std::array<uint32_t, kK> x{};
        for (size_t i = 0; i < kSeedWords; ++i) {
            x[i] = ReadBe32(seed + i * 4);
        }
        for (size_t i = kSeedWords; i < kK; ++i) {
            x[i] = (x[i - 17] << 23) ^ (x[i - 16] >> 9) ^ x[i - 1];
        }
        for (size_t i = 0; i < kK; ++i) {
            const uint32_t v = (x[i] & 0xFF00FFFFu) | ((x[i] >> 2) & 0x00FF0000u);
            uint8_t* b = reinterpret_cast<uint8_t*>(&m_words[i]);
            b[0] = static_cast<uint8_t>(v >> 24);
            b[1] = static_cast<uint8_t>(v >> 16);
            b[2] = static_cast<uint8_t>(v >> 8);
            b[3] = static_cast<uint8_t>(v);
        }
        for (int i = 0; i < 4; ++i) {
            Forward();
        }
        m_position = 0;
    }

    void Skip(size_t count) {
        m_position += count;
        while (m_position >= kK * 4) {
            Forward();
            m_position -= kK * 4;
        }
    }

    void Generate(size_t count, uint8_t* out) {
        while (count > 0) {
            const size_t n = std::min(count, kK * 4 - m_position);
            std::memcpy(out, reinterpret_cast<const uint8_t*>(m_words.data()) + m_position, n);
            m_position += n;
            out += n;
            count -= n;
            if (m_position == kK * 4) {
                Forward();
                m_position = 0;
            }
        }
    }

private:
    void Forward() {
        for (size_t i = 0; i < kJ; ++i) {
            m_words[i] ^= m_words[i + kK - kJ];
        }
        for (size_t i = kJ; i < kK; ++i) {
            m_words[i] ^= m_words[i - kJ];
        }
    }

    std::array<uint32_t, kK> m_words{};
    size_t m_position = 0;
};

bool Sha1Equals(const uint8_t* data, size_t size, const uint8_t* expected) {
    uint8_t digest[CryptoPP::SHA1::DIGESTSIZE];
    CryptoPP::SHA1().CalculateDigest(digest, data, size);
    return std::memcmp(digest, expected, sizeof(digest)) == 0;
}

class WiaPartition final : public PartitionData {
public:
    WiaPartition(std::unique_ptr<HostFile> file, bool rvz, uint32_t compression, uint32_t chunkSize,
                 std::vector<GroupEntry> groups)
        : m_file(std::move(file)), m_rvz(rvz), m_compression(compression), m_chunkSize(chunkSize),
          m_groups(std::move(groups)), m_maxSlots(std::max<size_t>(4, kSlotBudget / chunkSize)) {}

    std::vector<DataRange> raw;           // disc bytes outside partitions
    std::array<DataRange, 2> partition;   // the game partition's two data ranges, in partition data bytes
    uint64_t partitionSize = 0;

    ~WiaPartition() override {
        {
            std::lock_guard lock(m_mutex);
            m_stop = true;
        }
        m_jobsChanged.notify_all();
        for (std::thread& worker : m_workers) {
            worker.join();
        }
    }

    uint64_t Size() const override { return partitionSize; }

    // A read spanning several groups decodes the first itself and has workers decode the others meanwhile.
    bool Read(uint64_t offset, size_t length, uint8_t* dst) override {
        if (offset > partitionSize || length > partitionSize - offset) {
            return false;
        }
        m_refs.clear();
        if (!ForEachPartitionGroup(offset, length, [&](const GroupRef& ref) { m_refs.push_back(ref); })) {
            return false;
        }
        for (size_t i = m_refs.size(); i-- > 1;) {
            Enqueue(m_refs[i], true);
        }
        for (const GroupRef& ref : m_refs) {
            if (!ReadGroup(ref, dst)) {
                return false;
            }
            dst += ref.length;
        }
        return true;
    }

    void AllowWorkers(bool allow) override { m_allowWorkers = allow; }

    void ReadAhead(uint64_t offset, uint64_t length) override {
        if (!m_allowWorkers || offset >= partitionSize) {
            return;
        }
        length = std::min(length, partitionSize - offset);
        ForEachPartitionGroup(offset, length, [&](const GroupRef& ref) { Enqueue(ref, false); });
    }

    // Disc bytes from the raw (non-partition) ranges; only headers are read this way.
    bool ReadRaw(uint64_t offset, size_t length, uint8_t* dst) {
        for (const DataRange& range : raw) {
            if (length == 0) {
                break;
            }
            if (offset < (range.offset - range.offset % kClusterSize) || offset >= range.offset + range.size) {
                continue;
            }
            if (!ReadFromGroups(offset, length, dst, m_chunkSize, kClusterSize, range, 0)) {
                return false;
            }
        }
        return length == 0;
    }

    void SetGroups(std::vector<GroupEntry> groups) { m_groups = std::move(groups); }

    // The raw data and group tables: compressed like the groups, without exception lists or packing.
    bool DecodeTable(uint64_t offset, uint32_t compressedSize, size_t size, std::vector<uint8_t>& out) {
        if (size == 0) {
            out.clear();
            return true;
        }
        Chunk c;
        Reset(c, ~0u, GroupEntry{offset, compressedSize, true, 0}, size, 0, 0);
        out.resize(size);
        return ReadChunk(c, 0, size, out.data());
    }

    bool Supported(std::string& error) const {
        switch (m_compression) {
        case kNone:
            return true;
        case kPurge:
            if (!m_rvz) {
                return true;
            }
            break;
        case kZstd:
#if defined(DISC_HAVE_ZSTD)
            if (m_rvz) {
                return true;
            }
            break;
#else
            if (m_rvz) {
                error = "unsupported compression: zstd (this build has no zstd)";
                return false;
            }
            break;
#endif
        case kBzip2:
            error = "unsupported compression: bzip2 (convert the image to RVZ with zstd, or to ISO)";
            return false;
        case kLzma:
        case kLzma2:
            error = "unsupported compression: LZMA (convert the image to RVZ with zstd, or to ISO)";
            return false;
        default:
            break;
        }
        error = "unsupported compression method " + std::to_string(m_compression);
        return false;
    }

private:
#if defined(DISC_HAVE_ZSTD)
    struct ZstdFree {
        void operator()(ZSTD_DCtx* context) const { ZSTD_freeDCtx(context); }
    };
#endif

    // One group being decoded. As in Dolphin, decoding goes only as far as reads have asked, and the state is kept
    // for the next read: a file read piece by piece (music streams 16 KiB at a time) decodes each byte once.
    struct Chunk {
        uint32_t group = ~0u;
        GroupEntry entry;
        uint32_t compression = kNone;
        size_t dataSize = 0;
        uint64_t dataOffset = 0;  // where the group starts in its data range (RVZ junk is phased by it)
        uint32_t lists = 0;       // exception lists before the payload
        bool listsParsed = false;
        size_t skip = 0;          // their size, in `in` (NONE, PURGE) or `dec` (zstd)
        std::vector<uint8_t> in;  // the group as stored, read as far as needed
        size_t inHave = 0;
        std::vector<uint8_t> dec;  // decompressed (zstd, PURGE)
        size_t decHave = 0;
        size_t zstdIn = 0;
        bool decDone = false;
        std::vector<uint8_t> out;  // unpacked (RVZ packing)
        size_t outHave = 0;
        size_t packedPos = 0;
        size_t runLeft = 0;
        bool junk = false;
        LaggedFibonacci lfg;
#if defined(DISC_HAVE_ZSTD)
        std::unique_ptr<ZSTD_DCtx, ZstdFree> zstd;
#endif
    };

    // A group a read touches: its data size, where it starts in its range, and the part wanted.
    struct GroupRef {
        uint32_t group = 0;
        size_t size = 0;
        uint32_t lists = 0;
        uint64_t dataOffset = 0;
        size_t within = 0;
        size_t length = 0;
    };

    // A group a worker decodes, front to back; bytes below `have` are final.
    struct Slot {
        std::vector<uint8_t> bytes;
        size_t have = 0;
        bool done = false;
    };

    template <typename Visit>
    bool ForEachPartitionGroup(uint64_t offset, uint64_t length, Visit&& visit) const {
        const uint64_t chunk = uint64_t{m_chunkSize} * kClusterDataSize / kClusterSize;
        const uint32_t lists = std::max<uint32_t>(1, static_cast<uint32_t>(chunk / kGroupDataSize));
        for (const DataRange& range : partition) {
            if (length == 0) {
                break;
            }
            if (range.size == 0 || range.offset + range.size <= offset) {
                continue;
            }
            if (offset < range.offset) {
                return false;
            }
            for (uint64_t i = (offset - range.offset) / chunk; i < range.groups && length > 0; ++i) {
                const uint64_t group = uint64_t{range.groupIndex} + i;
                const uint64_t groupOffset = i * chunk;
                const uint64_t groupSize = std::min(chunk, range.size - groupOffset);
                const uint64_t within = offset - range.offset - groupOffset;
                if (group >= m_groups.size() || within >= groupSize) {
                    return false;
                }
                const uint64_t n = std::min(groupSize - within, length);
                visit(GroupRef{static_cast<uint32_t>(group), static_cast<size_t>(groupSize), lists, groupOffset,
                               static_cast<size_t>(within), static_cast<size_t>(n)});
                offset += n;
                length -= n;
            }
        }
        return length == 0;
    }

    bool ReadGroup(const GroupRef& ref, uint8_t* dst) {
        const GroupEntry& entry = m_groups[ref.group];
        if (entry.size == 0) {
            std::memset(dst, 0, ref.length);
            return true;
        }
        if (std::shared_ptr<Slot> slot = FindSlot(ref.group)) {
            const size_t end = ref.within + ref.length;
            std::unique_lock lock(m_mutex);
            m_slotDone.wait(lock, [&] { return slot->have >= end || slot->done; });
            if (slot->have >= end) {
                const uint8_t* bytes = slot->bytes.data();
                lock.unlock();
                std::memcpy(dst, bytes + ref.within, ref.length);
                return true;
            }
        }
        Chunk& chunk = GetChunk(ref.group, ref.size, ref.lists, ref.dataOffset);
        if (!ReadChunk(chunk, ref.within, ref.length, dst)) {
            chunk.group = ~0u;
            return false;
        }
        return true;
    }

    std::shared_ptr<Slot> FindSlot(uint32_t group) {
        std::lock_guard lock(m_mutex);
        const auto it = m_slots.find(group);
        return it != m_slots.end() ? it->second : nullptr;
    }

    // Has a worker decode the group, unless it is stored as is (read in place), already decoded or being decoded.
    // A group a read is waiting for goes before those only read ahead.
    void Enqueue(const GroupRef& ref, bool urgent) {
        const GroupEntry& entry = m_groups[ref.group];
        if (!m_allowWorkers || entry.size == 0 || (!entry.compressed && entry.packedSize == 0) ||
            (m_compression == kNone && entry.packedSize == 0)) {
            return;
        }
        for (const Chunk& chunk : m_cache) {
            if (chunk.group == ref.group) {
                return;
            }
        }
        {
            std::lock_guard lock(m_mutex);
            if (m_slots.count(ref.group) != 0) {
                if (urgent) {
                    const auto queued = std::find_if(m_jobs.begin(), m_jobs.end(),
                                                     [&](const GroupRef& job) { return job.group == ref.group; });
                    if (queued != m_jobs.end()) {
                        const GroupRef job = *queued;
                        m_jobs.erase(queued);
                        m_jobs.push_front(job);
                    }
                }
                return;
            }
            if (m_workers.empty()) {
                const unsigned threads = std::clamp(std::thread::hardware_concurrency() / 2, 1u, kMaxWorkers);
                for (unsigned i = 0; i < threads; ++i) {
                    m_workers.emplace_back([this] { WorkerLoop(); });
                }
            }
            m_slots.emplace(ref.group, std::make_shared<Slot>());
            m_slotOrder.push_back(ref.group);
            if (urgent) {
                m_jobs.push_front(ref);
            } else {
                m_jobs.push_back(ref);
            }
            // Forget the oldest finished groups beyond the budget.
            while (m_slotOrder.size() > m_maxSlots) {
                const auto it = m_slots.find(m_slotOrder.front());
                if (it != m_slots.end() && !it->second->done) {
                    break;
                }
                if (it != m_slots.end()) {
                    m_slots.erase(it);
                }
                m_slotOrder.pop_front();
            }
        }
        m_jobsChanged.notify_one();
    }

    void WorkerLoop() {
        Chunk scratch;
        for (;;) {
            GroupRef job;
            std::shared_ptr<Slot> slot;
            {
                std::unique_lock lock(m_mutex);
                m_jobsChanged.wait(lock, [&] { return m_stop || !m_jobs.empty(); });
                if (m_stop) {
                    return;
                }
                job = m_jobs.front();
                m_jobs.pop_front();
                const auto it = m_slots.find(job.group);
                if (it == m_slots.end()) {
                    continue;
                }
                slot = it->second;
            }
            std::vector<uint8_t> bytes(job.size);
            uint8_t* const out = bytes.data();
            {
                std::lock_guard lock(m_mutex);
                slot->bytes = std::move(bytes);
                slot->done = job.size == 0;
            }
            Reset(scratch, job.group, m_groups[job.group], job.size, job.lists, job.dataOffset);
            bool ok = true;
            for (size_t at = 0; ok && at < job.size; at += kWorkerPiece) {
                const size_t n = std::min(kWorkerPiece, job.size - at);
                ok = ReadChunk(scratch, at, n, out + at);
                {
                    std::lock_guard lock(m_mutex);
                    if (ok) {
                        slot->have = at + n;
                    }
                    slot->done = !ok || at + n == job.size;
                }
                m_slotDone.notify_all();
            }
        }
    }

    void Reset(Chunk& c, uint32_t group, const GroupEntry& entry, size_t dataSize, uint32_t lists,
               uint64_t dataOffset) const {
        c.group = group;
        c.entry = entry;
        c.compression = entry.compressed ? m_compression : kNone;
        c.dataSize = dataSize;
        c.dataOffset = dataOffset;
        c.lists = lists;
        c.listsParsed = false;
        c.skip = 0;
        c.in.resize(entry.size);
        c.inHave = 0;
        c.decHave = 0;
        c.zstdIn = 0;
        c.decDone = false;
        c.outHave = 0;
        c.packedPos = 0;
        c.runLeft = 0;
        c.junk = false;
#if defined(DISC_HAVE_ZSTD)
        if (c.zstd) {
            ZSTD_DCtx_reset(c.zstd.get(), ZSTD_reset_session_only);
        }
#endif
    }

    bool ReadFromGroups(uint64_t& offset, size_t& length, uint8_t*& dst, uint64_t chunkSize, uint64_t sectorSize,
                        const DataRange& range, uint32_t exceptionLists) {
        uint64_t dataOffset = range.offset;
        uint64_t dataSize = range.size;
        if (dataSize == 0 || dataOffset + dataSize <= offset) {
            return true;
        }
        const uint64_t skipped = dataOffset % sectorSize;
        dataOffset -= skipped;
        dataSize += skipped;
        if (offset < dataOffset) {
            return false;
        }
        for (uint64_t i = (offset - dataOffset) / chunkSize; i < range.groups && length > 0; ++i) {
            const uint64_t groupIndex = uint64_t{range.groupIndex} + i;
            if (groupIndex >= m_groups.size()) {
                return false;
            }
            const uint64_t groupOffsetInData = i * chunkSize;
            const uint64_t groupSize = std::min(chunkSize, dataSize - groupOffsetInData);
            const uint64_t within = offset - dataOffset - groupOffsetInData;
            if (within >= groupSize) {
                return false;
            }
            const size_t n = static_cast<size_t>(std::min<uint64_t>(groupSize - within, length));
            const GroupEntry& group = m_groups[groupIndex];
            if (group.size == 0) {
                std::memset(dst, 0, n);
            } else {
                Chunk& chunk = GetChunk(static_cast<uint32_t>(groupIndex), static_cast<size_t>(groupSize),
                                        exceptionLists, groupOffsetInData);
                if (!ReadChunk(chunk, static_cast<size_t>(within), n, dst)) {
                    chunk.group = ~0u;
                    return false;
                }
            }
            offset += n;
            length -= n;
            dst += n;
        }
        return true;
    }

    Chunk& GetChunk(uint32_t groupIndex, size_t dataSize, uint32_t exceptionLists, uint64_t dataOffset) {
        for (auto it = m_cache.begin(); it != m_cache.end(); ++it) {
            if (it->group == groupIndex) {
                m_cache.splice(m_cache.begin(), m_cache, it);
                return m_cache.front();
            }
        }
        if (m_cache.size() < kCacheChunks) {
            m_cache.emplace_front();
        } else {
            m_cache.splice(m_cache.begin(), m_cache, std::prev(m_cache.end()));
        }
        Reset(m_cache.front(), groupIndex, m_groups[groupIndex], dataSize, exceptionLists, dataOffset);
        return m_cache.front();
    }

    bool ReadChunk(Chunk& c, size_t within, size_t length, uint8_t* dst) {
        if (within > c.dataSize || length > c.dataSize - within) {
            return false;
        }
        if (c.compression == kNone && c.entry.packedSize == 0) {
            // Stored as is: read just the bytes asked for.
            if (!c.listsParsed && !ParseStoredLists(c)) {
                return false;
            }
            if (c.skip + within + length > c.entry.size) {
                return false;
            }
            return m_file->ReadAt(c.entry.fileOffset + c.skip + within, length, dst);
        }
        const uint8_t* data = nullptr;
        if (!Data(c, within + length, data)) {
            return false;
        }
        std::memcpy(dst, data + within, length);
        return true;
    }

    // The stored group up to `want` bytes (at least 64 KiB more at a time).
    bool FetchInput(Chunk& c, size_t want) {
        want = std::min(want, c.in.size());
        if (c.inHave >= want) {
            return true;
        }
        const size_t target = std::min(c.in.size(), std::max(want, c.inHave + kInputStep));
        if (!m_file->ReadAt(c.entry.fileOffset + c.inHave, target - c.inHave, c.in.data() + c.inHave)) {
            return false;
        }
        c.inHave = target;
        return true;
    }

    // NONE and PURGE store the exception lists uncompressed, padded to 4 bytes after the last.
    bool ParseStoredLists(Chunk& c) {
        size_t pos = 0;
        for (uint32_t i = 0; i < c.lists; ++i) {
            if (!FetchInput(c, pos + 2) || c.inHave < pos + 2) {
                return false;
            }
            pos += 2 + size_t{ReadBe16(&c.in[pos])} * kExceptionSize;
        }
        if (c.lists > 0) {
            pos = (pos + 3) & ~size_t{3};
        }
        c.skip = pos;
        c.listsParsed = true;
        return true;
    }

    // The payload (the data, or RVZ's packed stream) up to `n` bytes; `base` points at its start.
    bool Payload(Chunk& c, size_t n, const uint8_t*& base) {
        switch (c.compression) {
        case kNone:
            if ((!c.listsParsed && !ParseStoredLists(c)) || !FetchInput(c, c.skip + n) || c.inHave < c.skip + n) {
                return false;
            }
            base = c.in.data() + c.skip;
            return true;
        case kPurge:
            if ((!c.decDone && !Unpurge(c)) || c.decHave < n) {
                return false;
            }
            base = c.dec.data();
            return true;
#if defined(DISC_HAVE_ZSTD)
        case kZstd:
            if (!c.listsParsed) {
                size_t pos = 0;
                for (uint32_t i = 0; i < c.lists; ++i) {
                    if (!Decompress(c, pos + 2)) {
                        return false;
                    }
                    pos += 2 + size_t{ReadBe16(&c.dec[pos])} * kExceptionSize;
                }
                c.skip = pos;
                c.listsParsed = true;
            }
            if (!Decompress(c, c.skip + n)) {
                return false;
            }
            base = c.dec.data() + c.skip;
            return true;
#endif
        default:
            return false;
        }
    }

    // The group's data up to `end` bytes.
    bool Data(Chunk& c, size_t end, const uint8_t*& data) {
        if (c.entry.packedSize == 0) {
            return Payload(c, end, data);
        }
        if (c.out.size() < c.dataSize) {
            c.out.resize(c.dataSize);
        }
        const uint8_t* payload = nullptr;
        while (c.outHave < end) {
            if (c.runLeft == 0) {
                if (!Payload(c, c.packedPos + 4, payload)) {
                    return false;
                }
                const uint32_t word = ReadBe32(payload + c.packedPos);
                c.packedPos += 4;
                c.runLeft = word & 0x7FFFFFFFu;
                c.junk = (word & 0x80000000u) != 0;
                if (c.runLeft > c.dataSize - c.outHave) {
                    return false;
                }
                if (c.junk) {
                    if (!Payload(c, c.packedPos + LaggedFibonacci::kSeedWords * 4, payload)) {
                        return false;
                    }
                    c.lfg.SetSeed(payload + c.packedPos);
                    c.packedPos += LaggedFibonacci::kSeedWords * 4;
                    c.lfg.Skip(static_cast<size_t>((c.dataOffset + c.outHave) % kClusterSize));
                }
                continue;
            }
            const size_t n = std::min(c.runLeft, end - c.outHave);
            if (c.junk) {
                c.lfg.Generate(n, c.out.data() + c.outHave);
            } else {
                if (!Payload(c, c.packedPos + n, payload)) {
                    return false;
                }
                std::memcpy(c.out.data() + c.outHave, payload + c.packedPos, n);
                c.packedPos += n;
            }
            c.outHave += n;
            c.runLeft -= n;
        }
        data = c.out.data();
        return true;
    }

    // PURGE (WIA only, rare): the whole group at once. (offset, size, bytes) segments over zeros, then a SHA-1 of
    // the group (not checked).
    bool Unpurge(Chunk& c) {
        if ((!c.listsParsed && !ParseStoredLists(c)) || !FetchInput(c, c.in.size())) {
            return false;
        }
        const size_t outSize = c.entry.packedSize != 0 ? c.entry.packedSize : c.dataSize;
        c.dec.assign(outSize, 0);
        if (c.in.size() < 20 || c.skip > c.in.size() - 20) {
            return false;
        }
        const size_t end = c.in.size() - 20;
        for (size_t pos = c.skip; pos < end;) {
            if (end - pos < 8) {
                return false;
            }
            const uint32_t offset = ReadBe32(&c.in[pos]);
            const uint32_t size = ReadBe32(&c.in[pos + 4]);
            pos += 8;
            if (size > end - pos || offset > outSize || size > outSize - offset) {
                return false;
            }
            std::memcpy(c.dec.data() + offset, &c.in[pos], size);
            pos += size;
        }
        c.decHave = outSize;
        c.decDone = true;
        return true;
    }

#if defined(DISC_HAVE_ZSTD)
    // Decompresses until `target` bytes are out, feeding the stored group in as it is needed.
    bool Decompress(Chunk& c, size_t target) {
        if (!c.zstd) {
            c.zstd.reset(ZSTD_createDCtx());
            if (!c.zstd) {
                return false;
            }
        }
        if (c.dec.size() < std::min(target, c.dataSize)) {
            c.dec.resize(std::max(c.dataSize, size_t{c.entry.packedSize}) + (64u << 10));
        }
        while (c.decHave < target) {
            if (c.decDone) {
                return false;
            }
            if (c.zstdIn == c.inHave) {
                if (c.inHave == c.in.size() || !FetchInput(c, c.inHave + kInputStep)) {
                    return false;
                }
            }
            if (c.decHave == c.dec.size()) {
                c.dec.resize(c.dec.size() * 2);
            }
            ZSTD_inBuffer input{c.in.data(), c.inHave, c.zstdIn};
            ZSTD_outBuffer output{c.dec.data(), c.dec.size(), c.decHave};
            const size_t ret = ZSTD_decompressStream(c.zstd.get(), &output, &input);
            if (ZSTD_isError(ret)) {
                return false;
            }
            c.zstdIn = input.pos;
            c.decHave = output.pos;
            c.decDone = ret == 0;
        }
        return true;
    }
#endif

    static constexpr size_t kCacheChunks = 4;
    static constexpr size_t kInputStep = 64u << 10;
    static constexpr unsigned kMaxWorkers = 4;
    static constexpr size_t kSlotBudget = 32u << 20;
    static constexpr size_t kWorkerPiece = 128u << 10;
    std::unique_ptr<HostFile> m_file;
    bool m_rvz;
    uint32_t m_compression;
    uint32_t m_chunkSize;
    std::vector<GroupEntry> m_groups;
    size_t m_maxSlots;
    std::list<Chunk> m_cache;  // the calling thread's groups, decoded as far as asked
    std::vector<GroupRef> m_refs;
    bool m_allowWorkers = true;
    // Workers, and the groups they decode (shared with the calling thread under m_mutex).
    std::mutex m_mutex;
    std::condition_variable m_jobsChanged;
    std::condition_variable m_slotDone;
    std::deque<GroupRef> m_jobs;
    std::unordered_map<uint32_t, std::shared_ptr<Slot>> m_slots;
    std::deque<uint32_t> m_slotOrder;
    std::vector<std::thread> m_workers;
    bool m_stop = false;
};

}  // namespace

OpenResult OpenWiaRvz(std::unique_ptr<HostFile> file, bool rvz) {
    OpenResult result;
    result.format = rvz ? Format::Rvz : Format::Wia;
    const auto fail = [&](OpenError error, std::string message) {
        result.error = error;
        result.message = std::move(message);
        return std::move(result);
    };
    uint8_t header1[kHeader1Size];
    if (!file->ReadAt(0, sizeof(header1), header1)) {
        return fail(OpenError::Damaged, "the header is truncated");
    }
    const uint32_t version = ReadBe32(header1 + 4);
    const uint32_t versionCompatible = ReadBe32(header1 + 8);
    const uint32_t readCompatible = rvz ? 0x00030000u : 0x00080000u;
    if (0x01000000u < versionCompatible || readCompatible > version) {
        return fail(OpenError::Unsupported, "unsupported format version");
    }
    if (!Sha1Equals(header1, kHeader1Size - 20, header1 + kHeader1Size - 20)) {
        return fail(OpenError::Damaged, "the header is damaged");
    }
    if (ReadBe64(header1 + 0x2C) != file->Size()) {
        return fail(OpenError::Damaged, "the file size is wrong (truncated or damaged)");
    }
    const uint32_t header2Size = ReadBe32(header1 + 0x0C);
    if (header2Size < kHeader2MinSize || header2Size > 0x10000) {
        return fail(OpenError::Damaged, "the header is damaged");
    }
    std::vector<uint8_t> header2(std::max<size_t>(header2Size, 0xDC), 0);
    if (!file->ReadAt(kHeader1Size, header2Size, header2.data()) ||
        !Sha1Equals(header2.data(), header2Size, header1 + 0x10)) {
        return fail(OpenError::Damaged, "the header is damaged");
    }
    const uint8_t* h2 = header2.data();
    const uint32_t compression = ReadBe32(h2 + 0x04);
    const uint32_t chunkSize = ReadBe32(h2 + 0x0C);
    const bool powerOfTwo = (chunkSize & (chunkSize - 1)) == 0;
    if (chunkSize == 0 || ((!rvz || chunkSize < kClusterSize || !powerOfTwo) && chunkSize % (2u << 20) != 0)) {
        return fail(OpenError::Damaged, "unsupported chunk size");
    }
    if (ReadBe32(h2 + 0x00) != 2) {
        return fail(OpenError::NotADisc, "this is not a Wii disc");
    }
    if (ReadBe32(h2 + 0x10 + 0x18) != 0x5D1C9EA3u) {
        return fail(OpenError::NotADisc, "this is not a Wii disc");
    }

    const uint32_t groupCount = ReadBe32(h2 + 0xC4);
    const uint32_t rawCount = ReadBe32(h2 + 0xB4);
    const uint32_t partitionCount = ReadBe32(h2 + 0x90);
    const uint32_t partitionEntrySize = ReadBe32(h2 + 0x94);
    if (groupCount > (1u << 24) || rawCount > (1u << 16) || partitionCount > 64 || partitionEntrySize > 0x1000) {
        return fail(OpenError::Damaged, "the image's tables are damaged");
    }
    HostFile* const host = file.get();
    auto data = std::make_unique<WiaPartition>(std::move(file), rvz, compression, chunkSize, std::vector<GroupEntry>{});
    std::string unsupported;
    if (!data->Supported(unsupported)) {
        return fail(OpenError::Unsupported, unsupported);
    }

    std::vector<uint8_t> partitions(size_t{partitionCount} * partitionEntrySize);
    if (!host->ReadAt(ReadBe64(h2 + 0x98), partitions.size(), partitions.data()) ||
        !Sha1Equals(partitions.data(), partitions.size(), h2 + 0xA0)) {
        return fail(OpenError::Damaged, "the partition table is damaged");
    }
    std::vector<uint8_t> table;
    if (!data->DecodeTable(ReadBe64(h2 + 0xB8), ReadBe32(h2 + 0xC0), size_t{rawCount} * 0x18, table)) {
        return fail(OpenError::Damaged, "the raw data table is damaged");
    }
    for (uint32_t i = 0; i < rawCount; ++i) {
        const uint8_t* e = &table[i * 0x18ull];
        data->raw.push_back({ReadBe64(e), ReadBe64(e + 8), ReadBe32(e + 16), ReadBe32(e + 20)});
    }
    const size_t groupEntrySize = rvz ? 0x0C : 0x08;
    if (!data->DecodeTable(ReadBe64(h2 + 0xC8), ReadBe32(h2 + 0xD0), size_t{groupCount} * groupEntrySize, table)) {
        return fail(OpenError::Damaged, "the group table is damaged");
    }
    std::vector<GroupEntry> groups(groupCount);
    for (uint32_t i = 0; i < groupCount; ++i) {
        const uint8_t* e = &table[i * groupEntrySize];
        GroupEntry& group = groups[i];
        group.fileOffset = uint64_t{ReadBe32(e)} << 2;
        group.size = ReadBe32(e + 4);
        if (rvz) {
            group.compressed = (group.size & 0x80000000u) != 0;
            group.size &= 0x7FFFFFFFu;
            group.packedSize = ReadBe32(e + 8);
        }
    }
    data->SetGroups(std::move(groups));

    // The game partition: the partition table's type 0 entry, matched to a WIA partition by where its data starts.
    const auto entrySector = [&](uint32_t i, int range, int field) {
        if (partitionEntrySize < 16u + 16u * (range + 1)) {
            return 0u;
        }
        return ReadBe32(&partitions[i * size_t{partitionEntrySize} + 16 + range * 16 + field * 4]);
    };
    int64_t chosen = -1;
    uint8_t buffer[8];
    for (int group = 0; group < 4 && chosen < 0; ++group) {
        if (!data->ReadRaw(0x40000 + group * 8, 8, buffer)) {
            break;
        }
        const uint32_t count = ReadBe32(buffer);
        const uint64_t tableOffset = uint64_t{ReadBe32(buffer + 4)} << 2;
        for (uint32_t i = 0; i < count && i < 64 && chosen < 0; ++i) {
            uint8_t info[8];
            if (!data->ReadRaw(tableOffset + i * 8, 8, info) || ReadBe32(info + 4) != 0) {
                continue;
            }
            const uint64_t partitionOffset = uint64_t{ReadBe32(info)} << 2;
            if (!data->ReadRaw(partitionOffset + 0x2B8, 4, buffer)) {
                continue;
            }
            const uint64_t dataStart = partitionOffset + (uint64_t{ReadBe32(buffer)} << 2);
            for (uint32_t p = 0; p < partitionCount; ++p) {
                if (uint64_t{entrySector(p, 0, 0)} * kClusterSize == dataStart) {
                    chosen = p;
                    break;
                }
            }
        }
    }
    if (chosen < 0) {
        // No readable partition table: the largest partition is the game's.
        uint64_t best = 0;
        for (uint32_t p = 0; p < partitionCount; ++p) {
            const uint64_t sectors = uint64_t{entrySector(p, 0, 1)} + entrySector(p, 1, 1);
            if (sectors > best) {
                best = sectors;
                chosen = p;
            }
        }
    }
    if (chosen < 0) {
        return fail(OpenError::Damaged, "the image has no game data partition");
    }
    const uint32_t p = static_cast<uint32_t>(chosen);
    const uint32_t firstSector = entrySector(p, 0, 0);
    for (int range = 0; range < 2; ++range) {
        const uint32_t sector = entrySector(p, range, 0);
        const uint32_t sectors = entrySector(p, range, 1);
        if (sectors != 0 && sector < firstSector) {
            return fail(OpenError::Damaged, "the partition table is damaged");
        }
        data->partition[range] = {uint64_t{sector - firstSector} * kClusterDataSize, uint64_t{sectors} * kClusterDataSize,
                                  entrySector(p, range, 2), entrySector(p, range, 3)};
    }
    const uint32_t secondSectors = entrySector(p, 1, 1);
    const uint64_t totalSectors = secondSectors != 0 ? uint64_t{entrySector(p, 1, 0)} - firstSector + secondSectors
                                                     : entrySector(p, 0, 1);
    data->partitionSize = totalSectors * kClusterDataSize;

    uint8_t boot[0x20];
    if (!data->Read(0, sizeof(boot), boot)) {
        return fail(OpenError::Damaged, "the game partition can't be read");
    }
    if (std::memcmp(boot, h2 + 0x10, 6) != 0 || ReadBe32(boot + 0x18) != 0x5D1C9EA3u) {
        return fail(OpenError::Damaged, "the game partition is damaged");
    }
    result.data = std::move(data);
    return result;
}

}  // namespace DiscImage::Detail
