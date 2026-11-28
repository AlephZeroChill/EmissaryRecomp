// save_key.h: an image and every extraction of it share saves, and nobody's existing saves move.
// Synthetic games only: a few files with the paths and sizes of a disc's layout.

#include "save_key.h"

#include <chrono>
#include <iostream>
#include <map>
#include <stdexcept>

namespace fs = std::filesystem;

static int g_failures = 0;
static void Check(bool condition, const char* what) {
    if (!condition) {
        std::cerr << "FAIL: " << what << "\n";
        ++g_failures;
    }
}

static void Write(const fs::path& path, size_t size, char fill = 'x') {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << std::string(size, fill);
}

// The game's files: what an image lists and the launcher extracts.
static const SaveKey::Listing kGame = {
    {"sys/boot.bin", 0x440}, {"sys/bi2.bin", 0x2000}, {"sys/apploader.img", 0x1234},
    {"sys/main.dol", 0x5000}, {"sys/fst.bin", 0x300}, {"files/a.pac", 100}, {"files/sound/b.brsar", 200},
};
// What Dolphin's Extract Entire Disc / `extract -g` adds beside them.
static const SaveKey::Listing kExtras = {
    {"ticket.bin", 0x2A4}, {"tmd.bin", 0x208}, {"cert.bin", 0xA00}, {"h3.bin", 0x18000},
    {"disc/header.bin", 0x100}, {"disc/region.bin", 0x20},
};

static void MakeFolder(const fs::path& root, const SaveKey::Listing& files, const std::string& id = "RSBE01") {
    for (const auto& [name, size] : files) {
        Write(root / name, size);
    }
    std::fstream boot(root / "sys" / "boot.bin", std::ios::in | std::ios::out | std::ios::binary);
    boot.write(id.data(), 6);
}

// A disc image: a regular file named *.iso whose listing is the game's (as dvd_root.h lists one).
static std::map<fs::path, std::pair<SaveKey::Listing, std::string>> g_images;
static const SaveKey::ImageAccess kImages{
    [](const fs::path& root) { return g_images.count(root) != 0 && fs::is_regular_file(root); },
    [](const fs::path& image, SaveKey::Listing& out) { out = g_images.at(image).first; return true; },
    [](const fs::path& image, std::string& id) { id = g_images.at(image).second; return true; },
};
static fs::path MakeImage(const fs::path& path, const std::string& id = "RSBE01") {
    Write(path, 16);
    g_images[path] = {kGame, id};
    return path;
}

static SaveKey::Keys KeysOf(const fs::path& root) { return SaveKey::OfRoot(root, &kImages); }
static SaveKey::Choice Choose(const fs::path& data, const fs::path& root) {
    return SaveKey::Choose(data, KeysOf(root), root, KeysOf);
}

// What the runtime before images did (nand_path.h then): every file of the folder, the owner's first line.
static fs::path OldRuntimeNand(const fs::path& data, const fs::path& root) {
    const std::string key = KeysOf(root).legacy;
    const fs::path shared = data / "NAND";
    SaveKey::Record owner = SaveKey::ReadRecord(shared / ".game");
    if (owner.key.empty()) {
        fs::create_directories(shared);
        std::ofstream(shared / ".game") << key << "\n" << SaveKey::PathText(root) << "\n";
        return shared;
    }
    return owner.key == key ? shared : data / "Saves" / key / "NAND";
}

static void Save(const fs::path& nand, const std::string& id = "RSBE") {
    char hex[9];
    std::snprintf(hex, sizeof(hex), "%02x%02x%02x%02x", id[0], id[1], id[2], id[3]);
    Write(nand / "title" / "00010000" / hex / "data" / "autosv0.bin", 64);
}

int main() {
    const fs::path base = fs::temp_directory_path() /
        ("wiicomp-save-key-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    int scenario = 0;
    const auto fresh = [&] { return base / std::to_string(++scenario); };
    try {
        // Keys: an image, a sys+files folder and an extract -g folder share the key; only the latter's legacy differs.
        {
            const fs::path dir = fresh();
            MakeFolder(dir / "plain", kGame);
            SaveKey::Listing full = kGame;
            full.insert(full.end(), kExtras.begin(), kExtras.end());
            MakeFolder(dir / "dolphin", full);
            const auto plain = KeysOf(dir / "plain"), dolphin = KeysOf(dir / "dolphin"),
                       image = KeysOf(MakeImage(dir / "game.iso"));
            Check(!plain.Empty() && plain.key == plain.legacy, "a sys+files folder's key is its old key");
            Check(image.key == plain.key && image.legacy == plain.key, "an image keys as its sys+files extraction");
            Check(dolphin.key == plain.key, "an extract -g folder shares the image's key");
            Check(dolphin.legacy != dolphin.key, "an extract -g folder's old key covers its extras");
            Check(plain.gameId == "RSBE01" && image.gameId == "RSBE01", "game ID read from boot.bin");
            Check(SaveKey::Hash({{"a", 1}}) == SaveKey::Hash({{"a", 1}}) && SaveKey::Hash({}).empty(), "hash basics");
            Check(KeysOf(dir / "missing").Empty(), "no root, no key");
        }

        SaveKey::Listing dolphinFiles = kGame;  // the game plus extract -g's extras
        dolphinFiles.insert(dolphinFiles.end(), kExtras.begin(), kExtras.end());

        // Nothing moves: for both folder shapes, as the only game and as a second game, the new rules pick what the
        // old runtime picked.
        for (const SaveKey::Listing* shape : {&kGame, static_cast<const SaveKey::Listing*>(&dolphinFiles)}) {
            const fs::path dir = fresh(), data = dir / "data";
            MakeFolder(dir / "other", {{"sys/boot.bin", 0x440}, {"files/z", 1}}, "SMNE01");
            MakeFolder(dir / "brawl", *shape);
            const fs::path oldOwner = OldRuntimeNand(data, dir / "other");
            const fs::path oldSecond = OldRuntimeNand(data, dir / "brawl");
            Check(Choose(data, dir / "other").nand == oldOwner, "owner stays (old record)");
            Check(Choose(data, dir / "brawl").nand == oldSecond, "second game's Saves/<key> stays");
            Check(Choose(data, dir / "brawl").nand == oldSecond, "and again with the record written");

            const fs::path dir2 = fresh(), data2 = dir2 / "data";
            MakeFolder(dir2 / "brawl", *shape);
            const fs::path old = OldRuntimeNand(data2, dir2 / "brawl");
            Check(Choose(data2, dir2 / "brawl").nand == old && old == data2 / "NAND", "first game keeps the shared NAND");
        }

        // A fresh start claims the shared NAND under the old key, so an older runtime agrees about it.
        {
            const fs::path dir = fresh(), data = dir / "data";
            MakeFolder(dir / "brawl", dolphinFiles);
            Check(Choose(data, dir / "brawl").nand == data / "NAND", "fresh start: shared NAND");
            const auto record = SaveKey::ReadRecord(data / "NAND" / ".game");
            Check(record.key == KeysOf(dir / "brawl").legacy, "owner line is the old key");
            Check(record.Names(KeysOf(dir / "brawl").key), "owner record names the key");
            Check(OldRuntimeNand(data, dir / "brawl") == data / "NAND", "an older runtime finds the same NAND");
        }

        // Folder -> image, for each folder shape, with the folder run by this runtime first, then deleted.
        for (const SaveKey::Listing* shape : {&kGame, static_cast<const SaveKey::Listing*>(&dolphinFiles)}) {
            const fs::path dir = fresh(), data = dir / "data";
            MakeFolder(dir / "brawl", *shape);
            OldRuntimeNand(data, dir / "brawl");
            Save(data / "NAND");
            Check(Choose(data, dir / "brawl").nand == data / "NAND", "folder run: owner");
            fs::remove_all(dir / "brawl");
            Check(Choose(data, MakeImage(dir / "brawl.rvz")).nand == data / "NAND", "folder -> image keeps owner's saves");
        }

        // Folder -> image straight from an older runtime's record, the folder still there.
        {
            const fs::path dir = fresh(), data = dir / "data";
            MakeFolder(dir / "brawl", dolphinFiles);
            OldRuntimeNand(data, dir / "brawl");
            Check(Choose(data, MakeImage(dir / "brawl.iso")).nand == data / "NAND", "old record, folder present: owner");
            Check(SaveKey::ReadRecord(data / "NAND" / ".game").Names(KeysOf(dir / "brawl").key), "key recorded");
            fs::remove_all(dir / "brawl");
            Check(Choose(data, dir / "brawl.iso").nand == data / "NAND", "and after the folder is deleted");
        }

        // ... the folder already deleted: the owner's saves of this game are adopted.
        {
            const fs::path dir = fresh(), data = dir / "data";
            MakeFolder(dir / "brawl", dolphinFiles);
            OldRuntimeNand(data, dir / "brawl");
            Save(data / "NAND");
            fs::remove_all(dir / "brawl");
            Check(Choose(data, MakeImage(dir / "brawl.wbfs")).nand == data / "NAND", "old record, folder gone: adopted");
        }

        // ... but not by another game, nor when the shared NAND holds no save of this one.
        {
            const fs::path dir = fresh(), data = dir / "data";
            MakeFolder(dir / "brawl", dolphinFiles);
            OldRuntimeNand(data, dir / "brawl");
            Save(data / "NAND");
            fs::remove_all(dir / "brawl");
            const auto other = Choose(data, MakeImage(dir / "other.iso", "SMNE01"));
            Check(other.nand != data / "NAND", "another game doesn't adopt the owner's saves");

            const fs::path dir2 = fresh(), data2 = dir2 / "data";
            MakeFolder(dir2 / "brawl", dolphinFiles);
            OldRuntimeNand(data2, dir2 / "brawl");
            fs::remove_all(dir2 / "brawl");
            Check(Choose(data2, MakeImage(dir2 / "brawl.iso")).nand != data2 / "NAND", "no save to adopt: own saves");
        }

        // An older runtime's owner record whose folder is another game still there: a new location, and that
        // game's key recorded so it isn't read again.
        {
            const fs::path dir = fresh(), data = dir / "data";
            MakeFolder(dir / "other", {{"sys/boot.bin", 0x440}, {"files/z", 1}}, "SMNE01");
            OldRuntimeNand(data, dir / "other");
            const auto image = MakeImage(dir / "brawl.iso");
            Check(Choose(data, image).nand == data / "Saves" / KeysOf(image).key / "NAND", "other owner: own saves");
            Check(SaveKey::ReadRecord(data / "NAND" / ".game").Names(KeysOf(dir / "other").key), "owner's key recorded");
        }

        // A second game's Saves/<old key> (extract -g folder) reached from the image once the folder ran.
        {
            const fs::path dir = fresh(), data = dir / "data";
            MakeFolder(dir / "other", {{"sys/boot.bin", 0x440}, {"files/z", 1}}, "SMNE01");
            MakeFolder(dir / "brawl", dolphinFiles);
            OldRuntimeNand(data, dir / "other");
            const fs::path old = OldRuntimeNand(data, dir / "brawl");
            Save(old);
            Check(Choose(data, dir / "brawl").nand == old, "folder run finds Saves/<old key>");
            fs::remove_all(dir / "brawl");
            Check(Choose(data, MakeImage(dir / "brawl.iso")).nand == old, "image finds the folder's Saves/<old key>");
            // And back to a folder of the other shape (the launcher's extraction).
            MakeFolder(dir / "plain", kGame);
            Check(Choose(data, dir / "plain").nand == old, "image -> sys+files folder: same saves");
        }

        // Image first, then a Dolphin extraction of it: the same saves.
        {
            const fs::path dir = fresh(), data = dir / "data";
            MakeFolder(dir / "other", {{"sys/boot.bin", 0x440}, {"files/z", 1}}, "SMNE01");
            OldRuntimeNand(data, dir / "other");
            const auto first = Choose(data, MakeImage(dir / "brawl.iso"));
            fs::create_directories(first.nand);  // as the runtime does with the choice
            MakeFolder(dir / "brawl", dolphinFiles);
            Check(Choose(data, dir / "brawl").nand == first.nand, "image -> extract -g folder: same saves");
        }
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << "\n";
        ++g_failures;
    }
    std::error_code ec;
    fs::remove_all(base, ec);
    if (g_failures == 0) {
        std::cout << "save_key_tests: all passed (" << scenario << " scenarios)\n";
    }
    return g_failures == 0 ? 0 : 1;
}
