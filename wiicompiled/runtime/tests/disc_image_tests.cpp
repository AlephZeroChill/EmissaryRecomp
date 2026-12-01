// Disc image reader (src/disc) against small synthetic images written here, one per container format: the files
// and every random sub-read must come back as the partition data the image was made from.

#include "disc/disc_fs.h"
#include "dvd_root.h"

#include <cryptopp/aes.h>
#include <cryptopp/modes.h>
#include <cryptopp/sha.h>

#if defined(DISC_HAVE_ZLIB)
#include <zlib.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using Bytes = std::vector<uint8_t>;

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << "\n";
        ++g_failures;
    }
}

void Put32(Bytes& b, size_t at, uint32_t v) {
    b[at] = uint8_t(v >> 24), b[at + 1] = uint8_t(v >> 16), b[at + 2] = uint8_t(v >> 8), b[at + 3] = uint8_t(v);
}
void Put16(Bytes& b, size_t at, uint16_t v) { b[at] = uint8_t(v >> 8), b[at + 1] = uint8_t(v); }
void Put64(Bytes& b, size_t at, uint64_t v) { Put32(b, at, uint32_t(v >> 32)), Put32(b, at + 4, uint32_t(v)); }
void PutLe32(Bytes& b, size_t at, uint32_t v) {
    b[at] = uint8_t(v), b[at + 1] = uint8_t(v >> 8), b[at + 2] = uint8_t(v >> 16), b[at + 3] = uint8_t(v >> 24);
}
void PutLe64(Bytes& b, size_t at, uint64_t v) { PutLe32(b, at, uint32_t(v)), PutLe32(b, at + 4, uint32_t(v >> 32)); }
void Append(Bytes& to, const Bytes& from) { to.insert(to.end(), from.begin(), from.end()); }
void Append32(Bytes& to, uint32_t v) {
    to.push_back(uint8_t(v >> 24)), to.push_back(uint8_t(v >> 16)), to.push_back(uint8_t(v >> 8)), to.push_back(uint8_t(v));
}

void WriteFile(const fs::path& path, const Bytes& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!out) throw std::runtime_error("cannot write " + path.string());
}

constexpr uint64_t kCluster = 0x8000, kClusterData = 0x7C00;
constexpr uint64_t kPartition = 0x50000, kPartitionDataOffset = 0x20000;
constexpr uint64_t kDataStart = kPartition + kPartitionDataOffset;  // 0x70000, a whole number of sectors
constexpr uint32_t kClusters = 180;
constexpr uint32_t kFirstRangeClusters = 64;  // wit splits the partition data at 2 MiB (on the disc)
const uint8_t kCommonKey[16] = {0xEB, 0xE4, 0x2A, 0x22, 0x5E, 0x85, 0x93, 0xE4,
                                0x48, 0xD9, 0xC5, 0x45, 0x73, 0x81, 0xAA, 0xF7};
const uint8_t kTitleKey[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};

// Disc padding exactly as docs/WiaAndRvz.md describes it (kept apart from the reader's version on purpose).
Bytes SpecJunk(const std::array<uint32_t, 17>& seed, size_t skip, size_t length) {
    std::vector<uint32_t> b(521);
    std::copy(seed.begin(), seed.end(), b.begin());
    for (size_t i = 17; i < 521; ++i) b[i] = (b[i - 17] << 23) ^ (b[i - 16] >> 9) ^ b[i - 1];
    const auto advance = [&] {
        for (size_t i = 0; i < 32; ++i) b[i] ^= b[i + 521 - 32];
        for (size_t i = 32; i < 521; ++i) b[i] ^= b[i - 32];
    };
    for (int i = 0; i < 4; ++i) advance();
    Bytes out;
    while (out.size() < skip + length) {
        for (uint32_t w : b) {
            out.push_back(uint8_t(w >> 24)), out.push_back(uint8_t(w >> 18)), out.push_back(uint8_t(w >> 8)),
                out.push_back(uint8_t(w));
        }
        advance();
    }
    return Bytes(out.begin() + skip, out.begin() + skip + length);
}

struct Junk {
    uint64_t offset;  // in partition data
    uint64_t size;
    std::array<uint32_t, 17> seed;
};

struct Game {
    Bytes data;  // the partition's decrypted data
    std::vector<std::pair<std::string, Bytes>> files;  // what each file must read back as
    std::vector<Junk> junk;
};

// RVZ junk restarts its generator at each run, at the run's position modulo 0x8000 counted from the start of the
// partition data range the run's group belongs to.
uint64_t RangeStart(uint64_t offset) {
    return offset >= kFirstRangeClusters * kClusterData ? kFirstRangeClusters * kClusterData : 0;
}

Game MakeGame() {
    Game game;
    Bytes& d = game.data;
    d.assign(kClusters * kClusterData, 0);
    std::mt19937 rng(99);
    const auto fill = [&](uint64_t at, uint64_t size) {
        for (uint64_t i = 0; i < size; ++i) d[at + i] = uint8_t(rng());
    };
    // boot.bin, bi2.bin, apploader, main.dol
    std::memcpy(&d[0], "RTST01", 6);
    d[7] = 1;
    Put32(d, 0x18, 0x5D1C9EA3u);
    std::memcpy(&d[0x20], "Disc reader test", 16);
    fill(0x440, 0x2000);
    Put32(d, 0x2440 + 0x14, 0x0C00);
    Put32(d, 0x2440 + 0x18, 0x0100);
    fill(0x2460, 0x0D00);
    const uint64_t dol = 0x4000;
    Put32(d, dol + 0, 0x100);
    Put32(d, dol + 0x48, 0x80004000u);
    Put32(d, dol + 0x90, 0x1E00);
    fill(dol + 0x100, 0x1E00);
    Put32(d, 0x420, uint32_t(dol >> 2));

    // Files: a cluster boundary, groups, an empty file, whole zero groups and RVZ junk.
    struct Spec {
        const char* dir;
        const char* name;
        uint64_t offset;
        uint64_t size;
    };
    const std::vector<Spec> specs = {
        {"", "a.bin", 0x8000, 100},
        {"d", "big.bin", 0x8080, 0x280000},
        {"d", "Mixed.Case", 0x288100, kClusterData + 5},
        {"d/e", "empty.bin", 0x290000, 0},
        {"", "zero.bin", kClusterData * 90, kClusterData * 8},
        {"", "junk.bin", kClusterData * 100, kClusterData * 6},
        {"", "tail.bin", kClusterData * 106 + 8, kClusterData * 70},
    };
    for (const Spec& s : specs) {
        if (std::string(s.name) != "zero.bin" && std::string(s.name) != "junk.bin") fill(s.offset, s.size);
    }
    // junk.bin: data, padding generated in the middle of a group, data, a whole group of padding, more of it.
    const uint64_t j = kClusterData * 100;
    fill(j, kClusterData * 6);
    for (const auto& [at, size] : std::vector<std::pair<uint64_t, uint64_t>>{
             {j + 0x123, 0x3000}, {j + kClusterData * 2, kClusterData}, {j + kClusterData * 4 + 0x40, 0x7000}}) {
        Junk junk{at, size, {}};
        for (auto& w : junk.seed) w = uint32_t(rng());
        const uint64_t phase = (at - RangeStart(at)) % kCluster;
        const Bytes bytes = SpecJunk(junk.seed, phase, size);
        std::copy(bytes.begin(), bytes.end(), d.begin() + at);
        game.junk.push_back(junk);
    }

    // The FST: root, a.bin, d/ {big.bin, Mixed.Case, e/ {empty.bin}}, junk.bin, tail.bin, zero.bin (ordered by name).
    struct Node {
        bool dir;
        std::string name;
        uint32_t a, b;
    };
    std::vector<Node> nodes = {{true, "", 0, 0}};
    std::vector<std::string> paths;
    const auto addFile = [&](const Spec& s) {
        nodes.push_back({false, s.name, uint32_t(s.offset >> 2), uint32_t(s.size)});
        paths.push_back(std::string("files/") + (*s.dir ? std::string(s.dir) + "/" : "") + s.name);
    };
    addFile(specs[0]);
    nodes.push_back({true, "d", 0, 0});
    const size_t dIndex = nodes.size() - 1;
    addFile(specs[1]);
    addFile(specs[2]);
    nodes.push_back({true, "e", uint32_t(dIndex), 0});
    const size_t eIndex = nodes.size() - 1;
    addFile(specs[3]);
    nodes[eIndex].b = uint32_t(nodes.size());
    nodes[dIndex].b = uint32_t(nodes.size());
    addFile(specs[5]);
    addFile(specs[6]);
    addFile(specs[4]);
    nodes[0].b = uint32_t(nodes.size());
    Bytes fst(nodes.size() * 12, 0);
    Bytes names;
    for (size_t i = 0; i < nodes.size(); ++i) {
        const uint32_t nameOffset = uint32_t(names.size());
        if (i != 0) names.insert(names.end(), nodes[i].name.begin(), nodes[i].name.end()), names.push_back(0);
        Put32(fst, i * 12, (nodes[i].dir ? 0x01000000u : 0) | (i == 0 ? 0 : nameOffset));
        Put32(fst, i * 12 + 4, nodes[i].a);
        Put32(fst, i * 12 + 8, nodes[i].b);
    }
    Append(fst, names);
    fst.resize((fst.size() + 3) & ~size_t{3}, 0);
    const uint64_t fstOffset = 0x6000;
    std::copy(fst.begin(), fst.end(), d.begin() + fstOffset);
    Put32(d, 0x424, uint32_t(fstOffset >> 2));
    Put32(d, 0x428, uint32_t(fst.size() >> 2));

    const auto slice = [&](uint64_t at, uint64_t size) { return Bytes(d.begin() + at, d.begin() + at + size); };
    game.files.push_back({"sys/boot.bin", slice(0, 0x440)});
    game.files.push_back({"sys/bi2.bin", slice(0x440, 0x2000)});
    game.files.push_back({"sys/apploader.img", slice(0x2440, 0x20 + 0x0C00 + 0x0100)});
    game.files.push_back({"sys/main.dol", slice(dol, 0x1F00)});
    game.files.push_back({"sys/fst.bin", slice(fstOffset, fst.size())});
    const std::vector<size_t> order = {0, 1, 2, 3, 5, 6, 4};
    for (size_t i = 0; i < order.size(); ++i) {
        game.files.push_back({paths[i], slice(specs[order[i]].offset, specs[order[i]].size)});
    }
    return game;
}

// ------------------------------------------------------------------------------------------------- raw disc (ISO)

Bytes MakeIso(const Game& game) {
    Bytes iso(kDataStart + kClusters * kCluster + 0x10000, 0);
    std::copy(game.data.begin(), game.data.begin() + 0x80, iso.begin());
    Put32(iso, 0x40000, 1);
    Put32(iso, 0x40004, 0x40020 >> 2);
    Put32(iso, 0x40020, uint32_t(kPartition >> 2));
    Put32(iso, 0x40024, 0);
    // Ticket: the title key encrypted with the common key, IV = title id.
    uint8_t iv[16] = {0, 1, 0, 0, 'R', 'T', 'S', 'T'};
    std::memcpy(&iso[kPartition + 0x1DC], iv, 8);
    CryptoPP::CBC_Mode<CryptoPP::AES>::Encryption titleKey(kCommonKey, 16, iv);
    titleKey.ProcessData(&iso[kPartition + 0x1BF], kTitleKey, 16);
    Put32(iso, kPartition + 0x2B8, uint32_t(kPartitionDataOffset >> 2));
    Put32(iso, kPartition + 0x2BC, uint32_t((kClusters * kCluster) >> 2));
    std::mt19937 rng(5);
    for (uint32_t c = 0; c < kClusters; ++c) {
        uint8_t* cluster = &iso[kDataStart + c * kCluster];
        for (int i = 0; i < 0x400; ++i) cluster[i] = uint8_t(rng());  // stands in for the encrypted hashes
        CryptoPP::CBC_Mode<CryptoPP::AES>::Encryption aes(kTitleKey, 16, cluster + 0x3D0);
        aes.ProcessData(cluster + 0x400, &game.data[c * kClusterData], kClusterData);
    }
    return iso;
}

Bytes MakeCiso(const Bytes& iso, uint32_t block) {
    Bytes out(0x8000, 0);
    std::memcpy(&out[0], "CISO", 4);
    PutLe32(out, 4, block);
    for (size_t i = 0; i * block < iso.size(); ++i) {
        const size_t n = std::min<size_t>(block, iso.size() - i * block);
        if (std::all_of(iso.begin() + i * block, iso.begin() + i * block + n, [](uint8_t x) { return x == 0; })) continue;
        out[8 + i] = 1;
        Bytes b(iso.begin() + i * block, iso.begin() + i * block + n);
        b.resize(block, 0);
        Append(out, b);
    }
    return out;
}

Bytes MakeWbfs(const Bytes& iso, unsigned shift) {
    const uint64_t block = uint64_t{1} << shift;
    const uint64_t blocksPerDisc = (143432ull * 2 * 0x8000 + block - 1) / block;
    Bytes out(block, 0);
    std::memcpy(&out[0], "WBFS", 4);
    out[8] = 9, out[9] = uint8_t(shift), out[12] = 1;
    std::copy(iso.begin(), iso.begin() + 0x100, out.begin() + 512);
    uint16_t lba = 1;
    for (uint64_t i = 0; i * block < iso.size() && i < blocksPerDisc; ++i) {
        const size_t n = std::min<size_t>(block, iso.size() - i * block);
        if (std::all_of(iso.begin() + i * block, iso.begin() + i * block + n, [](uint8_t x) { return x == 0; })) continue;
        Put16(out, 512 + 0x100 + i * 2, lba++);
        Bytes b(iso.begin() + i * block, iso.begin() + i * block + n);
        b.resize(block, 0);
        Append(out, b);
    }
    Put32(out, 4, uint32_t(out.size() >> 9));
    return out;
}

#if defined(DISC_HAVE_ZLIB)
Bytes MakeGcz(const Bytes& iso, uint32_t block) {
    const uint32_t blocks = uint32_t((iso.size() + block - 1) / block);
    Bytes header(32, 0), pointers(blocks * 8ull, 0), hashes(blocks * 4ull, 0), data;
    PutLe32(header, 0, 0xB10BC001u);
    PutLe32(header, 4, 1);
    PutLe64(header, 16, iso.size());
    PutLe32(header, 24, block);
    PutLe32(header, 28, blocks);
    for (uint32_t i = 0; i < blocks; ++i) {
        Bytes raw(iso.begin() + i * uint64_t{block}, iso.begin() + std::min<uint64_t>(iso.size(), (i + 1ull) * block));
        raw.resize(block, 0);
        uLongf size = compressBound(block);
        Bytes z(size);
        compress2(z.data(), &size, raw.data(), block, 6);
        z.resize(size);
        uint64_t pointer = data.size();
        if (i % 7 == 3 || z.size() >= block) {  // some blocks stored, as GCZ does when compression doesn't help
            pointer |= uint64_t{1} << 63;
            Append(data, raw);
        } else {
            Append(data, z);
        }
        PutLe64(pointers, i * 8ull, pointer);
    }
    PutLe64(header, 8, data.size());
    Bytes out = header;
    Append(out, pointers);
    Append(out, hashes);
    Append(out, data);
    return out;
}
#endif

// --------------------------------------------------------------------------------------------------------- WIA/RVZ

enum class Method { None, Purge, Zstd, Bzip2 };

Bytes Sha1(const uint8_t* data, size_t size) {
    Bytes digest(20);
    CryptoPP::SHA1().CalculateDigest(digest.data(), data, size);
    return digest;
}

// A zstd frame of raw blocks: what a decoder sees from any compressor, without needing one here.
Bytes ZstdRaw(const Bytes& data) {
    Bytes out = {0x28, 0xB5, 0x2F, 0xFD, 0x20};  // magic; single segment, 1-byte content size... set below
    out[4] = 0xA0;  // Single_Segment_flag | Frame_Content_Size_flag = 2 (4 bytes)
    out.push_back(uint8_t(data.size())), out.push_back(uint8_t(data.size() >> 8)),
        out.push_back(uint8_t(data.size() >> 16)), out.push_back(uint8_t(data.size() >> 24));
    size_t at = 0;
    do {
        const size_t n = std::min<size_t>(data.size() - at, 100000);
        const uint32_t header = uint32_t(n << 3) | (at + n == data.size() ? 1u : 0u);  // raw block, last flag
        out.push_back(uint8_t(header)), out.push_back(uint8_t(header >> 8)), out.push_back(uint8_t(header >> 16));
        out.insert(out.end(), data.begin() + at, data.begin() + at + n);
        at += n;
    } while (at < data.size());
    return out;
}

struct WiaOptions {
    bool rvz;
    Method method;
    uint32_t chunk;
    bool pack;  // RVZ: encode junk as seeds
};

Bytes MakeWia(const Game& game, const Bytes& iso, const WiaOptions& o) {
    const uint32_t compression = o.method == Method::None ? 0 : o.method == Method::Purge ? 1
                                 : o.method == Method::Bzip2 ? 2 : 5;
    Bytes groupsTable, body;
    uint32_t groupCount = 0;
    const uint64_t bodyBase = 0x10000;  // headers and tables first, group data after
    std::mt19937 rng(17);

    // One group: exception lists, then the (packed) data; compressed as the method says.
    const auto addGroup = [&](const Bytes& raw, uint32_t exceptionLists, uint64_t dataOffsetForJunk,
                              uint64_t partitionOffset) {
        const bool allZero = std::all_of(raw.begin(), raw.end(), [](uint8_t x) { return x == 0; });
        Bytes lists;
        for (uint32_t i = 0; i < exceptionLists; ++i) {
            const uint16_t n = uint16_t(rng() % 3);
            Bytes list(2 + n * 22u);
            Put16(list, 0, n);
            for (size_t k = 2; k < list.size(); ++k) list[k] = uint8_t(rng());
            Append(lists, list);
        }
        Bytes payload = raw;
        uint32_t packedSize = 0;
        if (o.pack) {
            // Stored runs and junk runs, from the game's junk table.
            payload.clear();
            uint64_t at = 0;
            while (at < raw.size()) {
                const Junk* run = nullptr;
                uint64_t next = raw.size();
                for (const Junk& j : game.junk) {
                    if (j.offset >= partitionOffset + at && j.offset < partitionOffset + raw.size()) {
                        if (j.offset == partitionOffset + at) run = &j;
                        else next = std::min<uint64_t>(next, j.offset - partitionOffset);
                    }
                }
                if (run) {
                    Append32(payload, 0x80000000u | uint32_t(run->size));
                    for (uint32_t w : run->seed) Append32(payload, w);
                    at += run->size;
                } else {
                    Append32(payload, uint32_t(next - at));
                    payload.insert(payload.end(), raw.begin() + at, raw.begin() + next);
                    at = next;
                }
            }
            packedSize = uint32_t(payload.size());
            (void)dataOffsetForJunk;
        }
        bool compressed = true;
        Bytes stored;
        switch (o.method) {
        case Method::None:
            stored = lists;
            stored.resize((stored.size() + 3) & ~size_t{3}, 0);
            Append(stored, payload);
            break;
        case Method::Purge: {
            stored = lists;
            stored.resize((stored.size() + 3) & ~size_t{3}, 0);
            const size_t segmentsStart = stored.size();
            // Segments over the non-zero stretches.
            size_t i = 0;
            while (i < payload.size()) {
                while (i < payload.size() && payload[i] == 0) ++i;
                size_t e = i;
                while (e < payload.size() && (payload[e] != 0 || (e + 8 < payload.size() && payload[e + 1] != 0))) ++e;
                if (e > i) {
                    Bytes seg(8);
                    Put32(seg, 0, uint32_t(i));
                    Put32(seg, 4, uint32_t(e - i));
                    Append(stored, seg);
                    stored.insert(stored.end(), payload.begin() + i, payload.begin() + e);
                }
                i = e;
            }
            (void)segmentsStart;
            Append(stored, Sha1(stored.data(), stored.size()));
            break;
        }
        case Method::Zstd:
        case Method::Bzip2: {
            Bytes plain = lists;
            Append(plain, payload);
            stored = ZstdRaw(plain);
            if (o.rvz && (rng() % 4) == 0) {  // RVZ may store a group uncompressed
                compressed = false;
                stored = lists;
                stored.resize((stored.size() + 3) & ~size_t{3}, 0);
                Append(stored, payload);
            }
            break;
        }
        }
        Bytes entry(o.rvz ? 12 : 8, 0);
        if (allZero) {
            Put32(entry, 0, 0);
            Put32(entry, 4, o.rvz ? 0x80000000u : 0);
        } else {
            Put32(entry, 0, uint32_t((bodyBase + body.size()) >> 2));
            Put32(entry, 4, uint32_t(stored.size()) | (o.rvz && compressed ? 0x80000000u : 0));
            if (o.rvz) Put32(entry, 8, packedSize);
            Append(body, stored);
            body.resize((body.size() + 3) & ~size_t{3}, 0);
        }
        Append(groupsTable, entry);
        return groupCount++;
    };

    // Raw data: 0x80 up to the partition data (the header region, partition table, ticket...).
    const uint32_t rawFirstGroup = groupCount;
    for (uint64_t at = 0; at < kDataStart; at += o.chunk) {
        Bytes raw(iso.begin() + at, iso.begin() + std::min<uint64_t>(kDataStart, at + o.chunk));
        addGroup(raw, 0, at, 0);
    }
    const uint32_t rawGroups = groupCount - rawFirstGroup;
    // The partition's two ranges, decrypted, hashes left out.
    const uint64_t chunkData = uint64_t{o.chunk} / kCluster * kClusterData;
    const uint32_t lists = std::max<uint32_t>(1, o.chunk / (2u << 20));
    struct Range {
        uint32_t firstSector, sectors, firstGroup, groups;
    } ranges[2];
    for (int r = 0; r < 2; ++r) {
        const uint32_t first = r == 0 ? 0 : kFirstRangeClusters;
        const uint32_t count = r == 0 ? kFirstRangeClusters : kClusters - kFirstRangeClusters;
        ranges[r] = {uint32_t(kDataStart / kCluster) + first, count, groupCount, 0};
        const uint64_t start = first * kClusterData, size = count * kClusterData;
        for (uint64_t at = 0; at < size; at += chunkData) {
            Bytes raw(game.data.begin() + start + at, game.data.begin() + start + std::min(size, at + chunkData));
            addGroup(raw, lists, at, start + at);
            ++ranges[r].groups;
        }
    }

    Bytes partitionEntry(0x30, 0);
    std::memcpy(&partitionEntry[0], kTitleKey, 16);
    for (int r = 0; r < 2; ++r) {
        Put32(partitionEntry, 16 + r * 16, ranges[r].firstSector);
        Put32(partitionEntry, 20 + r * 16, ranges[r].sectors);
        Put32(partitionEntry, 24 + r * 16, ranges[r].firstGroup);
        Put32(partitionEntry, 28 + r * 16, ranges[r].groups);
    }
    Bytes rawEntry(0x18, 0);
    Put64(rawEntry, 0, 0x80);
    Put64(rawEntry, 8, kDataStart - 0x80);
    Put32(rawEntry, 16, rawFirstGroup);
    Put32(rawEntry, 20, rawGroups);

    const auto table = [&](const Bytes& t) {
        if (o.method == Method::None) return t;
        if (o.method == Method::Purge) {
            Bytes s(8);
            Put32(s, 0, 0);
            Put32(s, 4, uint32_t(t.size()));
            Append(s, t);
            Append(s, Sha1(s.data(), s.size()));
            return s;
        }
        return ZstdRaw(t);
    };
    const Bytes rawTable = table(rawEntry);
    const Bytes groupTable = table(groupsTable);

    Bytes out(bodyBase, 0);
    const uint64_t partOff = 0x200, rawOff = 0x300, groupOff = 0x400;
    if (groupOff + groupTable.size() > bodyBase) throw std::runtime_error("test WIA tables too big");
    std::copy(partitionEntry.begin(), partitionEntry.end(), out.begin() + partOff);
    std::copy(rawTable.begin(), rawTable.end(), out.begin() + rawOff);
    std::copy(groupTable.begin(), groupTable.end(), out.begin() + groupOff);
    Append(out, body);

    Bytes h2(0xDC, 0);
    Put32(h2, 0x00, 2);
    Put32(h2, 0x04, compression);
    Put32(h2, 0x0C, o.chunk);
    std::copy(iso.begin(), iso.begin() + 0x80, h2.begin() + 0x10);
    Put32(h2, 0x90, 1);
    Put32(h2, 0x94, 0x30);
    Put64(h2, 0x98, partOff);
    const Bytes partHash = Sha1(partitionEntry.data(), partitionEntry.size());
    std::copy(partHash.begin(), partHash.end(), h2.begin() + 0xA0);
    Put32(h2, 0xB4, 1);
    Put64(h2, 0xB8, rawOff);
    Put32(h2, 0xC0, uint32_t(rawTable.size()));
    Put32(h2, 0xC4, groupCount);
    Put64(h2, 0xC8, groupOff);
    Put32(h2, 0xD0, uint32_t(groupTable.size()));
    std::copy(h2.begin(), h2.end(), out.begin() + 0x48);

    Bytes h1(0x48, 0);
    std::memcpy(&h1[0], o.rvz ? "RVZ\x01" : "WIA\x01", 4);
    Put32(h1, 4, 0x01000000u);
    Put32(h1, 8, o.rvz ? 0x00030000u : 0x00090000u);
    Put32(h1, 0x0C, 0xDC);
    const Bytes h2Hash = Sha1(h2.data(), h2.size());
    std::copy(h2Hash.begin(), h2Hash.end(), h1.begin() + 0x10);
    Put64(h1, 0x24, iso.size());
    Put64(h1, 0x2C, out.size());
    const Bytes h1Hash = Sha1(h1.data(), 0x48 - 20);
    std::copy(h1Hash.begin(), h1Hash.end(), h1.begin() + 0x34);
    std::copy(h1.begin(), h1.end(), out.begin());
    return out;
}

// --------------------------------------------------------------------------------------------------------- checks

void CheckImage(const std::string& label, const std::vector<fs::path>& parts, const std::vector<Bytes>& contents,
                const Game& game, DiscImage::Format format) {
    for (size_t i = 0; i < parts.size(); ++i) WriteFile(parts[i], contents[i]);
    DiscImage::OpenError error{};
    std::string message;
    auto disc = DiscImage::FileSystem::Open(parts[0], &error, &message);
    Check(disc != nullptr, label + ": opens (" + message + ")");
    if (!disc) return;
    Check(disc->format() == format, label + ": format");
    Check(disc->GameId() == "RTST01" && disc->Revision() == 1, label + ": game ID and revision");
    Check(disc->Files().size() == game.files.size(), label + ": file count");
    for (const auto& [path, bytes] : game.files) {
        const DiscImage::DiscFile* file = disc->Find(path);
        Check(file != nullptr, label + ": finds " + path);
        if (!file) continue;
        Bytes got;
        Check(disc->ReadAll(*file, got) && got == bytes, label + ": reads " + path);
    }
    Check(disc->Find("FILES/D/mixed.case") != nullptr && disc->Find("/files\\d\\Mixed.Case") != nullptr,
          label + ": case-insensitive lookup");
    std::mt19937_64 rng(3);
    const uint64_t size = game.data.size();
    for (int i = 0; i < 400; ++i) {
        const uint64_t offset = rng() % size;
        const size_t length = size_t(rng() % std::min<uint64_t>(size - offset + 1, i % 2 ? 0x30000 : 0x200));
        Bytes got(length);
        const bool ok = disc->Data().Read(offset, length, got.data());
        if (!ok || !std::equal(got.begin(), got.end(), game.data.begin() + offset)) {
            Check(false, label + ": sub-read at " + std::to_string(offset) + "+" + std::to_string(length));
            break;
        }
    }
    Bytes all(size);
    Check(disc->Data().Read(0, size, all.data()) && all == game.data, label + ": whole partition in one read");
    Bytes past(16);
    Check(!disc->Data().Read(size - 8, 16, past.data()), label + ": refuses a read past the partition");
}

void CheckFails(const std::string& label, const fs::path& path, const Bytes& content, DiscImage::OpenError expected) {
    WriteFile(path, content);
    DiscImage::OpenError error{};
    std::string message;
    auto disc = DiscImage::FileSystem::Open(path, &error, &message);
    Check(!disc && error == expected, label + ": fails as " + DiscImage::OpenErrorName(expected) + " (got " +
                                          DiscImage::OpenErrorName(error) + ": " + message + ")");
}

}  // namespace

int main() {
    const fs::path dir = fs::temp_directory_path() /
                         ("wiicomp-disc-tests-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(dir);
    try {
        const Game game = MakeGame();
        const Bytes iso = MakeIso(game);
        using F = DiscImage::Format;
        CheckImage("iso", {dir / "game.iso"}, {iso}, game, F::Iso);
        CheckImage("ciso", {dir / "game.ciso"}, {MakeCiso(iso, 0x8000 * 4)}, game, F::Ciso);
        const Bytes wbfs = MakeWbfs(iso, 21);
        const size_t cut = 0x123456;  // splits mid-block
        CheckImage("wbfs", {dir / "one.wbfs"}, {wbfs}, game, F::Wbfs);
        CheckImage("split wbfs", {dir / fs::path(std::u8string(u8"Spl\u00EFt.wbfs")), dir / fs::path(std::u8string(u8"Spl\u00EFt.wbf1"))},
                   {Bytes(wbfs.begin(), wbfs.begin() + cut), Bytes(wbfs.begin() + cut, wbfs.end())}, game, F::Wbfs);
#if defined(DISC_HAVE_ZLIB)
        CheckImage("gcz", {dir / "game.gcz"}, {MakeGcz(iso, 0x4000)}, game, F::Gcz);
#endif
        CheckImage("wia none", {dir / "none.wia"}, {MakeWia(game, iso, {false, Method::None, 2u << 20, false})}, game,
                   F::Wia);
        CheckImage("wia purge", {dir / "purge.wia"}, {MakeWia(game, iso, {false, Method::Purge, 2u << 20, false})},
                   game, F::Wia);
        CheckImage("wia none 4m", {dir / "none4.wia"}, {MakeWia(game, iso, {false, Method::None, 4u << 20, false})},
                   game, F::Wia);
        CheckImage("rvz none packed", {dir / "none.rvz"}, {MakeWia(game, iso, {true, Method::None, 0x8000, true})},
                   game, F::Rvz);
        CheckImage("rvz zstd packed", {dir / "zstd.rvz"}, {MakeWia(game, iso, {true, Method::Zstd, 0x8000, true})},
                   game, F::Rvz);
        CheckImage("rvz zstd 64k", {dir / "zstd64.rvz"}, {MakeWia(game, iso, {true, Method::Zstd, 0x10000, false})},
                   game, F::Rvz);
        CheckImage("rvz zstd 2m", {dir / "zstd2m.rvz"}, {MakeWia(game, iso, {true, Method::Zstd, 2u << 20, false})},
                   game, F::Rvz);

        // The runtime's helpers over an image root (dvd_root.h).
        {
            const fs::path rvz = dir / "zstd.rvz";
            Check(DvdRoot::IsImage(rvz) && !DvdRoot::IsImage(dir) && !DvdRoot::IsImage(dir / "absent.iso"),
                  "DvdRoot::IsImage");
            Bytes dol;
            Check(DvdRoot::ReadImageFile(rvz, "sys/main.dol", dol) && dol == game.files[3].second,
                  "DvdRoot::ReadImageFile sys/main.dol");
            Bytes big;
            Check(DvdRoot::ReadImageFile(rvz, "files/D/BIG.bin", big) && big == game.files[6].second,
                  "DvdRoot::ReadImageFile files/ case-insensitively");
            Check(!DvdRoot::ReadImageFile(rvz, "files/absent.bin", big), "DvdRoot::ReadImageFile of a missing file");
            std::vector<std::pair<std::string, uint64_t>> list;
            Check(DvdRoot::ListImageFiles(rvz, list) && list.size() == game.files.size() &&
                      list[0] == std::make_pair(std::string("sys/boot.bin"), uint64_t{0x440}),
                  "DvdRoot::ListImageFiles");
            Check(DvdRoot::Probe(rvz) == 0, "DvdRoot::Probe of a readable image");
            Check(DvdRoot::Probe(dir / "absent.iso") == 4, "DvdRoot::Probe of a missing file");
        }

        using E = DiscImage::OpenError;
        CheckFails("bzip2 wia", dir / "bz.wia", MakeWia(game, iso, {false, Method::Bzip2, 2u << 20, false}),
                   E::Unsupported);
        Check(DvdRoot::Probe(dir / "bz.wia") == 2, "DvdRoot::Probe of an unsupported image");
        Bytes notDisc(0x50000, 0x5A);
        CheckFails("random file", dir / "random.bin", notDisc, E::NotADisc);
        Check(DvdRoot::Probe(dir / "random.bin") == 3, "DvdRoot::Probe of a file that is not a disc");
        Bytes gamecube(0x50000, 0);
        Put32(gamecube, 0x1C, 0xC2339F3Du);
        CheckFails("gamecube disc", dir / "gc.iso", gamecube, E::NotADisc);
        CheckFails("wbfs without its second part", dir / "lonely.wbfs", Bytes(wbfs.begin(), wbfs.begin() + cut),
                   E::Damaged);
        Bytes truncatedRvz = MakeWia(game, iso, {true, Method::Zstd, 0x8000, true});
        truncatedRvz.resize(truncatedRvz.size() - 100);
        CheckFails("truncated rvz", dir / "short.rvz", truncatedRvz, E::Damaged);
        Bytes truncatedIso(iso.begin(), iso.begin() + kDataStart + (kClusters / 2) * kCluster);
        CheckFails("truncated iso", dir / "short.iso", truncatedIso, E::Damaged);
        Check(DvdRoot::Probe(dir / "short.iso") == 3, "DvdRoot::Probe of a truncated image");
#if defined(DISC_HAVE_ZLIB)
        Bytes truncatedGcz = MakeGcz(iso, 0x4000);
        truncatedGcz.resize(truncatedGcz.size() - 100);
        CheckFails("truncated gcz", dir / "short.gcz", truncatedGcz, E::Damaged);
#endif
        Bytes badKey = iso;
        badKey[kPartition + 0x1F1] = 1;
        CheckFails("korean common key", dir / "korean.iso", badKey, E::Unsupported);
        CheckFails("empty file", dir / "empty.iso", {}, E::NotADisc);
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << "\n";
        ++g_failures;
    }
    std::error_code ec;
    fs::remove_all(dir, ec);
    if (g_failures) {
        std::cerr << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "disc image tests passed\n";
    return 0;
}
