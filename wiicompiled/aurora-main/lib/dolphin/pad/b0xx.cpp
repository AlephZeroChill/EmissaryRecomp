// The B0XX keyboard layout's evaluator: a port of HayBox's Project M mode (src/modes/ProjectM.cpp with
// true_z_press and the ledgedash SOCD override on), ControllerMode::UpdateDirections and
// socd::second_input_priority_no_reactivation. HayBox -> B0XX inputs: lf1 Right, lf2 Down, lf3 Left, lf4 L,
// lt1 Mod X, lt2 Mod Y, mb1 Start, rt1 A, rt2 C-Down, rt3 C-Left, rt4 C-Up, rt5 C-Right, rf1 B, rf2 X, rf3 Z,
// rf4 Up, rf5 R, rf6 Y, rf7 Light Shield. rf8 (D-pad up in Project M) is Mid Shield here (R analog 94, as
// Melee20Button's rf8), and the D-pad keys are OR'd into the D-pad. No Nunchuk, mb2 or mb3.
// No SDL: the runtime's unit tests compile this file alone.
#include <dolphin/pad_b0xx.h>

namespace {

constexpr int kStickMin = 28;
constexpr int kStickNeutral = 128;
constexpr int kStickMax = 228;

struct InputInfo {
  const char* key;
  const char* label;
  const char* defaultKey;
};

// PADB0xxInput order; defaults are b0xx-ahk's hotkeys.ini.
constexpr InputInfo kInputs[PAD_B0XX_INPUT_COUNT] = {
    {"up", "Up", "]"},
    {"down", "Down", "3"},
    {"left", "Left", "2"},
    {"right", "Right", "4"},
    {"mod_x", "Mod X", "V"},
    {"mod_y", "Mod Y", "B"},
    {"a", "A", "M"},
    {"b", "B", "O"},
    {"l", "L", "Q"},
    {"r", "R", "9"},
    {"x", "X", "P"},
    {"y", "Y", "0"},
    {"z", "Z", "["},
    {"c_up", "C-Up", "K"},
    {"c_down", "C-Down", "Space"},
    {"c_left", "C-Left", "N"},
    {"c_right", "C-Right", ","},
    {"light_shield", "Light Shield", "-"},
    {"mid_shield", "Mid Shield", "="},
    {"start", "Start", "7"},
    {"dpad_up", "D-Pad Up", "Up"},
    {"dpad_down", "D-Pad Down", "Down"},
    {"dpad_left", "D-Pad Left", "Left"},
    {"dpad_right", "D-Pad Right", "Right"},
};

// socd::second_input_priority_no_reactivation.
void SecondInputPriorityNoReactivation(bool& dir1, bool& dir2, PADB0xxSocdPair& state) {
  bool result1 = false;
  bool result2 = false;
  const bool dir1Pressed = dir1;
  const bool dir2Pressed = dir2;
  if (dir1Pressed && dir2Pressed) {
    if (state.wasDir2) {
      result1 = true;
      result2 = false;
      state.lockDir2 = true;
    }
    if (state.wasDir1) {
      result1 = false;
      result2 = true;
      state.lockDir1 = true;
    }
  }
  if (!dir1Pressed && dir2Pressed && !state.lockDir2) {
    result1 = false;
    result2 = true;
    state.wasDir2 = true;
    state.wasDir1 = false;
    state.lockDir1 = false;
  }
  if (dir1Pressed && !dir2Pressed && !state.lockDir1) {
    result1 = true;
    result2 = false;
    state.wasDir1 = true;
    state.wasDir2 = false;
    state.lockDir2 = false;
  }
  if (!dir1Pressed && !dir2Pressed) {
    state.wasDir2 = false;
    state.wasDir1 = false;
    state.lockDir1 = false;
    state.lockDir2 = false;
  }
  dir1 = result1;
  dir2 = result2;
}

struct Directions {
  bool horizontal = false;
  bool vertical = false;
  bool diagonal = false;
  int x = 0;
  int y = 0;
  int cx = 0;
  int cy = 0;
};

// HayBox's analog outputs (bytes, neutral 128).
struct Outputs {
  int leftStickX = kStickNeutral;
  int leftStickY = kStickNeutral;
  int rightStickX = kStickNeutral;
  int rightStickY = kStickNeutral;
  int triggerLAnalog = 0;
  int triggerRAnalog = 0;
};

// ControllerMode::UpdateDirections.
Directions UpdateDirections(bool lsLeft, bool lsRight, bool lsDown, bool lsUp, bool rsLeft, bool rsRight, bool rsDown,
                            bool rsUp, Outputs& outputs) {
  Directions directions;
  outputs.leftStickX = kStickNeutral;
  outputs.leftStickY = kStickNeutral;
  outputs.rightStickX = kStickNeutral;
  outputs.rightStickY = kStickNeutral;

  if (lsLeft || lsRight) {
    directions.horizontal = true;
    if (lsLeft) {
      directions.x = -1;
      outputs.leftStickX = kStickMin;
    } else {
      directions.x = 1;
      outputs.leftStickX = kStickMax;
    }
  }
  if (lsDown || lsUp) {
    directions.vertical = true;
    if (lsDown) {
      directions.y = -1;
      outputs.leftStickY = kStickMin;
    } else {
      directions.y = 1;
      outputs.leftStickY = kStickMax;
    }
  }
  if (directions.horizontal && directions.vertical) {
    directions.diagonal = true;
  }

  if (rsLeft || rsRight) {
    if (rsLeft) {
      directions.cx = -1;
      outputs.rightStickX = kStickMin;
    } else {
      directions.cx = 1;
      outputs.rightStickX = kStickMax;
    }
  }
  if (rsDown || rsUp) {
    if (rsDown) {
      directions.cy = -1;
      outputs.rightStickY = kStickMin;
    } else {
      directions.cy = 1;
      outputs.rightStickY = kStickMax;
    }
  }
  return directions;
}

s8 StickValue(const int v) { return static_cast<s8>(v - kStickNeutral); }

} // namespace

void PADB0xxEvaluate(const bool held[PAD_B0XX_INPUT_COUNT], PADB0xxSocdState* socd, PADStatus* status) {
  bool in[PAD_B0XX_INPUT_COUNT];
  for (int i = 0; i < PAD_B0XX_INPUT_COUNT; ++i) {
    in[i] = held[i];
  }

  // ProjectM::HandleSocd: horizontal SOCD from the keys as pressed, then each pair resolved.
  const bool horizontalSocd = in[PAD_B0XX_LEFT] && in[PAD_B0XX_RIGHT];
  SecondInputPriorityNoReactivation(in[PAD_B0XX_LEFT], in[PAD_B0XX_RIGHT], socd->pairs[0]);
  SecondInputPriorityNoReactivation(in[PAD_B0XX_DOWN], in[PAD_B0XX_UP], socd->pairs[1]);
  SecondInputPriorityNoReactivation(in[PAD_B0XX_C_LEFT], in[PAD_B0XX_C_RIGHT], socd->pairs[2]);
  SecondInputPriorityNoReactivation(in[PAD_B0XX_C_DOWN], in[PAD_B0XX_C_UP], socd->pairs[3]);

  const bool modX = in[PAD_B0XX_MOD_X];
  const bool modY = in[PAD_B0XX_MOD_Y];
  const bool dpadLayer = modX && modY;

  // ProjectM::UpdateDigitalOutputs (true Z press).
  u16 button = 0;
  if (in[PAD_B0XX_A]) button |= PAD_BUTTON_A;
  if (in[PAD_B0XX_B]) button |= PAD_BUTTON_B;
  if (in[PAD_B0XX_X]) button |= PAD_BUTTON_X;
  if (in[PAD_B0XX_Y]) button |= PAD_BUTTON_Y;
  if (in[PAD_B0XX_Z]) button |= PAD_TRIGGER_Z;
  const bool triggerLDigital = in[PAD_B0XX_L];
  const bool triggerRDigital = in[PAD_B0XX_R];
  if (triggerLDigital) button |= PAD_TRIGGER_L;
  if (triggerRDigital) button |= PAD_TRIGGER_R;
  if (in[PAD_B0XX_START]) button |= PAD_BUTTON_START;
  if (dpadLayer) {
    if (in[PAD_B0XX_C_UP]) button |= PAD_BUTTON_UP;
    if (in[PAD_B0XX_C_DOWN]) button |= PAD_BUTTON_DOWN;
    if (in[PAD_B0XX_C_LEFT]) button |= PAD_BUTTON_LEFT;
    if (in[PAD_B0XX_C_RIGHT]) button |= PAD_BUTTON_RIGHT;
  }
  if (in[PAD_B0XX_DPAD_UP]) button |= PAD_BUTTON_UP;
  if (in[PAD_B0XX_DPAD_DOWN]) button |= PAD_BUTTON_DOWN;
  if (in[PAD_B0XX_DPAD_LEFT]) button |= PAD_BUTTON_LEFT;
  if (in[PAD_B0XX_DPAD_RIGHT]) button |= PAD_BUTTON_RIGHT;

  // ProjectM::UpdateAnalogOutputs.
  Outputs outputs;
  const Directions directions =
      UpdateDirections(in[PAD_B0XX_LEFT], in[PAD_B0XX_RIGHT], in[PAD_B0XX_DOWN], in[PAD_B0XX_UP], in[PAD_B0XX_C_LEFT],
                       in[PAD_B0XX_C_RIGHT], in[PAD_B0XX_C_DOWN], in[PAD_B0XX_C_UP], outputs);

  // ProjectM's lf4 || rf7, plus Mid Shield (it takes rf8's place).
  const bool shieldButtonPressed = in[PAD_B0XX_L] || in[PAD_B0XX_LIGHT_SHIELD] || in[PAD_B0XX_MID_SHIELD];
  const bool b = in[PAD_B0XX_B];
  const bool r = in[PAD_B0XX_R];
  const bool cUp = in[PAD_B0XX_C_UP];
  const bool cDown = in[PAD_B0XX_C_DOWN];
  const bool cLeft = in[PAD_B0XX_C_LEFT];
  const bool cRight = in[PAD_B0XX_C_RIGHT];
  const int x = directions.x;
  const int y = directions.y;

  if (directions.diagonal) {
    if (y == 1) {
      outputs.leftStickX = 128 + (x * 83);
      outputs.leftStickY = 128 + (y * 93);
    }
  }

  /* Mod X */
  if (modX) {
    if (directions.horizontal) {
      outputs.leftStickX = 128 + (x * 70);
    }
    if (directions.vertical) {
      outputs.leftStickY = 128 + (y * 60);
    }

    if (directions.cx != 0) {
      outputs.rightStickX = 128 + (directions.cx * 65);
      outputs.rightStickY = 128 + (y * 23);
    }

    if (directions.diagonal) {
      // Default MX Diagonal
      outputs.leftStickX = 128 + (x * 70);
      outputs.leftStickY = 128 + (y * 34);

      if (b) {
        outputs.leftStickX = 128 + (x * 85);
        outputs.leftStickY = 128 + (y * 31);
      }

      // Airdodge angle
      if (r) {
        outputs.leftStickX = 128 + (x * 82);
        outputs.leftStickY = 128 + (y * 35);
      }

      if (cUp) {
        outputs.leftStickX = 128 + (x * 77);
        outputs.leftStickY = 128 + (y * 55);
      }

      if (cDown) {
        outputs.leftStickX = 128 + (x * 82);
        outputs.leftStickY = 128 + (y * 36);
      }

      if (cLeft) {
        outputs.leftStickX = 128 + (x * 84);
        outputs.leftStickY = 128 + (y * 50);
      }

      if (cRight) {
        outputs.leftStickX = 128 + (x * 72);
        outputs.leftStickY = 128 + (y * 61);
      }
    }
  }

  /* Mod Y */
  if (modY) {
    if (directions.horizontal) {
      outputs.leftStickX = 128 + (x * 35);
    }
    if (directions.vertical) {
      outputs.leftStickY = 128 + (y * 70);
    }

    if (directions.diagonal) {
      outputs.leftStickX = 128 + (x * 28);
      outputs.leftStickY = 128 + (y * 58);

      if (b) {
        outputs.leftStickX = 128 + (x * 28);
        outputs.leftStickY = 128 + (y * 85);
      }

      if (r) {
        outputs.leftStickX = 128 + (x * 51);
        outputs.leftStickY = 128 + (y * 82);
      }

      if (cUp) {
        outputs.leftStickX = 128 + (x * 55);
        outputs.leftStickY = 128 + (y * 77);
      }

      if (cDown) {
        outputs.leftStickX = 128 + (x * 34);
        outputs.leftStickY = 128 + (y * 82);
      }

      if (cLeft) {
        outputs.leftStickX = 128 + (x * 40);
        outputs.leftStickY = 128 + (y * 84);
      }

      if (cRight) {
        outputs.leftStickX = 128 + (x * 62);
        outputs.leftStickY = 128 + (y * 72);
      }
    }
  }

  // C-stick ASDI slideoff angle overrides any other C-stick modifiers (such as angled fsmash).
  if (directions.cx != 0 && directions.cy == -1) {
    outputs.rightStickX = 128 + (directions.cx * 35);
    outputs.rightStickY = 128 + (directions.cy * 98);
  }

  // Horizontal SOCD overrides X-axis modifiers (for ledgedash maximum jump trajectory).
  if (horizontalSocd && !directions.vertical && !shieldButtonPressed) {
    outputs.leftStickX = 128 + (x * 100);
  }

  if (in[PAD_B0XX_LIGHT_SHIELD]) {
    outputs.triggerRAnalog = 49;
  }
  if (in[PAD_B0XX_MID_SHIELD]) {
    outputs.triggerRAnalog = 94;
  }
  if (triggerLDigital) {
    outputs.triggerLAnalog = 140;
  }
  if (triggerRDigital) {
    outputs.triggerRAnalog = 140;
  }

  // Shut off C-stick when using D-Pad layer.
  if (dpadLayer) {
    outputs.rightStickX = 128;
    outputs.rightStickY = 128;
  }

  status->button = button;
  status->stickX = StickValue(outputs.leftStickX);
  status->stickY = StickValue(outputs.leftStickY);
  status->substickX = StickValue(outputs.rightStickX);
  status->substickY = StickValue(outputs.rightStickY);
  status->triggerLeft = static_cast<u8>(outputs.triggerLAnalog);
  status->triggerRight = static_cast<u8>(outputs.triggerRAnalog);
}

const char* PADB0xxInputConfigKey(const PADB0xxInput input) {
  return input >= 0 && input < PAD_B0XX_INPUT_COUNT ? kInputs[input].key : nullptr;
}

const char* PADB0xxInputLabel(const PADB0xxInput input) {
  return input >= 0 && input < PAD_B0XX_INPUT_COUNT ? kInputs[input].label : nullptr;
}

const char* PADB0xxInputDefaultKeyName(const PADB0xxInput input) {
  return input >= 0 && input < PAD_B0XX_INPUT_COUNT ? kInputs[input].defaultKey : nullptr;
}
