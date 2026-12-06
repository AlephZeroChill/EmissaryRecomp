# gc_host

Boots a GameCube disc on Poyo with the hardware emulated at the register level. The game's own code runs unmodified,
SDK included (OS, DVD, VI, PAD, AX, GX); nothing is replaced with a native. That makes it the general path for games
Emissary has no per-game support for, and an end-to-end test of Poyo on code that was never translated.

Built with `GC_HOST_LIVE` it is playable: a window drawn by Aurora straight from the game's GX FIFO, the game's own
AX mix played through SDL, and controllers and the keyboard read through Aurora. Without it the machine runs headless:
the GX stream is walked for what the CPU waits on, and frames can be recorded as a Dolphin FIFO log for
`aurora_dff_runner`.

## In Emissary

The machine is a library (`gc_machine`) and Emissary's runtime embeds it: in a Poyo build (`MKW_POYO`), a GameCube disc
image as the game folder (`dvd_root` in `Config.toml`, a plain `.iso` / `.gcm`) plays in GameCube mode
(`wiicompiled/runtime/src/poyo/gamecube_mode.cpp`) with Emissary's window, settings overlay, controller handling
(including the GameCube adapter and its bindings) and audio output, and nothing of Brawl's.

## Playing (standalone)

```
(cd poyo && cmake --preset x64-live) && ninja -C build/poyo/x64-live gc_host
build/poyo/x64-live/tools/gc_host/gc_host <disc.iso>
```

Configuring fetches Aurora's dependencies (SDL3 and others) the first time. A controller SDL knows is player 1; the
keyboard plays player 1 too: arrows for the main stick, IJKL the C stick, X / Z / C / S for A / B / X / Y, Enter for
Start, D for Z, Q / W for L / R, TFGH the D-pad. Alt+Enter switches to fullscreen and back; closing the window quits.

- `--vsync`: present on the display's refresh (default: each frame as soon as it is ready).
- `--fullscreen`: start fullscreen.
- `--scale N`: the window in multiples of 640x480 (default 1.5).
- `--shot FRAME FILE`: save the picture presented at frame FRAME as a .bmp (repeatable); `--wav FILE`: also write the
  sound to a .wav. For checking a run without watching it, e.g. under `gamescope --backend headless`.
- `--headless`: the machine alone, as in a build without Aurora.

## Usage

```
gc_host <disc.iso> [--seconds N] [--pads FILE] [--dff out.dff FROM COUNT] [--dsp-coef FILE] [--ir] [--dump-threads]
        [--verbose]
```

- `--pads FILE`: a controller script, one step per line: `FRAME PORT BUTTONS FRAMES [X Y]`. From the FRAME-th XFB
  copy, for FRAMES frames, port PORT (0-3) holds BUTTONS (`A,B,X,Y,START,Z,R,L,DUP,DDOWN,DLEFT,DRIGHT` joined by
  commas, or `-`) and, with X Y, its main stick (0-255, 128 centred). Lines starting with `#` are comments.
- `--dff out.dff FROM COUNT`: records frames FROM to FROM+COUNT-1. Then `aurora_dff_runner out.dff --out-dir DIR`
  writes them as PNGs.
- `--dsp-coef FILE`: the DSP coefficient ROM (`dsp_coef.bin`) for the AX voices' polyphase resampling. By default
  gc_host looks next to itself, then in the source tree (`wiicompiled/runtime/assets/dsp`); without it those voices
  are resampled linearly, as Dolphin does.
- `--ir`: Poyo's IR interpreter instead of native code (to tell a code generation bug from a host bug).
- `--dump-threads`: the OS thread list (retail SDK layout) at exit, for a game that stops making progress.

Once a second it prints frames per second, busy time per frame (wall time not spent in an idle exit), interrupts per
second, GX draws per frame and AX command lists per second. `OSReport` output arrives on the IPL UART and is printed.

## How it works

**Boot.** As Dolphin's BS2 emulation: the low-memory globals the IPL leaves (disc ID, memory size, clocks, console type
devkit so `OSReport` reaches the UART, default exception vectors), then the disc's own apploader, run on Poyo, loads
the DOL and the FST.

**CPU.** One guest thread of execution on one host thread. The host delivers exceptions between Poyo's exits:

| Poyo exit | gc_host |
|---|---|
| `Syscall` | system call exception (0xC00) |
| `FpUnavailable` | FP unavailable exception (0x800): the OS's lazy FPU switch |
| `Trap` | program exception (0x700) |
| `Rfi` | continue at SRR0 (the interpreter restored MSR) |
| `Idle` (`b .`) | sleep until an interrupt is pending |
| `Stopped` | take the pending external interrupt (0x500) or decrementer (0x900) if MSR[EE] |
| `Invalid` below 24 MiB | real-mode code jumped to a physical address: continue at its cached alias |

Exception handlers run at their physical vectors; Poyo fetches from the cached view, so they run at 0x80000000 + vector
(the same memory). Loads and stores at physical addresses reach MEM1 through Poyo's guest window.

**Engine options and hooks it relies on** (all off or unset by default, so Emissary's runtime is unaffected):

- `SetStoreHandler` with the GX write-gather pipe: every MMIO store, the FIFO in runs.
- `SetTimebase`: the time base from guest time (40.5 MHz; below).
- `StallNanos`: the time Poyo spent compiling on demand, which guest time leaves out.
- `SetSprHandler`: DEC reads and writes (the decrementer is scheduled from them), time-base writes.
- `EngineOptions::pollLoops`: a loop polls for `RequestStop`, so a guest loop waiting for an interrupt's side effect
  can be stopped and the interrupt delivered.
- `EngineOptions::idleExit`: a branch to itself exits instead of spinning.
- `EngineOptions::fpUnavailable`: a floating-point instruction with MSR[FP] clear exits before it runs. The OS saves
  FPU registers lazily and an interrupt callback that uses the FPU depends on this to keep the interrupted thread's
  registers.
- `RequestStop`: the timer thread's way to get an interrupt delivered.

**Devices.** Registers live in Poyo's MMIO backing, which guest loads read directly; the store handler applies writes
and their side effects. A timer thread advances what moves with time.

| Device | Modelled |
|---|---|
| PI | interrupt cause and mask, the CPU FIFO's base / end / write pointer |
| VI | beam position (DPV / DPH) and display interrupts from guest time and the game's timing registers |
| DI | reads (with the disc ID subcommand), inquiry, seek / stream / motor commands as no-ops; each completes after Dolphin's time (300 us, a read 600 us plus 32 MiB/s) |
| SI | four standard controllers (ID, origin, direct polls, polled input buffers always fresh), from the pad script |
| EXI | the IPL device: RTC, SRAM (Dolphin's defaults), UART; the memory card slots are empty |
| AI | the stream sample counter (AISCNT) and its interrupt |
| DSP | mailboxes, the ROM's boot handshake, the IPL init microcode, AX's command lists (mixed by `ax.cpp`, below; the done mail at once, its interrupt 2500 CPU cycles later, as Dolphin) |
| Audio DMA | 32-byte blocks at the AI's DSP rate (32 or 48 kHz); each buffer goes to the front end as it starts, its interrupt when it ends |
| ARAM | 16 MiB, DMA both ways, busy for Dolphin's measured 246 CPU cycles per 32 bytes |
| CP / PE | status, draw done and token interrupts; the FIFO is consumed at once |
| GX | walked (`gx_fifo.cpp`): vertex formats to size draws, BP state, TMEM loads (TLUT, preload), display lists in place; drawn by Aurora in a live build |

**AX.** `ax.cpp` is a port of Dolphin's AX microcode HLE (GameCube): the command lists (setup, voices, aux send and
return, compressor, output), and per voice the DSP's sample accelerator (ADPCM, PCM8, PCM16 from ARAM, loops and
stream history), polyphase / linear / nearest resampling, the volume envelope, the low-pass filter and the mix into the
main and aux buses, with per-millisecond parameter updates. The oldest microcode's voice layout and mixer encoding
(`0x4E8A8B21`) are handled too.

**Live front end** (`live.cpp`, the `Frontend` interface in `machine.h`). Every gather-pipe run goes to Aurora's
hardware FIFO decoder (`aurora_submit_guest_fifo`) as well as the walker; Aurora reads display lists, vertex arrays,
textures and TLUTs from guest memory in place and runs EFB copies natively. At each XFB copy the CPU thread stops,
presents the frame (the EFB carried over, as the hardware never clears it on its own) and reads the controllers into the
SI's poll buffers. Audio is queued to an SDL stream; should the sound card's clock run slow, a buffer that would take the
queue past 100 ms is dropped instead of letting the delay grow.

Approximations worth knowing when a game misbehaves:

- Time is guest time, not cycle counted: wall time since boot, less the time the guest could not run (Poyo compiling a
  region on demand, the front end presenting a frame). Every device keeps time by it: the time base and decrementer,
  the video beam, the AI sample counter, the audio DMA, and the DVD / ARAM DMA / AX completions (which take Dolphin's
  times). Kept by wall time, a host stall let console time pass between two guest instructions: an alarm set just
  before a thread slept on it fired before the sleep, nothing woke the thread, and the game froze or never finished
  loading. When the guest falls behind, the game runs slower, as Dolphin's does; runs are still not deterministic.
- Reading the DSP's mailbox has no side effect here (Poyo's MMIO loads read backing), so a DSP mail is taken as read
  when the CPU next writes a mail to the DSP. The ROM handshake and AX alternate that way.
- The SDK's `AIInit` times single sample-counter edges with interrupts off; the timer keeps AISCNT continuously
  current for 3 ms after each AI control write so those measurements land in the hardware's window.
- A stop drops every published dispatch entry, so the timer asks for one at most every 0.5 ms while an interrupt is
  pending (and every 100 ms for the status line).
- Headless, EFB copies leave RAM unchanged; in a live build Aurora performs them. EFB peeks (CPU reads of the EFB) read
  zero either way.
- Aurora reads guest memory when its GX thread decodes, a little after the CPU wrote the FIFO, as a dual-core
  emulator does.

## Status

- **Sonic Riders Tournament Edition 3.0** (`GXSRTE`): playable. Menus and a 4-player race render correctly live at
  60 fps, with sound. Busy time in the race is about 4.5-5 ms per frame live (3-4 ms headless).
- **Sonic Gems Collection** (`G2XE8P`, a build that starts Sonic the Fighters): boots through the SDK (OS, DVD, AI
  calibration, AX), reaches its first screen at 60 fps with interrupts and AX running, but does not get past it: the
  CPU never idles there and the screen's textures are never drawn, live as headless. Not understood yet.

Not done: memory cards (games see empty slots), EFB peeks, the IPL ROM's fonts, PAL / progressive timing beyond what
the VI registers give, DVD audio streaming, Wii titles.
