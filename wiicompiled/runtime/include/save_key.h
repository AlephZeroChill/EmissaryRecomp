#pragma once

// Which saves belong to which game (nand_path.h ManagedNandRootPath). The shared NAND in the user data folder
// belongs to the first game played with it (its record in NAND/.game); every other game gets Saves/<key>/NAND, so
// the original and a mod don't share files.
//
// A game is keyed by a fingerprint of its files (relative path and size of each). The key is taken over sys/ and
// files/ only: that is everything a disc image lists, and everything an extraction holds except the extras some
// extractors add beside them (Dolphin's Extract Entire Disc and `extract -g` write ticket.bin, tmd.bin, cert.bin,
// h3.bin and disc/), so an image and every extraction of it share one key. Runtimes before disc images keyed a
// folder on all of its files: that "legacy" key is still what a folder's saves are found and named by, so nobody's
// saves move. Every record this code writes lists the game's key, and a location is found by either key:
//
//   1. the shared NAND, when its record names the root's key or legacy key;
//   2. Saves/<key>/NAND, then Saves/<legacy>/NAND;
//   3. any Saves/<dir>/NAND whose record names the key (a folder's saves seen again as an image);
//   4. a shared NAND recorded by an earlier runtime (no key listed): its recorded root still there and of the
//      same key, or that root gone and the NAND holding this game's saves (the folder was replaced by an image
//      before this runtime ever ran it);
//   5. otherwise a new Saves/<legacy>/NAND (the shared NAND when nobody owns it yet).
//
// A location found through the legacy key or rule 4 gets the key added to its record, so rule 1 or 3 finds it
// from then on, whatever shape the game takes. A legacy key equals the key for an image and for a folder of only
// sys/ and files/ (what the launcher extracts), so for those nothing changes at all.

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace SaveKey {

using Listing = std::vector<std::pair<std::string, uint64_t>>;  // "sys/boot.bin", size

// FNV-1a 64 over the sorted (path, size as 8 little-endian bytes) pairs; "" for no files. The launcher's
// WiiSave.GameSaveKey is the same hash.
inline std::string Hash(Listing files) {
    if (files.empty()) {
        return {};
    }
    std::sort(files.begin(), files.end());
    uint64_t hash = 1469598103934665603ull;
    const auto mix = [&hash](const void* data, size_t size) {
        for (size_t i = 0; i < size; ++i) {
            hash = (hash ^ static_cast<const uint8_t*>(data)[i]) * 1099511628211ull;
        }
    };
    for (const auto& [name, size] : files) {
        mix(name.data(), name.size());
        uint8_t bytes[8];
        for (int i = 0; i < 8; ++i) {
            bytes[i] = static_cast<uint8_t>(size >> (8 * i));
        }
        mix(bytes, sizeof(bytes));
    }
    char text[17];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash));
    return text;
}

struct Keys {
    std::string key;     // sys/ and files/: the same for an image and any extraction of it
    std::string legacy;  // every file of the root, as earlier runtimes keyed it
    std::string gameId;  // boot.bin's six characters, "" when unreadable
    bool Empty() const { return key.empty(); }
};

inline Keys FromListing(const Listing& files, std::string gameId = {}) {
    Listing game;
    for (const auto& file : files) {
        if (file.first.compare(0, 4, "sys/") == 0 || file.first.compare(0, 6, "files/") == 0) {
            game.push_back(file);
        }
    }
    Keys keys;
    keys.key = Hash(std::move(game));
    keys.legacy = keys.key.empty() ? std::string() : Hash(files);
    keys.gameId = std::move(gameId);
    return keys;
}

// How an image root is read (dvd_root.h); null for a reader of folders only.
struct ImageAccess {
    bool (*isImage)(const std::filesystem::path& root);
    bool (*list)(const std::filesystem::path& image, Listing& out);
    bool (*readBootId)(const std::filesystem::path& image, std::string& gameId);
};

inline std::string PathText(const std::filesystem::path& path) {
    const auto text = path.generic_u8string();
    return std::string(text.begin(), text.end());
}

inline std::filesystem::path PathFromText(const std::string& text) {
#if defined(__cpp_char8_t)
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
#else
    return std::filesystem::u8path(text);
#endif
}

// The keys of the game at `root` (a folder, or an image when `image` says so); empty when there is none.
inline Keys OfRoot(const std::filesystem::path& root, const ImageAccess* image) {
    std::error_code ec;
    Listing files;
    std::string gameId;
    if (image && image->isImage(root)) {
        if (!image->list(root, files)) {
            return {};
        }
        image->readBootId(root, gameId);
    } else {
        if (root.empty() || !std::filesystem::is_directory(root, ec)) {
            return {};
        }
        for (std::filesystem::recursive_directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code fileError;
            if (it->is_regular_file(fileError)) {
                // Lexical: the iterator's paths are under root as written, and relative() would stat every
                // component of both paths for each of the disc's thousands of files.
                files.emplace_back(PathText(it->path().lexically_relative(root)), it->file_size(fileError));
            }
        }
        char id[6] = {};
        std::ifstream boot(root / "sys" / "boot.bin", std::ios::binary);
        if (boot.read(id, sizeof(id))) {
            gameId.assign(id, sizeof(id));
        }
    }
    return FromListing(files, std::move(gameId));
}

// A location's record (NAND/.game, Saves/<dir>/.game): the key it was made under, the root it was made for, and
// "key <key>" lines naming the keys of the games it holds (none in a record from an earlier runtime).
struct Record {
    std::string key;
    std::string root;
    std::vector<std::string> keys;

    bool Names(const std::string& k) const {
        return !k.empty() && (key == k || std::find(keys.begin(), keys.end(), k) != keys.end());
    }
    bool Known() const { return !keys.empty(); }
};

inline Record ReadRecord(const std::filesystem::path& file) {
    Record record;
    std::ifstream in(file);
    std::string line;
    for (int index = 0; std::getline(in, line); ++index) {
        // .game written on Windows ends its lines with CR LF (a text-mode stream): on Linux the CR
        // would make the same game's key differ, and its saves would go to an empty Saves/<key>/NAND.
        while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) {
            line.pop_back();
        }
        if (index == 0) {
            record.key = line;
        } else if (index == 1) {
            record.root = line;
        } else if (line.compare(0, 4, "key ") == 0 && line.size() > 4) {
            record.keys.push_back(line.substr(4));
        }
    }
    return record;
}

inline bool WriteRecord(const std::filesystem::path& file, const Record& record) {
    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    std::ofstream out(file, std::ios::trunc | std::ios::binary);
    out << record.key << "\n" << record.root << "\n";
    for (const auto& k : record.keys) {
        out << "key " << k << "\n";
    }
    out.close();
    return static_cast<bool>(out);
}

// Adds `key` to a record that doesn't name it yet (best effort: a read-only folder just finds it the long way).
inline void Remember(const std::filesystem::path& file, Record record, const std::string& key) {
    if (std::find(record.keys.begin(), record.keys.end(), key) == record.keys.end()) {
        record.keys.push_back(key);
        WriteRecord(file, record);
    }
}

// Whether a NAND holds a save of the game with this ID (title/00010000/<first four characters in hex>).
inline bool HoldsSaveOf(const std::filesystem::path& nand, const std::string& gameId) {
    if (gameId.size() < 4) {
        return false;
    }
    char hex[9];
    std::snprintf(hex, sizeof(hex), "%02x%02x%02x%02x", static_cast<unsigned char>(gameId[0]),
                  static_cast<unsigned char>(gameId[1]), static_cast<unsigned char>(gameId[2]),
                  static_cast<unsigned char>(gameId[3]));
    std::error_code ec;
    return std::filesystem::is_directory(nand / "title" / "00010000" / hex / "data", ec);
}

struct Choice {
    std::filesystem::path nand;
    const char* why = "";  // for the log
};

// The NAND for the game at `root` with these keys, under the user data folder `data` (rules at the top). Writes
// the records it relies on. `keysOf` reads another root's keys (rule 4).
inline Choice Choose(const std::filesystem::path& data, const Keys& keys, const std::filesystem::path& root,
                     const std::function<Keys(const std::filesystem::path&)>& keysOf) {
    const std::filesystem::path shared = data / "NAND";
    if (keys.Empty()) {
        return {shared, "no game to key"};
    }
    const std::string legacy = keys.legacy.empty() ? keys.key : keys.legacy;
    const auto named = [&](const Record& record) { return record.Names(keys.key) || record.Names(legacy); };
    const std::filesystem::path ownerFile = shared / ".game";
    const Record owner = ReadRecord(ownerFile);
    std::error_code ec;
    if (owner.key.empty()) {
        std::filesystem::create_directories(shared, ec);
        WriteRecord(ownerFile, Record{legacy, PathText(root), {keys.key}});
        return {shared, "first game"};
    }
    if (named(owner)) {
        Remember(ownerFile, owner, keys.key);
        return {shared, "owner"};
    }
    const std::filesystem::path saves = data / "Saves";
    for (const std::string& k : {keys.key, legacy}) {
        const std::filesystem::path dir = saves / k;
        if (std::filesystem::is_directory(dir / "NAND", ec)) {
            const Record record = ReadRecord(dir / ".game");
            Remember(dir / ".game", record.key.empty() ? Record{k, PathText(root), {}} : record, keys.key);
            return {dir / "NAND", "own saves"};
        }
    }
    for (std::filesystem::directory_iterator it(saves, ec), end; !ec && it != end; it.increment(ec)) {
        if (named(ReadRecord(it->path() / ".game")) && std::filesystem::is_directory(it->path() / "NAND", ec)) {
            return {it->path() / "NAND", "saves recorded for this game"};
        }
    }
    if (!owner.Known() && !owner.root.empty()) {
        const std::filesystem::path ownerRoot = PathFromText(owner.root);
        if (std::filesystem::exists(ownerRoot, ec)) {
            const Keys ownerKeys = keysOf(ownerRoot);
            if (!ownerKeys.Empty()) {
                Remember(ownerFile, owner, ownerKeys.key);
                if (ownerKeys.key == keys.key) {
                    return {shared, "owner's game, recorded by an earlier version"};
                }
            }
        } else if (HoldsSaveOf(shared, keys.gameId)) {
            Remember(ownerFile, owner, keys.key);
            return {shared, "owner's game gone, its saves adopted"};
        }
    }
    const std::filesystem::path own = saves / legacy;
    WriteRecord(own / ".game", Record{legacy, PathText(root), {keys.key}});
    return {own / "NAND", "new saves"};
}

}  // namespace SaveKey
