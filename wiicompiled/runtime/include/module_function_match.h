// Where a module's functions are in a mod's copy of it (hle/brawl_modules.cpp RedirectHome). The translation holds the
// disc's module at its home; a mod's module linked in place keeps the disc's code layout and patches it: Project+'s
// sora_enemy branches to hooks appended to its text, its sora_adv_stage and fighters rewrite some functions in place,
// longer or shorter, so the functions after them shift. Each home function is looked for in the mod's section by the
// shape of its first words, which relocation leaves alone wherever either copy was linked.
#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

namespace ModuleFunctionMatch {

// A word with what a relocation writes left out: a b/bl's displacement, the low half of anything else.
inline uint32_t CodeShape(uint32_t word) { return word & ((word >> 26) == 18u ? 0xFC000003u : 0xFFFF0000u); }
// A plain branch where the disc has none: a mod's hook in place of an instruction, which matches anything.
inline bool HookBranch(uint32_t word) { return (word >> 26) == 18u && (word & 3u) == 0; }

inline uint32_t BigEndian32(const uint8_t* p) {
    return uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | p[3];
}

// Whether the code at `place` starts as the function at `home` does, over `words` words (guest byte order).
inline bool SameFunctionStart(const uint8_t* home, const uint8_t* place, uint32_t words) {
    uint32_t matched = 0;
    for (uint32_t k = 0; k < words; ++k) {
        const uint32_t h = BigEndian32(home + k * 4u), p = BigEndian32(place + k * 4u);
        if (CodeShape(h) == CodeShape(p)) {
            ++matched;
        } else if (!HookBranch(p) || (h >> 26) == 18u) {
            return false;
        }
    }
    return matched != 0;
}

constexpr uint32_t kNotFound = UINT32_MAX;

struct Move {
    uint32_t homeOffset;
    uint32_t placeOffset;  // kNotFound: no such function in place
};

struct Result {
    std::vector<Move> moves;  // the functions not at their own offset, by home offset
    uint32_t same = 0, moved = 0, missing = 0;
};

constexpr uint32_t kWords = 8;        // compared at each function's start (fewer when the function is shorter)
constexpr int64_t kSearch = 0x800;    // bytes either way of where the shift so far puts a moved function

// home/homeSize: the disc's code section; place/placeSize: the mod's section that starts where it does;
// functions: the offsets of the home's functions in it, ascending. A function that moved is looked for after the last
// one found, nearest first to where the shift so far puts it: a short function's first words can be another's too.
inline Result Match(const uint8_t* home, uint32_t homeSize, const uint8_t* place, uint32_t placeSize,
                    const std::vector<uint32_t>& functions) {
    Result result;
    int64_t shift = 0, last = -4;
    for (size_t f = 0; f < functions.size(); ++f) {
        const uint32_t at = functions[f];
        if (at >= homeSize) break;
        const uint32_t next = f + 1 < functions.size() ? std::min(functions[f + 1], homeSize) : homeSize;
        const uint32_t words = std::min(kWords, (next - at) / 4u);
        if (words == 0) continue;
        const auto matchesAt = [&](int64_t to) {
            return to > last && to + int64_t{words} * 4 <= int64_t{placeSize} &&
                   SameFunctionStart(home + at, place + to, words);
        };
        if (int64_t{at} + int64_t{words} * 4 <= int64_t{placeSize} && SameFunctionStart(home + at, place + at, words)) {
            ++result.same;
            last = at;
            shift = 0;
            continue;
        }
        int64_t found = -1;
        const int64_t center = int64_t{at} + shift;
        if (shift != 0 && matchesAt(center)) found = center;
        for (int64_t d = 4; d <= kSearch && found < 0; d += 4) {
            if (matchesAt(center - d)) found = center - d;
            else if (matchesAt(center + d)) found = center + d;
        }
        if (found < 0) {
            ++result.missing;
            result.moves.push_back({at, kNotFound});
            continue;
        }
        ++result.moved;
        last = found;
        shift = found - at;
        result.moves.push_back({at, static_cast<uint32_t>(found)});
    }
    return result;
}

}  // namespace ModuleFunctionMatch
