// SPDX-License-Identifier: GPL-2.0-or-later
//
// gc_host: boot a GameCube disc on Poyo with the hardware emulated at the register level. See README.md.
#include "machine.h"
#if GC_HOST_LIVE
#include "live.h"
#endif

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <string>

namespace {

const char kUsage[] =
    "usage: gc_host <disc.iso> [options]\n"
    "  --seconds N              stop after N seconds (default: run until killed)\n"
    "  --pads FILE              controller script: lines 'FRAME PORT BUTTONS FRAMES [X Y]' (BUTTONS: A,B,X,Y,START,\n"
    "                           Z,R,L,DUP,DDOWN,DLEFT,DRIGHT joined by commas, or -; X Y: the main stick, 0..255)\n"
    "  --dff FILE FROM COUNT    record frames FROM..FROM+COUNT-1 as a Dolphin FIFO log (aurora_dff_runner draws it)\n"
    "  --dsp-coef FILE          the DSP coefficient ROM (dsp_coef.bin) for polyphase resampling (default: next to\n"
    "                           gc_host, then the source tree's copy; linear resampling without it)\n"
#if GC_HOST_LIVE
    "  --headless               no window, sound or controllers (the machine alone, as without Aurora)\n"
    "  --vsync                  present on the display's refresh (default: as soon as a frame is ready)\n"
    "  --fullscreen             start fullscreen (Alt+Enter switches)\n"
    "  --scale N                window size in multiples of 640x480 (default 1.5)\n"
    "  --shot FRAME FILE        save the picture presented at frame FRAME as a .bmp (repeatable)\n"
    "  --wav FILE               also write the sound played to a .wav\n"
#endif
    "  --ir                     run Poyo's IR interpreter instead of native code\n"
    "  --dump-threads           print the OS thread list at exit\n"
    "  --verbose                device notes (unhandled registers and commands, apploader reads)\n";

bool LoadPads(const char* path, std::vector<gc::Machine::PadStep>& out) {
    static const std::map<std::string, uint16_t> names = {
        {"A", 0x0100}, {"B", 0x0200}, {"X", 0x0400}, {"Y", 0x0800}, {"START", 0x1000}, {"Z", 0x0010},
        {"R", 0x0020}, {"L", 0x0040}, {"DLEFT", 0x0001}, {"DRIGHT", 0x0002}, {"DDOWN", 0x0004}, {"DUP", 0x0008},
        {"-", 0}};
    FILE* f = std::fopen(path, "r");
    if (!f) return false;
    char line[256];
    while (std::fgets(line, sizeof line, f)) {
        unsigned long long frame;
        int port, x = -1, y = -1;
        char buttons[128];
        unsigned frames;
        if (line[0] == '#' || std::sscanf(line, "%llu %d %127s %u %d %d", &frame, &port, buttons, &frames, &x, &y) < 4)
            continue;
        uint16_t b = 0;
        for (char* t = std::strtok(buttons, ","); t; t = std::strtok(nullptr, ",")) {
            const auto it = names.find(t);
            if (it == names.end()) {
                std::fprintf(stderr, "%s: unknown button %s\n", path, t);
                std::fclose(f);
                return false;
            }
            b |= it->second;
        }
        out.push_back({frame, port & 3, b, frames, x, y});
    }
    std::fclose(f);
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fputs(kUsage, stderr);
        return 1;
    }
    gc::Options o;
    const char* pads = nullptr;
    std::string coef;
#if GC_HOST_LIVE
    bool headless = false;
    gc::LiveOptions live;
#endif
    for (int i = 2; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--seconds") && i + 1 < argc) o.seconds = std::atof(argv[++i]);
        else if (!std::strcmp(argv[i], "--pads") && i + 1 < argc) pads = argv[++i];
        else if (!std::strcmp(argv[i], "--dff") && i + 3 < argc) {
            o.dffPath = argv[++i];
            o.dffFrom = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
            o.dffCount = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (!std::strcmp(argv[i], "--dsp-coef") && i + 1 < argc) coef = argv[++i];
#if GC_HOST_LIVE
        else if (!std::strcmp(argv[i], "--headless")) headless = true;
        else if (!std::strcmp(argv[i], "--vsync")) live.vsync = true;
        else if (!std::strcmp(argv[i], "--fullscreen")) live.fullscreen = true;
        else if (!std::strcmp(argv[i], "--scale") && i + 1 < argc) live.scale = std::atof(argv[++i]);
        else if (!std::strcmp(argv[i], "--wav") && i + 1 < argc) live.wav = argv[++i];
        else if (!std::strcmp(argv[i], "--shot") && i + 2 < argc) {
            const uint64_t frame = std::strtoull(argv[++i], nullptr, 10);
            live.shots.emplace_back(frame, argv[++i]);
        }
#endif
        else if (!std::strcmp(argv[i], "--ir")) o.ir = true;
        else if (!std::strcmp(argv[i], "--dump-threads")) o.dumpThreads = true;
        else if (!std::strcmp(argv[i], "--verbose")) gc::g_verbose = true;
        else {
            std::fprintf(stderr, "unknown option %s\n%s", argv[i], kUsage);
            return 1;
        }
    }
    auto m = std::make_unique<gc::Machine>();
    if (pads && !LoadPads(pads, m->padScript)) {
        std::fprintf(stderr, "cannot read %s\n", pads);
        return 1;
    }
    if (!m->Init(argv[1], o)) return 2;
    if (coef.empty()) {  // next to the executable, then the source tree's
        const std::filesystem::path exe = std::filesystem::absolute(argv[0]).parent_path() / "dsp_coef.bin";
        coef = std::filesystem::exists(exe) ? exe.string() : std::string(GC_HOST_DSP_COEF);
    }
    if (!coef.empty() && !m->ax().LoadCoefficients(coef.c_str()))
        std::fprintf(stderr, "[ax] no DSP coefficients at %s: polyphase voices resampled linearly\n", coef.c_str());
#if GC_HOST_LIVE
    std::unique_ptr<gc::Frontend> frontend;
    if (!headless) {
        const std::string title = std::filesystem::path(argv[1]).stem().string();
        frontend = gc::MakeLiveFrontend(live, m->GuestRam(), title.c_str());
        if (!frontend) return 4;
        m->frontend = frontend.get();
    }
#endif
    if (!m->Boot()) return 2;
    return m->Run();
}
