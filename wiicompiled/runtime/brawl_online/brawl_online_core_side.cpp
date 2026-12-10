// Brawl Online's core in-process, the core side (brawl_online_bridge.h): the engine and the host the
// core runs on (BrawlOnline::Engine, BrawlOnline::Host), over the runtime side's functions, and the
// main loop's hooks into the core. Only the core's headers here (brawlonline.net core/).

#include "brawl_online_bridge.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "BrawlOnline/Compat.h"
#include "BrawlOnline/Config/OnlineSettings.h"
#include "BrawlOnline/Engine.h"
#include "BrawlOnline/Host.h"
#include "BrawlOnline/Online/GameAlive.h"
#include "BrawlOnline/Online/GameBridge.h"
#include "BrawlOnline/Online/GameBuild.h"
#include "BrawlOnline/Online/GameSwitchKept.h"
#include "BrawlOnline/Online/OnlineClient.h"
#include "BrawlOnline/Online/OnlineSession.h"
#include "BrawlOnline/Online/Rooms.h"
#include "BrawlOnline/Rollback/GameplayRollback.h"
#include "BrawlOnline/Rollback/GameplaySession.h"
#include "Common/FileUtil.h"
#include "Common/Logging/Log.h"
#include "Common/Logging/LogManager.h"
#include "Core/Core.h"
#include "Core/Online/SpecialAssets.h"
#include "Core/Rollback/GameplayOnlineBackend.h"
#include "Core/Rollback/InputSuggest.h"
#include "Core/Rollback/InputTrace.h"
#include "Core/Rollback/PresentStats.h"
#include "Core/Rollback/ReplayPlayback.h"
#include "Core/System.h"

namespace B = BrawlOnlineBridge;

namespace {

u32 ReadBE32(u32 addr) {
    const u8* p = B::GuestPointer(addr, 4);
    return p ? (u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | u32(p[3])) : 0;
}
void WriteBE32(u32 addr, u32 v) {
    if (u8* p = B::GuestPointer(addr, 4)) {
        p[0] = u8(v >> 24); p[1] = u8(v >> 16); p[2] = u8(v >> 8); p[3] = u8(v);
        B::MarkDirty(addr, 4);
    }
}

#ifndef MKW_RELEASE_VERSION
#define MKW_RELEASE_VERSION "dev"  // a build without --release-version (tools/build.py)
#endif

// ---- A search of several games: the snapshots this recomp keeps of each build it ran ----------------------------
// Brawl Online's docs/design/game-switch.md §4.3 and §6; where they go and whether one is current: the core's
// Online/GameSwitchKept. A snapshot is the game switch's own (game_switch.cpp: the guest state at the main loop's top),
// made at the build's menus and loaded when mm pairs the player in that build.
namespace KeptSwitch {
// Loop-top passes a switch the core asks may wait for the game's threads to be the snapshot's: mm's answer ends the
// search, and the game leaves its training room for its character select first (about 2 s; 10 s at most).
constexpr int kLoadWaitPasses = 600;

std::atomic<bool> s_saving{false};

std::string SaveDir() {
    std::array<char, 1024> dir{};
    return B::BrawlSaveDir(dir.data(), dir.size()) ? std::string(dir.data()) : std::string();
}

// The build `key` has sat at its menus for 2 s: a snapshot of it unless the one kept is current. The game's thread, at
// the frame's end; the save is made at the next loop top, which this thread must reach first, so another waits for it.
void AtMenus(const std::string& key) {
    if (!B::SwitchSupported()) return;
    if (!Online::GameSwitchKept::LongAtMenus(key)) return;
    const std::string fingerprint =
        Online::GameSwitchKept::Fingerprint(key, File::GetUserPath(F_WIISDCARDIMAGE_IDX), SaveDir());
    if (Online::GameSwitchKept::Current(key, fingerprint) || s_saving.exchange(true)) return;
    std::thread([key, fingerprint] {
        const std::string sav = Online::GameSwitchKept::Path(key, ".sav");
        File::CreateFullPath(sav);
        std::array<char, 512> error{};
        if (B::SwitchSave(sav.c_str(), error.data(), error.size())) {
            Online::GameSwitchKept::Noted(key, fingerprint);
            INFO_LOG_FMT(BRAWLBACK, "game switch: kept a snapshot of {} at its menus ({})", key, sav);
        } else {
            WARN_LOG_FMT(BRAWLBACK, "game switch: no snapshot of {} kept: {}", key, error.data());
        }
        s_saving.store(false);
    }).detach();
}

// mm paired the player in build `key`: that build from its kept snapshot, under the card naming it. False
// (nothing changed): none that is current, or it did not load. mm's thread.
bool SwitchTo(const std::string& key, const std::string& name, const std::string& card, const std::string& boot) {
    if (!B::SwitchSupported()) return false;
    if (!Online::GameSwitchKept::Current(key, Online::GameSwitchKept::Fingerprint(key, card, SaveDir()))) {
        INFO_LOG_FMT(BRAWLBACK, "game switch: no current snapshot of {}", key);
        return false;
    }
    const std::string sav = Online::GameSwitchKept::Path(key, ".sav");
    Online::GameSwitchKept::BeforeLoad(key);
    Online::GameSwitchKept::BeginCard(name);
    // The snapshot is read while the card comes in, so the switch is only its load as the card stops: the new game
    // takes its Play (and plays its confirm sound, the card's picture slamming) right after (Brawl Online's
    // docs/design/game-switch.md §4.8). The load starts when the card is 99% in.
    const auto card_in = std::chrono::steady_clock::now() +
                         std::chrono::milliseconds(Online::GameSwitchKept::CARD_IN_MS - 30);
    std::array<char, 512> error{};
    if (!B::SwitchPrepare(sav.c_str(), error.data(), error.size()))
        WARN_LOG_FMT(BRAWLBACK, "game switch: {}", error.data());
    std::this_thread::sleep_until(card_in);
    B::SwitchTimings t{};
    const bool loaded = B::SwitchLoad(card.c_str(), sav.c_str(), boot.c_str(), &t, error.data(), error.size(),
                                      kLoadWaitPasses);
    B::SwitchForget(sav.c_str());   // (the read snapshot, ~86 MiB)
    if (!loaded) {
        WARN_LOG_FMT(BRAWLBACK, "game switch: the switch to {} failed: {}", key, error.data());
        Online::GameSwitchKept::TakeDirectSeq();
        Online::GameSwitchKept::Failed();
        return false;
    }
    Online::GameSwitchKept::Switched();
    INFO_LOG_FMT(BRAWLBACK, "game switch: {} from its snapshot: waited {:.0f} ms, loaded in {:.0f} ms (all {:.0f} ms)",
                 key, t.wait_ms, t.load_ms, t.total_ms);
    return true;
}
// No snapshot of build `key` yet: the black card naming it goes up (the game muted under it) and stays while the
// launcher's snapshot maker makes one (Rooms::AskLauncherSnapshot: a hidden EmissaryRecomp of its own boots that build,
// keeps the snapshot at its menus and quits); then the switch loads it in place. The game never closes. False (the
// card down, the sound back, nothing changed): none came in kMakeWait, or it did not load. mm's thread.
constexpr auto kMakeWait = std::chrono::seconds(50);   // (the card holds a reboot for 60 s at most)

bool MadeThenSwitch(const std::string& key, const std::string& name, const std::string& card, const std::string& boot) {
    if (!B::SwitchSupported()) {
        INFO_LOG_FMT(BRAWLBACK, "game switch: no snapshot of {}: game switch snapshots are not supported on this platform",
                     key);
        return false;
    }
    const auto start = std::chrono::steady_clock::now();
    Online::GameSwitchKept::BeginCard(name);   // (held until Switched or Failed below)
    B::SetAudioMuted(true);
    Online::Rooms::AskLauncherSnapshot(key, name, card, boot);
    INFO_LOG_FMT(BRAWLBACK, "game switch: no snapshot of {}: the launcher makes one", key);
    bool made = false;
    while (std::chrono::steady_clock::now() - start < kMakeWait) {
        if (Online::GameSwitchKept::Current(key, Online::GameSwitchKept::Fingerprint(key, card, SaveDir()))) {
            made = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    Online::Rooms::AskLauncherSnapshot("", "", "", "");
    const double made_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (!made) {
        WARN_LOG_FMT(BRAWLBACK, "game switch: no snapshot of {} came in {:.0f} ms", key, made_ms);
        Online::GameSwitchKept::Failed();
        B::SetAudioMuted(false);
        return false;
    }
    const std::string sav = Online::GameSwitchKept::Path(key, ".sav");
    Online::GameSwitchKept::BeforeLoad(key);
    B::SwitchTimings t{};
    std::array<char, 512> error{};
    if (!B::SwitchLoad(card.c_str(), sav.c_str(), boot.c_str(), &t, error.data(), error.size(), kLoadWaitPasses)) {
        WARN_LOG_FMT(BRAWLBACK, "game switch: the switch to {} failed: {}", key, error.data());
        Online::GameSwitchKept::TakeDirectSeq();
        Online::GameSwitchKept::Failed();
        B::SetAudioMuted(false);
        return false;
    }
    Online::GameSwitchKept::Switched();
    B::SetAudioMuted(false);
    INFO_LOG_FMT(BRAWLBACK, "game switch: {} from a snapshot made for it: made in {:.0f} ms, loaded in {:.0f} ms", key,
                 made_ms, t.load_ms);
    return true;
}
}  // namespace KeptSwitch

// ---- The engine ----------------------------------------------------------------------------------
class RecompEngine final : public BrawlOnline::Engine {
public:
    // Who this player runs, in mm's hello and tickets and the game reports (Brawl Online's
    // `engine` / `engineVersion`; docs/design/brawl-online-core.md §10, "Which engine").
    BrawlOnline::EngineIdentity Identity() const override { return {"emissary", MKW_RELEASE_VERSION}; }
    // A search of several games (KeptSwitch above).
    void AtMenus(const std::string& key) override { KeptSwitch::AtMenus(key); }
    bool SwitchGame(const std::string& key, const std::string& name, const std::string& card,
                    const std::string& boot) override {
        return KeptSwitch::SwitchTo(key, name, card, boot);
    }
    bool RebootGame(const std::string& key, const std::string& name, const std::string& card,
                    const std::string& boot) override {
        return KeptSwitch::MadeThenSwitch(key, name, card, boot);
    }

    B::Action action = B::Action::Normal;
    u32 call_target = 0;

    // Brawl's main loop at the session's hooks.
    void ContinueFrame() override { action = B::Action::Continue; }
    void SkipFrame() override {
        B::SetGpr(25, 1);
        action = B::Action::Skip;
    }
    void BackToLoopTop() override {}
    void FinishFrameEnd() override { WriteBE32(B::Gpr(23) + 0x100, B::Gpr(0)); }
    void CallFromLoopTop(u32 function, std::initializer_list<u32> args) override {
        int r = 3;
        for (const u32 a : args) B::SetGpr(r++, a);
        B::SetLr(BrawlOnline::LOOP_TOP);
        call_target = function;
        action = B::Action::Call;
    }
    u32 Gpr(int index) const override { return B::Gpr(index); }
    void SaveGuestRegs(BrawlOnline::GuestRegs* out) const override { B::SaveRegs(out); }
    void RestoreGuestRegs(const BrawlOnline::GuestRegs& in) override { B::RestoreRegs(&in); }
    bool CpuRunning() const override { return true; }

    // Emulated time: the deterministic clock's time base (60.75 MHz), paced by the runtime.
    u64 GetTicks() const override { return B::TimeBase(); }
    u32 GetTicksPerSecond() const override { return 60'750'000; }
    u32 GetTicksPerField() const override { return 1'013'513; }  // 60.75 MHz / 59.94 Hz
    u64 GetFakeTimeBase() const override { return B::TimeBase(); }
    bool IsRollbackResimulating() const override { return resimulating; }
    void SetRollbackResimulating(bool r) override {
        resimulating = r;
        B::SetResimulating(r);
    }
    // The loop top's wait for the game's loads: unpaced meanwhile (the deterministic clock's load wait).
    void SetRollbackLoadWait(bool waiting) override { B::SetLoadWait(waiting); }
    // The audio clock's waits for re-runs (by the fields the session adds as pauses) and its hold in the load waits,
    // as Dolphin's AudioDMACallback: the recomp's AI DMA holds its blocks (hle_stubs.h Audio_HLE_SetRollbackWaits).
    // Without them (PPR_GPRB_RESIM_AUDIO=advance, the core's switch) the audio runs through re-runs and plays them.
    void SetRollbackAudioWaits(bool wait) override { B::SetAudioWaits(wait); }
    void AddRollbackAudioPause(s64 ticks) override { B::AddAudioPause(ticks); }
#ifdef BRAWL_ONLINE_ENGINE_PLAYBACK_MUTE
    // A playback running fast (a watcher's catch-up, a seek's fast-forward): the output silenced meanwhile.
    void SetPlaybackMuted(bool muted) override {
        const double dropped = B::SetAudioMuted(muted);
        if (muted) INFO_LOG_FMT(BRAWLBACK, "recomp audio: muted (a playback running fast)");
        else INFO_LOG_FMT(BRAWLBACK, "recomp audio: unmuted, {:.3f} s of sound dropped while muted", dropped);
    }
#endif
    // Time sync (docs/design/brawl-online-core.md §10.2): the session's speed for this machine (a little slower when
    // it is ahead of the other, faster when behind) and its catch-up frames, on the deterministic clock's schedule,
    // as Dolphin's CoreTiming throttle takes them.
    void SetRollbackSpeedAdjustment(double factor) override { B::SetSpeed(factor * TestClockSkew()); }
    // BRAWL_TEST_CLOCK_SKEW=<factor> (tests): this machine's match runs that much faster than real time before time
    // sync's own factor (1.004: 0.4% fast), as a PC whose clock or frame pacing is off would; Dolphin's equivalent is
    // its emulation speed (Core.EmulationSpeed).
    static double TestClockSkew() {
        static const double skew = [] {
            const char* e = std::getenv("BRAWL_TEST_CLOCK_SKEW");
            const double v = e ? std::strtod(e, nullptr) : 1.0;
            if (e) INFO_LOG_FMT(BRAWLBACK, "test: BRAWL_TEST_CLOCK_SKEW: the match runs at {:.4f} times real time", v);
            return v > 0.5 && v < 2.0 ? v : 1.0;
        }();
        return skew;
    }
    void AdvanceThrottle(DT amount) override {
        B::AdvancePacing(std::chrono::duration_cast<std::chrono::nanoseconds>(amount).count());
    }
    // The match's frame pacing; a pacing wait ends early by the lead (a coming rollback runs in it).
    void SetPresentPacing(bool on) override {
        if (!on && present_pacing) {
            char line[512];
            B::PacingReport(line, sizeof line);
            INFO_LOG_FMT(BRAWLBACK, "{}", line);
            B::AudioReport(line, sizeof line);
            INFO_LOG_FMT(BRAWLBACK, "{}", line);
            B::DisplayReport(line, sizeof line);
            INFO_LOG_FMT(BRAWLBACK, "{}", line);
        }
        present_pacing = on;
        B::SetPresentPacing(on, lead != nullptr);
    }
    void SetPacedSleepLead(PacedSleepLead l) override {
        lead = l;
        B::SetPresentPacing(present_pacing, l != nullptr);
    }
    void ResetThrottleToNow() override { B::ResetPacing(); }
    void BeginRollbackBurst() override { B::BeginBurst(); }
    DT TakeMaxBehindSchedule() override {
        return std::chrono::duration_cast<DT>(std::chrono::nanoseconds(B::TakeMaxBehindNs()));
    }
    std::optional<TimePoint> ScheduledHostTime() override {
        int64_t ns = 0;
        if (!B::ScheduledHostTime(&ns)) return std::nullopt;
        return TimePoint(std::chrono::duration_cast<DT>(std::chrono::nanoseconds(ns)));
    }
    void SleepUntil(TimePoint t) override {
        B::SleepUntilNs(std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count());
    }
    // The lead (the core's PacedSleepLead), asked by the pacing's waits.
    PacedSleepLead lead = nullptr;
    bool present_pacing = false;

    // Snapshots: the region set in the runtime's delta store, in Dolphin's ring (RollbackManager:
    // 8 slots, a load `back` saves before the newest frees the ones after it).
    static constexpr int SLOTS = 8;
    void BeginRegionMode(const Ranges& ranges, const Ranges& exclude) override {
        std::vector<std::pair<u64, u64>> spans;  // [start, end) effective
        for (const auto& [a, n] : ranges) spans.emplace_back(a, u64(a) + n);
        for (const auto& [ha, hn] : exclude) {
            const u64 hs = ha, he = u64(ha) + hn;
            std::vector<std::pair<u64, u64>> out;
            for (const auto& [st, e] : spans) {
                if (e <= hs || st >= he) { out.emplace_back(st, e); continue; }
                if (st < hs) out.emplace_back(st, hs);
                if (e > he) out.emplace_back(he, e);
            }
            spans = std::move(out);
        }
        // Physical order, merged where they touch (the write tracker wants neither overlap nor
        // disorder).
        std::sort(spans.begin(), spans.end(), [](const auto& x, const auto& y) {
            return (x.first & 0x3FFFFFFF) < (y.first & 0x3FFFFFFF);
        });
        std::vector<u32> addrs, sizes;
        size_t total = 0;
        for (const auto& [st, e] : spans) {
            if (e <= st || !B::GuestPointer(u32(st), u32(e - st))) continue;
            if (!addrs.empty() && (addrs.back() & 0x3FFFFFFF) + sizes.back() >= (u32(st) & 0x3FFFFFFF) &&
                (addrs.back() >> 28) == (u32(st) >> 28)) {
                const u32 end = std::max(addrs.back() + sizes.back(), u32(e));
                total += end - (addrs.back() + sizes.back());
                sizes.back() = end - addrs.back();
                continue;
            }
            addrs.push_back(u32(st));
            sizes.push_back(u32(e - st));
            total += size_t(e - st);
        }
        B::SnapshotRegions(addrs.data(), sizes.data(), addrs.size());
        have_regions = !addrs.empty();
        ring_next = ring_count = 0;
        next_key = 1;
        std::fprintf(stderr, "[brawl-online] region set: %zu ranges, %zu bytes\n", addrs.size(), total);
    }
    void EndRegionMode() override {
        B::SnapshotRegions(nullptr, nullptr, 0);
        have_regions = false;
        ring_next = ring_count = 0;
    }
    void ToggleFrameSave() override {}
    void SaveFrame(s64 tag) override {
        if (!have_regions) return;
        const int key = next_key++;
        B::SnapshotSave(key);
        slots[size_t(ring_next)] = {tag, key};
        ring_next = (ring_next + 1) % SLOTS;
        ring_count = std::min(ring_count + 1, SLOTS);
        ++saves;
    }
    bool LoadFrame(int back) override {
        if (!have_regions || back < 1 || back >= ring_count) return false;
        const int target = ((ring_next - 1 - back) % SLOTS + SLOTS) % SLOTS;
        B::SnapshotRestore(slots[size_t(target)].key);
        next_key = slots[size_t(target)].key + 1;
        ring_next = (target + 1) % SLOTS;
        ring_count -= back;
        ++loads;
        return true;
    }
    int SlotsBackForTag(s64 tag) const override {
        if (tag == NO_TAG) return -1;
        for (int back = 1; back < ring_count; ++back)
            if (slots[size_t(((ring_next - 1 - back) % SLOTS + SLOTS) % SLOTS)].tag == tag) return back;
        return -1;
    }
    int RingCount() const override { return ring_count; }
    std::optional<PhysRange> MailboxRegion() const override { return mailbox; }
    void SetMailboxRegion(u32 virt_addr, u32 size_bytes) override {
        if (size_bytes == 0) mailbox.reset();
        else mailbox = PhysRange{virt_addr & 0x1FFFFFFF, (virt_addr & 0x1FFFFFFF) + size_bytes};
    }
    std::vector<std::pair<std::string, double>> SnapshotStats() const override {
        return {{"save_count", double(saves)}, {"load_count", double(loads)}, {"partial_granules", 0}};
    }
    std::vector<std::pair<u32, u64>> PartialGranuleSkips() const override { return {}; }
#ifdef BRAWL_ONLINE_ENGINE_STANDING_STILL  // a playback paused or buffering (a core before it has none)
    // The runtime presents and handles the window's events on the game's thread: while the core holds
    // it at the loop top, the last frame and the UI are shown again from here.
    void WhileStandingStill() override { B::StandStill(); }
#endif
#ifdef BRAWL_ONLINE_ENGINE_STALL_REPORT  // the core's loop watch (a core before it has none)
    std::string StallReport() const override {
        char text[512];
        B::StallReport(text, sizeof text);
        char stack[2048];
        B::CoreGameThreadStack(stack, sizeof stack);
        return *stack ? std::string(text) + "; " + stack : std::string(text);
    }
#endif
#ifdef BRAWL_ONLINE_ENGINE_PROFILE_DELAY_FRAMES  // the core adds this to its automatic delay profiles
    int ProfileDelayFrames() const override { return B::ProfileDelayFrames(); }
#endif
#ifdef BRAWL_ONLINE_ENGINE_FRAME_END_PRESENT  // an older replay plays as recorded (the core's Replay::SIM_VERSION)
    void SetFrameEndPresent(bool on) override { B::SetFrameEndPresent(on); }
#endif

private:
    struct Slot { s64 tag = NO_TAG; int key = 0; };
    bool resimulating = false;
    bool have_regions = false;
    std::array<Slot, SLOTS> slots;
    int ring_next = 0, ring_count = 0, next_key = 1;
    u64 saves = 0, loads = 0;
    std::optional<PhysRange> mailbox;
};

// ---- The host ------------------------------------------------------------------------------------
// A port as the runtime reads it, as Dolphin's SI device hands it to the game (and back).
GCPadStatus ToStatus(const B::Pad& p) {
    GCPadStatus s{};
    s.button = p.button;
    s.stickX = u8(128 + p.stickX);
    s.stickY = u8(128 + p.stickY);
    s.substickX = u8(128 + p.substickX);
    s.substickY = u8(128 + p.substickY);
    s.triggerLeft = p.triggerL;
    s.triggerRight = p.triggerR;
    s.isConnected = p.connected;
    return s;
}
B::Pad ToPad(const GCPadStatus& s) {
    B::Pad p{};
    p.connected = s.isConnected;
    p.button = s.button;
    p.stickX = int8_t(int(s.stickX) - 128);
    p.stickY = int8_t(int(s.stickY) - 128);
    p.substickX = int8_t(int(s.substickX) - 128);
    p.substickY = int8_t(int(s.substickY) - 128);
    p.triggerL = s.triggerLeft;
    p.triggerR = s.triggerRight;
    return p;
}

class RecompHost final : public BrawlOnline::Host {
public:
    u8* GuestPointer(u32 addr, u32 size) override { return B::GuestPointer(addr, size); }
    u8* Mem1() override { return B::Mem1(); }
    u32 Mem1Size() const override { return B::Mem1Size(); }
    u8* Mem2() override { return B::Mem2(); }
    u32 Mem2Size() const override { return B::Mem2Size(); }
    void MarkDirty(u32 addr, u32 size) override { B::MarkDirty(addr, size); }
    void OnScreenMessage(std::string_view text, u32 ms, u32 argb) override {
        const std::string t(text);
        INFO_LOG_FMT(BRAWLBACK, "[screen] {}", t);
        B::ScreenMessage(t.c_str(), ms, argb);
    }
    // The core's read outside the game's (its read after a rollback, Gprb::HostDecodeReadAt): a look at the ports
    // now (B::LocalPad), the game's thread.
    GCPadStatus LocalPad(int chan) override { return ToStatus(B::LocalPad(chan)); }
    // A room's game watched (RoomWatch, the Rooms thread): the controllers are only read on the game's
    // thread, which reads them while the watch stands still (B::StandStill).
#ifdef BRAWL_ONLINE_HOST_LEAVE_BUTTONS_HELD  // a core before it has none
    bool LeaveButtonsHeld() override { return B::LeaveButtonsHeld(); }
#endif
    void StopGame() override { B::StopGame(); }
    bool HarnessActive() const override { return BrawlOnlineBridge::CoreHarnessActive(); }
    // The shape the picture is shown at: the game draws for it (GameBridge::PutAspect; 0 = as the game draws).
    float DrawAspectRatio() const override { return B::DrawAspect(); }
    void QueueHostJob(std::function<void()> job) override { std::thread(std::move(job)).detach(); }
};

RecompEngine s_engine;
RecompHost s_host;
bool s_started = false;

const Core::CPUThreadGuard& Guard() {
    static Core::CPUThreadGuard guard(Core::System::GetInstance());
    return guard;
}

// The launcher's Music setting ([Online] Music in the core's Dolphin.ini) off: P+'s "[P+] Music Off"
// patch, which Dolphin applies at every retrace (PatchEngine IsEnabledMusicCode, Sys/GameSettings
// "ID-Project+ Netplay Launcher.ini"): 0 into the music volume float. It is outside the rollback
// region set and the song streams either way, so only this PC's music goes quiet, in menus and matches.
// Only where Dolphin applies it: the patch is in P+'s Netplay Launcher's game settings, so a build Dolphin boots
// with a launcher of its own (BRAWL_ONLINE_BOOT_FILE: REX's, vBrawl's) never gets it, and the word may be anything
// there (another build's sound heap).
// Worked out once per build: at the start, and again after a game switch (CoreGameSwitched), which names another boot file.
std::atomic<int> s_musicPatch{-1};  // -1: not worked out yet

bool MusicPatchApplies() {
    const int known = s_musicPatch.load(std::memory_order_relaxed);
    if (known >= 0) return known != 0;
    const bool applies = [] {
        const char* boot = std::getenv("BRAWL_ONLINE_BOOT_FILE");
        if (!boot || !*boot) return true;  // P+ (the launcher names no boot file for it, or P+'s own)
        std::string name = std::filesystem::path(boot).stem().string();
        std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) { return std::tolower(ch); });
        const bool pplus = name == "project+ netplay launcher";
        if (!pplus) INFO_LOG_FMT(BRAWLBACK, "music setting: not applied, {} is not P+'s Netplay Launcher", boot);
        return pplus;
    }();
    s_musicPatch.store(applies ? 1 : 0, std::memory_order_relaxed);
    return applies;
}

void ApplyMusicOff() {
    constexpr u32 kMusicVolume = 0x90E60F34;
    if (Config::Get(Config::ONLINE_MUSIC) || !MusicPatchApplies()) return;
    if (ReadBE32(kMusicVolume) != 0) WriteBE32(kMusicVolume, 0);
}

// Boot fast-forward, as Brawl Online's Dolphin does it (Online/LoadFastForward.cpp): the boot runs unpaced until the
// first scene that takes input. Most of the boot is the game counting frames, not work, and nothing the game computes
// changes, only when it happens. Its audio is dropped meanwhile (the boot plays none). Only the boot: dropping the
// audio of a later load cut short the sound still playing from the scene before. Not for a session, a replay or a
// spectated game; `[Online] LoadFastForward = False` turns it off.
namespace LoadFastForward {

constexpr u64 kCapTicks = 20 * 60'750'000ull;  // 20 s of game: past it, normal speed (a prompt waiting for a press)
constexpr u64 kMakerCapTicks = 120 * 60'750'000ull;  // a snapshot maker: on to its menus and the 2 s there

struct Boot {
    bool on = false;
    u64 until = 0;  // the cap, in time-base ticks
    u32 frames = 0;
    std::chrono::steady_clock::time_point since;
};
Boot s_boot;

bool Allowed() {
    return Config::Get(Config::ONLINE_LOAD_FAST_FORWARD) && !Gprb::Session::IsRunning() &&
           !Gprb::Session::IsPlayback();
}

// P+'s strap and save check, the memory swaps between scenes, and no scene (or anything that isn't a scene's name).
bool IsBootScene(const std::string& scene) {
    const bool named = scene.size() >= 3 && (scene.starts_with("sc") || scene.starts_with("mu"));
    return !named || scene == "scMemoryChange" || scene == "scStrap" || scene == "scBoot";
}

void End(const std::string& to) {
    const bool capped = B::TimeBase() >= s_boot.until;
    B::SetBootFastForward(false, s_boot.until);
    s_boot.on = false;
    const double ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s_boot.since).count();
    INFO_LOG_FMT(BRAWLBACK, "load fast-forward: boot -> {}: {} frames in {:.0f} ms{}", to, s_boot.frames, ms,
                 capped ? " (capped: the rest ran at normal speed)" : "");
}

void OnBoot() {
    if (!Allowed()) return;
    const u64 cap = Online::GameSwitchKept::Maker() ? kMakerCapTicks : kCapTicks;
    s_boot = {.on = true, .until = B::TimeBase() + cap, .since = std::chrono::steady_clock::now()};
    B::SetBootFastForward(true, s_boot.until);
}

void OnLoopTop() {
    if (!s_boot.on) return;
    if (!Allowed()) return End("a session or setting");
    std::array<char, 64> name{};
    const std::string scene = B::SceneName(name.data(), name.size()) ? name.data() : "";
    // A snapshot maker (GameSwitchKept::Maker) boots unseen: fast to its snapshot, then it quits.
    if (!IsBootScene(scene) && !Online::GameSwitchKept::Maker()) return End(scene);
    ++s_boot.frames;
}

}  // namespace LoadFastForward

}  // namespace

namespace BrawlOnlineBridge {

void CoreStart(const char* user_dir, const char* replay_comm) {
    if (s_started) return;
    s_started = true;
    B::CoreHoldWinsock();
    B::CoreWatchExit();
    B::CoreWatchCrashes();
    B::CoreWatchHangs();
    BrawlOnline::SetEngine(&s_engine);
    BrawlOnline::SetHost(&s_host);
    // InitCompat first: on Android it names the Sys folder (BRAWL_ONLINE_SYS_DIR), and CoreUiStart
    // reads it (the game switch card's mark). Dolphin's GetSysDirectory keeps the first answer, and
    // asks for a Sys folder that was never set with an assert that ends the program.
    BrawlOnline::InitCompat(user_dir);
    CoreUiStart();
    Common::Log::LogManager::Init();
    INFO_LOG_FMT(BRAWLBACK, "Brawl Online core in EmissaryRecomp {}, user folder {}", MKW_RELEASE_VERSION, user_dir);
    // The game's SD card, not Dolphin's User/Wii/sd.raw: the room's rules menu has P+'s Special Versus box read
    // from it (GameBridge CMD_SPECIAL_ASSETS, Online/SpecialAssets.h).
    std::array<char, 4096> sd{};
    if (B::SdCardImage(sd.data(), sd.size())) {
        File::SetUserPath(F_WIISDCARDIMAGE_IDX, sd.data());
        INFO_LOG_FMT(BRAWLBACK, "SD card for the core: {}", sd.data());
    } else {
        WARN_LOG_FMT(BRAWLBACK, "SD card for the core: none (no plain UserData/sd.raw): rooms show no Special Versus box");
    }
    Gprb::RegisterOnlineBackend();
    Online::Session::SelectConfigured();
    Online::GameBridge::Reset();
    if (replay_comm && *replay_comm) Gprb::Replay::Playback::SetCommFile(replay_comm);
    B::CoreHarnessStart();
    LoadFastForward::OnBoot();
}

void CoreGameSwitched(const char* card, const char* boot) {
    // The boot file names the build (its key for mm, the music setting's patch): the rest of the run reads it from here.
    const std::string bootFile = boot ? boot : "";
#ifdef _WIN32
    _putenv_s("BRAWL_ONLINE_BOOT_FILE", bootFile.c_str());
#else
    if (bootFile.empty()) unsetenv("BRAWL_ONLINE_BOOT_FILE");
    else setenv("BRAWL_ONLINE_BOOT_FILE", bootFile.c_str(), 1);
#endif
    s_musicPatch.store(-1, std::memory_order_relaxed);
    if (card && *card) File::SetUserPath(F_WIISDCARDIMAGE_IDX, card);
    // What the core knows of the build that ran: forgotten, as at a boot (Dolphin's Online/GameSwitch.cpp).
    Online::GameBuild::OnBoot(bootFile);
    Online::GameBridge::OnGameSwitched();
    Online::SpecialAssets::Reset();
    INFO_LOG_FMT(BRAWLBACK, "game switch: card {}, boot {}", card ? card : "", bootFile);
}

void CoreShutdown() {
    if (!s_started) return;
    BrawlOnline::NotifyStopping();
    Gprb::Replay::Playback::Shutdown();
    // The recomp's window is both Dolphin's game and its app: closing it stops the game (above,
    // Core::Stop's Stopping) and quits, as ~MainWindow does: Rooms' connection closed and
    // game-status.json removed (the launcher's "is the game open"), Ranked's leave and reports
    // still to send given their 2 s.
    Online::Client::Shutdown();
}

Action CoreLoopTop(uint32_t* call_target) {
    CoreProfileStart();
    CoreNoteGameThread();
    auto& system = Core::System::GetInstance();
    s_engine.action = Action::Normal;
    Online::GameAlive::Beat();
    LoadFastForward::OnLoopTop();
    ApplyMusicOff();
    if (!Gprb::Session::IsRunning()) Gprb::CpuTraceOnLoopTop(system);
    Gprb::PadsOnLoopTop(system);
    Gprb::PadsWatchdog(Guard());
    if (!Gprb::Session::OnLoopTop(Guard())) return Action::Normal;
    *call_target = s_engine.call_target;
    return s_engine.action == Action::Normal ? Action::Continue : s_engine.action;
}

bool CoreFrameEnd() {
    if (Gprb::Session::OnFrameEnd(Guard())) return true;
    Online::GameBridge::OnFrameEnd(Guard());
    WriteBE32(B::Gpr(23) + 0x100, B::Gpr(0));
    Gprb::FrameTraceOnFrameEnd(Core::System::GetInstance(), B::Gpr(24), false);
    return true;
}

int64_t CorePacedSleepLeadNs() {
    const auto lead = s_engine.lead;
    return lead ? std::chrono::duration_cast<std::chrono::nanoseconds>(lead()).count() : 0;
}

SoundAlloc CoreSoundAlloc(uint32_t sound_id, uint32_t handle, uint32_t* sound) {
    const auto d = Gprb::Session::OnSoundAlloc(Guard(), sound_id, handle);
    switch (d.action) {
    case Gprb::Session::SoundAllocAction::Reattach:
        *sound = d.sound;
        return SoundAlloc::Reattach;
    case Gprb::Session::SoundAllocAction::NoChannel:
        return SoundAlloc::NoChannel;
    case Gprb::Session::SoundAllocAction::Proceed:
        break;
    }
    return SoundAlloc::Proceed;
}
void CoreSoundAttached(uint32_t handle, uint32_t sound, uint32_t sound_id) {
    Gprb::Session::OnSoundAttached(Guard(), handle, sound, sound_id);
}
bool CoreSoundStop(uint32_t sound) { return Gprb::Session::OnSoundStop(Guard(), sound); }

void CoreLoopEnd() { Gprb::Session::OnLoopEnd(Guard()); }
bool CoreDrivesLoop() { return Gprb::Session::DrivesLoop(); }
bool CorePlayback() { return Gprb::Session::IsPlayback(); }
int CoreMotorPad(int chan, uint32_t* generation) {
    *generation = Gprb::MotorRouteGeneration();
    return Gprb::MotorPadOf(chan);
}
void CoreStageCreate() { Gprb::Session::OnStageCreate(Guard()); }
void CoreStageFile() { Gprb::Session::OnStageFileLoad(Guard()); }
void CorePadRead() { Gprb::PadsOnPadRead(); }
void CoreHostPadsRead(Pad* pads) {
    auto& system = Core::System::GetInstance();
    for (int chan = 0; chan < 4; ++chan)
        pads[chan] = ToPad(Gprb::EngineHostPadRead(system, chan, Gprb::HostPadSource::Mapped, ToStatus(pads[chan])));
}
int CoreSuggestChannel() { return Gprb::Suggest::SampleChannel(); }
int64_t CoreSuggestPeriodNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Gprb::Suggest::SamplePeriod()).count();
}
void CoreSuggestSample(int chan, const Pad& pad, int64_t start_ns, int64_t end_ns) {
    const auto at = [](int64_t ns) { return Clock::time_point(std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(ns))); };
    Gprb::Suggest::Sample(chan, ToStatus(pad), at(start_ns), at(end_ns));
}
#ifdef GPRB_SUGGEST_ENGINE_THREAD  // a core before it has none
bool CoreSuggestThread() { return true; }
int CoreSuggestThreadChannel() { return Gprb::Suggest::ThreadSampleChannel(); }
void CoreSuggestThreadSample(int chan, const Pad& pad, int64_t start_ns, int64_t end_ns) {
    const auto at = [](int64_t ns) { return Clock::time_point(std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(ns))); };
    Gprb::Suggest::ThreadSample(chan, ToStatus(pad), at(start_ns), at(end_ns));
}
#else
bool CoreSuggestThread() { return false; }
int CoreSuggestThreadChannel() { return -1; }
void CoreSuggestThreadSample(int, const Pad&, int64_t, int64_t) {}
#endif
void CorePadThreadUpdated() { Gprb::PadsOnPadThreadUpdated(Core::System::GetInstance()); }
void CoreTracePresent(int64_t copy_ns, int64_t done_ns, bool own_picture) {
    auto& tag = Rollback::PresentStats::g_displayed_tag;
    if (tag.pass_frame < 0 || !Rollback::InputTrace::Enabled()) return;
    const auto at = [](int64_t ns) { return Clock::time_point(std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(ns))); };
    // (An own picture's confirmed flag is still the one of the frame before: the tag has no other.)
    Rollback::InputTrace::Write(fmt::format("P {} {} {} {} {} {}", tag.pass_frame,
                                            own_picture ? tag.pass_frame : tag.picture_frame,
                                            tag.picture_confirmed, tag.after_resim ? 1 : 0,
                                            Rollback::InputTrace::Us(at(copy_ns)), Rollback::InputTrace::Us(at(done_ns))));
    tag.pass_frame = -1;
}

}  // namespace BrawlOnlineBridge
