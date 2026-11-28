#pragma once

// The files of a disc image's game partition, laid out as an extraction of it would be: sys/boot.bin, sys/bi2.bin,
// sys/apploader.img, sys/main.dol, sys/fst.bin, and files/<the FST's tree>.

#include "disc/disc_image.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace DiscImage {

struct DiscFile {
    std::string path;     // "sys/boot.bin", "files/sound/strm/x.brstm" (generic separators, as on the disc)
    uint64_t offset = 0;  // in the partition's data
    uint32_t size = 0;
};

class FileSystem {
public:
    // Opens the image and reads its file table. On failure returns null and fills error/message.
    static std::unique_ptr<FileSystem> Open(const std::filesystem::path& image, OpenError* error = nullptr,
                                            std::string* message = nullptr);
    static std::unique_ptr<FileSystem> FromData(std::unique_ptr<PartitionData> data, Format format,
                                                std::string* message = nullptr);

    Format format() const { return m_format; }
    std::string GameId() const;
    int Revision() const;

    // The five sys files first, then the FST's files in table order.
    const std::vector<DiscFile>& Files() const { return m_files; }
    // ASCII case-insensitive, like the console's FST lookup; '/' or '\' separators.
    const DiscFile* Find(const std::string& path) const;

    bool Read(const DiscFile& file, uint64_t offset, size_t length, uint8_t* dst);
    bool ReadAll(const DiscFile& file, std::vector<uint8_t>& out);
    PartitionData& Data() { return *m_data; }
    void AllowWorkers(bool allow) { m_data->AllowWorkers(allow); }

private:
    static constexpr uint64_t kReadAhead = 4u << 20;
    std::unique_ptr<PartitionData> m_data;
    Format m_format = Format::Iso;
    uint8_t m_header[8] = {};
    std::vector<DiscFile> m_files;
    std::unordered_map<std::string, size_t> m_byPath;
};

}  // namespace DiscImage
