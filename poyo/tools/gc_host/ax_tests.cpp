// SPDX-License-Identifier: GPL-2.0-or-later
//
// AxHle: a command list mixing one voice (PCM16 and ADPCM from ARAM) into the output buffer, a one-shot voice
// stopping at its end, the parameter block written back.
#include "ax.h"
#include "harness.h"

#include <cstring>
#include <vector>

namespace {

constexpr uint32_t kList = 0x1000, kSetup = 0x2000, kPb = 0x3000, kSurround = 0x4000, kOut = 0x6000;

// Word offsets in the GameCube voice parameter block.
enum : uint32_t {
    kSrcType = 4, kMixerControl = 6, kRunning = 7, kMainLVol = 9, kMainRVol = 11, kVolEnv = 50, kLooping = 55,
    kFormat = 56, kEndHi = 59, kCurHi = 61, kGain = 79, kPredScale = 80, kRatioHi = 83,
};

struct Rig {
    std::vector<uint8_t> ram = std::vector<uint8_t>(1u << 20), aram = std::vector<uint8_t>(1u << 20);
    uint16_t pb[122] = {};
    gc::AxHle ax;
    Rig() {
        ax.ram = ram.data();
        ax.ramMask = 0xFFFFFu;
        ax.aram = aram.data();
        ax.aramMask = 0xFFFFFu;
        ax.writeUser = this;
        ax.write = [](void* u, uint32_t a, const void* src, uint32_t n) {
            std::memcpy(static_cast<Rig*>(u)->ram.data() + a, src, n);
        };
        ax.ucodeHash = 0x3DAF59B9u;
        pb[kSrcType] = 2;  // nearest: one input sample per output sample
        pb[kMixerControl] = 0x0003;  // main left and right
        pb[kRunning] = 1;
        pb[kMainLVol] = 0x8000;      // x1
        pb[kMainRVol] = 0x4000;      // x0.5
        pb[kVolEnv] = 0x7FFF;
        pb[kRatioHi] = 1;
    }
    void W16(uint32_t a, uint16_t v) {
        ram[a] = uint8_t(v >> 8);
        ram[a + 1] = uint8_t(v);
    }
    uint16_t R16(uint32_t a) const { return uint16_t((ram[a] << 8) | ram[a + 1]); }
    void Set32(uint32_t word, uint32_t v) {
        pb[word] = uint16_t(v >> 16);
        pb[word + 1] = uint16_t(v);
    }
    // SETUP (buses from zero), the voice, PROCESS, OUTPUT, END.
    void Run() {
        for (uint32_t i = 0; i < 122; ++i) W16(kPb + 2 * i, pb[i]);
        const uint16_t list[] = {0x0000, 0, uint16_t(kSetup), 0x0002, 0, uint16_t(kPb), 0x0003,
                                 0x000E, 0, uint16_t(kSurround), 0, uint16_t(kOut), 0x000F};
        for (uint32_t i = 0; i < std::size(list); ++i) W16(kList + 2 * i, list[i]);
        ax.RunList(kList, std::size(list));
    }
    int16_t Left(uint32_t i) const { return int16_t(R16(kOut + 4 * i + 2)); }
    int16_t Right(uint32_t i) const { return int16_t(R16(kOut + 4 * i)); }
};

int Env(int s) { return (s * 0x7FFF) >> 15; }  // the volume envelope at 0x7FFF

}  // namespace

TEST(ax_pcm16_voice_mixed_to_output) {
    Rig r;
    for (uint32_t i = 0; i < 200; ++i) {  // samples at ARAM 0x1000 (16-bit address 0x800)
        const int16_t s = int16_t(int(i) * 97 - 9000);
        r.aram[0x1000 + 2 * i] = uint8_t(uint16_t(s) >> 8);
        r.aram[0x1000 + 2 * i + 1] = uint8_t(s);
    }
    r.pb[kFormat] = 0x000A;  // PCM16
    r.pb[kGain] = 0x0800;    // x1 at the 2048 gain scale
    r.Set32(kCurHi, 0x800);
    r.Set32(kEndHi, 0x800 + 199);
    r.Run();
    for (uint32_t i = 0; i < 160; ++i) {
        const int v = Env(int(i) * 97 - 9000);
        CHECK_EQ(r.Left(i), v);
        CHECK_EQ(r.Right(i), (v * 0x4000) >> 15);
    }
    // Written back: 160 samples on, still running.
    CHECK_EQ(r.R16(kPb + 2 * kRunning), 1u);
    CHECK_EQ((uint32_t(r.R16(kPb + 2 * kCurHi)) << 16) | r.R16(kPb + 2 * (kCurHi + 1)), 0x800u + 160);
}

TEST(ax_one_shot_voice_stops_at_end) {
    Rig r;
    for (uint32_t i = 0; i < 100; ++i) {
        r.aram[0x1000 + 2 * i] = 0x10;  // 0x1000
        r.aram[0x1000 + 2 * i + 1] = 0x00;
    }
    r.pb[kFormat] = 0x000A;
    r.pb[kGain] = 0x0800;
    r.pb[kLooping] = 0;
    r.Set32(kCurHi, 0x800);
    r.Set32(kEndHi, 0x800 + 99);
    r.Run();
    for (uint32_t i = 0; i < 100; ++i) CHECK_EQ(r.Left(i), Env(0x1000));
    for (uint32_t i = 100; i < 160; ++i) CHECK_EQ(r.Left(i), 0);
    CHECK_EQ(r.R16(kPb + 2 * kRunning), 0u);
}

TEST(ax_adpcm_frames_and_headers) {
    Rig r;
    // Two 8-byte frames at ARAM 0x100 (nibble address 0x200): a header (coefficient pair 0, scale 1 << n) and 14
    // nibbles. With zero coefficients a sample is scale * the signed nibble.
    const uint8_t nibbles[14] = {1, 2, 3, 4, 5, 6, 7, 9, 10, 11, 12, 13, 14, 15};
    for (int f = 0; f < 2; ++f) {
        r.aram[0x100 + 8 * f] = uint8_t(f);  // scale 1, then 2
        for (int k = 0; k < 7; ++k) r.aram[0x100 + 8 * f + 1 + k] = uint8_t((nibbles[2 * k] << 4) | nibbles[2 * k + 1]);
    }
    r.pb[kFormat] = 0x0000;
    r.pb[kPredScale] = 0x00;  // the first frame's header
    r.Set32(kCurHi, 0x202);   // past the header
    r.Set32(kEndHi, 0x2FFF);
    r.Run();
    for (int f = 0; f < 2; ++f)
        for (int k = 0; k < 14; ++k) {
            const int n = nibbles[k] >= 8 ? nibbles[k] - 16 : nibbles[k];
            CHECK_EQ(r.Left(uint32_t(14 * f + k)), Env(n << f));
        }
}
