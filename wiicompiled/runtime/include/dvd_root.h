#pragma once

// [paths] dvd_root names the game: an extracted DATA folder (sys/ and files/), or a disc image file
// (.iso, .ciso, .wbfs, .gcz, .wia, .rvz) whose game partition is read in place. A folder is read exactly as
// before; these helpers are the image side, with paths spelled as in an extraction ("sys/main.dol",
// "files/sound/x.brstm").

#include "disc/disc_fs.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace DvdRoot {

// A regular file is an image; anything else (a folder, nothing) is not.
bool IsImage(const std::filesystem::path& root);

// A reader of the image for one thread's own use (readers keep caches and are not thread-safe).
std::unique_ptr<DiscImage::FileSystem> OpenImage(const std::filesystem::path& image, std::string* message = nullptr);

// One file of an image by its path in an extraction; ASCII case-insensitive. Thread-safe, for occasional reads:
// the calls share one reader under a lock.
bool ReadImageFile(const std::filesystem::path& image, const std::string& path, std::vector<uint8_t>& out);

// Every file of an image (the five sys/ files, then files/...) with its size, as an extraction would hold them.
bool ListImageFiles(const std::filesystem::path& image, std::vector<std::pair<std::string, uint64_t>>& out);

// The launcher's check: game ID, revision and format of an image, or why it can't be read. Prints one line,
// "disc-probe: ok format=rvz id=RSBE01 revision=1" or "disc-probe: error kind=unsupported message=...", and
// returns the process exit code (0 readable, 2 unsupported, 3 not a disc or damaged, 4 can't open).
int Probe(const std::filesystem::path& image);

}  // namespace DvdRoot
