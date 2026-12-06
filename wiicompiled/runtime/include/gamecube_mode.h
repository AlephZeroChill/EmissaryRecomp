#pragma once

// GameCube mode: a GameCube disc image as the game folder (dvd_root) runs on Emissary's GameCube machine (Poyo's
// gc_machine: the game's own code and SDK on Poyo, the console's hardware emulated at the register level) instead of
// Brawl, with Emissary's window, settings overlay, controllers and sound. Poyo builds (MKW_POYO) only.

#include <cstdint>
#include <cstdio>
#include <filesystem>

namespace GameCubeMode {

// A plain GameCube disc image (.iso / .gcm): the GameCube magic word at 0x1C.
inline bool IsGameCubeDisc(const std::filesystem::path& image) {
    std::error_code ec;
    if (image.empty() || !std::filesystem::is_regular_file(image, ec)) return false;
#if defined(_WIN32)
    FILE* f = _wfopen(image.c_str(), L"rb");
#else
    FILE* f = std::fopen(image.c_str(), "rb");
#endif
    if (!f) return false;
    uint8_t magic[4] = {};
    const bool read = std::fseek(f, 0x1C, SEEK_SET) == 0 && std::fread(magic, 1, 4, f) == 4;
    std::fclose(f);
    return read && magic[0] == 0xC2 && magic[1] == 0x33 && magic[2] == 0x9F && magic[3] == 0x3D;
}

// Boots the disc and runs it until the window closes (which ends the process, as for Brawl). Called once Aurora, the
// display settings and the settings overlay are up. Returns an exit code when the machine cannot start or stops.
int Run(const std::filesystem::path& image);

}  // namespace GameCubeMode
