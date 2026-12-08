#pragma once
// Game switch (Brawl Online's docs/design/game-switch.md): one running game becomes another Brawl build (Project+,
// Cobalt, REX, vBrawl...) from a snapshot made at that build's character select, without a restart.
//
// Every Brawl build Brawl Online plays is the same disc with another SD card and code list: once a build runs, its
// codes, plugin and loaded files are all in guest memory. Its threads are not: each guest thread is a host fiber whose
// host stack holds where it is, and a save state (save_states.h) copies those stacks, so it only loads in the process
// that made it. A snapshot is therefore made where the threads are at the same places in every build: the main loop's
// top (BrawlOnlineCore::RunLoop), where Brawl Online's rollback restores guest memory each frame too. There the main
// thread sits in the same frames every frame and the others wait in the same calls (P+, Cobalt X 1.34, vBrawl V4 and
// REX at their CSS: the same threads, the same stacks and resume points). A load keeps this process's fibers and stacks
// and puts back what they hold of the guest: guest memory, each thread's registers and the copies of them its stack
// keeps, and the runtime's own state the guest sees (the timeline, VI, AI DMA, the SD card and its controller, sleep
// timers, interrupts, the code patches recorded over the run and the module redirects; game_switch_state.h). It
// refuses a snapshot whose threads are not where this process's are (another scene, a thread more or less, another
// host stack depth, other guest frames).
//
// Not carried: guest registers that translated frames keep in host locals across the call a thread waits in (they
// stay this process's: a build whose waiting threads hold other values there resumes them with the old build's), and
// the host side of sound. Brawl Online's docs/design/game-switch.md §6.
//
// A snapshot only loads into the program that made it (the same exe), with Brawl Online's core in it; Windows only so
// far (the program's identity).

#include <cstdint>
#include <string>

struct CpuContext;

namespace GameSwitch {

// The main loop's top, every pass (BrawlOnlineCore::RunLoop): the harness's hold and frame advance, and the saves and
// loads asked for meanwhile. The game's thread.
void AtLoopTop(CpuContext* ctx);

}  // namespace GameSwitch
