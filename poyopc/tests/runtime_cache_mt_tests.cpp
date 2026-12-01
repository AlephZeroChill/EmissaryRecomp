// Disk cache and Precompile concurrency (also run under the x64-tsan preset): engines on several threads sharing one
// cache directory, several processes sharing one (fork on POSIX, CreateProcess of this executable on Windows), and
// Precompile + host invalidation racing with running guest code.
#include "runtime_cache_test_util.h"

#include <thread>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

using namespace rt_test;
using namespace cache_test;
using poyopc::CompileStats;
using poyopc::State;

namespace {

uint32_t ProgramOrg(int i) { return 0x80100000u + 0x10000u * static_cast<uint32_t>(i); }
uint32_t ProgramData(int i) { return 0x80800000u + 0x10000u * static_cast<uint32_t>(i); }

// Runs program i (its own address, its own constant) on a fresh engine over `dir`, `rounds` times with a flush each
// time (so writers interleave). Returns false on a wrong result.
bool RunProgram(const std::string& dir, int i, int rounds) {
    std::string error;
    poyopc::EngineOptions o = CacheOptions(dir, 1);  // default arena size: the cache directory depends on it
    auto e = poyopc::Engine::Create(o, &error);
    if (!e) return false;
    const auto load = [&](const Asm& a) {
        for (size_t k = 0; k < a.words().size(); ++k) {
            const uint32_t be = poyopc::Bswap32(a.words()[k]);
            e->memory().Write(a.org() + 4 * static_cast<uint32_t>(k), &be, 4);
        }
        e->InvalidateRange(a.org(), static_cast<uint32_t>(a.words().size() * 4));
    };
    load(SumMain(ProgramOrg(i), ProgramData(i)));
    load(SumHelper(ProgramOrg(i), i));
    load(SumMain(ProgramOrg(99), ProgramData(99)));  // shared by everyone
    load(SumHelper(ProgramOrg(99), 99));
    bool ok = true;
    for (int r = 0; r < rounds; ++r) {
        ok &= CallR3(*e, ProgramOrg(i), 10 + r) == SumExpected(10 + r, i);
        ok &= CallR3(*e, ProgramOrg(99), 5) == SumExpected(5, 99);
        e->FlushDiskCache();
    }
    return ok;
}

// Every program's regions come from the disk now.
void CheckAllCached(const std::string& dir, int programs) {
    auto m = Machine::Create(Mode::Native, CacheOptions(dir, 1));
    if (!m->native) return;
    for (int i : {99}) {
        m->Load(SumMain(ProgramOrg(i), ProgramData(i)));
        m->Load(SumHelper(ProgramOrg(i), i));
    }
    for (int i = 0; i < programs; ++i) {
        m->Load(SumMain(ProgramOrg(i), ProgramData(i)));
        m->Load(SumHelper(ProgramOrg(i), i));
    }
    for (int i = 0; i < programs; ++i) CHECK_EQ(CallR3(*m->engine, ProgramOrg(i), 9), SumExpected(9, i));
    CHECK_EQ(CallR3(*m->engine, ProgramOrg(99), 9), SumExpected(9, 99));
    const CompileStats s = m->engine->GetCompileStats();
    CHECK_EQ(s.compiled, 0u);
    CHECK_EQ(s.diskLoaded, 2u * static_cast<uint64_t>(programs + 1));
    CHECK(s.diskEntries >= 2u * static_cast<uint64_t>(programs + 1));
}

#if defined(_WIN32)
// Child mode: this executable started by the process test with POYO_CACHE_CHILD="<index> <dir>".
struct ChildMode {
    ChildMode() {
        char buf[4096];
        const DWORD n = GetEnvironmentVariableA("POYO_CACHE_CHILD", buf, sizeof buf);
        if (n == 0 || n >= sizeof buf) return;
        char* rest = nullptr;
        const int index = static_cast<int>(std::strtol(buf, &rest, 10));
        while (rest && *rest == ' ') ++rest;
        ExitProcess(RunProgram(rest ? rest : "", index, 4) ? 0 : 1);
    }
} g_childMode;
#endif

bool SpawnChildren(const std::string& dir, int count) {
#if defined(_WIN32)
    wchar_t exe[32768];
    if (GetModuleFileNameW(nullptr, exe, 32768) == 0) return false;
    std::vector<PROCESS_INFORMATION> procs;
    for (int i = 0; i < count; ++i) {
        const std::string value = std::to_string(i) + " " + dir;
        SetEnvironmentVariableA("POYO_CACHE_CHILD", value.c_str());
        STARTUPINFOW si{};
        si.cb = sizeof si;
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"\"" + std::wstring(exe) + L"\" RuntimeCacheMt_NoSuchTest";
        if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return false;
        procs.push_back(pi);
    }
    SetEnvironmentVariableA("POYO_CACHE_CHILD", nullptr);
    bool ok = true;
    for (PROCESS_INFORMATION& pi : procs) {
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        ok &= code == 0;
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    return ok;
#else
    std::vector<pid_t> pids;
    for (int i = 0; i < count; ++i) {
        const pid_t pid = fork();
        if (pid < 0) return false;
        if (pid == 0) _exit(RunProgram(dir, i, 4) ? 0 : 1);
        pids.push_back(pid);
    }
    bool ok = true;
    for (pid_t pid : pids) {
        int status = 0;
        while (waitpid(pid, &status, 0) < 0) {
        }
        ok &= WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }
    return ok;
#endif
}

}  // namespace

TEST(RuntimeCacheMt_ThreadsShareDirectory) {
    if (!Machine::Create(Mode::Native)->native) return;
    TempDir dir;
    constexpr int kThreads = 4;
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < kThreads; ++i)
        threads.emplace_back([&, i] {
            if (!RunProgram(dir.path(), i, 3)) failures.fetch_add(1);
        });
    for (std::thread& t : threads) t.join();
    CHECK_EQ(failures.load(), 0);
    CheckAllCached(dir.path(), kThreads);
}

TEST(RuntimeCacheMt_ProcessesShareDirectory) {
#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
    return;  // fork + TSan's runtime threads: covered by the thread test under TSan, by this one elsewhere
#endif
#endif
    if (!Machine::Create(Mode::Native)->native) return;
    TempDir dir;
    constexpr int kChildren = 4;
    CHECK(SpawnChildren(dir.path(), kChildren));
    CheckAllCached(dir.path(), kChildren);
}

TEST(RuntimeCacheMt_PrecompileWhileRunning) {
    // A guest thread keeps calling program 0 while this thread precompiles programs 1..N (and program 0 itself)
    // and rewrites program 1's helper constant through host writes (invalidating loaded / precompiled regions).
    for (Mode mode : {Mode::Native, Mode::Ir}) {
        TempDir dir;
        auto m = Machine::Create(mode, CacheOptions(dir.path(), 3));
        constexpr int kPrograms = 6;
        for (int i = 0; i < kPrograms; ++i) {
            m->Load(SumMain(ProgramOrg(i), ProgramData(i)));
            m->Load(SumHelper(ProgramOrg(i), i));
        }
        std::atomic<bool> done{false};
        std::atomic<int> wrong{0};
        std::thread guest([&] {
            for (int r = 0; r < 300 && !done.load(); ++r) {
                State s = NewState();
                s.gpr[1] = 0x80E00000u;
                s.gpr[3] = 8;
                m->engine->Call(s, ProgramOrg(0));
                if (s.gpr[3] != SumExpected(8, 0)) wrong.fetch_add(1);
            }
        });
        std::vector<uint32_t> pcs;
        for (int i = 0; i < kPrograms; ++i) {
            pcs.push_back(ProgramOrg(i));
            pcs.push_back(ProgramOrg(i) + 0x400);
        }
        for (int round = 0; round < 20; ++round) {
            m->engine->Precompile(pcs.data(), pcs.size());
            // Helper of program 1: `addi r3, r3, k` is its fourth word; k alternates.
            const int32_t k = 1 + (round & 1) * 100;
            const uint32_t be = poyopc::Bswap32(interp_test::DForm(Opcode::Addi, 3, 3, k));
            m->engine->Write(ProgramOrg(1) + 0x400 + 12, &be, 4);  // under the engine lock: race-free
            if (round % 4 == 3) m->engine->WaitForPrecompile();
        }
        m->engine->WaitForPrecompile();
        const int32_t k = 1 + (19 & 1) * 100;
        done.store(true);
        guest.join();
        CHECK_EQ(wrong.load(), 0);
        CHECK_EQ(CallR3(*m->engine, ProgramOrg(1), 6), SumExpected(6, k));
        for (int i = 2; i < kPrograms; ++i) CHECK_EQ(CallR3(*m->engine, ProgramOrg(i), 6), SumExpected(6, i));
        m->engine->FlushDiskCache();
    }
}

TEST(RuntimeCacheMt_EngineDestroyedWhilePrecompiling) {
    // Destruction stops the workers (dropping queued work) and writes what was queued for the disk.
    TempDir dir;
    for (int rep = 0; rep < 5; ++rep) {
        auto m = Machine::Create(Mode::Native, CacheOptions(dir.path(), 4));
        std::vector<uint32_t> pcs;
        for (int i = 0; i < 6; ++i) {
            m->Load(SumMain(ProgramOrg(i), ProgramData(i)));
            m->Load(SumHelper(ProgramOrg(i), i));
            pcs.push_back(ProgramOrg(i));
            pcs.push_back(ProgramOrg(i) + 0x400);
        }
        m->engine->Precompile(pcs.data(), pcs.size());
        m.reset();
    }
}
