// game_switch.cpp - see game_switch.h. Built with the runtime (not under src/: the translation does not read it).

#include "game_switch.h"
#include "game_switch_state.h"

#include "abi_bridge.h"
#include "axfx_async.h"
#include "brawl_dirty_memory.h"
#include "brawl_online_bridge.h"
#include "det_clock.h"
#include "fiber_manager.h"
#include "guest_code_patch.h"
#include "guest_memory_map.h"
#include "guest_thread_guard.h"
#include "gx_guest_write.h"
#include "../src/hle/os/os_internal.h"
#include "../src/hle/storage/sd_card.h"
#include "host_context.h"
#include "memory.h"
#include "runtime_log.h"
#include "save_states.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__linux__) && !defined(__ANDROID__)
#include <elf.h>
#include <link.h>
#include <sys/stat.h>
#endif

extern "C" void aurora_gx_sync();  // aurora.cpp: wait for Aurora's GX thread
size_t DvdPendingCallbackCount();  // hle/storage/dvd.cpp

namespace OsHleInternal {
extern GuestThreadGuard gSleepTimerGuard;
extern std::vector<SleepTimerEntry> gSleepTimers;
extern GuestThreadGuard gOutstandingParkGuard;
extern std::unordered_set<uint32_t> gOutstandingParks;
extern std::atomic<bool> g_interrupts_enabled;
extern std::atomic<uint32_t> g_interrupt_mask;
}  // namespace OsHleInternal
namespace Fiber {
extern std::atomic<uint32_t> g_viRetracePendingCount;
}

namespace GameSwitch {
namespace {

using Clock = std::chrono::steady_clock;
constexpr uint32_t kMagic = 0x53474D45u;  // "EMGS"
constexpr uint32_t kVersion = 4;
constexpr uint32_t kThreadQueue = 0x2DCu;  // OSThread.queue: what a waiting thread waits on
constexpr uint32_t kPage = 4096;
constexpr int kWaitFrames = 180;  // a save or load waits up to ~3 s for the disc and the threads to be where it needs them

double Ms(Clock::time_point from, Clock::time_point to) {
    return std::chrono::duration<double, std::milli>(to - from).count();
}

std::filesystem::path Utf8Path(const std::string& text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

// ---- The program ---------------------------------------------------------------------------------------------------
// What names this program: a snapshot loads only into the program that made it (its translated code, its structures).
// Empty where it is not worked out yet (Windows and desktop Linux so far): no snapshots there.
const std::string& ProgramIdentity() {
    static const std::string identity = [] {
#ifdef _WIN32
        const auto module = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(module + dos->e_lfanew);
        wchar_t path[MAX_PATH * 4] = {};
        GetModuleFileNameW(nullptr, path, DWORD(std::size(path)));
        std::error_code ec;
        const auto bytes = std::filesystem::file_size(path, ec);
        char text[96];
        std::snprintf(text, sizeof(text), "pe %08lx %08lx %llu", static_cast<unsigned long>(nt->FileHeader.TimeDateStamp),
                      static_cast<unsigned long>(nt->OptionalHeader.SizeOfImage), static_cast<unsigned long long>(bytes));
        return std::string(text);
#elif defined(__linux__) && !defined(__ANDROID__)
        struct ElfSearch {
            std::string buildId;
            uint64_t loadHash = 0xcbf29ce484222325ull;
            bool sawMain = false;
        };
        ElfSearch found;
        dl_iterate_phdr(
            [](struct dl_phdr_info* info, size_t, void* data) -> int {
                if (info->dlpi_name && info->dlpi_name[0] != '\0') return 0;
                auto* out = static_cast<ElfSearch*>(data);
                out->sawMain = true;
                const auto mix = [&](uint64_t v) {
                    for (int b = 0; b < 8; ++b) {
                        out->loadHash ^= (v >> (b * 8)) & 0xFFu;
                        out->loadHash *= 0x100000001b3ull;
                    }
                };
                for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
                    const ElfW(Phdr)& phdr = info->dlpi_phdr[i];
                    if (phdr.p_type == PT_LOAD) {
                        mix(static_cast<uint64_t>(phdr.p_offset));
                        mix(static_cast<uint64_t>(phdr.p_vaddr));
                        mix(static_cast<uint64_t>(phdr.p_filesz));
                        mix(static_cast<uint64_t>(phdr.p_memsz));
                        mix(static_cast<uint64_t>(phdr.p_flags));
                        continue;
                    }
                    if (phdr.p_type != PT_NOTE || phdr.p_memsz == 0 || !out->buildId.empty()) continue;
                    const auto* cur = reinterpret_cast<const uint8_t*>(info->dlpi_addr + phdr.p_vaddr);
                    const auto* end = cur + phdr.p_memsz;
                    const size_t align = phdr.p_align == 8 ? 8 : 4;
                    const auto roundUp = [align](size_t n) { return (n + align - 1) & ~(align - 1); };
                    while (static_cast<size_t>(end - cur) >= sizeof(ElfW(Nhdr))) {
                        const size_t avail = static_cast<size_t>(end - cur);
                        ElfW(Nhdr) nhdr;
                        std::memcpy(&nhdr, cur, sizeof(nhdr));
                        const size_t nameOff = sizeof(ElfW(Nhdr));
                        if (nhdr.n_namesz > avail - nameOff) break;
                        const size_t descOff = roundUp(nameOff + nhdr.n_namesz);
                        if (descOff > avail || nhdr.n_descsz > avail - descOff) break;
                        const uint8_t* name = cur + nameOff;
                        const uint8_t* desc = cur + descOff;
                        if (nhdr.n_type == NT_GNU_BUILD_ID && nhdr.n_namesz == 4 &&
                            std::memcmp(name, "GNU\0", 4) == 0 && nhdr.n_descsz > 0) {
                            static constexpr char kHex[] = "0123456789abcdef";
                            out->buildId = "elf ";
                            out->buildId.reserve(4 + nhdr.n_descsz * 2);
                            for (size_t k = 0; k < nhdr.n_descsz; ++k) {
                                out->buildId.push_back(kHex[desc[k] >> 4]);
                                out->buildId.push_back(kHex[desc[k] & 0x0F]);
                            }
                            break;
                        }
                        const size_t nextOff = roundUp(descOff + nhdr.n_descsz);
                        if (nextOff == 0 || nextOff > avail) break;
                        cur += nextOff;
                    }
                }
                return 1;
            },
            &found);
        if (!found.buildId.empty()) return found.buildId;
        struct stat st{};
        if (found.sawMain && stat("/proc/self/exe", &st) == 0) {
            char text[128];
            std::snprintf(text, sizeof(text), "elf-stat %016llx %llu %lld %lld",
                          static_cast<unsigned long long>(found.loadHash),
                          static_cast<unsigned long long>(st.st_size),
                          static_cast<long long>(st.st_mtim.tv_sec),
                          static_cast<long long>(st.st_mtim.tv_nsec));
            return std::string(text);
        }
        return std::string();
#else
        return std::string();
#endif
    }();
    return identity;
}

// ---- A thread's place ----------------------------------------------------------------------------------------------
// Where a thread is, as far as a snapshot can tell from either run: its host stack's depth (the program's frames
// down to where it waits) and the guest's own frames (the back chain's saved LRs, from its registers). The host
// stack's words are not compared: a frame's slots not written yet hold whatever an earlier call left there.
struct Place {
    uint64_t depth = 0;
    std::vector<uint32_t> guest;  // lr, then each frame's saved LR
};

Place HostPlace(const char* sp, const char* top) {
    Place p;
    p.depth = static_cast<uint64_t>(top - sp);
    return p;
}

void GuestPlace(const CpuContext& cpu, Place& p) {
    p.guest.clear();
    p.guest.push_back(cpu.lr);
    uint32_t frame = cpu.gpr[1];
    for (int n = 0; n < 64 && Memory::Contains(frame, 8); ++n) {
        const uint32_t next = Memory::Read32(frame);
        if (next == 0 || next == 0xFFFFFFFFu || !Memory::Contains(next, 8) || next <= frame) break;
        p.guest.push_back(Memory::Read32(next + 4));
        frame = next;
    }
}

// ---- A snapshot ----------------------------------------------------------------------------------------------------
struct Thread {
    uint32_t guest = 0;
    Fiber::GuestFiber fiber;  // its fiber handle is the making run's: never used
    bool hasStack = false;
    Place place;
    uint32_t queue = 0;
    // A thread waiting inside the scheduler's SwitchToThread keeps its caller's registers on its stack (it may resume
    // with them): another run's, put back by a load like the thread's own registers.
    bool hasCaller = false;
    CpuContext caller{};
    // Every other copy of the thread's registers its host stack holds (a switch's caller, an interrupt's or alarm's
    // kept context): (distance from the stack's top, the copy). The same frames hold them at the same places in every
    // run; the thread may go back to any of them.
    std::vector<std::pair<uint32_t, CpuContext>> copies;
};

struct Snapshot {
    std::string identity, card, boot, scene;
    std::vector<std::vector<std::pair<uint32_t, std::vector<uint8_t>>>> banks;  // per bank: (page index, bytes), zero pages left out
    CpuContext cpu{};
    Place mainPlace;  // the thread at the loop top (it holds no fiber stack of its own while it runs)
    uint32_t current = 0;
    std::vector<Thread> threads;
    std::vector<std::pair<uint32_t, int64_t>> sleepTimers;  // (thread, deadline: ns of the virtual timeline)
    std::vector<uint32_t> parks;
    uint64_t now = 0;
    uint8_t interruptsEnabled = 1;
    uint32_t interruptMask = 0, retracesPending = 0;
    std::vector<uint8_t> vi, ai, sdio, codePatch;
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> sdWritten;
};

// A little writer/reader of the file's sections.
struct Writer {
    std::vector<uint8_t> out;
    void Bytes(const void* p, size_t n) { out.insert(out.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n); }
    template <typename T> void Put(T v) { Bytes(&v, sizeof(v)); }
    void Str(const std::string& s) { Put<uint32_t>(uint32_t(s.size())); Bytes(s.data(), s.size()); }
    void Blob(const std::vector<uint8_t>& b) { Put<uint64_t>(b.size()); Bytes(b.data(), b.size()); }
    void PlaceOf(const Place& p) {
        Put<uint64_t>(p.depth);
        Put<uint32_t>(uint32_t(p.guest.size()));
        for (uint32_t v : p.guest) Put(v);
    }
};

struct Reader {
    const uint8_t* p;
    size_t left;
    bool ok = true;
    bool Bytes(void* to, size_t n) {
        if (!ok || n > left) return ok = false;
        std::memcpy(to, p, n);
        p += n; left -= n;
        return true;
    }
    template <typename T> T Get() { T v{}; Bytes(&v, sizeof(v)); return v; }
    std::string Str() {
        const uint32_t n = Get<uint32_t>();
        if (!ok || n > left) { ok = false; return {}; }
        std::string s(reinterpret_cast<const char*>(p), n);
        p += n; left -= n;
        return s;
    }
    std::vector<uint8_t> Blob() {
        const uint64_t n = Get<uint64_t>();
        if (!ok || n > left) { ok = false; return {}; }
        std::vector<uint8_t> b(p, p + n);
        p += n; left -= n;
        return b;
    }
    Place PlaceOf() {
        Place pl;
        pl.depth = Get<uint64_t>();
        const uint32_t g = Get<uint32_t>();
        if (!ok || g > left / 4) { ok = false; return pl; }
        for (uint32_t i = 0; i < g; ++i) pl.guest.push_back(Get<uint32_t>());
        return pl;
    }
};

std::vector<uint8_t> Encode(const Snapshot& s) {
    Writer w;
    w.Put(kMagic);
    w.Put(kVersion);
    w.Str(s.identity);
    w.Str(s.card);
    w.Str(s.boot);
    w.Str(s.scene);
    w.Put<uint32_t>(uint32_t(s.banks.size()));
    for (const auto& bank : s.banks) {
        w.Put<uint32_t>(uint32_t(bank.size()));
        for (const auto& [index, bytes] : bank) { w.Put(index); w.Bytes(bytes.data(), kPage); }
    }
    w.Bytes(&s.cpu, sizeof(CpuContext));
    w.PlaceOf(s.mainPlace);
    w.Put(s.current);
    w.Put<uint32_t>(uint32_t(s.threads.size()));
    for (const Thread& t : s.threads) {
        w.Put(t.guest);
        w.Put(t.fiber.entryPoint);
        w.Put(t.fiber.entryArg);
        w.Bytes(&t.fiber.cpuContext, sizeof(CpuContext));
        w.Put<uint32_t>(static_cast<uint32_t>(t.fiber.state));
        w.Put<uint8_t>(t.fiber.isSchedulerFiber);
        w.Put<uint8_t>(t.fiber.terminated);
        w.Put<uint8_t>(t.hasStack);
        w.PlaceOf(t.place);
        w.Put(t.queue);
        w.Put<uint8_t>(t.hasCaller);
        w.Bytes(&t.caller, sizeof(CpuContext));
        w.Put<uint32_t>(uint32_t(t.copies.size()));
        for (const auto& [distance, copy] : t.copies) { w.Put(distance); w.Bytes(&copy, sizeof(CpuContext)); }
    }
    w.Put<uint32_t>(uint32_t(s.sleepTimers.size()));
    for (auto [thread, deadline] : s.sleepTimers) { w.Put(thread); w.Put(deadline); }
    w.Put<uint32_t>(uint32_t(s.parks.size()));
    for (uint32_t p : s.parks) w.Put(p);
    w.Put(s.now);
    w.Put(s.interruptsEnabled);
    w.Put(s.interruptMask);
    w.Put(s.retracesPending);
    w.Blob(s.vi);
    w.Blob(s.ai);
    w.Blob(s.sdio);
    w.Blob(s.codePatch);
    w.Put<uint32_t>(uint32_t(s.sdWritten.size()));
    for (const auto& [sector, bytes] : s.sdWritten) { w.Put(sector); w.Blob(bytes); }
    w.Put(kMagic);
    return std::move(w.out);
}

bool Decode(const std::vector<uint8_t>& bytes, Snapshot& s, std::string* error) {
    Reader r{bytes.data(), bytes.size()};
    if (r.Get<uint32_t>() != kMagic || r.Get<uint32_t>() != kVersion) {
        *error = "not a game switch snapshot of this version";
        return false;
    }
    s.identity = r.Str();
    s.card = r.Str();
    s.boot = r.Str();
    s.scene = r.Str();
    const uint32_t banks = r.Get<uint32_t>();
    if (!r.ok || banks != std::size(GuestMemoryMap::kBanks)) {
        *error = "a snapshot of another memory layout";
        return false;
    }
    s.banks.resize(banks);
    for (uint32_t b = 0; b < banks && r.ok; ++b) {
        const uint32_t pages = r.Get<uint32_t>();
        const uint32_t max = GuestMemoryMap::kBanks[b].size / kPage;
        if (!r.ok || pages > max) { r.ok = false; break; }
        s.banks[b].reserve(pages);
        for (uint32_t i = 0; i < pages && r.ok; ++i) {
            const uint32_t index = r.Get<uint32_t>();
            if (index >= max) { r.ok = false; break; }
            std::vector<uint8_t> page(kPage);
            r.Bytes(page.data(), kPage);
            s.banks[b].emplace_back(index, std::move(page));
        }
    }
    r.Bytes(&s.cpu, sizeof(CpuContext));
    s.mainPlace = r.PlaceOf();
    s.current = r.Get<uint32_t>();
    const uint32_t threads = r.Get<uint32_t>();
    if (!r.ok || threads > 256) { *error = "a damaged snapshot (threads)"; return false; }
    for (uint32_t i = 0; i < threads && r.ok; ++i) {
        Thread t;
        t.guest = r.Get<uint32_t>();
        t.fiber.entryPoint = r.Get<uint32_t>();
        t.fiber.entryArg = r.Get<uint32_t>();
        r.Bytes(&t.fiber.cpuContext, sizeof(CpuContext));
        t.fiber.state = static_cast<Fiber::ThreadState>(r.Get<uint32_t>());
        t.fiber.isSchedulerFiber = r.Get<uint8_t>() != 0;
        t.fiber.terminated = r.Get<uint8_t>() != 0;
        t.hasStack = r.Get<uint8_t>() != 0;
        t.place = r.PlaceOf();
        t.queue = r.Get<uint32_t>();
        t.hasCaller = r.Get<uint8_t>() != 0;
        r.Bytes(&t.caller, sizeof(CpuContext));
        const uint32_t copies = r.Get<uint32_t>();
        if (!r.ok || copies > 4096) { r.ok = false; break; }
        for (uint32_t k = 0; k < copies && r.ok; ++k) {
            const uint32_t distance = r.Get<uint32_t>();
            CpuContext copy{};
            r.Bytes(&copy, sizeof(CpuContext));
            t.copies.emplace_back(distance, copy);
        }
        s.threads.push_back(std::move(t));
    }
    const uint32_t timers = r.Get<uint32_t>();
    if (!r.ok || timers > 256) { *error = "a damaged snapshot (timers)"; return false; }
    for (uint32_t i = 0; i < timers; ++i) { const uint32_t t = r.Get<uint32_t>(); s.sleepTimers.emplace_back(t, r.Get<int64_t>()); }
    const uint32_t parks = r.Get<uint32_t>();
    if (!r.ok || parks > 256) { *error = "a damaged snapshot (parks)"; return false; }
    for (uint32_t i = 0; i < parks; ++i) s.parks.push_back(r.Get<uint32_t>());
    s.now = r.Get<uint64_t>();
    s.interruptsEnabled = r.Get<uint8_t>();
    s.interruptMask = r.Get<uint32_t>();
    s.retracesPending = r.Get<uint32_t>();
    s.vi = r.Blob();
    s.ai = r.Blob();
    s.sdio = r.Blob();
    s.codePatch = r.Blob();
    const uint32_t written = r.Get<uint32_t>();
    if (!r.ok || written > (1u << 20)) { *error = "a damaged snapshot (card writes)"; return false; }
    for (uint32_t i = 0; i < written && r.ok; ++i) { const uint64_t sector = r.Get<uint64_t>(); s.sdWritten.emplace_back(sector, r.Blob()); }
    if (r.Get<uint32_t>() != kMagic || !r.ok || r.left != 0) {
        *error = "a damaged snapshot";
        return false;
    }
    if (ProgramIdentity().empty() || s.identity != ProgramIdentity()) {
        *error = "a snapshot made by another program (" + s.identity + ", this one " + ProgramIdentity() + ")";
        return false;
    }
    return true;
}

bool ReadFile(const std::string& path, Snapshot& s, std::string* error) {
    std::ifstream in(Utf8Path(path), std::ios::binary);
    if (!in) {
        *error = "cannot read " + path;
        return false;
    }
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), {});
    return Decode(bytes, s, error);
}

// ---- This run ------------------------------------------------------------------------------------------------------
// The copies of a thread's registers on its host stack [sp, top): CpuContexts whose r2 and r13 are the game's small
// data bases and whose r1 is in the thread's guest stack.
std::vector<char*> RegisterCopies(uint32_t guest, const CpuContext& own, char* sp, char* top) {
    std::vector<char*> out;
    if (!Memory::Contains(guest + 0x304u, 8)) return out;
    const uint32_t stackBase = Memory::Read32(guest + 0x304u), stackEnd = Memory::Read32(guest + 0x308u);
    const uintptr_t first = (reinterpret_cast<uintptr_t>(sp) + 7) & ~uintptr_t{7};
    for (uintptr_t at = first; at + sizeof(CpuContext) <= reinterpret_cast<uintptr_t>(top); at += 8) {
        const auto* c = reinterpret_cast<const CpuContext*>(at);
        if (c->gpr[2] != own.gpr[2] || c->gpr[13] != own.gpr[13] || c->gpr[2] == 0) continue;
        if (c->gpr[1] < stackEnd || c->gpr[1] > stackBase) continue;
        out.push_back(reinterpret_cast<char*>(at));
        at += sizeof(CpuContext) - 8;
    }
    return out;
}

void ThreadExtras(Thread& t, const char* mainSp) {
    if (Memory::Contains(t.guest + kThreadQueue, 4)) t.queue = Memory::Read32(t.guest + kThreadQueue);
    char* sp = nullptr;
    char* top = nullptr;
    if (!t.fiber.terminated && SaveStates::FiberStack(t.fiber.fiber, &sp, &top)) {
        if (HostContext::IsCurrent(t.fiber.fiber)) sp = const_cast<char*>(mainSp);
        // A running thread's own registers are in the CpuContext it runs on (not a copy on the stack to find): the
        // loop's for the current thread, its fiber's for the others.
        for (char* copy : RegisterCopies(t.guest, t.fiber.cpuContext.gpr[2] ? t.fiber.cpuContext : GetPersistentCpuContext(), sp, top)) {
            CpuContext c;
            std::memcpy(&c, copy, sizeof(CpuContext));
            t.copies.emplace_back(static_cast<uint32_t>(top - copy), c);
        }
    }
    if (const CpuContext* caller = Fiber::GuestFiberManager::SuspendedCallerContext(t.guest)) {
        t.hasCaller = true;
        t.caller = *caller;
    }
}

// The machine as it is now, at the loop top (`ctx`: the loop's registers; `mainSp`: AtLoopTop's own stack, the same
// depth in every run).
Snapshot Take(const CpuContext& ctx, const char* mainSp) {
    Snapshot s;
    s.identity = ProgramIdentity();
    s.card = SdCard::PlainImagePath();
    if (const char* boot = std::getenv("BRAWL_ONLINE_BOOT_FILE")) s.boot = boot;
    char scene[64] = {};
    if (BrawlOnlineBridge::SceneName(scene, sizeof(scene))) s.scene = scene;
    s.banks.resize(std::size(GuestMemoryMap::kBanks));
    for (size_t b = 0; b < std::size(GuestMemoryMap::kBanks); ++b) {
        const auto& info = GuestMemoryMap::kBanks[b];
        const auto* base = static_cast<const uint8_t*>(Memory::GetPointer(info.primary, info.size));
        static const uint8_t zero[kPage] = {};
        for (uint32_t i = 0; i < info.size / kPage; ++i) {
            const uint8_t* page = base + size_t(i) * kPage;
            if (std::memcmp(page, zero, kPage) != 0) s.banks[b].emplace_back(i, std::vector<uint8_t>(page, page + kPage));
        }
    }
    s.cpu = ctx;
    const auto fibers = Fiber::GuestFiberManager::CopyFibers(s.current);
    for (const auto& [guest, fiber] : fibers) {
        Thread t;
        t.guest = guest;
        t.fiber = fiber;
        char* sp = nullptr;
        char* top = nullptr;
        if (HostContext::IsCurrent(fiber.fiber)) {
            // The thread running the loop: its stack from here (AtLoopTop's frame), its registers the loop's.
            if (SaveStates::FiberStack(fiber.fiber, &sp, &top)) {
                t.hasStack = true;
                t.place = HostPlace(mainSp, top);
            }
            GuestPlace(ctx, t.place);
        } else {
            if (!fiber.terminated && SaveStates::FiberStack(fiber.fiber, &sp, &top) && sp != nullptr) {
                t.hasStack = true;
                t.place = HostPlace(sp, top);
            }
            GuestPlace(fiber.cpuContext, t.place);
        }
        ThreadExtras(t, mainSp);
        s.threads.push_back(std::move(t));
    }
    std::sort(s.threads.begin(), s.threads.end(), [](const Thread& a, const Thread& b) { return a.guest < b.guest; });
    {
        std::lock_guard<GuestThreadGuard> lock(OsHleInternal::gSleepTimerGuard);
        for (const auto& e : OsHleInternal::gSleepTimers)
            s.sleepTimers.emplace_back(e.threadPtr,
                                       std::chrono::duration_cast<std::chrono::nanoseconds>(e.deadline.time_since_epoch()).count());
    }
    {
        std::lock_guard<GuestThreadGuard> lock(OsHleInternal::gOutstandingParkGuard);
        s.parks.assign(OsHleInternal::gOutstandingParks.begin(), OsHleInternal::gOutstandingParks.end());
        std::sort(s.parks.begin(), s.parks.end());
    }
    s.now = DetClock::Now();
    s.interruptsEnabled = OsHleInternal::g_interrupts_enabled.load() ? 1 : 0;
    s.interruptMask = OsHleInternal::g_interrupt_mask.load();
    s.retracesPending = Fiber::g_viRetracePendingCount.load();
    s.vi = VI_HLE_SwitchState();
    s.ai = Audio_HLE_SwitchState();
    s.sdio = Sdio_HLE_SwitchState();
    s.codePatch = GuestCodePatch::SwitchState();
    s.sdWritten = SdCard::WrittenSectors();
    return s;
}

// Why `s` cannot load here now (empty: it can): its threads must be this run's, each where this run's is.
std::string LoadProblem(const Snapshot& s, const CpuContext& ctx, const char* mainSp) {
    const Snapshot here = [&] {
        Snapshot h;
        const auto fibers = Fiber::GuestFiberManager::CopyFibers(h.current);
        for (const auto& [guest, fiber] : fibers) {
            Thread t;
            t.guest = guest;
            t.fiber = fiber;
            char* sp = nullptr;
            char* top = nullptr;
            if (HostContext::IsCurrent(fiber.fiber)) {
                if (SaveStates::FiberStack(fiber.fiber, &sp, &top)) {
                    t.hasStack = true;
                    t.place = HostPlace(mainSp, top);
                }
                GuestPlace(ctx, t.place);
            } else {
                if (!fiber.terminated && SaveStates::FiberStack(fiber.fiber, &sp, &top) && sp != nullptr) {
                    t.hasStack = true;
                    t.place = HostPlace(sp, top);
                }
                GuestPlace(fiber.cpuContext, t.place);
            }
            ThreadExtras(t, mainSp);
            h.threads.push_back(std::move(t));
        }
        std::sort(h.threads.begin(), h.threads.end(), [](const Thread& a, const Thread& b) { return a.guest < b.guest; });
        return h;
    }();
    // The guest thread at the loop top: the fiber manager's current one, where none (0) and the main thread (the one on
    // the scheduler fiber, which runs the loop) are the same. Which of the two it notes depends on how the last thread
    // switch came back (a game that has been through a match notes the main thread, one fresh from its boot none), and
    // the load puts the snapshot's note back with the rest of the fibers' (RestoreFibers).
    const auto loopThread = [](const Snapshot& x) -> uint32_t {
        for (const Thread& t : x.threads)
            if (t.guest == x.current && t.fiber.isSchedulerFiber) return 0;
        return x.current;
    };
    char text[160];
    if (loopThread(here) != loopThread(s)) {
        std::snprintf(text, sizeof(text), "another thread runs the loop (%08x here, %08x in the snapshot)", here.current,
                      s.current);
        return text;
    }
    if (here.threads.size() != s.threads.size()) {
        return "the snapshot has " + std::to_string(s.threads.size()) + " threads, this game " + std::to_string(here.threads.size());
    }
    for (size_t i = 0; i < s.threads.size(); ++i) {
        const Thread& a = here.threads[i];
        const Thread& b = s.threads[i];
        if (a.guest != b.guest) {
            std::snprintf(text, sizeof(text), "thread %08x here, %08x in the snapshot", a.guest, b.guest);
            return text;
        }
        if (a.fiber.terminated != b.fiber.terminated || a.hasStack != b.hasStack || a.fiber.entryPoint != b.fiber.entryPoint) {
            std::snprintf(text, sizeof(text), "thread %08x is not the same thread (ended, started or entry differ)", a.guest);
            return text;
        }
        // (An ended thread's OSThread may be memory the game uses again for something else.)
        if ((!a.fiber.terminated && a.queue != b.queue) || a.hasCaller != b.hasCaller) {
            std::snprintf(text, sizeof(text), "thread %08x waits on %08x%s here, on %08x%s in the snapshot", a.guest, a.queue,
                          a.hasCaller ? " (switching)" : "", b.queue, b.hasCaller ? " (switching)" : "");
            return text;
        }
        if (a.copies.size() != b.copies.size() ||
            !std::equal(a.copies.begin(), a.copies.end(), b.copies.begin(),
                        [](const auto& x, const auto& y) { return x.first == y.first; })) {
            std::snprintf(text, sizeof(text), "thread %08x keeps %zu copies of its registers here, %zu in the snapshot", a.guest,
                          a.copies.size(), b.copies.size());
            return text;
        }
        if (!a.hasStack) continue;
        // The same host stack depth, to the byte. Its words are not compared: a frame's slots not written yet hold
        // whatever an earlier call left there (stale return addresses differ between two waits at the same place). With
        // the guest frames below the same too, the host frames are the same functions: a function run another way here
        // (interpreted for one build's patch, translated for the other's) has frames of another size.
        if (a.place.depth != b.place.depth) {
            std::snprintf(text, sizeof(text), "thread %08x waits elsewhere (host stack %llu bytes here, %llu in the snapshot)",
                          a.guest, static_cast<unsigned long long>(a.place.depth), static_cast<unsigned long long>(b.place.depth));
            return text;
        }
        if (a.place.guest != b.place.guest) {
            std::snprintf(text, sizeof(text), "thread %08x is in other guest frames (lr %08x here, %08x in the snapshot)", a.guest,
                          a.place.guest.empty() ? 0u : a.place.guest[0], b.place.guest.empty() ? 0u : b.place.guest[0]);
            return text;
        }
    }
    return {};
}

void Apply(const Snapshot& s, CpuContext& ctx) {
    AxfxAsync::Join();  // no AXFX job still writing guest memory (axfx_async.h)
    aurora_gx_sync();   // nor the GX thread still reading it
    // Guest memory: only the pages that differ are written (most of main.dol's code is the same in every build).
    BrawlDirtyMemory::MarksCleared();  // guest memory rewritten without marks
    static const uint8_t zero[kPage] = {};
    size_t written = 0;
    for (size_t b = 0; b < s.banks.size(); ++b) {
        const auto& info = GuestMemoryMap::kBanks[b];
        auto* base = static_cast<uint8_t*>(Memory::GetPointer(info.primary, info.size));
        size_t next = 0;
        const auto& pages = s.banks[b];
        for (uint32_t i = 0; i < info.size / kPage; ++i) {
            uint8_t* page = base + size_t(i) * kPage;
            const uint8_t* want = zero;
            if (next < pages.size() && pages[next].first == i) want = pages[next++].second.data();
            if (std::memcmp(page, want, kPage) == 0) continue;
            std::memcpy(page, want, kPage);
            GxGuestWrite::NoteRestoredRange(info.primary + i * kPage, kPage);
            ++written;
        }
    }
    GxGuestWrite::BumpRestoredPages();
    // The threads: this run's fibers and stacks, the snapshot's registers.
    ctx = s.cpu;
    if (&ctx != &GetPersistentCpuContext()) GetPersistentCpuContext() = s.cpu;
    MkwApplyHostNiMode(ctx.fpscr);
    uint32_t current = 0;
    auto fibers = Fiber::GuestFiberManager::CopyFibers(current);
    for (auto& [guest, fiber] : fibers) {
        const auto it = std::find_if(s.threads.begin(), s.threads.end(), [&](const Thread& t) { return t.guest == guest; });
        if (it == s.threads.end()) continue;  // (LoadProblem checked the sets are the same)
        fiber.entryPoint = it->fiber.entryPoint;
        fiber.entryArg = it->fiber.entryArg;
        fiber.cpuContext = it->fiber.cpuContext;
        fiber.state = it->fiber.state;
        fiber.terminated = it->fiber.terminated;
        if (it->hasCaller) {
            if (CpuContext* caller = Fiber::GuestFiberManager::SuspendedCallerContext(guest)) *caller = it->caller;
        }
    }
    // The copies of each thread's registers on its stack (LoadProblem checked they are at the same places).
    size_t copies = 0;
    for (auto& [guest, fiber] : fibers) {
        const auto it = std::find_if(s.threads.begin(), s.threads.end(), [&](const Thread& t) { return t.guest == guest; });
        char* sp = nullptr;
        char* top = nullptr;
        if (it == s.threads.end() || it->copies.empty() || fiber.terminated || !SaveStates::FiberStack(fiber.fiber, &sp, &top)) continue;
        for (const auto& [distance, copy] : it->copies) {
            std::memcpy(top - distance, &copy, sizeof(CpuContext));
            ++copies;
        }
    }
    Fiber::GuestFiberManager::RestoreFibers(fibers, s.current);
    {
        std::lock_guard<GuestThreadGuard> lock(OsHleInternal::gSleepTimerGuard);
        OsHleInternal::gSleepTimers.clear();
        for (auto [thread, deadline] : s.sleepTimers)
            OsHleInternal::gSleepTimers.push_back({thread, Clock::time_point{std::chrono::nanoseconds(deadline)}});
    }
    {
        std::lock_guard<GuestThreadGuard> lock(OsHleInternal::gOutstandingParkGuard);
        OsHleInternal::gOutstandingParks = std::unordered_set<uint32_t>(s.parks.begin(), s.parks.end());
    }
    DetClock::SetNowForSwitch(s.now);
    OsHleInternal::g_interrupts_enabled.store(s.interruptsEnabled != 0);
    OsHleInternal::g_interrupt_mask.store(s.interruptMask);
    Fiber::g_viRetracePendingCount.store(s.retracesPending);
    VI_HLE_SetSwitchState(s.vi);
    Audio_HLE_SetSwitchState(s.ai);
    Sdio_HLE_SetSwitchState(s.sdio);
    // The code: compared with the disc's again, the snapshot's recorded patches and module redirects.
    GuestCodePatch::SetSwitchState(s.codePatch);
    GuestCodePatch::Sync();
    RT_LOGF(RT_TAG_RUNTIME,
            "[game switch] %zu page(s) of guest memory written, %zu thread(s) (%zu copies of their registers on their "
            "stacks), scene %s\n",
            written, s.threads.size(), copies, s.scene.c_str());
}

// ---- Requests from the harness (any thread), carried out at the loop top --------------------------------------------
enum class Op { None, Save, Load };
struct Request {
    Op op = Op::None;
    std::string path, card, boot;
    bool taken = false;  // the game's thread has it (under g_mutex): no longer withdrawn
    bool done = false, ok = false;
    std::string error;
    BrawlOnlineBridge::SwitchTimings timings{};
    Clock::time_point asked;
    int waited = 0;
    int waitPasses = kWaitFrames;  // passes it may wait for the disc and the threads (a load the core asks waits longer)
    std::string problem, scene;     // a load's last reason not to load yet and its scene (logged when either changes)
    std::shared_ptr<const Snapshot> snapshot;  // a load's, once read
};

std::mutex g_mutex;
std::condition_variable g_cv;
Request* g_request = nullptr;                                  // under g_mutex
std::map<std::string, std::shared_ptr<const Snapshot>> g_prepared;  // under g_mutex
bool g_holdWanted = false;                                     // under g_mutex
uint64_t g_advance = 0;                                        // passes to run before holding again (under g_mutex)
bool g_held = false;                                           // the game waits at the loop top (under g_mutex)
std::atomic<uint64_t> g_passes{0};

void Finish(Request& r, bool ok, std::string error = {}) {
    r.ok = ok;
    r.error = std::move(error);
    r.done = true;
}

// One request, on the game's thread at the loop top. False: not now (the disc busy, or the threads elsewhere), the
// next pass tries again.
bool Serve(Request& r, CpuContext& ctx, const char* mainSp) {
    if (DvdPendingCallbackCount() != 0 && ++r.waited < r.waitPasses) return false;  // a disc read still finishing
    const auto reached = Clock::now();
    r.timings.wait_ms = Ms(r.asked, reached);
    if (r.op == Op::Save) {
        if (ProgramIdentity().empty()) {
            Finish(r, false, "game switch snapshots are not supported on this platform yet");
            return true;
        }
        AxfxAsync::Join();
        aurora_gx_sync();
        const Snapshot s = Take(ctx, mainSp);
        const std::vector<uint8_t> bytes = Encode(s);
        std::ofstream out(Utf8Path(r.path), std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
        out.close();
        if (!out) {
            Finish(r, false, "cannot write " + r.path);
            return true;
        }
        r.timings.total_ms = Ms(r.asked, Clock::now());
        RT_LOGF(RT_TAG_RUNTIME, "[game switch] snapshot %s: %zu bytes, %zu thread(s), scene %s, in %.0f ms\n", r.path.c_str(),
                bytes.size(), s.threads.size(), s.scene.c_str(), Ms(reached, Clock::now()));
        Finish(r, true);
        return true;
    }
    // Load: the prepared snapshot, else the file (read once: a load may wait a few passes).
    const auto readFrom = Clock::now();
    if (!r.snapshot) {
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (const auto it = g_prepared.find(r.path); it != g_prepared.end()) r.snapshot = it->second;
        }
        if (!r.snapshot) {
            auto s = std::make_shared<Snapshot>();
            std::string error;
            if (!ReadFile(r.path, *s, &error)) {
                Finish(r, false, error);
                return true;
            }
            r.snapshot = std::move(s);
            r.timings.read_ms = Ms(readFrom, Clock::now());
        }
    }
    const std::shared_ptr<const Snapshot> snapshot = r.snapshot;
    const auto read = Clock::now();
    if (const std::string problem = LoadProblem(*snapshot, ctx, mainSp); !problem.empty()) {
        char scene[64] = {};
        BrawlOnlineBridge::SceneName(scene, sizeof(scene));
        if (problem != r.problem || r.scene != scene) {
            r.problem = problem;
            r.scene = scene;
            RT_LOGF(RT_TAG_RUNTIME, "[game switch] load waits (pass %d, scene %s): %s\n", r.waited, scene,
                    problem.c_str());
        }
        if (++r.waited < r.waitPasses) return false;  // a thread still busy: the next passes may find it back in place
        Finish(r, false, "the snapshot does not fit this game now: " + problem);
        return true;
    }
    const auto checked = Clock::now();
    r.timings.check_ms = Ms(read, checked);
    // The card first: the one thing that can still fail leaves the game as it was.
    const std::string card = r.card.empty() ? snapshot->card : r.card;
    if (!card.empty()) {
        std::string error;
        if (!SdCard::SwitchImage(card, snapshot->sdWritten, &error)) {
            Finish(r, false, error + ": the game is as it was");
            return true;
        }
    }
    Apply(*snapshot, ctx);
    const std::string boot = r.boot.empty() ? snapshot->boot : r.boot;
    BrawlOnlineBridge::CoreGameSwitched(card.c_str(), boot.c_str());
    const auto loaded = Clock::now();
    r.timings.load_ms = Ms(checked, loaded);
    r.timings.total_ms = Ms(r.asked, loaded);
    RT_LOGF(RT_TAG_RUNTIME, "[game switch] %s with card %s (boot %s): read %.1f ms, check %.1f ms, load %.1f ms\n",
            r.path.c_str(), card.c_str(), boot.c_str(), r.timings.read_ms, r.timings.check_ms, r.timings.load_ms);
    Finish(r, true);
    return true;
}

bool WaitDone(std::unique_lock<std::mutex>& lock, Request& r, int timeoutMs) {
    if (g_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return r.done; })) return true;
    if (!r.taken) {  // the game never reached its loop top: withdrawn
        if (g_request == &r) g_request = nullptr;
        return false;
    }
    g_cv.wait(lock, [&] { return r.done; });  // being served: it ends within its own wait (waitPasses)
    return true;
}

bool Ask(Request& r, char* error, size_t size, int timeoutMs) {
    r.asked = Clock::now();
    std::unique_lock<std::mutex> lock(g_mutex);
    if (g_request != nullptr) {
        std::snprintf(error, size, "another save or load is in progress");
        return false;
    }
    g_request = &r;
    g_cv.notify_all();
    if (!WaitDone(lock, r, timeoutMs)) {
        std::snprintf(error, size, "the game did not reach its main loop's top (a load screen, or no game running)");
        return false;
    }
    if (!r.ok) std::snprintf(error, size, "%s", r.error.c_str());
    return r.ok;
}

}  // namespace

void AtLoopTop(CpuContext* ctx) {
    char here = 0;  // the stack's depth at the loop top: the same in every run (the thread's place, LoadProblem)
    const char* mainSp = &here;
    g_passes.fetch_add(1, std::memory_order_relaxed);
    bool wasHeld = false;
    for (;;) {
        Request* request = nullptr;
        bool hold = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            request = g_request;
            if (request) {
                request->taken = true;
                hold = g_holdWanted && g_advance == 0;
            } else if (g_advance > 0) {
                --g_advance;
            } else {
                hold = g_holdWanted;
            }
            if (!request && !hold) {
                if (g_held) { g_held = false; g_cv.notify_all(); }
                break;
            }
        }
        if (request) {
            // Served without the lock: a load can take a while, and the harness reads status meanwhile.
            const bool served = Serve(*request, *ctx, mainSp);
            std::lock_guard<std::mutex> lock(g_mutex);
            if (served) {
                g_request = nullptr;
                g_cv.notify_all();
                continue;
            }
            if (!hold) break;  // the next pass tries again
        }
        if (!hold) continue;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (!g_held) { g_held = true; g_cv.notify_all(); }
        }
        wasHeld = true;
        BrawlOnlineBridge::StandStill();  // the window's events, the last picture again
        std::unique_lock<std::mutex> lock(g_mutex);
        g_cv.wait_for(lock, std::chrono::milliseconds(8), [] { return g_request != nullptr || !g_holdWanted || g_advance > 0; });
    }
    if (wasHeld) DetClock::ResetPacing();  // the time held is not time the game is behind
}

}  // namespace GameSwitch

// ---- The bridge (brawl_online_bridge.h): the harness's commands -----------------------------------------------------
namespace BrawlOnlineBridge {

bool SwitchSupported() { return !GameSwitch::ProgramIdentity().empty(); }

bool SwitchSave(const char* path, char* error, size_t size) {
    GameSwitch::Request r;
    r.op = GameSwitch::Op::Save;
    r.path = path;
    return GameSwitch::Ask(r, error, size, 20000);
}

bool SwitchPrepare(const char* path, char* error, size_t size) {
    auto s = std::make_shared<GameSwitch::Snapshot>();
    std::string problem;
    if (!GameSwitch::ReadFile(path, *s, &problem)) {
        std::snprintf(error, size, "%s", problem.c_str());
        return false;
    }
    std::lock_guard<std::mutex> lock(GameSwitch::g_mutex);
    GameSwitch::g_prepared[path] = std::move(s);
    return true;
}

void SwitchForget(const char* path) {
    std::lock_guard<std::mutex> lock(GameSwitch::g_mutex);
    GameSwitch::g_prepared.erase(path);
}

bool SwitchLoad(const char* card, const char* path, const char* boot, SwitchTimings* timings, char* error, size_t size,
                int waitPasses) {
    GameSwitch::Request r;
    if (waitPasses > 0) r.waitPasses = waitPasses;
    r.op = GameSwitch::Op::Load;
    r.path = path;
    r.card = card ? card : "";
    r.boot = boot ? boot : "";
    const bool ok = GameSwitch::Ask(r, error, size, std::max(20000, r.waitPasses * 50));
    if (timings) *timings = r.timings;
    return ok;
}

bool HoldAtLoopTop(bool hold, int timeoutMs) {
    std::unique_lock<std::mutex> lock(GameSwitch::g_mutex);
    GameSwitch::g_holdWanted = hold;
    if (!hold) GameSwitch::g_advance = 0;
    GameSwitch::g_cv.notify_all();
    return GameSwitch::g_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return GameSwitch::g_held == hold; });
}

bool AdvanceHeld(uint64_t passes, int timeoutMs) {
    std::unique_lock<std::mutex> lock(GameSwitch::g_mutex);
    if (!GameSwitch::g_holdWanted || !GameSwitch::g_held) return false;
    const uint64_t target = GameSwitch::g_passes.load() + passes;
    GameSwitch::g_advance = passes;
    GameSwitch::g_cv.notify_all();
    return GameSwitch::g_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] {
        return GameSwitch::g_advance == 0 && GameSwitch::g_held && GameSwitch::g_passes.load() >= target;
    });
}

bool HeldAtLoopTop() {
    std::lock_guard<std::mutex> lock(GameSwitch::g_mutex);
    return GameSwitch::g_held;
}

uint64_t LoopPasses() { return GameSwitch::g_passes.load(); }

}  // namespace BrawlOnlineBridge
