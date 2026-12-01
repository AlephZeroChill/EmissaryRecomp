#include "disc/disc_fs.h"

#include "disc_internal.h"

#include <algorithm>
#include <cstring>

namespace DiscImage {
namespace {

std::string LookupKey(const std::string& path) {
    std::string key;
    key.reserve(path.size());
    for (const char c : path) {
        key.push_back(c == '\\' ? '/' : (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c);
    }
    while (!key.empty() && key.front() == '/') {
        key.erase(key.begin());
    }
    return key;
}

}  // namespace

std::unique_ptr<FileSystem> FileSystem::Open(const std::filesystem::path& image, OpenError* error,
                                             std::string* message) {
    OpenResult opened = DiscImage::Open(image);
    if (!opened.data) {
        if (error) *error = opened.error;
        if (message) *message = opened.message;
        return nullptr;
    }
    std::unique_ptr<FileSystem> fs = FromData(std::move(opened.data), opened.format, message);
    if (!fs && error) {
        *error = OpenError::Damaged;
    }
    return fs;
}

std::unique_ptr<FileSystem> FileSystem::FromData(std::unique_ptr<PartitionData> data, Format format,
                                                 std::string* message) {
    using Detail::ReadBe32;
    const auto fail = [&](const char* text) -> std::unique_ptr<FileSystem> {
        if (message) *message = text;
        return nullptr;
    };
    auto fs = std::unique_ptr<FileSystem>(new FileSystem());
    fs->m_format = format;
    uint8_t boot[0x440];
    if (!data->Read(0, sizeof(boot), boot)) {
        return fail("boot.bin can't be read");
    }
    std::memcpy(fs->m_header, boot, sizeof(fs->m_header));
    // Wii partitions store these offsets >> 2.
    const uint64_t dolOffset = uint64_t{ReadBe32(boot + 0x420)} << 2;
    const uint64_t fstOffset = uint64_t{ReadBe32(boot + 0x424)} << 2;
    const uint64_t fstSize = uint64_t{ReadBe32(boot + 0x428)} << 2;
    if (fstSize < 12 || fstSize > (16u << 20)) {
        return fail("the disc's file table is damaged");
    }

    uint8_t dol[0x100];
    if (!data->Read(dolOffset, sizeof(dol), dol)) {
        return fail("main.dol can't be read");
    }
    uint64_t dolSize = 0x100;
    for (int i = 0; i < 18; ++i) {
        const uint32_t size = ReadBe32(dol + 0x90 + 4 * i);
        if (size != 0) {
            dolSize = std::max<uint64_t>(dolSize, uint64_t{ReadBe32(dol + 4 * i)} + size);
        }
    }
    uint8_t apploader[0x20];
    if (!data->Read(0x2440, sizeof(apploader), apploader)) {
        return fail("apploader.img can't be read");
    }
    const uint64_t apploaderSize = 0x20 + uint64_t{ReadBe32(apploader + 0x14)} + ReadBe32(apploader + 0x18);

    std::vector<uint8_t> fst(static_cast<size_t>(fstSize));
    if (!data->Read(fstOffset, fst.size(), fst.data())) {
        return fail("the disc's file table can't be read");
    }
    const uint32_t entries = ReadBe32(&fst[8]);
    if (entries == 0 || uint64_t{entries} * 12 > fst.size()) {
        return fail("the disc's file table is damaged");
    }

    auto& files = fs->m_files;
    files.push_back({"sys/boot.bin", 0, 0x440});
    files.push_back({"sys/bi2.bin", 0x440, 0x2000});
    files.push_back({"sys/apploader.img", 0x2440, static_cast<uint32_t>(apploaderSize)});
    files.push_back({"sys/main.dol", dolOffset, static_cast<uint32_t>(dolSize)});
    files.push_back({"sys/fst.bin", fstOffset, static_cast<uint32_t>(fstSize)});

    const size_t names = size_t{entries} * 12;
    struct Frame {
        uint32_t end;
        std::string path;
    };
    std::vector<Frame> stack{{entries, "files"}};
    for (uint32_t i = 1; i < entries; ++i) {
        while (stack.size() > 1 && i >= stack.back().end) {
            stack.pop_back();
        }
        const uint8_t* entry = &fst[i * size_t{12}];
        const uint32_t nameOffset = ReadBe32(entry) & 0x00FFFFFFu;
        if (names + nameOffset >= fst.size()) {
            return fail("the disc's file table is damaged");
        }
        const char* begin = reinterpret_cast<const char*>(&fst[names + nameOffset]);
        const size_t limit = fst.size() - names - nameOffset;
        const std::string name(begin, strnlen(begin, limit));
        if (name.empty() || name == "." || name == ".." || name.find_first_of("/\\") != std::string::npos) {
            return fail("the disc's file table has an unsafe file name");
        }
        const std::string path = stack.back().path + "/" + name;
        if (entry[0] != 0) {
            const uint32_t end = ReadBe32(entry + 8);
            if (end <= i || end > stack.back().end || stack.size() > 64) {
                return fail("the disc's file table is damaged");
            }
            stack.push_back({end, path});
            continue;
        }
        const uint64_t offset = uint64_t{ReadBe32(entry + 4)} << 2;
        const uint32_t size = ReadBe32(entry + 8);
        files.push_back({path, offset, size});
    }
    for (const DiscFile& file : files) {
        if (file.offset > data->Size() || file.size > data->Size() - file.offset) {
            return fail("a file on the disc lies outside the game partition");
        }
    }
    for (size_t i = 0; i < files.size(); ++i) {
        fs->m_byPath.emplace(LookupKey(files[i].path), i);
    }
    fs->m_data = std::move(data);
    return fs;
}

std::string FileSystem::GameId() const { return std::string(reinterpret_cast<const char*>(m_header), 6); }

int FileSystem::Revision() const { return m_header[7]; }

const DiscFile* FileSystem::Find(const std::string& path) const {
    const auto it = m_byPath.find(LookupKey(path));
    return it == m_byPath.end() ? nullptr : &m_files[it->second];
}

bool FileSystem::Read(const DiscFile& file, uint64_t offset, size_t length, uint8_t* dst) {
    if (offset > file.size || length > file.size - offset) {
        return false;
    }
    if (length == 0) {
        return true;
    }
    // Files are read front to back in pieces: let the reader get on with what follows this one.
    if (const uint64_t end = offset + length; end < file.size) {
        m_data->ReadAhead(file.offset + end, std::min<uint64_t>(file.size - end, kReadAhead));
    }
    return m_data->Read(file.offset + offset, length, dst);
}

bool FileSystem::ReadAll(const DiscFile& file, std::vector<uint8_t>& out) {
    out.resize(file.size);
    return Read(file, 0, file.size, out.data());
}

}  // namespace DiscImage
