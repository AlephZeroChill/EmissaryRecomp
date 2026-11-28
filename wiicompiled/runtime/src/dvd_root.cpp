#include "dvd_root.h"

#include <cstdio>
#include <map>
#include <mutex>

namespace DvdRoot {
namespace {

std::mutex g_sharedMutex;
std::map<std::filesystem::path, std::unique_ptr<DiscImage::FileSystem>> g_shared;

DiscImage::FileSystem* SharedReader(const std::filesystem::path& image) {
    auto& reader = g_shared[image];
    if (!reader) {
        reader = OpenImage(image);
    }
    return reader.get();
}

}  // namespace

bool IsImage(const std::filesystem::path& root) {
    std::error_code ec;
    return !root.empty() && std::filesystem::is_regular_file(root, ec) && !ec;
}

std::unique_ptr<DiscImage::FileSystem> OpenImage(const std::filesystem::path& image, std::string* message) {
    return DiscImage::FileSystem::Open(image, nullptr, message);
}

bool ReadImageFile(const std::filesystem::path& image, const std::string& path, std::vector<uint8_t>& out) {
    std::lock_guard lock(g_sharedMutex);
    DiscImage::FileSystem* reader = SharedReader(image);
    const DiscImage::DiscFile* file = reader ? reader->Find(path) : nullptr;
    return file && reader->ReadAll(*file, out);
}

bool ListImageFiles(const std::filesystem::path& image, std::vector<std::pair<std::string, uint64_t>>& out) {
    std::lock_guard lock(g_sharedMutex);
    DiscImage::FileSystem* reader = SharedReader(image);
    if (!reader) {
        return false;
    }
    out.clear();
    for (const DiscImage::DiscFile& file : reader->Files()) {
        out.emplace_back(file.path, file.size);
    }
    return true;
}

int Probe(const std::filesystem::path& image) {
    DiscImage::OpenError error = DiscImage::OpenError::None;
    std::string message;
    std::unique_ptr<DiscImage::FileSystem> disc;
    if (!IsImage(image)) {
        error = DiscImage::OpenError::Io;
        message = "not a file";
    } else {
        disc = DiscImage::FileSystem::Open(image, &error, &message);
    }
    if (!disc) {
        for (char& c : message) {
            if (c == '\n' || c == '\r') c = ' ';
        }
        std::printf("disc-probe: error kind=%s message=%s\n", DiscImage::OpenErrorName(error), message.c_str());
        std::fflush(stdout);
        switch (error) {
        case DiscImage::OpenError::Unsupported: return 2;
        case DiscImage::OpenError::Io: return 4;
        default: return 3;
        }
    }
    std::string id = disc->GameId();
    for (char& c : id) {
        if (static_cast<unsigned char>(c) < 0x20 || static_cast<unsigned char>(c) > 0x7E) c = '?';
    }
    std::printf("disc-probe: ok format=%s id=%s revision=%d\n", DiscImage::FormatName(disc->format()), id.c_str(),
                disc->Revision());
    std::fflush(stdout);
    return 0;
}

}  // namespace DvdRoot
