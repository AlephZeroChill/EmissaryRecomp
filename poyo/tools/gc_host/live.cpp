// SPDX-License-Identifier: GPL-2.0-or-later
//
// gc_host's live front end (live.h). Aurora decodes the GX FIFO as the graphics processor would (its hardware command
// processor: CP / BP / XF registers, display lists, EFB copies) from the bytes the game writes to the gather pipe,
// reading guest memory in place; a frame is presented at each XFB copy. The audio DMA's samples go to an SDL audio
// stream; controllers and the keyboard are read through Aurora's PAD at every frame.
#include "live.h"

#include <aurora/aurora.h>
#include <aurora/event.h>
#include <aurora/gfx.h>
#include <dolphin/pad.h>

#include <SDL3/SDL.h>

#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

extern "C" void aurora_gx_keep_efb_once();

namespace gc {

namespace {

class Live final : public Frontend {
public:
    bool Init(const LiveOptions& o, uint8_t* mem1, const char* title);
    ~Live() override;
    void Fifo(const uint8_t* bytes, uint32_t size) override { aurora_submit_guest_fifo(bytes, size); }
    bool Frame(PadInput pads[4]) override;
    void Audio(const int16_t* lr, uint32_t frames, uint32_t rate) override;

private:
    bool Begin();
    void KeyboardDefaults();

    std::string dataDir_, title_;
    std::vector<std::pair<uint64_t, std::string>> shots_;
    uint64_t frames_ = 0;
    bool initialized_ = false;
    std::mutex audioMu_;
    SDL_AudioStream* audio_ = nullptr;
    uint32_t audioRate_ = 0;
    FILE* wav_ = nullptr;
    uint32_t wavRate_ = 0, wavBytes_ = 0;
    void WavHeader();
};

bool Live::Init(const LiveOptions& o, uint8_t* mem1, const char* title) {
    title_ = std::string("gc_host - ") + title;
    shots_ = o.shots;
    if (char* pref = SDL_GetPrefPath(nullptr, "gc_host")) {  // pipeline cache, controller bindings
        dataDir_ = pref;
        SDL_free(pref);
    } else {
        dataDir_ = ".";
    }
    AuroraConfig config{};
    config.appName = title_.c_str();
    config.userPath = dataDir_.c_str();
    config.cachePath = dataDir_.c_str();
    config.resourcesPath = dataDir_.c_str();
    config.desiredBackend = BACKEND_AUTO;
    config.windowWidth = static_cast<uint32_t>(640 * o.scale);
    config.windowHeight = static_cast<uint32_t>(480 * o.scale);
    config.startFullscreen = o.fullscreen;
    // Controllers keep playing while another window has focus (a window started from a terminal or a launcher may
    // never get it on Wayland), as Emissary's own window does.
    config.allowJoystickBackgroundEvents = true;
    config.msaa = 1;
    config.maxTextureAnisotropy = 16;
    config.logLevel = LOG_WARNING;
    config.logCallback = [](AuroraLogLevel level, const char* module, const char* msg, unsigned len) {
        if (level >= LOG_WARNING) std::fprintf(stderr, "[aurora:%s] %.*s\n", module, static_cast<int>(len), msg);
    };
    config.mem1Size = 0;  // guest memory is Poyo's, handed over below
    config.mem2Size = 0;
    const AuroraInfo info = aurora_initialize(0, nullptr, &config);
    if (info.initializationStatus != AURORA_INITIALIZATION_SUCCESS) {
        std::fprintf(stderr, "[live] no graphics: %s\n", info.initializationError ? info.initializationError : "unknown");
        return false;
    }
    initialized_ = true;
    std::fprintf(stderr, "[live] %s\n", info.gpuName ? info.gpuName : "graphics ready");
    // A GameCube has 24 MiB of MEM1 and no MEM2: Aurora masks physical addresses to the 26-bit bus.
    aurora_set_guest_ram_banks(mem1, 24u << 20, nullptr, 0);
    aurora_set_vsync(o.vsync);

    PADInit();
    KeyboardDefaults();

    if (SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        const SDL_AudioSpec spec{SDL_AUDIO_S16, 2, 32000};
        audio_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
        if (audio_) {
            audioRate_ = 32000;
            SDL_ResumeAudioStreamDevice(audio_);
        }
    }
    if (!audio_) std::fprintf(stderr, "[live] no sound: %s\n", SDL_GetError());
    if (!o.wav.empty() && !(wav_ = std::fopen(o.wav.c_str(), "wb"))) std::fprintf(stderr, "[live] cannot write %s\n", o.wav.c_str());
    return Begin();
}

Live::~Live() {
    {
        std::lock_guard l(audioMu_);
        if (audio_) SDL_DestroyAudioStream(audio_);
        audio_ = nullptr;
        if (wav_) {
            WavHeader();
            std::fclose(wav_);
        }
    }
    if (initialized_) aurora_shutdown();
}

// The keyboard plays port 1 when no bindings were saved (Dolphin's defaults): the arrows are the main stick, IJKL the
// C stick, X / Z / C / S the A / B / X / Y buttons, Enter Start, D Z, Q / W the L / R triggers, TFGH the D-pad.
void Live::KeyboardDefaults() {
    u32 n = 0;
    if (PADGetKeyButtonBindings(0, &n) != nullptr) return;  // the user's own (keyboard_bindings.dat)
    const PADKeyButtonBinding buttons[] = {
        {SDL_SCANCODE_X, PAD_BUTTON_A},      {SDL_SCANCODE_Z, PAD_BUTTON_B},     {SDL_SCANCODE_C, PAD_BUTTON_X},
        {SDL_SCANCODE_S, PAD_BUTTON_Y},      {SDL_SCANCODE_RETURN, PAD_BUTTON_START}, {SDL_SCANCODE_D, PAD_TRIGGER_Z},
        {SDL_SCANCODE_Q, PAD_TRIGGER_L},     {SDL_SCANCODE_W, PAD_TRIGGER_R},    {SDL_SCANCODE_T, PAD_BUTTON_UP},
        {SDL_SCANCODE_G, PAD_BUTTON_DOWN},   {SDL_SCANCODE_F, PAD_BUTTON_LEFT},  {SDL_SCANCODE_H, PAD_BUTTON_RIGHT},
    };
    for (const auto& b : buttons) PADSetKeyButtonBinding(0, b);
    const PADKeyAxisBinding axes[] = {
        {SDL_SCANCODE_RIGHT, PAD_AXIS_LEFT_X_POS, 0}, {SDL_SCANCODE_LEFT, PAD_AXIS_LEFT_X_NEG, 0},
        {SDL_SCANCODE_UP, PAD_AXIS_LEFT_Y_POS, 0},    {SDL_SCANCODE_DOWN, PAD_AXIS_LEFT_Y_NEG, 0},
        {SDL_SCANCODE_L, PAD_AXIS_RIGHT_X_POS, 0},    {SDL_SCANCODE_J, PAD_AXIS_RIGHT_X_NEG, 0},
        {SDL_SCANCODE_I, PAD_AXIS_RIGHT_Y_POS, 0},    {SDL_SCANCODE_K, PAD_AXIS_RIGHT_Y_NEG, 0},
        {SDL_SCANCODE_Q, PAD_AXIS_TRIGGER_L, 0},      {SDL_SCANCODE_W, PAD_AXIS_TRIGGER_R, 0},
    };
    for (const auto& a : axes) PADSetKeyAxisBinding(0, a);
    PADSetKeyboardActive(0, TRUE);
}

// The next Aurora frame. While the window cannot present (minimized) the machine waits here; false once it is closed.
bool Live::Begin() {
    for (;;) {
        for (const AuroraEvent* e = aurora_update(); e && e->type != AURORA_NONE; ++e) {
            if (e->type == AURORA_EXIT) return false;
            if (e->type == AURORA_CONTROLLER_ADDED || e->type == AURORA_CONTROLLER_REMOVED) {
                std::fprintf(stderr, "[live] %u controller(s):", PADCount());
                for (u32 port = 0; port < PAD_CHANMAX; ++port) {
                    const s32 i = PADGetIndexForPort(port);
                    const char* name = i >= 0 ? PADGetNameForControllerIndex(static_cast<u32>(i)) : nullptr;
                    std::fprintf(stderr, " port %u %s;", port + 1, name ? name : "-");
                }
                std::fprintf(stderr, "\n");
            }
        }
        if (aurora_begin_frame()) return true;
        SDL_Delay(5);
    }
}

bool Live::Frame(PadInput pads[4]) {
    // The EFB carries over into the next frame: the hardware clears it only in the copies that ask to.
    aurora_gx_keep_efb_once();
    ++frames_;
    for (const auto& [frame, path] : shots_)
        if (frame == frames_) aurora_request_frame_capture(0, path.c_str());
    aurora_end_frame();
    if (!Begin()) return false;
    PADStatus st[PAD_CHANMAX];
    PADRead(st);
    for (int c = 0; c < 4; ++c) {
        PadInput p;
        if (st[c].err == PAD_ERR_NONE) {
            p.buttons = st[c].button;
            p.stick[0] = static_cast<uint8_t>(st[c].stickX + 128);
            p.stick[1] = static_cast<uint8_t>(st[c].stickY + 128);
            p.cstick[0] = static_cast<uint8_t>(st[c].substickX + 128);
            p.cstick[1] = static_cast<uint8_t>(st[c].substickY + 128);
            p.trigger[0] = st[c].triggerL;
            p.trigger[1] = st[c].triggerR;
        }
        pads[c] = p;
    }
    return true;
}

// Played as it comes. The machine's clock is the host's, so the queue holds steady; should the sound card's clock run
// slower, a buffer that would take the queue past 100 ms is dropped rather than letting the delay grow.
void Live::Audio(const int16_t* lr, uint32_t frames, uint32_t rate) {
    std::lock_guard l(audioMu_);
    if (wav_) {  // 16-bit stereo at the first rate played
        if (!wavRate_) {
            wavRate_ = rate;
            WavHeader();
        }
        wavBytes_ += static_cast<uint32_t>(std::fwrite(lr, 4, frames, wav_) * 4);
    }
    if (!audio_) return;
    if (rate != audioRate_) {
        const SDL_AudioSpec spec{SDL_AUDIO_S16, 2, static_cast<int>(rate)};
        SDL_SetAudioStreamFormat(audio_, &spec, nullptr);
        audioRate_ = rate;
    }
    if (SDL_GetAudioStreamQueued(audio_) > static_cast<int>(rate * 4 / 10)) return;
    SDL_PutAudioStreamData(audio_, lr, static_cast<int>(frames * 4));
}

void Live::WavHeader() {
    auto le32 = [](uint8_t* p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (8 * i)); };
    uint8_t h[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 2, 0};
    le32(h + 4, 36 + wavBytes_);
    le32(h + 24, wavRate_);
    le32(h + 28, wavRate_ * 4);
    h[32] = 4;
    h[34] = 16;
    std::memcpy(h + 36, "data", 4);
    le32(h + 40, wavBytes_);
    const long at = std::ftell(wav_);
    std::fseek(wav_, 0, SEEK_SET);
    std::fwrite(h, 1, sizeof h, wav_);
    std::fseek(wav_, at > 44 ? at : 44, SEEK_SET);
}

}  // namespace

std::unique_ptr<Frontend> MakeLiveFrontend(const LiveOptions& options, uint8_t* mem1, const char* title) {
    auto live = std::make_unique<Live>();
    if (!live->Init(options, mem1, title)) return nullptr;
    return live;
}

}  // namespace gc
