#pragma once
// The runtime's own state a game switch carries from the run that made a snapshot (game_switch.h): what the HLE keeps
// outside guest memory that the guest sees or that decides what code runs. Each part as bytes of this build (a
// snapshot only loads into the program that made it); Set* false: bytes of another layout, nothing changed.

#include <cstdint>
#include <string>
#include <vector>

// hle/vi.cpp: the VI's registers, retrace count and the virtual tick of the last retrace (the presentation's real-time
// stamps stay this run's).
std::vector<uint8_t> VI_HLE_SwitchState();
bool VI_HLE_SetSwitchState(const std::vector<uint8_t>& bytes);

// hle/audio/audio.cpp: the AI DMA (block in flight, its due tick); this run's output and its counters stay.
std::vector<uint8_t> Audio_HLE_SwitchState();
bool Audio_HLE_SetSwitchState(const std::vector<uint8_t>& bytes);

// hle/storage/sdio.cpp: /dev/sdio/slot0's registers and card status (an SDHC card or not, its events).
std::vector<uint8_t> Sdio_HLE_SwitchState();
bool Sdio_HLE_SetSwitchState(const std::vector<uint8_t>& bytes);

namespace SdCard {
// Another plain image in the slot (UTF-8 path), with the sectors the game wrote (volatile writes: never written to the
// image) given as (sector, 512 bytes) pairs; false if it does not open (the card in the slot stays).
bool SwitchImage(const std::string& path, const std::vector<std::pair<uint64_t, std::vector<uint8_t>>>& written,
                 std::string* error);
// The sectors the game wrote to this card (volatile writes), for a snapshot.
std::vector<std::pair<uint64_t, std::vector<uint8_t>>> WrittenSectors();
}  // namespace SdCard

namespace GuestCodePatch {
// The patches recorded over the run (every word a mod's code wrote into code, put back when a module is linked
// again) and the module redirects, as bytes.
std::vector<uint8_t> SwitchState();
// After guest memory was replaced: every guarded page compared again (functions whose code now differs from the disc's
// run in the interpreter or their variant; the ones another build patched stay there, running what memory holds), the
// variants checked again, then the recorded patches and redirects replaced by `bytes`.
bool SetSwitchState(const std::vector<uint8_t>& bytes);
}  // namespace GuestCodePatch
