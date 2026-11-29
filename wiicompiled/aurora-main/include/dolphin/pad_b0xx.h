#ifndef DOLPHIN_PAD_B0XX_H
#define DOLPHIN_PAD_B0XX_H

#include <dolphin/pad.h>

#ifdef __cplusplus
extern "C" {
#endif

// The B0XX keyboard layout: digital keys turned into B0XX analog coordinates the way HayBox's Project M mode does
// (Mod X / Mod Y, second-input-priority SOCD without reactivation, light and mid shield, a D-pad layer on
// Mod X + Mod Y). The inputs, in Config.toml [gc_keyboard_b0xx] order.
typedef enum PADB0xxInput {
  PAD_B0XX_UP = 0,
  PAD_B0XX_DOWN,
  PAD_B0XX_LEFT,
  PAD_B0XX_RIGHT,
  PAD_B0XX_MOD_X,
  PAD_B0XX_MOD_Y,
  PAD_B0XX_A,
  PAD_B0XX_B,
  PAD_B0XX_L,
  PAD_B0XX_R,
  PAD_B0XX_X,
  PAD_B0XX_Y,
  PAD_B0XX_Z,
  PAD_B0XX_C_UP,
  PAD_B0XX_C_DOWN,
  PAD_B0XX_C_LEFT,
  PAD_B0XX_C_RIGHT,
  PAD_B0XX_LIGHT_SHIELD,
  PAD_B0XX_MID_SHIELD,
  PAD_B0XX_START,
  PAD_B0XX_DPAD_UP,
  PAD_B0XX_DPAD_DOWN,
  PAD_B0XX_DPAD_LEFT,
  PAD_B0XX_DPAD_RIGHT,
  PAD_B0XX_INPUT_COUNT
} PADB0xxInput;

// HayBox's SocdState for one pair.
typedef struct PADB0xxSocdPair {
  bool wasDir1;
  bool wasDir2;
  bool lockDir1;
  bool lockDir2;
} PADB0xxSocdPair;

// The four pairs: (Left, Right), (Down, Up), (C-Left, C-Right), (C-Down, C-Up). Zero-initialize it.
typedef struct PADB0xxSocdState {
  PADB0xxSocdPair pairs[4];
} PADB0xxSocdState;

// One update from the keys held: resolves SOCD (advancing *socd) and writes status->button, the sticks and the
// triggers (analogA/analogB/err are left alone). Evaluate on a copy of the state to look without changing it.
void PADB0xxEvaluate(const bool held[PAD_B0XX_INPUT_COUNT], PADB0xxSocdState* socd, PADStatus* status);

// Config.toml key ("mod_x"), UI label ("Mod X") and default key name (b0xx-ahk's, an SDL scancode name: "V").
// nullptr for an input out of range.
const char* PADB0xxInputConfigKey(PADB0xxInput input);
const char* PADB0xxInputLabel(PADB0xxInput input);
const char* PADB0xxInputDefaultKeyName(PADB0xxInput input);

// Implemented in pad.cpp: the keyboard pad's layout (every port whose keyboard is active) and the B0XX key
// bindings (one key per input: an SDL scancode, a PAD_KEY_MOUSE_* button or PAD_KEY_INVALID for unbound). Neither is
// saved in keyboard_bindings.dat; the runtime applies them from Config.toml.
typedef enum PADKeyboardLayout {
  PAD_KEYBOARD_LAYOUT_STOCK = 0,
  PAD_KEYBOARD_LAYOUT_B0XX = 1,
} PADKeyboardLayout;

void PADSetKeyboardLayout(PADKeyboardLayout layout);
PADKeyboardLayout PADGetKeyboardLayout();
void PADSetB0xxKeyBinding(PADB0xxInput input, s32 scancode);
// PAD_B0XX_INPUT_COUNT scancodes in PADB0xxInput order (defaults until set).
const s32* PADGetB0xxKeyBindings(u32* count);
// Every binding back to its default key.
void PADResetB0xxKeyBindings();

#ifdef __cplusplus
}
#endif

#endif
