#include "disc/disc_image.h"

#include "disc_internal.h"
#include "wii_aes.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(DISC_HAVE_ZLIB)
#include <zlib.h>
#endif

namespace DiscImage {

const char* FormatName(Format format) {
    switch (format) {
    case Format::Iso: return "iso";
    case Format::Ciso: return "ciso";
    case Format::Wbfs: return "wbfs";
    case Format::Gcz: return "gcz";
    case Format::Wia: return "wia";
    case Format::Rvz: return "rvz";
    }
    return "unknown";
}

const char* OpenErrorName(OpenError error) {
    switch (error) {
    case OpenError::None: return "ok";
    case OpenError::Io: return "io";
    case OpenError::NotADisc: return "not-a-disc";
    case OpenError::Unsupported: return "unsupported";
    case OpenError::Damaged: return "damaged";
    }
    return "unknown";
}

// ---------------------------------------------------------------------------------------------------------- HostFile

HostFile::~HostFile() {
    for (const Part& part : m_parts) {
#if defined(_WIN32)
        ::CloseHandle(reinterpret_cast<HANDLE>(part.handle));
#else
        ::close(static_cast<int>(part.handle));
#endif
    }
}

bool HostFile::Open(const std::vector<std::filesystem::path>& parts) {
    for (const std::filesystem::path& path : parts) {
        Part part;
        part.base = m_size;
#if defined(_WIN32)
        const HANDLE handle = ::CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            return false;
        }
        part.handle = reinterpret_cast<intptr_t>(handle);
        m_parts.push_back(part);
        LARGE_INTEGER size{};
        if (!::GetFileSizeEx(handle, &size)) {
            return false;
        }
        m_parts.back().size = static_cast<uint64_t>(size.QuadPart);
#else
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            return false;
        }
        part.handle = fd;
        m_parts.push_back(part);
        struct stat st {};
        if (::fstat(fd, &st) != 0) {
            return false;
        }
        m_parts.back().size = static_cast<uint64_t>(st.st_size);
#endif
        m_size += m_parts.back().size;
    }
    return !m_parts.empty();
}

bool HostFile::ReadAt(uint64_t offset, size_t length, void* dst) const {
    uint8_t* out = static_cast<uint8_t*>(dst);
    for (const Part& part : m_parts) {
        if (length == 0) {
            break;
        }
        if (offset >= part.base + part.size) {
            continue;
        }
        uint64_t local = offset - part.base;
        while (length > 0 && local < part.size) {
            const size_t want = static_cast<size_t>(std::min<uint64_t>({length, part.size - local, 1u << 30}));
#if defined(_WIN32)
            OVERLAPPED overlapped{};
            overlapped.Offset = static_cast<DWORD>(local);
            overlapped.OffsetHigh = static_cast<DWORD>(local >> 32);
            DWORD got = 0;
            if (!::ReadFile(reinterpret_cast<HANDLE>(part.handle), out, static_cast<DWORD>(want), &got, &overlapped) ||
                got == 0) {
                return false;
            }
#else
            const ssize_t got = ::pread(static_cast<int>(part.handle), out, want, static_cast<off_t>(local));
            if (got <= 0) {
                return false;
            }
#endif
            out += got;
            local += static_cast<uint64_t>(got);
            offset += static_cast<uint64_t>(got);
            length -= static_cast<size_t>(got);
        }
    }
    return length == 0;
}

namespace Detail {

// --------------------------------------------------------------------------------------------------------- containers

namespace {

class IsoDisc final : public RawDisc {
public:
    explicit IsoDisc(std::unique_ptr<HostFile> file) : m_file(std::move(file)) {}
    bool Read(uint64_t offset, size_t length, uint8_t* dst) override { return m_file->ReadAt(offset, length, dst); }
    uint64_t Size() const override { return m_file->Size(); }

private:
    std::unique_ptr<HostFile> m_file;
};

// Blocks at fixed sizes, each stored somewhere in the file or not at all (CISO, WBFS).
class BlockMapDisc final : public RawDisc {
public:
    static constexpr uint64_t kAbsent = ~uint64_t{0};
    BlockMapDisc(std::unique_ptr<HostFile> file, uint64_t blockSize, std::vector<uint64_t> fileOffsets)
        : m_file(std::move(file)), m_blockSize(blockSize), m_fileOffsets(std::move(fileOffsets)) {}

    uint64_t Size() const override { return m_fileOffsets.size() * m_blockSize; }

    bool Read(uint64_t offset, size_t length, uint8_t* dst) override {
        while (length > 0) {
            const uint64_t block = offset / m_blockSize;
            const uint64_t within = offset % m_blockSize;
            const size_t n = static_cast<size_t>(std::min<uint64_t>(length, m_blockSize - within));
            const uint64_t stored = block < m_fileOffsets.size() ? m_fileOffsets[block] : kAbsent;
            if (stored == kAbsent) {
                std::memset(dst, 0, n);
            } else {
                // Consecutive blocks stored consecutively are one read.
                size_t run = n;
                uint64_t next = block + 1;
                while (run < length && next < m_fileOffsets.size() &&
                       m_fileOffsets[next] == stored + (next - block) * m_blockSize) {
                    run += static_cast<size_t>(std::min<uint64_t>(length - run, m_blockSize));
                    ++next;
                }
                if (!m_file->ReadAt(stored + within, run, dst)) {
                    return false;
                }
                offset += run;
                length -= run;
                dst += run;
                continue;
            }
            offset += n;
            length -= n;
            dst += n;
        }
        return true;
    }

private:
    std::unique_ptr<HostFile> m_file;
    uint64_t m_blockSize;
    std::vector<uint64_t> m_fileOffsets;
};

#if defined(DISC_HAVE_ZLIB)
// GCZ: zlib-compressed blocks (or stored ones, flagged in the pointer's top bit).
class GczDisc final : public RawDisc {
public:
    GczDisc(std::unique_ptr<HostFile> file, uint32_t blockSize, uint64_t dataOffset, uint64_t compressedSize,
            std::vector<uint64_t> pointers)
        : m_file(std::move(file)), m_blockSize(blockSize), m_dataOffset(dataOffset), m_compressedSize(compressedSize),
          m_pointers(std::move(pointers)), m_block(blockSize), m_in(blockSize + 64) {}

    uint64_t Size() const override { return m_pointers.size() * uint64_t{m_blockSize}; }

    bool Read(uint64_t offset, size_t length, uint8_t* dst) override {
        while (length > 0) {
            const uint64_t block = offset / m_blockSize;
            const uint64_t within = offset % m_blockSize;
            const size_t n = static_cast<size_t>(std::min<uint64_t>(length, m_blockSize - within));
            if (block >= m_pointers.size()) {
                return false;
            }
            if (block != m_cachedBlock && !LoadBlock(block)) {
                return false;
            }
            std::memcpy(dst, m_block.data() + within, n);
            offset += n;
            length -= n;
            dst += n;
        }
        return true;
    }

private:
    bool LoadBlock(uint64_t block) {
        m_cachedBlock = ~uint64_t{0};
        const uint64_t raw = m_pointers[block];
        const bool stored = (raw >> 63) != 0;
        const uint64_t start = raw & ~(uint64_t{1} << 63);
        const uint64_t end = block + 1 < m_pointers.size() ? (m_pointers[block + 1] & ~(uint64_t{1} << 63))
                                                            : m_compressedSize;
        if (end < start || end - start > m_in.size()) {
            return false;
        }
        const size_t size = static_cast<size_t>(end - start);
        if (!m_file->ReadAt(m_dataOffset + start, size, m_in.data())) {
            return false;
        }
        if (stored) {
            if (size != m_blockSize) {
                return false;
            }
            std::memcpy(m_block.data(), m_in.data(), size);
        } else {
            uLongf outLength = m_blockSize;
            if (::uncompress(m_block.data(), &outLength, m_in.data(), static_cast<uLong>(size)) != Z_OK) {
                return false;
            }
            if (outLength < m_blockSize) {
                std::memset(m_block.data() + outLength, 0, m_blockSize - outLength);
            }
        }
        m_cachedBlock = block;
        return true;
    }

    std::unique_ptr<HostFile> m_file;
    uint32_t m_blockSize;
    uint64_t m_dataOffset;
    uint64_t m_compressedSize;
    std::vector<uint64_t> m_pointers;
    std::vector<uint8_t> m_block;
    std::vector<uint8_t> m_in;
    uint64_t m_cachedBlock = ~uint64_t{0};
};
#endif

}  // namespace

std::unique_ptr<RawDisc> OpenIso(std::unique_ptr<HostFile> file) { return std::make_unique<IsoDisc>(std::move(file)); }

std::unique_ptr<RawDisc> OpenCiso(std::unique_ptr<HostFile> file, std::string& error) {
    constexpr size_t kHeaderSize = 0x8000;
    std::vector<uint8_t> header(kHeaderSize);
    if (!file->ReadAt(0, header.size(), header.data())) {
        error = "the CISO header is truncated";
        return nullptr;
    }
    const uint32_t blockSize = ReadLe32(&header[4]);
    if (blockSize == 0 || blockSize % 0x8000 != 0) {
        error = "unsupported CISO block size";
        return nullptr;
    }
    std::vector<uint64_t> offsets(kHeaderSize - 8, BlockMapDisc::kAbsent);
    uint64_t stored = 0;
    for (size_t i = 0; i < offsets.size(); ++i) {
        if (header[8 + i] == 1) {
            offsets[i] = kHeaderSize + stored * blockSize;
            ++stored;
        }
    }
    if (kHeaderSize + stored * blockSize > file->Size()) {
        error = "the CISO file is truncated";
        return nullptr;
    }
    return std::make_unique<BlockMapDisc>(std::move(file), blockSize, std::move(offsets));
}

std::unique_ptr<RawDisc> OpenWbfs(std::unique_ptr<HostFile> file, std::string& error) {
    uint8_t header[12 + 500] = {};
    if (!file->ReadAt(0, sizeof(header), header)) {
        error = "the WBFS header is truncated";
        return nullptr;
    }
    const uint64_t hdSectors = ReadBe32(&header[4]);
    const unsigned hdShift = header[8];
    const unsigned wbfsShift = header[9];
    if (hdShift < 9 || hdShift > 16 || wbfsShift < 15 || wbfsShift > 32) {
        error = "unsupported WBFS sector sizes";
        return nullptr;
    }
    if (header[12] == 0) {
        error = "the WBFS file holds no disc";
        return nullptr;
    }
    const uint64_t hdSectorSize = uint64_t{1} << hdShift;
    const uint64_t blockSize = uint64_t{1} << wbfsShift;
    if (file->Size() < hdSectors * hdSectorSize) {
        error = "the WBFS file is truncated (for a split WBFS, keep the .wbf1, .wbf2, ... parts beside the .wbfs)";
        return nullptr;
    }
    // Wide enough for a dual-layer disc; the first disc slot only, as homebrew dumpers write one game.
    const uint64_t blocksPerDisc = (143432ull * 2 * 0x8000 + blockSize - 1) / blockSize;
    std::vector<uint8_t> table(blocksPerDisc * 2);
    if (!file->ReadAt(hdSectorSize + 0x100, table.size(), table.data())) {
        error = "the WBFS block table is truncated";
        return nullptr;
    }
    std::vector<uint64_t> offsets(blocksPerDisc, BlockMapDisc::kAbsent);
    for (uint64_t i = 0; i < blocksPerDisc; ++i) {
        const uint16_t lba = ReadBe16(&table[i * 2]);
        if (lba != 0) {
            offsets[i] = uint64_t{lba} * blockSize;
        }
    }
    return std::make_unique<BlockMapDisc>(std::move(file), blockSize, std::move(offsets));
}

std::unique_ptr<RawDisc> OpenGcz(std::unique_ptr<HostFile> file, OpenError& kind, std::string& error) {
#if defined(DISC_HAVE_ZLIB)
    uint8_t header[32];
    if (!file->ReadAt(0, sizeof(header), header)) {
        kind = OpenError::Damaged;
        error = "the GCZ header is truncated";
        return nullptr;
    }
    const uint64_t compressedSize = ReadLe64(&header[8]);
    const uint32_t blockSize = ReadLe32(&header[24]);
    const uint32_t blocks = ReadLe32(&header[28]);
    if (blockSize == 0 || blockSize > (64u << 20) || blocks == 0 || blocks > (1u << 28)) {
        kind = OpenError::Damaged;
        error = "the GCZ header is damaged";
        return nullptr;
    }
    std::vector<uint8_t> raw(static_cast<size_t>(blocks) * 8);
    if (!file->ReadAt(sizeof(header), raw.size(), raw.data())) {
        kind = OpenError::Damaged;
        error = "the GCZ block table is truncated";
        return nullptr;
    }
    std::vector<uint64_t> pointers(blocks);
    for (uint32_t i = 0; i < blocks; ++i) {
        pointers[i] = ReadLe64(&raw[i * 8ull]);
    }
    const uint64_t dataOffset = sizeof(header) + uint64_t{blocks} * 12;
    if (dataOffset + compressedSize > file->Size()) {
        kind = OpenError::Damaged;
        error = "the GCZ file is truncated (copy or download it again)";
        return nullptr;
    }
    return std::make_unique<GczDisc>(std::move(file), blockSize, dataOffset, compressedSize, std::move(pointers));
#else
    (void)file;
    kind = OpenError::Unsupported;
    error = "GCZ images need zlib, which this build lacks";
    return nullptr;
#endif
}

// -------------------------------------------------------------------------------------------- the decrypted partition

namespace {

// Retail Wii common key (index 0), as in launcher/WiiDisc.cs.
constexpr uint8_t kCommonKey[16] = {0xEB, 0xE4, 0x2A, 0x22, 0x5E, 0x85, 0x93, 0xE4,
                                    0x48, 0xD9, 0xC5, 0x45, 0x73, 0x81, 0xAA, 0xF7};

class WiiPartition final : public PartitionData {
public:
    WiiPartition(std::unique_ptr<RawDisc> disc, const uint8_t titleKey[16], uint64_t dataBase, uint64_t clusters)
        : m_disc(std::move(disc)), m_aes(titleKey), m_dataBase(dataBase), m_clusters(clusters),
          m_cluster(kClusterDataSize) {}

    uint64_t Size() const override { return m_clusters * kClusterDataSize; }

    bool Read(uint64_t offset, size_t length, uint8_t* dst) override {
        if (offset > Size() || length > Size() - offset) {
            return false;
        }
        while (length > 0) {
            const uint64_t cluster = offset / kClusterDataSize;
            const size_t within = static_cast<size_t>(offset % kClusterDataSize);
            const size_t n = static_cast<size_t>(std::min<uint64_t>(length, kClusterDataSize - within));
            if (cluster == m_cachedCluster) {
                std::memcpy(dst, m_cluster.data() + within, n);
                offset += n;
                length -= n;
                dst += n;
                continue;
            }
            // The clusters this request still covers, fetched with one read.
            const uint64_t last = (offset + length - 1) / kClusterDataSize;
            const uint64_t count = std::min<uint64_t>(last - cluster + 1, kBatchClusters);
            m_raw.resize(static_cast<size_t>(count * kClusterSize));
            if (!m_disc->Read(m_dataBase + cluster * kClusterSize, m_raw.size(), m_raw.data())) {
                return false;
            }
            for (uint64_t i = 0; i < count; ++i) {
                const uint8_t* raw = m_raw.data() + i * kClusterSize;
                const size_t from = i == 0 ? within : 0;
                const size_t take = static_cast<size_t>(std::min<uint64_t>(length, kClusterDataSize - from));
                if (from == 0 && take == kClusterDataSize) {
                    m_aes.Decrypt(raw + 0x3D0, raw + kClusterHashSize, dst, kClusterDataSize);
                } else {
                    m_aes.Decrypt(raw + 0x3D0, raw + kClusterHashSize, m_cluster.data(), kClusterDataSize);
                    m_cachedCluster = cluster + i;
                    std::memcpy(dst, m_cluster.data() + from, take);
                }
                offset += take;
                length -= take;
                dst += take;
            }
        }
        return true;
    }

private:
    static constexpr uint64_t kBatchClusters = 64;
    std::unique_ptr<RawDisc> m_disc;
    Aes::CbcDecryptor m_aes;
    uint64_t m_dataBase;
    uint64_t m_clusters;
    std::vector<uint8_t> m_raw;
    std::vector<uint8_t> m_cluster;
    uint64_t m_cachedCluster = ~uint64_t{0};
};

}  // namespace

OpenResult OpenWiiPartition(std::unique_ptr<RawDisc> disc, Format format) {
    OpenResult result;
    result.format = format;
    const auto fail = [&](OpenError error, std::string message) {
        result.error = error;
        result.message = std::move(message);
        return std::move(result);
    };
    uint8_t header[0x60];
    if (!disc->Read(0, sizeof(header), header)) {
        return fail(OpenError::Io, "the disc header can't be read");
    }
    if (ReadBe32(&header[0x18]) != 0x5D1C9EA3u) {
        if (ReadBe32(&header[0x1C]) == 0xC2339F3Du) {
            return fail(OpenError::NotADisc, "this is a GameCube disc, not a Wii disc");
        }
        return fail(OpenError::NotADisc, "this file is not a Wii disc image");
    }
    // Four groups of (count, table offset >> 2); type 0 is the game data.
    uint64_t partition = 0;
    for (int group = 0; group < 4 && partition == 0; ++group) {
        uint8_t entry[8];
        if (!disc->Read(0x40000 + group * 8, 8, entry)) {
            return fail(OpenError::Io, "the partition table can't be read");
        }
        const uint32_t count = ReadBe32(entry);
        const uint64_t table = uint64_t{ReadBe32(entry + 4)} << 2;
        for (uint32_t i = 0; i < count && i < 64; ++i) {
            uint8_t info[8];
            if (!disc->Read(table + i * 8, 8, info)) {
                return fail(OpenError::Io, "the partition table can't be read");
            }
            if (ReadBe32(info + 4) == 0) {
                partition = uint64_t{ReadBe32(info)} << 2;
                break;
            }
        }
    }
    if (partition == 0) {
        return fail(OpenError::Damaged, "the image has no game data partition");
    }
    uint8_t ticket[0x2C0];
    if (!disc->Read(partition, sizeof(ticket), ticket)) {
        return fail(OpenError::Io, "the partition header can't be read");
    }
    if (ticket[0x1F1] != 0) {
        return fail(OpenError::Unsupported, "the disc uses a common key other than the retail one");
    }
    uint8_t iv[16] = {};
    std::memcpy(iv, ticket + 0x1DC, 8);
    uint8_t titleKey[16];
    Aes::DecryptCbc(kCommonKey, iv, ticket + 0x1BF, titleKey, 16);
    const uint64_t dataBase = partition + (uint64_t{ReadBe32(ticket + 0x2B8)} << 2);
    const uint64_t clusters = (uint64_t{ReadBe32(ticket + 0x2BC)} << 2) / kClusterSize;
    if (clusters == 0) {
        return fail(OpenError::Damaged, "the game partition is empty");
    }
    // A cut-off copy (an interrupted download or copy) otherwise opens, and its later files fail only when the game
    // reads them, mid-play.
    if (dataBase + clusters * kClusterSize > disc->Size()) {
        return fail(OpenError::Damaged, "the image is truncated: it ends before the game's data does (copy or "
                                        "download it again)");
    }
    auto data = std::make_unique<WiiPartition>(std::move(disc), titleKey, dataBase, clusters);
    uint8_t boot[0x20];
    if (!data->Read(0, sizeof(boot), boot)) {
        return fail(OpenError::Io, "the game partition can't be read");
    }
    if (std::memcmp(boot, header, 6) != 0 || ReadBe32(boot + 0x18) != 0x5D1C9EA3u) {
        return fail(OpenError::Damaged, "the game partition did not decrypt correctly; the image is damaged");
    }
    result.data = std::move(data);
    return result;
}

}  // namespace Detail

// -------------------------------------------------------------------------------------------------------------- Open

OpenResult Open(const std::filesystem::path& path) {
    OpenResult result;
    std::vector<std::filesystem::path> parts{path};
    auto file = std::make_unique<HostFile>();
    if (!file->Open(parts)) {
        result.error = OpenError::Io;
        result.message = "the file can't be opened";
        return result;
    }
    uint8_t magic[4] = {};
    uint8_t nkit[4] = {};
    if (!file->ReadAt(0, 4, magic)) {
        result.error = OpenError::NotADisc;
        result.message = "the file is too small to be a disc image";
        return result;
    }
    if (std::memcmp(magic, "WIA\x01", 4) == 0 || std::memcmp(magic, "RVZ\x01", 4) == 0) {
        return Detail::OpenWiaRvz(std::move(file), magic[0] == 'R');
    }
    std::unique_ptr<Detail::RawDisc> disc;
    Format format = Format::Iso;
    std::string error;
    OpenError kind = OpenError::Damaged;
    if (Detail::ReadLe32(magic) == 0xB10BC001u) {
        format = Format::Gcz;
        disc = Detail::OpenGcz(std::move(file), kind, error);
    } else if (std::memcmp(magic, "WBFS", 4) == 0) {
        format = Format::Wbfs;
        // Split WBFS: game.wbfs, game.wbf1, game.wbf2, ... (the last character of the extension counts up).
        std::string extension = path.extension().string();
        std::transform(extension.begin(), extension.end(), extension.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (extension == ".wbfs") {
            for (int i = 1; i < 10; ++i) {
                std::filesystem::path next = path;
                next.replace_extension(".wbf" + std::to_string(i));
                std::error_code ec;
                if (!std::filesystem::is_regular_file(next, ec)) {
                    break;
                }
                parts.push_back(next);
            }
            if (parts.size() > 1) {
                file = std::make_unique<HostFile>();
                if (!file->Open(parts)) {
                    result.format = format;
                    result.error = OpenError::Io;
                    result.message = "a part of the split WBFS can't be opened";
                    return result;
                }
            }
        }
        disc = Detail::OpenWbfs(std::move(file), error);
    } else if (std::memcmp(magic, "CISO", 4) == 0) {
        format = Format::Ciso;
        disc = Detail::OpenCiso(std::move(file), error);
    } else {
        if (file->ReadAt(0x200, 4, nkit) && std::memcmp(nkit, "NKIT", 4) == 0) {
            result.error = OpenError::Unsupported;
            result.message = "NKit images leave out parts of the disc; restore it to a full image first";
            return result;
        }
        disc = Detail::OpenIso(std::move(file));
    }
    if (!disc) {
        result.format = format;
        result.error = kind;
        result.message = error;
        return result;
    }
    return Detail::OpenWiiPartition(std::move(disc), format);
}

}  // namespace DiscImage
