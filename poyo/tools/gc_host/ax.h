// SPDX-License-Identifier: GPL-2.0-or-later
//
// gc_host: the GameCube AX microcode, emulated at the command-list level. A port of Dolphin's AX HLE
// (Source/Core/Core/HW/DSPHLE/UCodes/AX.cpp, AXVoice.h, AXStructs.h and Core/DSP/DSPAccelerator.cpp,
// Copyright 2008 Dolphin Emulator Project, GPL-2.0-or-later): the voices (ADPCM / PCM8 / PCM16 from ARAM, sample-rate
// conversion, volume envelope, low-pass filter) mixed into the main and aux buses, the aux send and return through main
// memory, and the 5 ms output buffer the audio DMA plays.
#pragma once

#include <array>
#include <cstdint>

namespace gc {

class AxHle {
public:
    // Main memory, read in place: `ram` + (physical address & ramMask). Writes go through `write` (the host's RAM
    // write, which keeps compiled code coherent).
    const uint8_t* ram = nullptr;
    uint32_t ramMask = 0x01FFFFFFu;
    void (*write)(void* user, uint32_t phys, const void* src, uint32_t size) = nullptr;
    void* writeUser = nullptr;
    // ARAM, which the voices' samples are read from.
    const uint8_t* aram = nullptr;
    uint32_t aramMask = 0x00FFFFFFu;

    // The microcode's hash (Dolphin's HashEctor): the oldest AX (0x4E8A8B21) has no low-pass filter in its voice
    // layout and another mixer-control encoding.
    uint32_t ucodeHash = 0;

    // The DSP coefficient ROM's polyphase table (dsp_coef.bin, 4 KiB); without it polyphase voices are resampled
    // linearly (as Dolphin does).
    bool LoadCoefficients(const char* path);

    // Runs the command list of `words` 16-bit words at physical `addr` (the CPU's 0xBABExxxx mail, then the address).
    void RunList(uint32_t addr, uint32_t words);

    uint64_t voicesMixed = 0;

private:
    static constexpr uint32_t kListWords = 512;
    static constexpr uint32_t kSamples = 5 * 32;  // a list mixes 5 ms at 32 kHz

    uint16_t R16(uint32_t a) const;
    uint32_t R32(uint32_t a) const;
    void Write(uint32_t a, const void* src, uint32_t size);
    void WriteS32(uint32_t a, const int* src, uint32_t count);
    void CopyList(uint32_t addr, uint32_t words);
    uint32_t MixerControl(uint32_t mc) const;

    void Setup(uint32_t addr);
    void DownloadAndMix(uint32_t addr, uint16_t volMain, uint16_t volAuxA, uint16_t volAuxB);
    void ProcessVoices(uint32_t pbAddr);
    void MixAux(int aux, uint32_t writeAddr, uint32_t readAddr);
    void UploadLrs(uint32_t addr);
    void SetMainLr(uint32_t addr);
    void Compressor(uint16_t threshold, uint16_t releaseFrames, uint32_t tableAddr);
    void Output(uint32_t lrAddr, uint32_t surroundAddr);
    void MixAuxBLr(uint32_t upAddr, uint32_t downAddr);
    void SetOppositeLr(uint32_t addr);
    void SendAuxAndMix(uint32_t auxaUp, uint32_t auxbSUp, uint32_t mainLDown, uint32_t mainRDown, uint32_t auxbLDown,
                       uint32_t auxbRDown);

    // Buses: main L R S, aux A L R S, aux B L R S.
    enum { MainL, MainR, MainS, AuxAL, AuxAR, AuxAS, AuxBL, AuxBR, AuxBS, kBuses };
    int bus_[kBuses][kSamples] = {};
    uint16_t list_[kListWords + 32] = {};
    std::array<int16_t, 0x800> coeffs_{};
    bool haveCoeffs_ = false;
    uint16_t compressorPos_ = 0;
};

}  // namespace gc
