#pragma once

#include "disc/disc_image.h"

#include <cstdint>
#include <memory>

namespace DiscImage::Detail {

constexpr uint64_t kClusterSize = 0x8000;      // a Wii disc sector, hashes included
constexpr uint64_t kClusterDataSize = 0x7C00;  // the data in one
constexpr uint64_t kClusterHashSize = 0x400;
constexpr uint64_t kGroupDataSize = kClusterDataSize * 64;  // the data under one H2 table (2 MiB on the disc)

inline uint32_t ReadBe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) << 24 | static_cast<uint32_t>(p[1]) << 16 | static_cast<uint32_t>(p[2]) << 8 |
           p[3];
}
inline uint16_t ReadBe16(const uint8_t* p) { return static_cast<uint16_t>(p[0] << 8 | p[1]); }
inline uint64_t ReadBe64(const uint8_t* p) {
    return static_cast<uint64_t>(ReadBe32(p)) << 32 | ReadBe32(p + 4);
}
inline uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[3]) << 24 | static_cast<uint32_t>(p[2]) << 16 | static_cast<uint32_t>(p[1]) << 8 |
           p[0];
}
inline uint64_t ReadLe64(const uint8_t* p) {
    return static_cast<uint64_t>(ReadLe32(p + 4)) << 32 | ReadLe32(p);
}

// The raw (still encrypted) bytes of a disc behind a container. Unstored blocks read as zeros.
class RawDisc {
public:
    virtual ~RawDisc() = default;
    virtual bool Read(uint64_t offset, size_t length, uint8_t* dst) = 0;
    // How far the disc's bytes reach: the file for a plain image, the block map for the others.
    virtual uint64_t Size() const = 0;
};

std::unique_ptr<RawDisc> OpenIso(std::unique_ptr<HostFile> file);
std::unique_ptr<RawDisc> OpenCiso(std::unique_ptr<HostFile> file, std::string& error);
std::unique_ptr<RawDisc> OpenWbfs(std::unique_ptr<HostFile> file, std::string& error);
std::unique_ptr<RawDisc> OpenGcz(std::unique_ptr<HostFile> file, OpenError& kind, std::string& error);

// The game partition of a raw disc, decrypted.
OpenResult OpenWiiPartition(std::unique_ptr<RawDisc> disc, Format format);

OpenResult OpenWiaRvz(std::unique_ptr<HostFile> file, bool rvz);

}  // namespace DiscImage::Detail
