/**
 * @file        input/switch/switch_input_driver.cpp
 * @brief       Input driver for Nintendo Switch pads through libnx HID
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/input/switch/switch_input_driver.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cmath>
#include <chrono>  // ME3 (2026-12-12, ultimate base port 52): input_switch_disconnect_grace_ms
#include <cstdio>
#include <cstring>
#include <vector>
#include <string>
#include <tuple>

#include <rex/chrono/clock.h>
#include <rex/cvar.h>
#include <rex/input/rumble_sender.h>
#include <rex/logging.h>
#include <rex/ui/keybinds.h>
#include <rex/ui/ui_event.h>
#include <rex/ui/virtual_key.h>

#include <switch.h>

extern "C" bool RexSwitchSetCurrentThreadMask(int preferred, unsigned long long mask);  // core/threading_switch.cpp
extern "C" unsigned long long RexSwitchProcessCoreMask(void);

// Face buttons. By position (the default since 2026-10-07, the user's choice): as on the Xbox 360 pad the game was
// made for, the bottom button (B on Switch controllers) acts as A, the right one (A) as B, the left one (Y) as X and
// the top one (X) as Y. false = by letter (the Switch's A acts as A), as in other Switch games. It applies at once;
// the settings menu reads it too (window_switch.cpp). input_p1_* / input_p2_* below override single buttons.
REXCVAR_DEFINE_BOOL(input_xbox_layout, true, "Input",
                    "Face buttons by position, as on an Xbox 360 pad (the bottom button, B, acts as A). "
                    "false = by letter: the Switch's A acts as A");

// Motion (gyro) aiming, from masseffect-cinnamon (2026-11-03): the controller's gyroscope adds to the right stick, so
// turning or tilting the console (or the right Joy-Con, or a Pro Controller) moves the camera and the aim. Rotation
// about the gravity axis turns the camera whatever the angle the controller is held at; tilting it about its own
// left-right axis looks up and down. The physical right stick still works on top. See ApplyGyro. Off by default here
// (the profile tomls turn it on); L+R+X / L+R+Y change the sensitivity while it is on.
// Ultimate base port 560 (me2a-nx v1.0.2; its user: "Remove/disable the legacy popup menu triggered by L + R +
// D-Pad"): for a player build. ME3 holds LB / RB for squad powers while the D-pad gives squad orders. true: as before.
REXCVAR_DEFINE_BOOL(input_lr_dpad_menus, true, "Input",
                    "L+R with a D-pad direction opens the SDK's developer windows (debug overlay, settings, log, "
                    "achievements). false: they do not open")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
// ME3 (2026-12-13): on by default (ME3 has no profile tomls; ME2's profiles set 1 and both axes inverted, the user's
// choice of 2026-11-03). ZL is ME3's aim too.
REXCVAR_DEFINE_INT32(input_gyro, 1, "Input",
                     "Gyro aiming: 0 = off, 1 = while ZL (aim / zoom) is held, 2 = always")
    .range(0, 2);
REXCVAR_DEFINE_DOUBLE(input_gyro_sensitivity, 3.0, "Input",
                      "Gyro aiming speed: the right stick is fully pushed at 120 / sensitivity degrees per second "
                      "of controller rotation (in game: L+R+X raises it, L+R+Y lowers it, by 0.5)")
    .range(0.5, 10.0);
REXCVAR_DEFINE_DOUBLE(input_gyro_deadzone, 1.5, "Input",
                      "Gyro aiming: rotation slower than this many degrees per second is ignored (hand tremor, "
                      "sensor drift)");
REXCVAR_DEFINE_INT32(input_gyro_min_stick, 9500, "Input",
                     "Gyro aiming: first stick value past the deadzone, so small motions get past the game's own "
                     "stick deadzone (0-32767)");
REXCVAR_DEFINE_BOOL(input_gyro_invert_x, true, "Input", "Gyro aiming: invert left/right");
REXCVAR_DEFINE_BOOL(input_gyro_invert_y, true, "Input", "Gyro aiming: invert up/down");

// ME3 (2026-12-12, ultimate base port 52, sasrt-nx 2026-11-03): a pad HID reports absent for a moment (a Bluetooth
// hiccup, a style change) reached the game as a disconnect at once, and the game paused for it. The pad is now kept,
// with its last state, for this long before the game is told; a pad that connects meanwhile ends the grace at once.
REXCVAR_DEFINE_INT32(input_switch_disconnect_grace_ms, 1000, "Input",
                     "A controller HID reports as not connected is kept, with its last state, for this long before "
                     "the game is told it is gone (a Bluetooth hiccup or a layout change clears in well under a "
                     "second); a controller that connects meanwhile (the handheld's Joy-Cons taken off, a new pad) ends "
                     "it at once. 0: reported at once, as before");

// ME3 (2026-12-24, work/me3_perf_map/rumble_1224.md): B89's fight recording put 0.72 % of the game thread (0.18 ms a
// frame on average, more in the frames that shake) in hidSendVibrationValues, a request that blocks until HID answers.
REXCVAR_DEFINE_BOOL(input_rumble_async, false, "Input",
                    "The controller's vibration is sent by a thread of its own; the game's thread only leaves the "
                    "newest value for it (it can arrive up to 8 ms later). false: sent on the game's thread, as before")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_BOOL(input_switch_diagnostic_shortcuts, false, "Input",
                    "Enable diagnostic controller chords: L+R+ZL toggles GPU A/B tests; "
                    "L+R+ZR opens the controller applet");

// Remapping, per player: which Switch buttons press each Xbox 360 button, read at start (sa2.toml sections
// [input_p1] and [input_p2]: a = "B, ZR" there is input_p1_a). Empty = the default (the layout above for A/B/X/Y; for
// the rest, the button in the same place). A comma-separated list of: A B X Y L R ZL ZR PLUS MINUS LSTICK RSTICK UP
// DOWN LEFT RIGHT SL SR, or NONE. Player 1's map also serves players 3 and 4. Single Joy-Cons held sideways name their
// four face buttons by the place they take there (the right one is A, the bottom one B, the top one X, the left one Y),
// as two-handed controllers do.
#define REX_INPUT_MAP_CVARS(P, WHO)                                                                                 \
  REXCVAR_DEFINE_STRING(input_##P##_a, "", "Input", WHO ": Switch buttons for the Xbox A button (empty = default)"); \
  REXCVAR_DEFINE_STRING(input_##P##_b, "", "Input", WHO ": Switch buttons for the Xbox B button");                  \
  REXCVAR_DEFINE_STRING(input_##P##_x, "", "Input", WHO ": Switch buttons for the Xbox X button");                  \
  REXCVAR_DEFINE_STRING(input_##P##_y, "", "Input", WHO ": Switch buttons for the Xbox Y button");                  \
  REXCVAR_DEFINE_STRING(input_##P##_lb, "", "Input", WHO ": Switch buttons for the left bumper (default L)");       \
  REXCVAR_DEFINE_STRING(input_##P##_rb, "", "Input", WHO ": Switch buttons for the right bumper (default R)");      \
  REXCVAR_DEFINE_STRING(input_##P##_lt, "", "Input", WHO ": Switch buttons for the left trigger (default ZL)");     \
  REXCVAR_DEFINE_STRING(input_##P##_rt, "", "Input", WHO ": Switch buttons for the right trigger (default ZR)");    \
  REXCVAR_DEFINE_STRING(input_##P##_start, "", "Input", WHO ": Switch buttons for Start (default PLUS)");           \
  REXCVAR_DEFINE_STRING(input_##P##_back, "", "Input", WHO ": Switch buttons for Back (default MINUS)");            \
  REXCVAR_DEFINE_STRING(input_##P##_ls, "", "Input", WHO ": Switch buttons for the left stick click (LSTICK)");     \
  REXCVAR_DEFINE_STRING(input_##P##_rs, "", "Input", WHO ": Switch buttons for the right stick click (RSTICK)");    \
  REXCVAR_DEFINE_STRING(input_##P##_up, "", "Input", WHO ": Switch buttons for D-pad up (default UP)");             \
  REXCVAR_DEFINE_STRING(input_##P##_down, "", "Input", WHO ": Switch buttons for D-pad down (default DOWN)");       \
  REXCVAR_DEFINE_STRING(input_##P##_left, "", "Input", WHO ": Switch buttons for D-pad left (default LEFT)");       \
  REXCVAR_DEFINE_STRING(input_##P##_right, "", "Input", WHO ": Switch buttons for D-pad right (default RIGHT)")
REX_INPUT_MAP_CVARS(p1, "Player 1");
REX_INPUT_MAP_CVARS(p2, "Player 2");
#undef REX_INPUT_MAP_CVARS

// Single Joy-Cons (one per player, for multiplayer) are held sideways: the system is told so (it then turns the
// stick for that grip), and the four buttons under the player's right thumb become the face buttons. SL and SR are
// the triggers (ZL / ZR: the camera in Sonic Adventure 2), the minus or plus button is Start, the stick is the left
// stick. false = held upright (the system's default; no remapping).
REXCVAR_DEFINE_BOOL(input_joycon_sideways, true, "Input",
                    "Single Joy-Cons are held sideways, one per player (face buttons, stick and SL/SR turned "
                    "accordingly)")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

// Route recording for unattended test runs: the game's own pad input, written and played back here.
// MINUS on pad 1 marks the start (and, while recording, the end), so the load time before the route does not
// matter; the game does not see MINUS while either is set. Lines: "ms<TAB>npad buttons (hex)<TAB>lx ly rx ry".
REXCVAR_DEFINE_STRING(input_record, "", "Input",
                      "Record pad 1 to this file (e.g. sdmc:/switch/masseffect-nx/route.tsv) between two MINUS presses");
REXCVAR_DEFINE_STRING(input_play, "", "Input",
                      "Play this recorded file (input_record) back as pad 1, starting at the next MINUS press");

#if defined(REX_SWITCH_INPUT_DIAGNOSTICS)
REXCVAR_DEFINE_STRING(input_test_commands, "", "Input/Diagnostics",
                      "Opt-in local controller test file: sequence buttons(hex) hold_ms lx ly rx ry. Empty disables it");
#endif

namespace rex::ui {
// rex/ui/overlay/debug_overlay.h (not included here because it pulls in ImGui).
bool DebugOverlayOpen();
}  // namespace rex::ui

namespace rex::input::nx {

namespace {

// input_gyro: the six-axis sensor handles of the layout attached to a pad (redone when the layout changes, like the
// vibration devices) and the filtered sensor values.
struct GyroState {
  std::array<HidSixAxisSensorHandle, 2> handles{};
  int count = 0;  // handles started (0 = not set up)
  int use = 0;    // the handle read: the right Joy-Con of a pair, else the only one
  HidNpadIdType npad_id = HidNpadIdType_No1;
  uint32_t style = 0;
  bool failed_logged = false;
  // Low-passed "up" direction from the accelerometer (gravity), in sensor axes.
  float up_x = 0.0f, up_y = 0.0f, up_z = 1.0f;
  bool up_valid = false;
  // Smoothed turn and tilt rates, degrees per second.
  float yaw = 0.0f, pitch = 0.0f;
};

/*
 * input_gyro (from masseffect-cinnamon): adds the controller's rotation to the right stick (rx, ry), for the pad's
 * attached layout.
 *
 * The six-axis sensor reports angular velocity in revolutions per second and acceleration in G, in the controller's
 * own axes. Turning the camera is rotation about the world's vertical: the accelerometer's low-passed reading points
 * "up" (a resting accelerometer measures the reaction to gravity), so the turn rate is the angular velocity projected on
 * it, which works whether the console is held upright or a Pro Controller is tilted. Looking up and down is rotation
 * about the controller's left-right (X) axis. The rate maps to the stick like a held stick: past the deadzone it starts
 * at input_gyro_min_stick (to clear the game's own stick deadzone) and is full at 120 / sensitivity degrees per second.
 * `aiming` = the button that acts as the left trigger (aim / zoom) is held.
 */
void ApplyGyro(GyroState& g, HidNpadIdType slot_npad, bool aiming, int16_t& rx, int16_t& ry) {
  const int32_t mode = REXCVAR_GET(input_gyro);
  if (mode == 0) {
    if (g.count) {
      for (int i = 0; i < g.count; ++i) hidStopSixAxisSensor(g.handles[i]);
      g.count = 0;
    }
    return;
  }

  // The layout attached now, as for the vibration devices.
  const HidNpadIdType npad_id = slot_npad;
  uint32_t style = 0;
  int count = 0, use = 0;
  if (npad_id == HidNpadIdType_Handheld) {
    style = HidNpadStyleTag_NpadHandheld;
    count = 1;
  } else {
    const uint32_t attached = hidGetNpadStyleSet(npad_id);
    if (attached & HidNpadStyleTag_NpadFullKey) {
      style = HidNpadStyleTag_NpadFullKey;
      count = 1;
    } else if (attached & HidNpadStyleTag_NpadJoyDual) {
      style = HidNpadStyleTag_NpadJoyDual;
      count = 2;
      use = 1;  // the right Joy-Con: the aiming hand
    } else if (attached & HidNpadStyleTag_NpadJoyRight) {
      style = HidNpadStyleTag_NpadJoyRight;
      count = 1;
    } else if (attached & HidNpadStyleTag_NpadJoyLeft) {
      style = HidNpadStyleTag_NpadJoyLeft;
      count = 1;
    } else {
      return;  // nothing with a gyroscope
    }
  }
  if (!g.count || g.npad_id != npad_id || g.style != style) {
    for (int i = 0; i < g.count; ++i) hidStopSixAxisSensor(g.handles[i]);
    g.count = 0;
    g.up_valid = false;
    g.yaw = g.pitch = 0.0f;
    const Result rc =
        hidGetSixAxisSensorHandles(g.handles.data(), count, npad_id, static_cast<HidNpadStyleTag>(style));
    if (R_FAILED(rc)) {
      if (!g.failed_logged) {
        g.failed_logged = true;
        REXLOG_WARN("[gyro] no six-axis sensor for npad {} style 0x{:X}: 0x{:08X}", int(npad_id), style, rc);
      }
      return;
    }
    for (int i = 0; i < count; ++i) hidStartSixAxisSensor(g.handles[i]);
    g.count = count;
    g.use = use;
    g.npad_id = npad_id;
    g.style = style;
    REXLOG_INFO("[gyro] six-axis sensor started for npad {} style 0x{:X} (input_gyro = {})", int(npad_id), style, mode);
  }

  HidSixAxisSensorState s{};
  if (!hidGetSixAxisSensorStates(g.handles[g.use], &s, 1)) return;
  // Gravity direction, low-passed so hand motion barely moves it.
  const float a = std::sqrt(s.acceleration.x * s.acceleration.x + s.acceleration.y * s.acceleration.y +
                            s.acceleration.z * s.acceleration.z);
  if (a > 0.5f && a < 1.5f) {
    const float k = g.up_valid ? 0.05f : 1.0f;
    g.up_x += (s.acceleration.x / a - g.up_x) * k;
    g.up_y += (s.acceleration.y / a - g.up_y) * k;
    g.up_z += (s.acceleration.z / a - g.up_z) * k;
    const float n = std::sqrt(g.up_x * g.up_x + g.up_y * g.up_y + g.up_z * g.up_z);
    if (n > 0.0f) {
      g.up_x /= n;
      g.up_y /= n;
      g.up_z /= n;
    }
    g.up_valid = true;
  }
  if (!g.up_valid) return;
  const float w_x = s.angular_velocity.x * 360.0f, w_y = s.angular_velocity.y * 360.0f,
              w_z = s.angular_velocity.z * 360.0f;  // degrees per second
  const float yaw = w_x * g.up_x + w_y * g.up_y + w_z * g.up_z;  // positive = turning right (measured on console)
  const float pitch = w_x;                                          // top towards the player = looking up
  g.yaw += (yaw - g.yaw) * 0.6f;  // a little smoothing against sensor noise
  g.pitch += (pitch - g.pitch) * 0.6f;
  if (mode == 1 && !aiming) return;  // only while aiming

  const double dz = std::max(0.0, REXCVAR_GET(input_gyro_deadzone));
  const double full = 120.0 / std::max(0.05, REXCVAR_GET(input_gyro_sensitivity));
  const double min_stick = std::clamp(double(REXCVAR_GET(input_gyro_min_stick)), 0.0, 32767.0);
  const auto to_stick = [&](double rate) {
    const double m = std::abs(rate) - dz;
    if (m <= 0.0) return 0.0;
    const double v = min_stick + (32767.0 - min_stick) * std::min(1.0, m / std::max(1.0, full - dz));
    return rate < 0.0 ? -v : v;
  };
  double sx = to_stick(g.yaw);  // turning right -> stick right
  double sy = to_stick(g.pitch);
  if (REXCVAR_GET(input_gyro_invert_x)) sx = -sx;
  if (REXCVAR_GET(input_gyro_invert_y)) sy = -sy;
  rx = static_cast<int16_t>(std::clamp(double(rx) + sx, -32768.0, 32767.0));
  ry = static_cast<int16_t>(std::clamp(double(ry) + sy, -32768.0, 32767.0));
}

constexpr int16_t kThumbThreshold = 0x4E00;
constexpr uint8_t kTriggerThreshold = 0x1F;
constexpr uint32_t kRepeatDelayMs = 400;
constexpr uint32_t kRepeatRateMs = 100;

// Low byte of a DeviceId is the slot, the upper half a per-run connection
// counter, so a pad that reconnects never gets an id it had before.
constexpr uint64_t kDeviceIdTag = 0x4E5800;  // "NX"

// Which Switch buttons press each Xbox 360 button: per player (1, and 2; players 3-4 use player 1's), one table per
// face-button layout (input_xbox_layout), that player's overrides (input_p1_* / input_p2_*) applied to both. Built
// once at Setup.
struct ButtonTable {
  std::array<uint64_t, 16> buttons{};  // per XInput button bit (X_INPUT_GAMEPAD_*: bit i)
  uint64_t left_trigger = 0, right_trigger = 0;
};
std::array<std::array<ButtonTable, 2>, 2> g_tables;  // [player 1 / 2][0 by letter, 1 by position]

constexpr int BitIndex(uint16_t bit) { return std::countr_zero(bit); }

// One name of input_p1_* / input_p2_*: the Switch buttons it stands for (0 for NONE), false when unknown.
bool SwitchButtonByName(std::string name, uint64_t& out) {
  for (char& c : name) c = char(std::toupper(static_cast<unsigned char>(c)));
  static const std::pair<const char*, uint64_t> kNames[] = {
      {"A", HidNpadButton_A},          {"B", HidNpadButton_B},          {"X", HidNpadButton_X},
      {"Y", HidNpadButton_Y},          {"L", HidNpadButton_L},          {"R", HidNpadButton_R},
      {"ZL", HidNpadButton_ZL},        {"ZR", HidNpadButton_ZR},        {"PLUS", HidNpadButton_Plus},
      {"+", HidNpadButton_Plus},       {"MINUS", HidNpadButton_Minus},  {"-", HidNpadButton_Minus},
      {"LSTICK", HidNpadButton_StickL}, {"L3", HidNpadButton_StickL},  {"RSTICK", HidNpadButton_StickR},
      {"R3", HidNpadButton_StickR},    {"UP", HidNpadButton_Up},        {"DOWN", HidNpadButton_Down},
      {"LEFT", HidNpadButton_Left},    {"RIGHT", HidNpadButton_Right},  {"SL", HidNpadButton_AnySL},
      {"SR", HidNpadButton_AnySR},     {"NONE", 0},
  };
  for (const auto& [n, mask] : kNames)
    if (name == n) {
      out = mask;
      return true;
    }
  return false;
}

// "A, ZR" -> their buttons; false (and logged) when a name is unknown, then the default stays.
bool ParseButtonList(const char* cvar, const std::string& list, uint64_t& out) {
  uint64_t mask = 0;
  std::string token;
  auto flush = [&]() {
    if (token.empty()) return true;
    uint64_t m = 0;
    if (!SwitchButtonByName(token, m)) {
      REXLOG_WARN("{}: unknown Switch button \"{}\" (A B X Y L R ZL ZR PLUS MINUS LSTICK RSTICK UP DOWN LEFT RIGHT "
                  "SL SR NONE); the default is kept",
                  cvar, token);
      return false;
    }
    mask |= m;
    token.clear();
    return true;
  };
  for (char c : list) {
    if (c == ',' || c == ';' || c == '|' || c == ' ' || c == '\t') {
      if (!flush()) return false;
    } else {
      token += c;
    }
  }
  if (!flush()) return false;
  out = mask;
  return true;
}

void BuildButtonTables() {
  for (auto& player : g_tables) {
    for (int layout = 0; layout < 2; ++layout) {
      ButtonTable& t = player[layout];
      t = {};
      const bool by_position = layout == 1;
      t.buttons[BitIndex(X_INPUT_GAMEPAD_A)] = by_position ? HidNpadButton_B : HidNpadButton_A;
      t.buttons[BitIndex(X_INPUT_GAMEPAD_B)] = by_position ? HidNpadButton_A : HidNpadButton_B;
      t.buttons[BitIndex(X_INPUT_GAMEPAD_X)] = by_position ? HidNpadButton_Y : HidNpadButton_X;
      t.buttons[BitIndex(X_INPUT_GAMEPAD_Y)] = by_position ? HidNpadButton_X : HidNpadButton_Y;
      t.buttons[BitIndex(X_INPUT_GAMEPAD_DPAD_UP)] = HidNpadButton_Up;
      t.buttons[BitIndex(X_INPUT_GAMEPAD_DPAD_DOWN)] = HidNpadButton_Down;
      t.buttons[BitIndex(X_INPUT_GAMEPAD_DPAD_LEFT)] = HidNpadButton_Left;
      t.buttons[BitIndex(X_INPUT_GAMEPAD_DPAD_RIGHT)] = HidNpadButton_Right;
      t.buttons[BitIndex(X_INPUT_GAMEPAD_START)] = HidNpadButton_Plus;
      t.buttons[BitIndex(X_INPUT_GAMEPAD_BACK)] = HidNpadButton_Minus;
      t.buttons[BitIndex(X_INPUT_GAMEPAD_LEFT_SHOULDER)] = HidNpadButton_L;
      t.buttons[BitIndex(X_INPUT_GAMEPAD_RIGHT_SHOULDER)] = HidNpadButton_R;
      t.buttons[BitIndex(X_INPUT_GAMEPAD_LEFT_THUMB)] = HidNpadButton_StickL;
      t.buttons[BitIndex(X_INPUT_GAMEPAD_RIGHT_THUMB)] = HidNpadButton_StickR;
      t.left_trigger = HidNpadButton_ZL;
      t.right_trigger = HidNpadButton_ZR;
    }
  }
  // The overrides: the same in both layouts, since they name Switch buttons.
  struct Override {
    const char* name;
    std::string value;
    int bit;  // XInput bit index; -1 / -2 = left / right trigger
  };
#define REX_INPUT_OVERRIDES(P)                                                                      \
  {                                                                                                 \
    {"input_" #P "_a", REXCVAR_GET(input_##P##_a), BitIndex(X_INPUT_GAMEPAD_A)},                  \
    {"input_" #P "_b", REXCVAR_GET(input_##P##_b), BitIndex(X_INPUT_GAMEPAD_B)},                  \
    {"input_" #P "_x", REXCVAR_GET(input_##P##_x), BitIndex(X_INPUT_GAMEPAD_X)},                  \
    {"input_" #P "_y", REXCVAR_GET(input_##P##_y), BitIndex(X_INPUT_GAMEPAD_Y)},                  \
    {"input_" #P "_lb", REXCVAR_GET(input_##P##_lb), BitIndex(X_INPUT_GAMEPAD_LEFT_SHOULDER)},    \
    {"input_" #P "_rb", REXCVAR_GET(input_##P##_rb), BitIndex(X_INPUT_GAMEPAD_RIGHT_SHOULDER)},   \
    {"input_" #P "_lt", REXCVAR_GET(input_##P##_lt), -1},                                         \
    {"input_" #P "_rt", REXCVAR_GET(input_##P##_rt), -2},                                         \
    {"input_" #P "_start", REXCVAR_GET(input_##P##_start), BitIndex(X_INPUT_GAMEPAD_START)},      \
    {"input_" #P "_back", REXCVAR_GET(input_##P##_back), BitIndex(X_INPUT_GAMEPAD_BACK)},         \
    {"input_" #P "_ls", REXCVAR_GET(input_##P##_ls), BitIndex(X_INPUT_GAMEPAD_LEFT_THUMB)},       \
    {"input_" #P "_rs", REXCVAR_GET(input_##P##_rs), BitIndex(X_INPUT_GAMEPAD_RIGHT_THUMB)},      \
    {"input_" #P "_up", REXCVAR_GET(input_##P##_up), BitIndex(X_INPUT_GAMEPAD_DPAD_UP)},          \
    {"input_" #P "_down", REXCVAR_GET(input_##P##_down), BitIndex(X_INPUT_GAMEPAD_DPAD_DOWN)},    \
    {"input_" #P "_left", REXCVAR_GET(input_##P##_left), BitIndex(X_INPUT_GAMEPAD_DPAD_LEFT)},    \
    {"input_" #P "_right", REXCVAR_GET(input_##P##_right), BitIndex(X_INPUT_GAMEPAD_DPAD_RIGHT)}, \
  }
  const Override overrides[2][16] = {REX_INPUT_OVERRIDES(p1), REX_INPUT_OVERRIDES(p2)};
#undef REX_INPUT_OVERRIDES
  for (size_t player = 0; player < g_tables.size(); ++player) {
    for (const Override& o : overrides[player]) {
      if (o.value.empty()) continue;
      uint64_t mask = 0;
      if (!ParseButtonList(o.name, o.value, mask)) continue;
      for (ButtonTable& t : g_tables[player]) {
        if (o.bit == -1) t.left_trigger = mask;
        else if (o.bit == -2) t.right_trigger = mask;
        else t.buttons[o.bit] = mask;
      }
      REXLOG_INFO("{} = {}", o.name, o.value);
    }
  }
}

// The presses of a single Joy-Con held sideways, as a two-handed controller reports the same places (the right face
// button is A, the bottom one B, the top one X, the left one Y). The system names a single Joy-Con's buttons as they
// are printed; held sideways the left Joy-Con's arrow buttons and the right Joy-Con's letters turn a quarter: same
// table as devkitPro's SDL (pad_mapping_left_joy / pad_mapping_right_joy). SL / SR are the triggers (the camera in
// Sonic Adventure 2) and stay readable as SL / SR for input_p1_* / input_p2_*; minus or plus is Start; the stick
// click is LSTICK.
uint64_t SidewaysLeftJoyCon(uint64_t p) {
  uint64_t v = 0;
  if (p & HidNpadButton_Down) v |= HidNpadButton_A;
  if (p & HidNpadButton_Left) v |= HidNpadButton_B;
  if (p & HidNpadButton_Right) v |= HidNpadButton_X;
  if (p & HidNpadButton_Up) v |= HidNpadButton_Y;
  if (p & HidNpadButton_LeftSL) v |= HidNpadButton_ZL | HidNpadButton_LeftSL;
  if (p & HidNpadButton_LeftSR) v |= HidNpadButton_ZR | HidNpadButton_LeftSR;
  if (p & HidNpadButton_Minus) v |= HidNpadButton_Plus;
  if (p & HidNpadButton_StickL) v |= HidNpadButton_StickL;
  return v;
}
uint64_t SidewaysRightJoyCon(uint64_t p) {
  uint64_t v = 0;
  if (p & HidNpadButton_X) v |= HidNpadButton_A;
  if (p & HidNpadButton_A) v |= HidNpadButton_B;
  if (p & HidNpadButton_Y) v |= HidNpadButton_X;
  if (p & HidNpadButton_B) v |= HidNpadButton_Y;
  if (p & HidNpadButton_RightSL) v |= HidNpadButton_ZL | HidNpadButton_RightSL;
  if (p & HidNpadButton_RightSR) v |= HidNpadButton_ZR | HidNpadButton_RightSR;
  if (p & HidNpadButton_Plus) v |= HidNpadButton_Plus;
  if (p & HidNpadButton_StickR) v |= HidNpadButton_StickL;
  return v;
}

// The order of this list is also the order in which events are sent if
// multiple buttons change at once. Same table as the SDL driver.
constexpr std::array<rex::ui::VirtualKey, 34> kVkLookup = {
    // 00 - True buttons from xinput button field
    rex::ui::VirtualKey::kXInputPadDpadUp,
    rex::ui::VirtualKey::kXInputPadDpadDown,
    rex::ui::VirtualKey::kXInputPadDpadLeft,
    rex::ui::VirtualKey::kXInputPadDpadRight,
    rex::ui::VirtualKey::kXInputPadStart,
    rex::ui::VirtualKey::kXInputPadBack,
    rex::ui::VirtualKey::kXInputPadLThumbPress,
    rex::ui::VirtualKey::kXInputPadRThumbPress,
    rex::ui::VirtualKey::kXInputPadLShoulder,
    rex::ui::VirtualKey::kXInputPadRShoulder,
    rex::ui::VirtualKey::kNone, /* Guide has no VK */
    rex::ui::VirtualKey::kNone, /* Unknown */
    rex::ui::VirtualKey::kXInputPadA,
    rex::ui::VirtualKey::kXInputPadB,
    rex::ui::VirtualKey::kXInputPadX,
    rex::ui::VirtualKey::kXInputPadY,
    // 16 - Fake buttons generated from analog inputs
    rex::ui::VirtualKey::kXInputPadLTrigger,
    rex::ui::VirtualKey::kXInputPadRTrigger,
    // 18
    rex::ui::VirtualKey::kXInputPadLThumbUp,
    rex::ui::VirtualKey::kXInputPadLThumbDown,
    rex::ui::VirtualKey::kXInputPadLThumbRight,
    rex::ui::VirtualKey::kXInputPadLThumbLeft,
    rex::ui::VirtualKey::kXInputPadLThumbUpLeft,
    rex::ui::VirtualKey::kXInputPadLThumbUpRight,
    rex::ui::VirtualKey::kXInputPadLThumbDownRight,
    rex::ui::VirtualKey::kXInputPadLThumbDownLeft,
    // 26
    rex::ui::VirtualKey::kXInputPadRThumbUp,
    rex::ui::VirtualKey::kXInputPadRThumbDown,
    rex::ui::VirtualKey::kXInputPadRThumbRight,
    rex::ui::VirtualKey::kXInputPadRThumbLeft,
    rex::ui::VirtualKey::kXInputPadRThumbUpLeft,
    rex::ui::VirtualKey::kXInputPadRThumbUpRight,
    rex::ui::VirtualKey::kXInputPadRThumbDownRight,
    rex::ui::VirtualKey::kXInputPadRThumbDownLeft,
};

enum class RepeatState {
  kIdle,       // no buttons pressed or repeating has ended
  kWaiting,    // a button is held and the delay is awaited
  kRepeating,  // actively repeating at a rate
};

int16_t ClampStickAxis(s32 value) {
  return static_cast<int16_t>(std::clamp<s32>(value, INT16_MIN, INT16_MAX));
}

// Check if the analog inputs exceed their thresholds to become a button press
// and build the bitfield.
uint64_t AnalogToKeyfield(const X_INPUT_GAMEPAD& gamepad) {
  uint64_t f = 0;

  f |= static_cast<uint64_t>(gamepad.left_trigger > kTriggerThreshold) << 16;
  f |= static_cast<uint64_t>(gamepad.right_trigger > kTriggerThreshold) << 17;

  auto thumb_x = static_cast<int16_t>(gamepad.thumb_lx);
  auto thumb_y = static_cast<int16_t>(gamepad.thumb_ly);
  for (size_t i = 0; i <= 8; i = i + 8) {
    uint64_t u = thumb_y > kThumbThreshold;
    uint64_t d = thumb_y < ~kThumbThreshold;
    uint64_t r = thumb_x > kThumbThreshold;
    uint64_t l = thumb_x < ~kThumbThreshold;
    if (u && l) {
      u = l = 0;
      f |= uint64_t(1) << (22 + i);
    }
    if (u && r) {
      u = r = 0;
      f |= uint64_t(1) << (23 + i);
    }
    if (d && r) {
      d = r = 0;
      f |= uint64_t(1) << (24 + i);
    }
    if (d && l) {
      d = l = 0;
      f |= uint64_t(1) << (25 + i);
    }
    f |= u << (18 + i);
    f |= d << (19 + i);
    f |= r << (20 + i);
    f |= l << (21 + i);

    thumb_x = static_cast<int16_t>(gamepad.thumb_rx);
    thumb_y = static_cast<int16_t>(gamepad.thumb_ry);
  }
  return f;
}

}  // namespace

struct SwitchInputDriver::Slot {
  HidNpadIdType npad_id = HidNpadIdType_No1;
  PadState pad{};
  bool connected = false;
  DeviceId id = DeviceId::kInvalid;
  // The guest player this controller is (0 = player 1), as the input system assigned it (OnDevicesAssigned): picks
  // the button table (player 2's map for player 2, player 1's for the others).
  uint32_t ordinal = 0;
  // ME3 (2026-12-12, ultimate base port 52, sasrt-nx): when HID first reported the pad absent (0: it is there), and the
  // connection count then (another pad connecting ends the grace; input_switch_disconnect_grace_ms).
  int64_t disconnected_since_ns = 0;
  uint32_t disconnected_at_count = 0;

  X_INPUT_STATE state{};
  bool state_changed = false;
  bool is_active = true;

  /*
   * One bit per menu shortcut, so it fires only on press and not while held.
   * See DispatchMenuShortcuts.
   */
  uint64_t menu_shortcuts = 0;

  // Keystroke synthesis, per pad rather than per guest user.
  uint64_t key_buttons = 0;
  RepeatState repeat_state = RepeatState::kIdle;
  uint8_t repeat_index = 0;
  uint32_t repeat_time = 0;

  // Vibration devices are initialized for one controller layout; redone only
  // when the attached layout changes.
  HidNpadIdType vibration_npad_id = HidNpadIdType_No1;
  uint32_t vibration_style = 0;
  int vibration_count = 0;
  std::array<HidVibrationDeviceHandle, 2> vibration_handles{};
  // The last value sent to the controller. Stack sampling put 5.8 % of the thread that prepares
  // each frame inside SetState: the game calls XInputSetState very often, and every call ended
  // in hidSendVibrationValues, an IPC request that blocks the thread. With vibration off
  // (input_rumble = false) it kept sending "zero" over and over. If the requested value is
  // the same as the controller already has, nothing is sent: the controller is already in that
  // state.
  bool vibration_sent = false;
  uint16_t vibration_left = 0;
  uint16_t vibration_right = 0;

  GyroState gyro;  // input_gyro
};

namespace {

struct VibrationTarget {
  std::array<HidVibrationDeviceHandle, 2> handles{};
  int count = 0;
};

// The two motors' XInput values as HD rumble. Blocks until HID answers.
Result SendVibration(const VibrationTarget& target, uint16_t left, uint16_t right) {
  // XInput's left motor is the heavy low-frequency one, the right motor the
  // light high-frequency one.
  HidVibrationValue value{};
  value.amp_low = float(left) / 65535.0f;
  value.freq_low = 160.0f;
  value.amp_high = float(right) / 65535.0f;
  value.freq_high = 320.0f;
  const std::array<HidVibrationValue, 2> values = {value, value};
  return hidSendVibrationValues(target.handles.data(), values.data(), target.count);
}

}  // namespace

// input_rumble_async: RumbleSender's thread. Above the guest threads (0x3B): were it left waiting for a busy core, a
// pad would go on shaking after the game stopped it. Not on core 0, which UE3's render thread has to itself.
struct SwitchInputDriver::RumbleThread {
  static constexpr int kPriority = 0x2C;
  static constexpr size_t kStack = 0x10000;  // it logs
  static constexpr unsigned long long kCores = 0xE;

  static std::unique_ptr<RumbleThread> Start() {
    auto self = std::make_unique<RumbleThread>();
    Result rc = threadCreate(
        &self->thread, [](void* arg) { static_cast<RumbleThread*>(arg)->Main(); }, self.get(), nullptr, kStack,
        kPriority, -2);
    if (R_SUCCEEDED(rc)) {
      rc = threadStart(&self->thread);
      if (R_FAILED(rc)) {
        threadClose(&self->thread);
      }
    }
    if (R_FAILED(rc)) {
      REXLOG_WARN("[rumble] no thread for the vibration (0x{:08X}): sent on the game's thread", rc);
      return nullptr;
    }
    self->started = true;
    return self;
  }

  // Nothing is sent once this returns.
  ~RumbleThread() {
    if (started) {
      sender.Stop();
      threadWaitForExit(&thread);
      threadClose(&thread);
    }
  }

  void Main() {
    const unsigned long long cores = kCores & RexSwitchProcessCoreMask();
    const bool placed = cores && RexSwitchSetCurrentThreadMask(63 - __builtin_clzll(cores), cores);
    REXLOG_INFO("[rumble] vibration sent by its own thread, cores {:#x} ({})", cores, placed ? "set" : "as created");
    sender.Loop();
  }

  bool Send(const VibrationTarget& target, uint16_t left, uint16_t right) {
    const uint64_t from = armGetSystemTick();
    const Result rc = SendVibration(target, left, right);
    const uint64_t ticks = armGetSystemTick() - from;
    total += ticks;
    longest = std::max(longest, ticks);
    if (R_FAILED(rc) && ++failures <= 4) {
      REXLOG_WARN("[rumble] value not sent: 0x{:08X}", rc);
    }
    if (++sends % 1000 == 0) {
      REXLOG_INFO("[rumble] {} values sent off the game's thread, {:.3f} ms each, longest {:.3f} ms", sends,
                  double(armTicksToNs(total)) / 1e6 / double(sends), double(armTicksToNs(longest)) / 1e6);
    }
    return R_SUCCEEDED(rc);
  }

  ::Thread thread{};
  bool started = false;
  uint64_t sends = 0, failures = 0, total = 0, longest = 0;  // the sender thread's only
  RumbleSender<VibrationTarget, kSlotCount> sender{
      [this](const VibrationTarget& target, uint16_t left, uint16_t right) { return Send(target, left, right); }};
};

SwitchInputDriver::SwitchInputDriver(rex::ui::Window* window, size_t window_z_order)
    : InputDriver(window, window_z_order) {}

SwitchInputDriver::~SwitchInputDriver() {
  if (!initialized_) {
    return;
  }
  // XInput vibration holds until changed, so a pad left rumbling would keep
  // rumbling after the process exits.
  std::lock_guard<std::mutex> lock(mutex_);
  rumble_.reset();  // first: a value still on its way must not follow the stop below
  for (auto& slot : slots_) {
    if (slot && slot->vibration_count) {
      std::array<HidVibrationValue, 2> stop{};
      for (auto& value : stop) {
        value.freq_low = 160.0f;
        value.freq_high = 320.0f;
      }
      hidSendVibrationValues(slot->vibration_handles.data(), stop.data(), slot->vibration_count);
    }
  }
}

X_STATUS SwitchInputDriver::Setup() {
  // Reference counted in libnx. MarathonRecomp-NX found that without it the
  // first padUpdate can abort with 2345-0008 when HID was not brought up by
  // __appInit.
  Result rc = hidInitialize();
  if (R_FAILED(rc)) {
    REXLOG_ERROR("SwitchInputDriver: hidInitialize failed: 0x{:08X}", rc);
    return X_STATUS_UNSUCCESSFUL;
  }
  padConfigureInput(kPlayerCount, HidNpadStyleSet_NpadStandard);
  // Single Joy-Cons are held sideways (input_joycon_sideways): the system then turns their stick for that grip.
  if (REXCVAR_GET(input_joycon_sideways)) {
    hidSetNpadJoyHoldType(HidNpadJoyHoldType_Horizontal);
  }

  // Slot 0 the handheld, slots 1-4 the system's players No1-No4 (see the header).
  static constexpr std::array<HidNpadIdType, kSlotCount> kNpadIds = {
      HidNpadIdType_Handheld, HidNpadIdType_No1, HidNpadIdType_No2, HidNpadIdType_No3, HidNpadIdType_No4};
  for (size_t i = 0; i < kSlotCount; ++i) {
    auto slot = std::make_unique<Slot>();
    slot->npad_id = kNpadIds[i];
    padInitialize(&slot->pad, kNpadIds[i]);
    slots_[i] = std::move(slot);
  }
  BuildButtonTables();
  hidPermitVibration(true);
  if (REXCVAR_GET(input_rumble_async)) {
    rumble_ = RumbleThread::Start();
  }
  initialized_ = true;
  return X_STATUS_SUCCESS;
}

namespace {
struct RouteSample {
  uint32_t ms;
  uint64_t buttons;
  int32_t lx, ly, rx, ry;
};
struct RouteState {
  bool configured = false;
  std::string record_path, play_path;
  FILE* record = nullptr;
  bool recording = false, playing = false, minus_before = false;
  uint64_t start_tick = 0, last_flush_tick = 0;
  RouteSample last{};
  std::vector<RouteSample> samples;
  size_t next = 0;
  RouteSample current{};
};
RouteState route_;
uint32_t RouteMs(uint64_t start) { return uint32_t(armTicksToNs(armGetSystemTick() - start) / 1000000); }
}  // namespace

// input_record / input_play (see the cvars above). Pad 1 only, on the polling thread.
static void RouteRecording(uint64_t& held, HidAnalogStickState& left, HidAnalogStickState& right) {
  RouteState& r = route_;
  if (!r.configured) {
    r.configured = true;
    r.record_path = REXCVAR_GET(input_record);
    r.play_path = REXCVAR_GET(input_play);
    if (!r.play_path.empty()) {
      if (FILE* f = std::fopen(r.play_path.c_str(), "r")) {
        RouteSample m{};
        unsigned long long buttons = 0;
        while (std::fscanf(f, "%u\t%llx\t%d %d %d %d", &m.ms, &buttons, &m.lx, &m.ly, &m.rx, &m.ry) == 6) {
          m.buttons = buttons;
          r.samples.push_back(m);
        }
        std::fclose(f);
      }
      REXLOG_INFO("input_play: {} samples from {}", r.samples.size(), r.play_path);
    }
  }
  if (r.record_path.empty() && r.play_path.empty()) {
    return;
  }
  const bool minus = (held & HidNpadButton_Minus) != 0;
  const bool minus_pressed = minus && !r.minus_before;
  r.minus_before = minus;
  held &= ~uint64_t(HidNpadButton_Minus);  // the marker is not game input
  if (!r.record_path.empty()) {
    if (minus_pressed && !r.recording) {
      r.record = std::fopen(r.record_path.c_str(), "w");
      r.recording = r.record != nullptr;
      r.start_tick = r.last_flush_tick = armGetSystemTick();
      r.last = RouteSample{~0u, ~0ull, 0, 0, 0, 0};
      REXLOG_INFO("input_record: recording to {} ({})", r.record_path, r.recording ? "open" : "FAILED");
    } else if (minus_pressed && r.recording) {
      std::fclose(r.record);
      r.record = nullptr;
      r.recording = false;
      REXLOG_INFO("input_record: recording closed");
    }
    if (r.recording) {
      const RouteSample m{RouteMs(r.start_tick), held, left.x, left.y, right.x, right.y};
      if (m.buttons != r.last.buttons || m.lx != r.last.lx || m.ly != r.last.ly || m.rx != r.last.rx ||
          m.ry != r.last.ry) {
        std::fprintf(r.record, "%u\t%llx\t%d %d %d %d\n", m.ms, static_cast<unsigned long long>(m.buttons), m.lx,
                     m.ly, m.rx, m.ry);
        r.last = m;
      }
      if (armTicksToNs(armGetSystemTick() - r.last_flush_tick) > 1000000000ull) {
        std::fflush(r.record);
        r.last_flush_tick = armGetSystemTick();
      }
    }
  }
  if (!r.play_path.empty() && !r.samples.empty()) {
    if (minus_pressed && !r.playing) {
      r.playing = true;
      r.next = 0;
      r.current = RouteSample{};
      r.start_tick = armGetSystemTick();
      REXLOG_INFO("input_play: playback started");
    }
    if (r.playing) {
      const uint32_t now = RouteMs(r.start_tick);
      while (r.next < r.samples.size() && r.samples[r.next].ms <= now) {
        r.current = r.samples[r.next++];
      }
      if (r.next >= r.samples.size() && now > r.samples.back().ms + 500) {
        r.playing = false;
        r.current = RouteSample{};
        REXLOG_INFO("input_play: playback finished");
      }
      // The recording replaces the pad completely (sys-botbase's own presses included).
      held = r.current.buttons;
      left.x = r.current.lx;
      left.y = r.current.ly;
      right.x = r.current.rx;
      right.y = r.current.ry;
    }
  }
}

#if defined(REX_SWITCH_INPUT_DIAGNOSTICS)
// Diagnostic builds only. No polling or input substitution unless explicitly configured.
// A new sequence holds the requested input, then releases it through the normal packet path.
static void DiagnosticInput(uint64_t& held, HidAnalogStickState& left, HidAnalogStickState& right) {
  static const std::string path = REXCVAR_GET(input_test_commands);
  if (path.empty()) return;
  static uint64_t next_read = 0, until = 0, sequence = 0, buttons = 0;
  static HidAnalogStickState test_left{}, test_right{};
  const uint64_t now = armGetSystemTick();
  if (now >= next_read) {
    next_read = now + armNsToTicks(100000000);
    if (FILE* file = std::fopen(path.c_str(), "r")) {
      unsigned long long id = 0, mask = 0;
      unsigned duration = 0;
      int lx = 0, ly = 0, rx = 0, ry = 0;
      const int count = std::fscanf(file, "%llu %llx %u %d %d %d %d", &id, &mask, &duration, &lx, &ly, &rx, &ry);
      std::fclose(file);
      if (count == 7 && id && id != sequence && duration <= 5000) {
        sequence = id;
        buttons = mask;
        test_left = {ClampStickAxis(lx), ClampStickAxis(ly)};
        test_right = {ClampStickAxis(rx), ClampStickAxis(ry)};
        until = now + armNsToTicks(uint64_t(duration) * 1000000);
        REXLOG_INFO("[input-test] command {}: buttons {:X}, {} ms, sticks {} {} {} {}", id, mask, duration, lx, ly, rx, ry);
      }
    }
  }
  if (now < until) {
    held = buttons;
    left = test_left;
    right = test_right;
  }
}
#endif

void SwitchInputDriver::Poll(size_t index) {
  Slot& slot = *slots_[index];
  padUpdate(&slot.pad);

  const bool connected = padIsConnected(&slot.pad);
  // ME3 (2026-12-12, ultimate base port 52, sasrt-nx): a pad reported absent stays connected, with its last state,
  // until it has been absent for input_switch_disconnect_grace_ms; a pad back within it was never gone to the game (a
  // Bluetooth hiccup no longer pauses it). The handheld has a slot of its own (slot 0), so a pad connecting meanwhile
  // ends the grace: the player moved to it, and the game is not shown two pads for the grace time.
  if (!connected && slot.connected) {
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    const int64_t grace_ms = REXCVAR_GET(input_switch_disconnect_grace_ms);
    if (slot.disconnected_since_ns == 0) {
      slot.disconnected_since_ns = now;
      slot.disconnected_at_count = connection_counter_;
    }
    const int64_t absent_ms = (now - slot.disconnected_since_ns) / 1000000;
    if (grace_ms > 0 && absent_ms < grace_ms && connection_counter_ == slot.disconnected_at_count) {
      return;
    }
    REXLOG_INFO("SwitchInputDriver: pad {} absent for {} ms: reported disconnected{}", index, absent_ms,
                connection_counter_ != slot.disconnected_at_count ? " (another pad connected)" : "");
    slot.disconnected_since_ns = 0;
  } else if (connected && slot.disconnected_since_ns != 0) {
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    REXLOG_INFO("SwitchInputDriver: pad {} back after {} ms absent: kept connected", index,
                (now - slot.disconnected_since_ns) / 1000000);
    slot.disconnected_since_ns = 0;
  }
  if (connected != slot.connected) {
    slot.connected = connected;
    if (connected) {
      slot.id = DeviceId((uint64_t(++connection_counter_) << 32) | (kDeviceIdTag << 8) | index);
      slot.state = {};
      slot.state_changed = true;
      slot.key_buttons = 0;
      slot.repeat_state = RepeatState::kIdle;
      slot.vibration_count = 0;
    } else {
      slot.id = DeviceId::kInvalid;
    }
  }
  if (!connected) {
    return;
  }

  uint64_t held = padGetButtons(&slot.pad);
  HidAnalogStickState left = padGetStickPos(&slot.pad, 0);
  HidAnalogStickState right = padGetStickPos(&slot.pad, 1);
  // A single Joy-Con held sideways (input_joycon_sideways): its presses as a two-handed controller's, and its one
  // stick as the left stick (the right Joy-Con reports its stick as stick 1). The system already turned the stick.
  if (index != 0 && REXCVAR_GET(input_joycon_sideways)) {
    const uint32_t style = padGetStyleSet(&slot.pad);
    const uint32_t whole = HidNpadStyleTag_NpadJoyDual | HidNpadStyleTag_NpadFullKey | HidNpadStyleTag_NpadHandheld;
    if (!(style & whole) && (style & HidNpadStyleTag_NpadJoyLeft)) {
      held = SidewaysLeftJoyCon(held);
      right = HidAnalogStickState{};
    } else if (!(style & whole) && (style & HidNpadStyleTag_NpadJoyRight)) {
      held = SidewaysRightJoyCon(held);
      left = right;
      right = HidAnalogStickState{};
    }
  }
  // Route recording (a test tool) follows player 1: the handheld, or No1 when the handheld is not in use.
  if (index == 0 || (index == 1 && !slots_[0]->connected)) {
    RouteRecording(held, left, right);
#if defined(REX_SWITCH_INPUT_DIAGNOSTICS)
    DiagnosticInput(held, left, right);
#endif
  }
  DispatchMenuShortcuts(slot, held);
  // L+R+X / L+R+Y adjust the gyro sensitivity (DispatchMenuShortcuts): the game must not also see X and Y then.
  if (REXCVAR_GET(input_gyro) != 0 &&
      (held & (HidNpadButton_L | HidNpadButton_R)) == (HidNpadButton_L | HidNpadButton_R)) {
    held &= ~uint64_t(HidNpadButton_X | HidNpadButton_Y);
  }
  X_INPUT_GAMEPAD gamepad{};
  const ButtonTable& table = g_tables[slot.ordinal == 1 ? 1 : 0][REXCVAR_GET(input_xbox_layout) ? 1 : 0];
  uint16_t buttons = 0;
  for (int i = 0; i < 16; ++i) {
    if (held & table.buttons[i]) {
      buttons |= uint16_t(1u << i);
    }
  }
  gamepad.buttons = buttons;
  // ZL and ZR are digital.
  gamepad.left_trigger = (held & table.left_trigger) ? 0xFF : 0;
  gamepad.right_trigger = (held & table.right_trigger) ? 0xFF : 0;
  // HID reports up as positive Y, like XInput, so no inversion is needed.
  gamepad.thumb_lx = ClampStickAxis(left.x);
  gamepad.thumb_ly = ClampStickAxis(left.y);
  int16_t thumb_rx = ClampStickAxis(right.x);
  int16_t thumb_ry = ClampStickAxis(right.y);
  ApplyGyro(slot.gyro, slot.npad_id, (held & table.left_trigger) != 0, thumb_rx, thumb_ry);  // input_gyro
  gamepad.thumb_rx = thumb_rx;
  gamepad.thumb_ry = thumb_ry;
  /*
   * With the debug overlay open, L+R and the right stick move it (debug_overlay.cpp,
   * on the UI thread). While L and R are held, the game sees neither those two
   * buttons nor the right stick.
   */
  constexpr uint64_t kMoveOverlay = HidNpadButton_L | HidNpadButton_R;
  if ((held & kMoveOverlay) == kMoveOverlay && rex::ui::DebugOverlayOpen()) {
    // The XInput state fields are stored big-endian: they are rewritten whole.
    gamepad.buttons = static_cast<uint16_t>(
        buttons & ~(X_INPUT_GAMEPAD_LEFT_SHOULDER | X_INPUT_GAMEPAD_RIGHT_SHOULDER));
    gamepad.thumb_rx = static_cast<int16_t>(0);
    gamepad.thumb_ry = static_cast<int16_t>(0);
  }

  if (std::memcmp(&gamepad, &slot.state.gamepad, sizeof(gamepad)) != 0) {
    slot.state.gamepad = gamepad;
    slot.state_changed = true;
  }
}


/* From the profiler (switch_perf.cpp): turns the GPU A/B test lap on and off. */
extern "C" void RexSwitchPerfToggleAb(void);
/*
 * The SDK menus, on the controller
 *
 * On the PC they are function keys (see RegisterBind in rex_app.cpp): F3 debug,
 * F4 settings, F7 achievements and the tilde key for the log console. The Switch
 * has no keyboard, so they go to combinations with L+R, which no game uses
 * together with the D-pad:
 *
 *   L + R + Up    -> debug overlay (counters, statistics)
 *   L + R + Right -> settings
 *   L + R + Down  -> log console
 *   L + R + Left  -> achievements
 *   L + R + ZL    -> GPU A/B test lap (input_switch_diagnostic_shortcuts, off by default)
 *   L + R + ZR    -> controller applet (input_switch_diagnostic_shortcuts, off by default)
 *   L + R + right stick -> moves the debug overlay if it is open
 *                          (its position is saved; see Poll and debug_overlay.cpp)
 *
 * It fires once per press, not while held: each shortcut stores its bit in
 * slot.menu_shortcuts with the state from the previous poll.
 */
void SwitchInputDriver::DispatchMenuShortcuts(Slot& slot, uint64_t held) {
  struct Shortcut {
    uint64_t button;
    rex::ui::VirtualKey keystroke;
  };
  constexpr uint64_t kModifier = HidNpadButton_L | HidNpadButton_R;
  static const Shortcut kShortcuts[] = {
      {HidNpadButton_Up, rex::ui::VirtualKey::kF3},
      {HidNpadButton_Right, rex::ui::VirtualKey::kF4},
      {HidNpadButton_Down, rex::ui::VirtualKey::kOem3},
      {HidNpadButton_Left, rex::ui::VirtualKey::kF7},
  };

  const bool modifier = (held & kModifier) == kModifier;
  // Track physical chord edges below even when disabled, so enabling the cvar
  // while a chord is held does not trigger a diagnostic action.
  const bool diagnostic_shortcuts = REXCVAR_GET(input_switch_diagnostic_shortcuts);
  static const bool lr_dpad_menus = REXCVAR_GET(input_lr_dpad_menus);  // port 560: off, none of these four open
  for (size_t i = 0; i < std::size(kShortcuts); ++i) {
    const uint64_t bit = uint64_t(1) << i;
    const bool now = lr_dpad_menus && modifier && (held & kShortcuts[i].button) != 0;
    const bool before = (slot.menu_shortcuts & bit) != 0;
    if (now && !before) {
      /*
       * Each shortcut creates or destroys an ImGui menu, and the UI thread
       * draws them continuously while any is open. From this game thread a
       * menu could be deleted in the middle of its Draw, so it is done on the
       * UI thread.
       */
      const rex::ui::VirtualKey vk = kShortcuts[i].keystroke;
      auto press = [vk] {
        rex::ui::KeyEvent keystroke(nullptr, vk, 1, false, false, false, false, false);
        rex::ui::ProcessKeyEvent(keystroke);
      };
      rex::ui::Window* const window = window_ui_.load(std::memory_order_acquire);
      if (!window || !window->app_context().CallInUIThread(press)) {
        press();
      }
      REXLOG_INFO("menu shortcut: {}", rex::ui::VirtualKeyToString(vk));
    }
    slot.menu_shortcuts = now ? (slot.menu_shortcuts | bit) : (slot.menu_shortcuts & ~bit);
  }

  /*
   * L+R+ZL starts the A/B test lap (switch_perf.cpp). It sends no key to the
   * game: it talks directly to the profiler. It is kept apart from the loop
   * above because that one translates buttons into keys and this is not a key.
   */
  const uint64_t kBitAb = uint64_t(1) << 8;
  const bool ab_now = modifier && (held & HidNpadButton_ZL) != 0;
  const bool ab_before = (slot.menu_shortcuts & kBitAb) != 0;
  if (diagnostic_shortcuts && ab_now && !ab_before) {
    RexSwitchPerfToggleAb();
    REXLOG_INFO("menu shortcut: GPU A/B tests");
  }
  slot.menu_shortcuts = ab_now ? (slot.menu_shortcuts | kBitAb)
                                 : (slot.menu_shortcuts & ~kBitAb);

  /*
   * L+R+ZR opens the system's controller applet: connect a second controller, change the player order, or split a
   * Joy-Con pair into two sideways Joy-Cons for two players. On the UI thread, like the menus (it blocks until the
   * player closes it).
   */
  const uint64_t kBitApplet = uint64_t(1) << 9;
  const bool applet_now = modifier && (held & HidNpadButton_ZR) != 0;
  const bool applet_before = (slot.menu_shortcuts & kBitApplet) != 0;
  if (diagnostic_shortcuts && applet_now && !applet_before) {
    REXLOG_INFO("menu shortcut: controllers");
    auto show = [this] { ShowControllerApplet(); };
    rex::ui::Window* const window = window_ui_.load(std::memory_order_acquire);
    if (!window || !window->app_context().CallInUIThread(show)) {
      show();
    }
  }
  slot.menu_shortcuts = applet_now ? (slot.menu_shortcuts | kBitApplet) : (slot.menu_shortcuts & ~kBitApplet);

  /*
   * L+R+X / L+R+Y: gyro aiming sensitivity up / down by 0.5 while gyro aiming is on (input_gyro; from
   * masseffect-cinnamon). Not keys either: the cvar is changed directly.
   */
  for (const auto& [bit_index, button, step] :
       {std::tuple<int, uint64_t, double>{10, HidNpadButton_X, 0.5}, {11, HidNpadButton_Y, -0.5}}) {
    const uint64_t bit = uint64_t(1) << bit_index;
    const bool now = modifier && (held & button) != 0;
    if (now && !(slot.menu_shortcuts & bit) && REXCVAR_GET(input_gyro) != 0) {
      const double value = std::clamp(REXCVAR_GET(input_gyro_sensitivity) + step, 0.5, 10.0);
      REXCVAR_SET(input_gyro_sensitivity, value);
      REXLOG_INFO("menu shortcut: gyro sensitivity {:.1f}", value);
    }
    slot.menu_shortcuts = now ? (slot.menu_shortcuts | bit) : (slot.menu_shortcuts & ~bit);
  }
}

void SwitchInputDriver::ShowControllerApplet() {
  HidLaControllerSupportArg arg;
  hidLaCreateControllerSupportArg(&arg);
  arg.hdr.player_count_min = 0;
  arg.hdr.player_count_max = static_cast<s8>(kPlayerCount);
  arg.hdr.enable_take_over_connection = 1;  // the controllers already connected stay
  arg.hdr.enable_left_justify = 1;          // players numbered without gaps
  arg.hdr.enable_permit_joy_dual = 1;       // a Joy-Con pair is one player
  arg.hdr.enable_single_mode = 0;           // several players (single Joy-Cons sideways allowed)
  HidLaControllerSupportResultInfo info{};
  const Result rc = hidLaShowControllerSupport(&info, &arg);
  if (R_FAILED(rc)) {
    REXLOG_WARN("controller applet: failed (0x{:08X})", rc);
  } else {
    REXLOG_INFO("controller applet: {} player(s), selected npad {}", int(info.player_count), int(info.selected_id));
  }
}

SwitchInputDriver::Slot* SwitchInputDriver::FindSlot(DeviceId id) {
  const size_t index = static_cast<uint64_t>(id) & 0xFF;
  if (id == DeviceId::kInvalid || index >= kSlotCount) {
    return nullptr;
  }
  Poll(index);
  Slot* slot = slots_[index].get();
  return slot->connected && slot->id == id ? slot : nullptr;
}

void SwitchInputDriver::EnumerateDevices(std::vector<DeviceInfo>& out) {
  if (!initialized_) {
    return;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  for (size_t i = 0; i < kSlotCount; ++i) {
    Poll(i);
    const Slot& slot = *slots_[i];
    if (!slot.connected) {
      continue;
    }
    DeviceInfo info;
    info.id = slot.id;
    const uint32_t style = padGetStyleSet(&slot.pad);
    if (i == 0) {
      info.name = "Nintendo Switch (handheld)";
    } else if (style & HidNpadStyleTag_NpadFullKey) {
      info.name = "Pro Controller";
    } else if (style & HidNpadStyleTag_NpadJoyDual) {
      info.name = "Joy-Con (L/R)";
    } else if (style & HidNpadStyleTag_NpadJoyLeft) {
      info.name = "Joy-Con (L)";
    } else if (style & HidNpadStyleTag_NpadJoyRight) {
      info.name = "Joy-Con (R)";
    } else {
      info.name = "Nintendo Switch controller";
    }
    info.guid = i == 0 ? std::string("switch-handheld") : "switch-npad-" + std::to_string(i);
    info.synthetic = false;
    out.push_back(std::move(info));
  }
}

void SwitchInputDriver::OnDevicesAssigned(const std::vector<DeviceInfo>& devices) {
  std::lock_guard<std::mutex> lock(mutex_);
  for (auto& slot : slots_) {
    if (!slot) continue;
    uint32_t ordinal = 0;
    for (const DeviceInfo& device : devices)
      if (device.id == slot->id) ordinal = device.ordinal;
    slot->ordinal = ordinal;
  }
}

X_RESULT SwitchInputDriver::GetDeviceState(DeviceId id, X_INPUT_STATE* out_state) {
  std::lock_guard<std::mutex> lock(mutex_);
  Slot* slot = FindSlot(id);
  if (!slot) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  // Make sure packet_number is only incremented by 1, even if there have been
  // multiple updates between GetState calls. Also track `is_active` to
  // increment the packet number if it changed.
  const bool is_active = this->is_active();
  if (is_active != slot->is_active || (is_active && slot->state_changed)) {
    slot->state.packet_number = uint32_t(slot->state.packet_number) + 1;
    slot->is_active = is_active;
    slot->state_changed = false;
  }
  std::memcpy(out_state, &slot->state, sizeof(*out_state));
  if (!is_active) {
    // Simulate an "untouched" controller.
    std::memset(&out_state->gamepad, 0, sizeof(out_state->gamepad));
  }
  return X_ERROR_SUCCESS;
}

X_RESULT SwitchInputDriver::GetDeviceCapabilities(DeviceId id, uint32_t flags,
                                                  X_INPUT_CAPABILITIES* out_caps) {
  (void)flags;
  if (!out_caps) {
    return X_ERROR_BAD_ARGUMENTS;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  Slot* slot = FindSlot(id);
  if (!slot) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  std::memset(out_caps, 0, sizeof(*out_caps));
  out_caps->type = 0x01;      // XINPUT_DEVTYPE_GAMEPAD
  out_caps->sub_type = 0x01;  // XINPUT_DEVSUBTYPE_GAMEPAD
  const bool handheld = slot->npad_id == HidNpadIdType_Handheld;
  out_caps->flags = handheld ? 0 : X_INPUT_CAPS_WIRELESS;
  out_caps->gamepad.buttons = 0xF3FF;
  out_caps->gamepad.left_trigger = 0xFF;
  out_caps->gamepad.right_trigger = 0xFF;
  out_caps->gamepad.thumb_lx = static_cast<int16_t>(0xFFFFu);
  out_caps->gamepad.thumb_ly = static_cast<int16_t>(0xFFFFu);
  out_caps->gamepad.thumb_rx = static_cast<int16_t>(0xFFFFu);
  out_caps->gamepad.thumb_ry = static_cast<int16_t>(0xFFFFu);
  out_caps->vibration.left_motor_speed = 0xFFFFu;
  out_caps->vibration.right_motor_speed = 0xFFFFu;
  return X_ERROR_SUCCESS;
}

X_RESULT SwitchInputDriver::SetDeviceVibration(DeviceId id, X_INPUT_VIBRATION* vibration) {
  std::lock_guard<std::mutex> lock(mutex_);
  Slot* slot = FindSlot(id);
  if (!slot) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  HidNpadIdType npad_id = slot->npad_id;
  uint32_t style = 0;
  int count = 0;
  if (slot->npad_id == HidNpadIdType_Handheld) {
    style = HidNpadStyleTag_NpadHandheld;
    count = 2;
  } else {
    const uint32_t attached = hidGetNpadStyleSet(npad_id);
    if (attached & HidNpadStyleTag_NpadFullKey) {
      style = HidNpadStyleTag_NpadFullKey;
      count = 2;
    } else if (attached & HidNpadStyleTag_NpadJoyDual) {
      style = HidNpadStyleTag_NpadJoyDual;
      count = 2;
    } else if (attached & HidNpadStyleTag_NpadJoyLeft) {
      style = HidNpadStyleTag_NpadJoyLeft;
      count = 1;
    } else if (attached & HidNpadStyleTag_NpadJoyRight) {
      style = HidNpadStyleTag_NpadJoyRight;
      count = 1;
    } else {
      // Nothing that can rumble.
      return X_ERROR_SUCCESS;
    }
  }

  if (!slot->vibration_count || slot->vibration_npad_id != npad_id ||
      slot->vibration_style != style) {
    Result rc = hidInitializeVibrationDevices(slot->vibration_handles.data(), count, npad_id,
                                              static_cast<HidNpadStyleTag>(style));
    if (R_FAILED(rc)) {
      slot->vibration_count = 0;
      return X_ERROR_FUNCTION_FAILED;
    }
    slot->vibration_npad_id = npad_id;
    slot->vibration_style = style;
    slot->vibration_count = count;
    slot->vibration_sent = false;  // new or reassigned controller: it needs the state sent
  }

  // See the vibration_sent comment in Slot: same value as the last one sent, nothing to do.
  const uint16_t left = uint16_t(vibration->left_motor_speed);
  const uint16_t right = uint16_t(vibration->right_motor_speed);
  const size_t index = size_t(uint64_t(id) & 0xFF);  // the slot's, see Poll
  if (rumble_ && rumble_->sender.TakeFailure(index)) {
    slot->vibration_sent = false;  // the thread could not send the last value: again
  }
  if (slot->vibration_sent && slot->vibration_left == left &&
      slot->vibration_right == right) {
    return X_ERROR_SUCCESS;
  }

  const VibrationTarget target{slot->vibration_handles, slot->vibration_count};
  if (rumble_) {
    rumble_->sender.Post(index, target, left, right);
  } else if (R_FAILED(SendVibration(target, left, right))) {
    slot->vibration_sent = false;  // retried on the next call
    return X_ERROR_FUNCTION_FAILED;
  }
  slot->vibration_sent = true;
  slot->vibration_left = left;
  slot->vibration_right = right;
  return X_ERROR_SUCCESS;
}

X_RESULT SwitchInputDriver::GetDeviceKeystroke(DeviceId id, uint32_t flags,
                                               X_INPUT_KEYSTROKE* out_keystroke) {
  (void)flags;
  if (!out_keystroke) {
    return X_ERROR_BAD_ARGUMENTS;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  Slot* slot = FindSlot(id);
  if (!slot) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  // If input is not active (e.g. due to a dialog overlay), force buttons to
  // "unpressed". The algorithm will automatically send UP events when
  // 'is_active()' goes low and DOWN events when it goes high again.
  const bool is_active = this->is_active();
  const uint64_t curr_butts =
      is_active ? (static_cast<uint64_t>(static_cast<uint16_t>(slot->state.gamepad.buttons)) |
                   AnalogToKeyfield(slot->state.gamepad))
                : uint64_t(0);

  // Handle repeating
  const auto guest_now = static_cast<uint32_t>(rex::chrono::Clock::QueryGuestUptimeMillis());
  if (slot->repeat_state == RepeatState::kWaiting &&
      (slot->repeat_time + kRepeatDelayMs < guest_now)) {
    slot->repeat_state = RepeatState::kRepeating;
  }
  if (slot->repeat_state == RepeatState::kRepeating &&
      (slot->repeat_time + kRepeatRateMs < guest_now)) {
    slot->repeat_time = guest_now;
    rex::ui::VirtualKey vk = kVkLookup.at(slot->repeat_index);
    out_keystroke->virtual_key = uint16_t(vk);
    out_keystroke->unicode = 0;
    // InputSystem stamps the guest user this device is assigned to.
    out_keystroke->user_index = 0;
    out_keystroke->hid_code = 0;
    out_keystroke->flags = X_INPUT_KEYSTROKE_KEYDOWN | X_INPUT_KEYSTROKE_REPEAT;
    return X_ERROR_SUCCESS;
  }

  const uint64_t butts_changed = curr_butts ^ slot->key_buttons;
  if (!butts_changed) {
    return X_ERROR_EMPTY;
  }

  // First try to clear buttons with up events. This is to match xinput
  // behavior when transitioning thumb sticks, e.g. so that THUMB_UPLEFT is
  // up before THUMB_LEFT is down.
  for (auto [clear_pass, pass] = std::tuple{true, 0}; pass < 2; clear_pass = false, pass++) {
    for (uint8_t i = 0; i < uint8_t(std::size(kVkLookup)); i++) {
      const uint64_t fbutton = uint64_t(1) << i;
      if (!(butts_changed & fbutton)) {
        continue;
      }
      rex::ui::VirtualKey vk = kVkLookup.at(i);
      if (vk == rex::ui::VirtualKey::kNone) {
        continue;
      }

      out_keystroke->virtual_key = uint16_t(vk);
      out_keystroke->unicode = 0;
      out_keystroke->user_index = 0;
      out_keystroke->hid_code = 0;

      const bool is_pressed = curr_butts & fbutton;
      if (clear_pass && !is_pressed) {
        out_keystroke->flags = X_INPUT_KEYSTROKE_KEYUP;
        slot->key_buttons &= ~fbutton;
        slot->repeat_state = RepeatState::kIdle;
        return X_ERROR_SUCCESS;
      }
      if (!clear_pass && is_pressed) {
        out_keystroke->flags = X_INPUT_KEYSTROKE_KEYDOWN;
        slot->key_buttons |= fbutton;
        slot->repeat_state = RepeatState::kWaiting;
        slot->repeat_index = i;
        slot->repeat_time = guest_now;
        return X_ERROR_SUCCESS;
      }
    }
  }
  return X_ERROR_EMPTY;
}

}  // namespace rex::input::nx
