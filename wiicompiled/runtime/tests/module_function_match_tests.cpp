// ModuleFunctionMatch (module_function_match.h): a mod's copy of a module, relocated elsewhere, hooked, with functions
// rewritten longer, shorter or gone, and where each of the disc's functions is in it.
#include "module_function_match.h"

#include <cstdio>
#include <cstring>

namespace {

int g_failures = 0;
void Check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++g_failures;
    }
}

// A function of n words: stwu r1,-x(r1); mflr r0; body words whose registers `tag` makes its own; blr.
std::vector<uint32_t> Function(uint32_t tag, uint32_t n) {
    std::vector<uint32_t> f = {0x9421FFF0u, 0x7C0802A6u};
    for (uint32_t k = 2; k + 1 < n; ++k) f.push_back(0x38000000u | ((tag * 37u + k) & 0x3FFu) << 16 | k);
    f.push_back(0x4E800020u);
    return f;
}

std::vector<uint8_t> Bytes(const std::vector<uint32_t>& words) {
    std::vector<uint8_t> out;
    for (uint32_t w : words) {
        out.push_back(static_cast<uint8_t>(w >> 24));
        out.push_back(static_cast<uint8_t>(w >> 16));
        out.push_back(static_cast<uint8_t>(w >> 8));
        out.push_back(static_cast<uint8_t>(w));
    }
    return out;
}

// What relocation at another address does to a word: a bl's displacement, the low half of an addi/lis.
uint32_t Relocated(uint32_t w, uint32_t salt) {
    if ((w >> 26) == 18u) return (w & 0xFC000003u) | ((w + salt * 4u) & 0x03FFFFFCu);
    if ((w >> 26) == 14u || (w >> 26) == 15u) return (w & 0xFFFF0000u) | ((w + salt) & 0xFFFFu);
    return w;
}

const ModuleFunctionMatch::Move* MoveFor(const ModuleFunctionMatch::Result& r, uint32_t home) {
    for (const auto& m : r.moves)
        if (m.homeOffset == home) return &m;
    return nullptr;
}

}  // namespace

int main() {
    using namespace ModuleFunctionMatch;
    // The disc's section: 40 functions of 6..20 words, each with a bl and an addi a relocation fills.
    std::vector<uint32_t> home;
    std::vector<uint32_t> starts;
    for (uint32_t i = 0; i < 40; ++i) {
        starts.push_back(static_cast<uint32_t>(home.size() * 4));
        auto f = Function(i, 6 + i % 15);
        f[2] = 0x48000001u | ((i * 0x40u) & 0x03FFFFFCu);  // bl
        f[3] = 0x38630000u | (i * 8u);                     // addi r3,r3,lo
        home.insert(home.end(), f.begin(), f.end());
    }
    const auto homeBytes = Bytes(home);
    const uint32_t homeSize = static_cast<uint32_t>(homeBytes.size());

    // Same layout, relocated elsewhere, hooks on two words (one a function's first) and code appended: all same.
    {
        std::vector<uint32_t> place;
        for (uint32_t w : home) place.push_back(Relocated(w, 0x1234));
        place[starts[5] / 4] = 0x48001000u;      // hook at an entry
        place[starts[9] / 4 + 4] = 0x48002000u;  // hook inside
        for (uint32_t k = 0; k < 50; ++k) place.push_back(0x60000000u);
        const auto bytes = Bytes(place);
        const auto r = Match(homeBytes.data(), homeSize, bytes.data(), static_cast<uint32_t>(bytes.size()), starts);
        Check(r.same == 40 && r.moved == 0 && r.missing == 0 && r.moves.empty(),
              "relocated, hooked and appended: every function at its own offset");
    }

    // Function 10 rewritten 7 words longer, function 20 3 words shorter, function 30 gone: the ones after each shift.
    {
        std::vector<uint32_t> place;
        for (uint32_t i = 0; i < 40; ++i) {
            const uint32_t from = starts[i] / 4, to = i + 1 < 40 ? starts[i + 1] / 4 : static_cast<uint32_t>(home.size());
            std::vector<uint32_t> f(home.begin() + from, home.begin() + to);
            if (i == 10) f = Function(1000, static_cast<uint32_t>(f.size()) + 7);
            if (i == 20) f = Function(2000, static_cast<uint32_t>(f.size()) - 3);
            if (i == 30) f = Function(3000, static_cast<uint32_t>(f.size()));
            for (uint32_t w : f) place.push_back(Relocated(w, 0x777));
        }
        const auto bytes = Bytes(place);
        const auto r = Match(homeBytes.data(), homeSize, bytes.data(), static_cast<uint32_t>(bytes.size()), starts);
        Check(r.missing == 3, "the three rewritten functions are not found");
        Check(r.same == 10 + 0, "the functions before the first rewrite stay at their offsets");
        Check(r.moved == 27, "every function after a rewrite is found shifted");
        const auto* m11 = MoveFor(r, starts[11]);
        Check(m11 != nullptr && m11->placeOffset == starts[11] + 28, "function 11 is 7 words later");
        const auto* m21 = MoveFor(r, starts[21]);
        Check(m21 != nullptr && m21->placeOffset == starts[21] + 16, "function 21 is 4 words later (+7 -3)");
        const auto* m30 = MoveFor(r, starts[30]);
        Check(m30 != nullptr && m30->placeOffset == kNotFound, "function 30 is not found");
        const auto* m39 = MoveFor(r, starts[39]);
        Check(m39 != nullptr && m39->placeOffset == starts[39] + 16, "the last function follows the shift");
    }

    // An unrelated section of the same size: next to nothing found.
    {
        std::vector<uint32_t> place;
        for (uint32_t i = 0; i < home.size(); ++i) place.push_back(0x7C000000u | (i * 0x2D7u & 0x03FFFFFEu));
        const auto bytes = Bytes(place);
        const auto r = Match(homeBytes.data(), homeSize, bytes.data(), static_cast<uint32_t>(bytes.size()), starts);
        Check(r.same + r.moved < starts.size() / 2, "an unrelated section matches less than half");
    }

    // A shorter section: functions past its end are not found, and nothing is read past it.
    {
        const auto r = Match(homeBytes.data(), homeSize, homeBytes.data(), starts[20], starts);
        Check(r.same == 20 && r.missing == 20, "a section that ends early keeps the functions it holds");
    }

    if (g_failures == 0) std::printf("module_function_match_tests: all passed\n");
    return g_failures == 0 ? 0 : 1;
}
