// GameCube mode (gamecube_mode.h): Poyo's GameCube machine (poyo/tools/gc_host: gc_machine) behind Emissary's own
// front end. The machine runs the disc's code on Poyo with the console's devices emulated at the register level; this
// file is what it shows and hears, and where its controllers come from:
//   * pictures: every gather-pipe run goes to Aurora's hardware FIFO decoder, and each frame (an XFB copy) is presented
//     the way Brawl's are, with the settings overlay drawn over it and the window's events handled (resizes, the
//     overlay's keys, closing);
//   * controllers: the four ports as Brawl's PADRead sees them (PAD_HLE_SampleLocalPads: SDL controllers and the
//     GameCube adapter, the keyboard, Emissary's bindings, Brawl Online's controller settings; neutral while the
//     overlay has input), into the SI's poll buffers;
//   * sound: what the audio DMA plays, into Emissary's audio backend (its volume, its output-queue control).
#include "gamecube_mode.h"

#include "audio_backend.h"
#include "aurora_events.h"
#include "display_settings.h"
#include "frame_input.h"
#include "runtime_config.h"
#include "runtime_log.h"
#include "settings_overlay.h"

#include "machine.h"

#include <aurora/aurora.h>
#include <aurora/gfx.h>

#include <chrono>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>

void PAD_HLE_SampleLocalPads(FrameInput::GcPad* pads);  // hle/input/pad.cpp
extern "C" uint32_t PAD__Init_HLE();                    // hle/input/pad.cpp: PADInit and the keyboard's bindings
extern "C" void aurora_gx_keep_efb_once();

namespace GameCubeMode {
namespace {

class RuntimeFrontend final : public gc::Frontend {
public:
    explicit RuntimeFrontend(uint8_t* mem1) {
        // A GameCube has 24 MiB of MEM1 and no MEM2: Aurora reads display lists, vertex arrays and textures there.
        aurora_set_guest_ram_banks(mem1, 24u << 20, nullptr, 0);
        PAD__Init_HLE();
        // No title card to press through: the game's own boot is the first thing on screen.
        settings_overlay::NotifyStrapInputAccepted();
        // GameCube games draw 4:3 (Brawl's default, fill, would stretch them); the overlay can change it.
        DisplaySettings::Settings display = DisplaySettings::Latest();
        display.aspect = DisplaySettings::kAspect4x3;
        DisplaySettings::Request(display);
        Begin();
    }

    void Fifo(const uint8_t* bytes, uint32_t size) override { aurora_submit_guest_fifo(bytes, size); }

    // As Brawl's frame end (hle/gx/gx_copy.cpp PresentFrame): the overlay over the frame, presented as soon as it is
    // ready (the machine keeps the console's time), then the window's events and the next frame.
    bool Frame(gc::PadInput pads[4]) override {
        aurora_wait_for_frame_worker();
        settings_overlay::Draw();
        aurora_gx_keep_efb_once();  // the hardware clears the EFB only in the copies that ask to
        aurora_set_present_schedule(0, 0);
        aurora_end_frame();
        settings_overlay::AdvancePresentedFrame();
        Begin();
        FrameInput::GcPad local[4];
        PAD_HLE_SampleLocalPads(local);
        for (int port = 0; port < 4; ++port) {
            const FrameInput::GcPad& p = local[port];
            gc::PadInput in;
            if (p.connected) {
                in.buttons = p.button;
                in.stick[0] = static_cast<uint8_t>(p.stickX + 128);
                in.stick[1] = static_cast<uint8_t>(p.stickY + 128);
                in.cstick[0] = static_cast<uint8_t>(p.substickX + 128);
                in.cstick[1] = static_cast<uint8_t>(p.substickY + 128);
                in.trigger[0] = p.triggerL;
                in.trigger[1] = p.triggerR;
            }
            pads[port] = in;
        }
        return true;
    }

    // The timer thread's (the audio DMA): native left / right samples.
    void Audio(const int16_t* lr, uint32_t frames, uint32_t rate) override {
        if (rate != rate_) {
            AudioBackend::Instance().Init(rate, 2);
            rate_ = rate;
        }
        AudioBackend::Instance().PushSamplesLE16(lr, size_t{frames} * 2);
    }

private:
    // The next Aurora frame; while the window cannot present (minimized) the machine waits here. Closing the window
    // ends the process in the event handling, as for Brawl.
    static void Begin() {
        for (;;) {
            UpdateAuroraAndProcessEvents();
            if (BeginAuroraFrame()) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

    uint32_t rate_ = 0;
};

// The DSP coefficient ROM the AX voices' polyphase resampling reads: the copy beside the program (bundled for the Wii
// AX mixer), else the source tree's.
std::filesystem::path FindDspCoefficients() {
    if (const auto directory = RuntimeConfigFile::ExecutableDirectory()) {
        if (std::filesystem::is_regular_file(*directory / "dsp_coef.bin")) return *directory / "dsp_coef.bin";
    }
    for (auto base = std::filesystem::current_path(); !base.empty();) {
        const auto asset = base / "runtime" / "assets" / "dsp" / "dsp_coef.bin";
        if (std::filesystem::is_regular_file(asset)) return asset;
        const auto parent = base.parent_path();
        if (parent == base) break;
        base = parent;
    }
    return {};
}

}  // namespace

int Run(const std::filesystem::path& image) {
    const std::string path = RuntimeConfigFile::PathToUtf8(image);
    RT_LOGF(RT_TAG_RUNTIME, "GameCube mode: %s\n", path.c_str());
    // Nothing of Brawl's runs: Aurora's hooks into Brawl's memory tracking and timing are taken back (with no
    // generation hook Aurora digests a texture's bytes to know whether they changed).
    aurora_set_frame_worker_wait_callback(nullptr);
    aurora_set_guest_write_hooks(nullptr, nullptr);
    aurora_set_guest_fine_write_hook(nullptr);

    gc::Options options;
    options.status = std::getenv("NSMBW_LOG_FPS") != nullptr;  // the machine's status line, as the fps log
    auto machine = std::make_unique<gc::Machine>();
    if (!machine->Init(path.c_str(), options)) return 2;
    if (const auto coefficients = FindDspCoefficients();
        coefficients.empty() || !machine->ax().LoadCoefficients(RuntimeConfigFile::PathToUtf8(coefficients).c_str())) {
        RT_LOGF(RT_TAG_RUNTIME, "GameCube mode: no dsp_coef.bin, polyphase voices are resampled linearly\n");
    }
    RuntimeFrontend frontend(machine->GuestRam());
    machine->frontend = &frontend;
    if (!machine->Boot()) return 2;
    return machine->Run();
}

}  // namespace GameCubeMode
