#include "base/cpu_features.h"

#include "base/base.h"

#include <cstdlib>
#include <cstring>

#if POYO_HOST_X64
#include <cpuid.h>
#endif

namespace poyopc {

namespace {

constexpr const char* kNames[] = {"sse3", "ssse3", "sse41", "sse42", "popcnt", "lzcnt",
                                  "bmi1", "bmi2",  "movbe", "avx",   "avx2",   "fma3"};
static_assert(sizeof kNames / sizeof kNames[0] == static_cast<size_t>(CpuFeature::Count));

bool* Field(CpuFeatures& c, CpuFeature f) noexcept {
    switch (f) {
        case CpuFeature::Sse3: return &c.sse3;
        case CpuFeature::Ssse3: return &c.ssse3;
        case CpuFeature::Sse41: return &c.sse41;
        case CpuFeature::Sse42: return &c.sse42;
        case CpuFeature::Popcnt: return &c.popcnt;
        case CpuFeature::Lzcnt: return &c.lzcnt;
        case CpuFeature::Bmi1: return &c.bmi1;
        case CpuFeature::Bmi2: return &c.bmi2;
        case CpuFeature::Movbe: return &c.movbe;
        case CpuFeature::Avx: return &c.avx;
        case CpuFeature::Avx2: return &c.avx2;
        case CpuFeature::Fma3: return &c.fma3;
        default: return nullptr;
    }
}

void Normalize(CpuFeatures& c) noexcept {
    if (!c.avx) c.avx2 = c.fma3 = false;
}

}  // namespace

const char* FeatureName(CpuFeature f) noexcept {
    const auto i = static_cast<size_t>(f);
    return i < static_cast<size_t>(CpuFeature::Count) ? kNames[i] : "?";
}

bool HasFeature(const CpuFeatures& c, CpuFeature f) noexcept {
    const bool* p = Field(const_cast<CpuFeatures&>(c), f);
    return p && *p;
}

void SetFeature(CpuFeatures& c, CpuFeature f, bool on) noexcept {
    if (bool* p = Field(c, f)) *p = on;
    Normalize(c);
}

CpuFeatures DetectCpuFeatures() noexcept {
    CpuFeatures c;
#if POYO_HOST_X64
    unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
    const unsigned maxLeaf = __get_cpuid_max(0, nullptr);
    if (maxLeaf >= 1 && __get_cpuid(1, &eax, &ebx, &ecx, &edx)) {
        c.sse3 = (ecx >> 0) & 1;
        c.ssse3 = (ecx >> 9) & 1;
        c.sse41 = (ecx >> 19) & 1;
        c.sse42 = (ecx >> 20) & 1;
        c.movbe = (ecx >> 22) & 1;
        c.popcnt = (ecx >> 23) & 1;
        const bool fma = (ecx >> 12) & 1, osxsave = (ecx >> 27) & 1, avx = (ecx >> 28) & 1;
        bool ymmState = false;
        if (osxsave) {
            uint32_t xcr0lo, xcr0hi;
            __asm__ __volatile__("xgetbv" : "=a"(xcr0lo), "=d"(xcr0hi) : "c"(0));
            ymmState = (xcr0lo & 6u) == 6u;  // the OS saves XMM and YMM state
        }
        c.avx = avx && ymmState;
        c.fma3 = c.avx && fma;
    }
    if (maxLeaf >= 7) {
        __cpuid_count(7, 0, eax, ebx, ecx, edx);
        c.bmi1 = (ebx >> 3) & 1;
        c.avx2 = c.avx && ((ebx >> 5) & 1);
        c.bmi2 = (ebx >> 8) & 1;
    }
    if (__get_cpuid_max(0x80000000u, nullptr) >= 0x80000001u && __get_cpuid(0x80000001u, &eax, &ebx, &ecx, &edx))
        c.lzcnt = (ecx >> 5) & 1;
#endif
    Normalize(c);
    return c;
}

CpuFeatures MaskCpuFeatures(CpuFeatures c, const char* list) noexcept {
    if (!list) return c;
    const char* p = list;
    while (*p) {
        while (*p == ',' || *p == ' ') ++p;
        const char* start = p;
        while (*p && *p != ',' && *p != ' ') ++p;
        const size_t n = static_cast<size_t>(p - start);
        if (n == 0) continue;
        if (n == 3 && std::strncmp(start, "all", 3) == 0) return CpuFeatures{};
        for (size_t i = 0; i < static_cast<size_t>(CpuFeature::Count); ++i)
            if (std::strlen(kNames[i]) == n && std::strncmp(start, kNames[i], n) == 0)
                *Field(c, static_cast<CpuFeature>(i)) = false;
    }
    Normalize(c);
    return c;
}

const CpuFeatures& HostCpuFeatures() noexcept {
    static const CpuFeatures features = MaskCpuFeatures(DetectCpuFeatures(), std::getenv("POYO_CPU_DISABLE"));
    return features;
}

}  // namespace poyopc
