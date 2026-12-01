// The B0XX keyboard layout's evaluator (aurora-main/lib/dolphin/pad/b0xx.cpp) against HayBox's Project M mode:
// src/modes/ProjectM.cpp (true_z_press, ledgedash SOCD override on), ControllerMode::UpdateDirections (stick
// 28/128/228) and socd::second_input_priority_no_reactivation. HayBox's byte v is the PADStatus value v - 128.

#include <dolphin/pad_b0xx.h>

#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>

namespace {

int g_failures = 0;

void Check(bool ok, const std::string& what) {
    if (!ok) {
        std::printf("  FAIL: %s\n", what.c_str());
        ++g_failures;
    }
}

PADStatus Eval(std::initializer_list<PADB0xxInput> keys, PADB0xxSocdState& socd) {
    bool held[PAD_B0XX_INPUT_COUNT] = {};
    for (const PADB0xxInput key : keys) held[key] = true;
    PADStatus status;
    std::memset(&status, 0x5A, sizeof(status));
    PADB0xxEvaluate(held, &socd, &status);
    return status;
}

// A fresh SOCD state per call: keys pressed together from nothing.
PADStatus Eval(std::initializer_list<PADB0xxInput> keys) {
    PADB0xxSocdState socd{};
    return Eval(keys, socd);
}

void CheckStick(const PADStatus& s, int x, int y, const std::string& what) {
    Check(s.stickX == x && s.stickY == y, what + ": stick (" + std::to_string(s.stickX) + "," +
                                              std::to_string(s.stickY) + ") want (" + std::to_string(x) + "," +
                                              std::to_string(y) + ")");
}

void CheckCStick(const PADStatus& s, int x, int y, const std::string& what) {
    Check(s.substickX == x && s.substickY == y, what + ": c-stick (" + std::to_string(s.substickX) + "," +
                                                    std::to_string(s.substickY) + ") want (" + std::to_string(x) +
                                                    "," + std::to_string(y) + ")");
}

void CheckTriggers(const PADStatus& s, int l, int r, const std::string& what) {
    Check(s.triggerLeft == l && s.triggerRight == r, what + ": triggers (" + std::to_string(s.triggerLeft) + "," +
                                                         std::to_string(s.triggerRight) + ") want (" +
                                                         std::to_string(l) + "," + std::to_string(r) + ")");
}

void CheckButtons(const PADStatus& s, unsigned want, const std::string& what) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), ": buttons 0x%04x want 0x%04x", s.button, want);
    Check(s.button == want, what + buf);
}

void TestNeutral() {
    const PADStatus s = Eval({});
    CheckStick(s, 0, 0, "neutral");
    CheckCStick(s, 0, 0, "neutral");
    CheckTriggers(s, 0, 0, "neutral");
    CheckButtons(s, 0, "neutral");
}

void TestCardinals() {
    CheckStick(Eval({PAD_B0XX_RIGHT}), 100, 0, "right");
    CheckStick(Eval({PAD_B0XX_LEFT}), -100, 0, "left");
    CheckStick(Eval({PAD_B0XX_UP}), 0, 100, "up");
    CheckStick(Eval({PAD_B0XX_DOWN}), 0, -100, "down");
    CheckCStick(Eval({PAD_B0XX_C_RIGHT}), 100, 0, "c-right");
    CheckCStick(Eval({PAD_B0XX_C_LEFT}), -100, 0, "c-left");
    CheckCStick(Eval({PAD_B0XX_C_UP}), 0, 100, "c-up");
    CheckCStick(Eval({PAD_B0XX_C_DOWN}), 0, -100, "c-down");
}

void TestDiagonals() {
    // Up diagonals: 83/93. Down diagonals keep the full 100/100 (no override for y == -1).
    CheckStick(Eval({PAD_B0XX_UP, PAD_B0XX_RIGHT}), 83, 93, "up+right");
    CheckStick(Eval({PAD_B0XX_UP, PAD_B0XX_LEFT}), -83, 93, "up+left");
    CheckStick(Eval({PAD_B0XX_DOWN, PAD_B0XX_RIGHT}), 100, -100, "down+right");
}

void TestModX() {
    CheckStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_RIGHT}), 70, 0, "modx right");
    CheckStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_LEFT}), -70, 0, "modx left");
    CheckStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_UP}), 0, 60, "modx up");
    CheckStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_DOWN}), 0, -60, "modx down");
    CheckStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_UP, PAD_B0XX_RIGHT}), 70, 34, "modx up+right");
    CheckStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_DOWN, PAD_B0XX_LEFT}), -70, -34, "modx down+left");
    CheckStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_UP, PAD_B0XX_RIGHT, PAD_B0XX_B}), 85, 31, "modx diag + B");
    const PADStatus airdodge = Eval({PAD_B0XX_MOD_X, PAD_B0XX_DOWN, PAD_B0XX_RIGHT, PAD_B0XX_R});
    CheckStick(airdodge, 82, -35, "modx diag + R (airdodge)");
    CheckTriggers(airdodge, 0, 140, "modx diag + R (airdodge)");
    CheckButtons(airdodge, PAD_TRIGGER_R, "modx diag + R (airdodge)");
    const PADStatus cup = Eval({PAD_B0XX_MOD_X, PAD_B0XX_UP, PAD_B0XX_RIGHT, PAD_B0XX_C_UP});
    CheckStick(cup, 77, 55, "modx diag + c-up");
    CheckCStick(cup, 0, 100, "modx diag + c-up (c-up still on the c-stick)");
    CheckStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_UP, PAD_B0XX_RIGHT, PAD_B0XX_C_DOWN}), 82, 36, "modx diag + c-down");
    CheckStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_UP, PAD_B0XX_RIGHT, PAD_B0XX_C_LEFT}), 84, 50, "modx diag + c-left");
    CheckStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_UP, PAD_B0XX_RIGHT, PAD_B0XX_C_RIGHT}), 72, 61, "modx diag + c-right");
}

void TestModY() {
    CheckStick(Eval({PAD_B0XX_MOD_Y, PAD_B0XX_RIGHT}), 35, 0, "mody right");
    CheckStick(Eval({PAD_B0XX_MOD_Y, PAD_B0XX_UP}), 0, 70, "mody up");
    CheckStick(Eval({PAD_B0XX_MOD_Y, PAD_B0XX_DOWN}), 0, -70, "mody down");
    CheckStick(Eval({PAD_B0XX_MOD_Y, PAD_B0XX_UP, PAD_B0XX_RIGHT}), 28, 58, "mody up+right");
    CheckStick(Eval({PAD_B0XX_MOD_Y, PAD_B0XX_DOWN, PAD_B0XX_LEFT}), -28, -58, "mody down+left");
    CheckStick(Eval({PAD_B0XX_MOD_Y, PAD_B0XX_UP, PAD_B0XX_RIGHT, PAD_B0XX_B}), 28, 85, "mody diag + B");
    CheckStick(Eval({PAD_B0XX_MOD_Y, PAD_B0XX_UP, PAD_B0XX_RIGHT, PAD_B0XX_R}), 51, 82, "mody diag + R");
}

void TestCStick() {
    // ASDI slideoff: c-down + c-left/right.
    CheckCStick(Eval({PAD_B0XX_C_DOWN, PAD_B0XX_C_LEFT}), -35, -98, "c-down+c-left");
    CheckCStick(Eval({PAD_B0XX_C_DOWN, PAD_B0XX_C_RIGHT}), 35, -98, "c-down+c-right");
    // c-up + c-left/right is left alone: full on both axes.
    CheckCStick(Eval({PAD_B0XX_C_UP, PAD_B0XX_C_LEFT}), -100, 100, "c-up+c-left");
    // Mod X + c-left/right: x 65, y 23 * the left stick's vertical direction.
    CheckCStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_C_RIGHT}), 65, 0, "modx c-right");
    CheckCStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_UP, PAD_B0XX_C_RIGHT}), 65, 23, "modx up c-right");
    CheckCStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_DOWN, PAD_B0XX_C_LEFT}), -65, -23, "modx down c-left");
    // Mod X + c-down + c-right: the slideoff angle wins.
    CheckCStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_C_DOWN, PAD_B0XX_C_RIGHT}), 35, -98, "modx c-down+c-right");
}

void TestSocd() {
    PADB0xxSocdState socd{};
    CheckStick(Eval({PAD_B0XX_LEFT}, socd), -100, 0, "socd: left");
    CheckStick(Eval({PAD_B0XX_LEFT, PAD_B0XX_RIGHT}, socd), 100, 0, "socd: left then right -> right");
    CheckStick(Eval({PAD_B0XX_LEFT}, socd), 0, 0, "socd: right released, left held -> neutral (no reactivation)");
    CheckStick(Eval({}, socd), 0, 0, "socd: all released");
    CheckStick(Eval({PAD_B0XX_LEFT}, socd), -100, 0, "socd: left again after release");

    // Vertical pair and c-stick pairs.
    PADB0xxSocdState v{};
    CheckStick(Eval({PAD_B0XX_UP}, v), 0, 100, "socd: up");
    CheckStick(Eval({PAD_B0XX_UP, PAD_B0XX_DOWN}, v), 0, -100, "socd: up then down -> down");
    CheckStick(Eval({PAD_B0XX_UP}, v), 0, 0, "socd: down released -> neutral");
    PADB0xxSocdState c{};
    CheckCStick(Eval({PAD_B0XX_C_RIGHT}, c), 100, 0, "socd: c-right");
    CheckCStick(Eval({PAD_B0XX_C_RIGHT, PAD_B0XX_C_LEFT}, c), -100, 0, "socd: c-right then c-left -> c-left");
    CheckCStick(Eval({PAD_B0XX_C_RIGHT}, c), 0, 0, "socd: c-left released -> neutral");

    // A peek evaluates on a copy: the state a real read sees is the one before the peek.
    PADB0xxSocdState real{};
    Eval({PAD_B0XX_LEFT}, real);
    const PADB0xxSocdState before = real;
    PADB0xxSocdState peekCopy = real;
    CheckStick(Eval({PAD_B0XX_RIGHT}, peekCopy), 100, 0, "peek: right alone");
    Check(std::memcmp(&before, &real, sizeof(real)) == 0, "peek: real state untouched");
    // Had the peek advanced the real state (was Right), Left+Right would resolve to Left.
    CheckStick(Eval({PAD_B0XX_LEFT, PAD_B0XX_RIGHT}, real), 100, 0, "peek: next real read still left then right");
}

void TestLedgedash() {
    // Horizontal SOCD with no vertical and no shield: x = 100 even under Mod X.
    PADB0xxSocdState s{};
    CheckStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_LEFT}, s), -70, 0, "ledgedash: modx left");
    CheckStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_LEFT, PAD_B0XX_RIGHT}, s), 100, 0, "ledgedash: modx left+right");
    // With a vertical direction: no override.
    PADB0xxSocdState sv{};
    Eval({PAD_B0XX_MOD_X, PAD_B0XX_LEFT, PAD_B0XX_UP}, sv);
    CheckStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_LEFT, PAD_B0XX_RIGHT, PAD_B0XX_UP}, sv), 70, 34,
               "ledgedash: vertical held -> modx diagonal");
    // With a shield button: no override.
    for (const PADB0xxInput shield : {PAD_B0XX_L, PAD_B0XX_LIGHT_SHIELD, PAD_B0XX_MID_SHIELD}) {
        PADB0xxSocdState ss{};
        Eval({PAD_B0XX_MOD_X, PAD_B0XX_LEFT, shield}, ss);
        CheckStick(Eval({PAD_B0XX_MOD_X, PAD_B0XX_LEFT, PAD_B0XX_RIGHT, shield}, ss), 70, 0,
                   std::string("ledgedash: shield ") + PADB0xxInputLabel(shield) + " held -> modx 70");
    }
    // Mod Y: 35 normally, 100 on the horizontal SOCD.
    PADB0xxSocdState sy{};
    Eval({PAD_B0XX_MOD_Y, PAD_B0XX_RIGHT}, sy);
    CheckStick(Eval({PAD_B0XX_MOD_Y, PAD_B0XX_RIGHT, PAD_B0XX_LEFT}, sy), -100, 0, "ledgedash: mody right+left");
}

void TestTriggers() {
    const PADStatus light = Eval({PAD_B0XX_LIGHT_SHIELD});
    CheckTriggers(light, 0, 49, "light shield");
    CheckButtons(light, 0, "light shield (no bit)");
    const PADStatus mid = Eval({PAD_B0XX_MID_SHIELD});
    CheckTriggers(mid, 0, 94, "mid shield");
    CheckButtons(mid, 0, "mid shield (no bit)");
    CheckTriggers(Eval({PAD_B0XX_LIGHT_SHIELD, PAD_B0XX_MID_SHIELD}), 0, 94, "light + mid -> mid");
    const PADStatus r = Eval({PAD_B0XX_R});
    CheckTriggers(r, 0, 140, "R");
    CheckButtons(r, PAD_TRIGGER_R, "R");
    CheckTriggers(Eval({PAD_B0XX_R, PAD_B0XX_LIGHT_SHIELD, PAD_B0XX_MID_SHIELD}), 0, 140, "R wins over light/mid");
    const PADStatus l = Eval({PAD_B0XX_L});
    CheckTriggers(l, 140, 0, "L");
    CheckButtons(l, PAD_TRIGGER_L, "L");
    const PADStatus z = Eval({PAD_B0XX_Z});
    CheckButtons(z, PAD_TRIGGER_Z, "Z (true Z press)");
    CheckTriggers(z, 0, 0, "Z (no lightshield macro)");
    CheckButtons(Eval({PAD_B0XX_A, PAD_B0XX_B, PAD_B0XX_X, PAD_B0XX_Y, PAD_B0XX_START}),
                 PAD_BUTTON_A | PAD_BUTTON_B | PAD_BUTTON_X | PAD_BUTTON_Y | PAD_BUTTON_START, "face buttons");
}

void TestDpad() {
    const PADStatus layer = Eval({PAD_B0XX_MOD_X, PAD_B0XX_MOD_Y, PAD_B0XX_C_UP});
    CheckButtons(layer, PAD_BUTTON_UP, "modx+mody c-up -> d-up");
    CheckCStick(layer, 0, 0, "modx+mody: c-stick neutral");
    const PADStatus layer2 = Eval({PAD_B0XX_MOD_X, PAD_B0XX_MOD_Y, PAD_B0XX_C_DOWN, PAD_B0XX_C_LEFT});
    CheckButtons(layer2, PAD_BUTTON_DOWN | PAD_BUTTON_LEFT, "modx+mody c-down+c-left -> d-down+d-left");
    CheckCStick(layer2, 0, 0, "modx+mody c-down+c-left: c-stick neutral");
    CheckButtons(Eval({PAD_B0XX_MOD_X, PAD_B0XX_MOD_Y, PAD_B0XX_C_RIGHT}), PAD_BUTTON_RIGHT, "layer c-right");
    // Only Mod X: C-buttons stay on the C-stick, no D-pad.
    CheckButtons(Eval({PAD_B0XX_MOD_X, PAD_B0XX_C_UP}), 0, "modx only: no d-pad");
    // The D-pad keys.
    const PADStatus up = Eval({PAD_B0XX_DPAD_UP});
    CheckButtons(up, PAD_BUTTON_UP, "d-pad up key");
    CheckStick(up, 0, 0, "d-pad up key: stick neutral");
    CheckButtons(Eval({PAD_B0XX_DPAD_DOWN, PAD_B0XX_DPAD_LEFT, PAD_B0XX_DPAD_RIGHT}),
                 PAD_BUTTON_DOWN | PAD_BUTTON_LEFT | PAD_BUTTON_RIGHT, "d-pad down/left/right keys");
    CheckButtons(Eval({PAD_B0XX_DPAD_UP, PAD_B0XX_MOD_X, PAD_B0XX_MOD_Y, PAD_B0XX_C_UP}), PAD_BUTTON_UP,
                 "d-pad key OR layer");
}

void TestNames() {
    Check(std::strcmp(PADB0xxInputConfigKey(PAD_B0XX_MOD_X), "mod_x") == 0, "config key mod_x");
    Check(std::strcmp(PADB0xxInputLabel(PAD_B0XX_C_DOWN), "C-Down") == 0, "label C-Down");
    Check(std::strcmp(PADB0xxInputDefaultKeyName(PAD_B0XX_UP), "]") == 0, "default up ]");
    Check(std::strcmp(PADB0xxInputDefaultKeyName(PAD_B0XX_C_DOWN), "Space") == 0, "default c_down Space");
    Check(std::strcmp(PADB0xxInputConfigKey(PAD_B0XX_DPAD_RIGHT), "dpad_right") == 0, "config key dpad_right");
    Check(PADB0xxInputConfigKey(PAD_B0XX_INPUT_COUNT) == nullptr, "out of range -> nullptr");
    for (int i = 0; i < PAD_B0XX_INPUT_COUNT; ++i) {
        const auto input = static_cast<PADB0xxInput>(i);
        Check(PADB0xxInputConfigKey(input) && PADB0xxInputLabel(input) && PADB0xxInputDefaultKeyName(input),
              "names for input " + std::to_string(i));
    }
}

} // namespace

int main() {
    TestNeutral();
    TestCardinals();
    TestDiagonals();
    TestModX();
    TestModY();
    TestCStick();
    TestSocd();
    TestLedgedash();
    TestTriggers();
    TestDpad();
    TestNames();
    if (g_failures != 0) {
        std::printf("b0xx keyboard tests: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("b0xx keyboard tests: all passed\n");
    return 0;
}
