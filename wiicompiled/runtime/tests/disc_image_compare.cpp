// Checks a disc image against an extraction of it: every sys/ and files/ file read through the image reader must be
// byte-identical to the extracted file, whole and in random sub-reads. Not a ctest (it needs a game).
// Usage: mkw_disc_image_compare <extracted DATA dir> <image> [<image>...]

#include "disc/disc_fs.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace fs = std::filesystem;

static fs::path Utf8Path(const std::string& text) {
    return fs::path(std::u8string(text.begin(), text.end()));
}

static std::string Utf8(const fs::path& path) {
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

// What Dolphin's extraction writes beside sys/ and files/ that is not the partition's file system.
static bool IsPartitionMetadata(const std::string& path) {
    return path == "ticket.bin" || path == "tmd.bin" || path == "cert.bin" || path == "h3.bin" ||
           path.rfind("disc/", 0) == 0;
}

static bool ReadHost(const fs::path& path, std::vector<uint8_t>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    in.seekg(0, std::ios::end);
    out.resize(static_cast<size_t>(in.tellg()));
    in.seekg(0);
    return static_cast<bool>(in.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size())));
}

static int Compare(const fs::path& root, const fs::path& image) {
    DiscImage::OpenError error{};
    std::string message;
    const auto start = std::chrono::steady_clock::now();
    auto disc = DiscImage::FileSystem::Open(image, &error, &message);
    if (!disc) {
        std::printf("%s: open failed (%s): %s\n", Utf8(image.filename()).c_str(), DiscImage::OpenErrorName(error),
                    message.c_str());
        return 1;
    }
    const double openMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    std::mt19937_64 rng(12345);
    std::set<std::string> seen;
    size_t mismatches = 0, subReads = 0;
    uint64_t bytes = 0;
    double readSeconds = 0;
    std::vector<uint8_t> expected, actual;
    for (const DiscImage::DiscFile& file : disc->Files()) {
        seen.insert(file.path);
        if (!ReadHost(root / Utf8Path(file.path), expected)) {
            std::printf("  missing in extraction: %s\n", file.path.c_str());
            ++mismatches;
            continue;
        }
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = disc->ReadAll(file, actual);
        readSeconds += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        bytes += file.size;
        if (!ok || actual != expected) {
            std::printf("  MISMATCH %s (image %zu bytes%s, extracted %zu)\n", file.path.c_str(), actual.size(),
                        ok ? "" : ", read failed", expected.size());
            ++mismatches;
            continue;
        }
        const int samples = file.size == 0 ? 0 : 4;
        for (int i = 0; i < samples; ++i) {
            const uint64_t offset = rng() % file.size;
            const uint64_t maxLength = std::min<uint64_t>(file.size - offset, (rng() & 1) ? 0x400000 : 0x10000);
            const size_t length = static_cast<size_t>(rng() % (maxLength + 1));
            std::vector<uint8_t> part(length);
            if (!disc->Read(file, offset, length, part.data()) ||
                (length && std::memcmp(part.data(), expected.data() + offset, length) != 0)) {
                std::printf("  MISMATCH %s sub-read @%llu+%zu\n", file.path.c_str(),
                            static_cast<unsigned long long>(offset), length);
                ++mismatches;
            }
            ++subReads;
        }
    }
    size_t extra = 0;
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_regular_file()) {
            const auto rel = entry.path().lexically_relative(root).generic_u8string();
            const std::string relText(rel.begin(), rel.end());
            if (!seen.count(relText) && !IsPartitionMetadata(relText)) {
                std::printf("  only in extraction: %s\n", relText.c_str());
                ++extra;
            }
        }
    }
    std::printf("%s: %s %s rev %d, open %.1f ms, %zu files, %llu MiB in %.2f s (%.0f MiB/s), %zu sub-reads, "
                "%zu mismatches, %zu only in extraction\n",
                Utf8(image.filename()).c_str(), DiscImage::FormatName(disc->format()), disc->GameId().c_str(),
                disc->Revision(), openMs, disc->Files().size(), static_cast<unsigned long long>(bytes >> 20),
                readSeconds, (bytes / 1048576.0) / readSeconds, subReads, mismatches, extra);
    return mismatches == 0 && extra == 0 ? 0 : 1;
}

#if defined(_WIN32)
int wmain(int argc, wchar_t** argv) {
    const auto arg = [&](int i) { return fs::path(argv[i]); };
#else
int main(int argc, char** argv) {
    const auto arg = [&](int i) { return Utf8Path(argv[i]); };
#endif
    if (argc < 3) {
        std::fprintf(stderr, "usage: mkw_disc_image_compare <extracted DATA dir> <image>...\n");
        return 2;
    }
    int status = 0;
    for (int i = 2; i < argc; ++i) {
        status |= Compare(arg(1), arg(i));
    }
    return status;
}
