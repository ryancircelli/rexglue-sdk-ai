/**
 * @file        hid/script/script_input_driver.h
 * @brief       Scripted virtual pads (the "script" input driver and the rexhid-script provider)
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/driver.h>
#include <rex/driver_context.h>
#include <rex/driver_module.h>
#include <rex/driver_registration.h>
#include <rex/hid/input_driver.h>
#include <rex/hid/pad.h>
#include <rex/console_command.h>
#include <rex/setting.h>

namespace rex::hid::script {

/// One entry of a pad script: "25:a" presses A at 25 s for a quarter second,
/// "60-90:stick_up+look_right" holds both from 60 s to 90 s, "100-110:disconnect"
/// unplugs the pad for those ten seconds.
///
/// "wait_event <name> [timeout_s]" and "wait_log <text> [timeout_s]" pause the
/// script once the steps before them are done, until the game signals <name>
/// (rex::hid::SignalScriptEvent) or logs a line containing <text>. Times of
/// later steps count from the end of the wait. A wait gives up after its
/// timeout (default kDefaultWaitTimeout) with a warning, and the script goes
/// on. "30:wait_event x" starts waiting no sooner than 30 s.
/// "until_log <text> [timeout_s]" is wait_log, but it cuts the steps before it
/// short the moment the line is logged (for press-A-until-the-screen-changes).
struct Step {
  enum class Wait { kNone, kEvent, kLog };

  double start = 0;
  double end = 0;
  u32 controls = 0;  // kControl* bits
  bool disconnect = false;
  Wait wait = Wait::kNone;
  std::string target;  // event name or log text
  double timeout = 0;
  bool interrupt = false;  // until_log: ends the steps before it as soon as the line is logged
  u32 segment = 0;  // waits before this step
};

constexpr double kDefaultWaitTimeout = 120.0;

// Low 16 bits are X_INPUT_GAMEPAD buttons; the rest are triggers and stick
// directions.
constexpr u32 kControlLT = 1u << 16;
constexpr u32 kControlRT = 1u << 17;
constexpr u32 kControlMoveUp = 1u << 18;
constexpr u32 kControlMoveDown = 1u << 19;
constexpr u32 kControlMoveRight = 1u << 20;
constexpr u32 kControlMoveLeft = 1u << 21;
constexpr u32 kControlLookUp = 1u << 22;
constexpr u32 kControlLookDown = 1u << 23;
constexpr u32 kControlLookRight = 1u << 24;
constexpr u32 kControlLookLeft = 1u << 25;

/// Steps separated by ',', ';', new lines or spaces. A wait step runs to the
/// next ',', ';' or new line, so its log text may hold spaces; put text with
/// those separators in double quotes. Bad steps are skipped and described in
/// *error.
std::vector<Step> ParseScript(std::string_view text, std::string* error = nullptr);

/// A script file: "key = value" lines, '#' comments. pad1..pad4 (or p1..p4)
/// hold each pad's script, "pads" the number of pads, "look_speed" the right
/// stick tilt in percent. The bo2 harness keys (BO2ZM_TEST_BUTTONS,
/// BO2ZM_TEST_BUTTONS_P2.._P4, players) are read too, so a .route file works
/// as is. Other keys are ignored.
struct ScriptFile {
  std::array<std::string, 4> pads;
  int pad_count = -1;   // -1: not given
  int look_speed = -1;  // -1: not given
};
ScriptFile ParseScriptFile(std::string_view text);

struct Frame {
  bool connected = true;
  u32 controls = 0;
};
/// The pad at `seconds` after the start of `segment` (the part of the script
/// after that many waits).
Frame Evaluate(const std::vector<Step>& steps, double seconds, u32 segment = 0);

/// Fills buttons, triggers and sticks. Moves tilt fully, looks by look_percent.
void ControlsToGamepad(u32 controls, int look_percent, PadState* out);

/// Pads 1..N on users 1..N, each replaying its script. Selected with hid.drivers=sdl3,script.
class ScriptInputDriver final : public IInputDriver, public SettingOwner {
 public:
  using Clock = std::function<double()>;  // seconds since start

  REX_SETTING(std::filesystem::path, file, "",
              "A pad script file: pad1..pad4 hold each pad's script (see ParseScriptFile)",
              kStartupOnly);
  REX_SETTING(i32, pads, 0, "Number of script pads, 0 takes it from the file", Range{0, 4},
              kStartupOnly);
  REX_SETTING(i32, look_speed, 0, "Right stick tilt in percent, 0 takes it from the file",
              Range{0, 100}, kStartupOnly);

  REX_SETTING(bool, guest_time, false,
              "Script times (seconds, wait timeouts) follow guest time instead of host time, so a "
              "route keeps its pace under a guest time scale",
              kStartupOnly);

  // Live pad layer: what a running test adds on top of each script pad (test channel verbs, or
  // `cmd hid.script.VERB ARGS`). NAMES as in scripts (a, down, lb+rb); pN picks pad N (default p1).
  REX_COMMAND(press, "press NAMES [ms] [pN]: queued tap, default 150 ms",
              [this](std::string_view args) { return Live("press", args); });
  REX_COMMAND(hold, "hold NAMES [pN]: hold until released",
              [this](std::string_view args) { return Live("hold", args); });
  REX_COMMAND(release, "release NAMES|all [pN]",
              [this](std::string_view args) { return Live("release", args); });
  // Named *_command: a field called pad/stick would shadow the locals of the same name.
  ::rex::ConsoleCommand stick_command{this, "stick", "stick l|r X Y [ms] [pN] (X, Y -1..1, up = +Y) | stick l|r off",
              [this](std::string_view args) { return Live("stick", args); }};
  REX_COMMAND(trigger, "trigger l|r V [ms] [pN] (V 0..1) | trigger l|r off",
              [this](std::string_view args) { return Live("trigger", args); });
  ::rex::ConsoleCommand pad_command{this, "pad", "pad [pN]: log what the live layer applies now",
              [this](std::string_view args) { return Live("pad", args); }};

  ScriptInputDriver();
  /// For tests: scripts without a file.
  ScriptInputDriver(std::vector<std::vector<Step>> scripts, int look_percent, Clock clock = nullptr);

  std::string_view GetName() const override { return "script"; }
  [[nodiscard]] Result<void> Initialize(IDriverContext& context) override;
  void Shutdown() override {}
  u64 GetDeviceRevision() const override;
  void EnumerateDevices(std::vector<PadDevice>& out) override;
  [[nodiscard]] Result<PadState> GetDeviceState(PadDeviceID id) override;
  [[nodiscard]] Result<PadCapabilities> GetDeviceCapabilities(PadDeviceID id) override;
  [[nodiscard]] Result<void> SetDeviceVibration(PadDeviceID id, const PadVibration&) override;

  /// Device ids of script pads: kScriptPadBase + pad index.
  static constexpr u64 kScriptPadBase = 0x5343525000000000ull;  // "SCRP"

 private:
  struct Pad {
    std::vector<Step> steps;
    std::vector<size_t> waits;  // indexes of wait steps, in order
    u32 segment = 0;
    double segment_start = 0;
    bool waiting = false;
    double wait_start = 0;
    std::map<std::string, u64, std::less<>> consumed;  // per event key
    bool connected = false;
    bool seen = false;
    u32 controls = 0;
    u32 packet = 0;
    double last_seconds = -1;
    // Live layer (Live): taps last until one poll saw them, so a slow frame never drops one.
    struct Tap {
      double start, end;
      u32 bits;
      bool seen;
    };
    u32 live_held = 0;
    std::vector<Tap> live_taps;
    double live_queue_end = -1;  // end of the last queued tap (none yet: the first is not delayed)
    i16 live_axis[4] = {};       // lx ly rx ry
    double live_axis_until[4] = {};  // 0 off, -1 until changed, else LiveNow() expiry
    u8 live_trigger[2] = {};
    double live_trigger_until[2] = {};
  };
  Result<void> Live(std::string_view verb, std::string_view args);
  u32 LiveControls(Pad& pad, double now);
  void ApplyLiveAnalog(const Pad& pad, double now, PadState& state) const;
  void SetScripts(std::vector<std::vector<Step>> scripts);
  bool Update(size_t index);
  double Advance(size_t index, double now);
  Pad* PadFor(PadDeviceID id, size_t* index);

  std::vector<Pad> pads_;
  int look_percent_ = 50;
  Clock clock_;
  std::mutex mutex_;
  u64 revision_ = 1;
};

class ScriptInputProvider final : public IModule, public IDriverModule {
 public:
  REX_MODULE_SERVES(::rex::IDriverModule)

  std::string_view GetName() const override;
  [[nodiscard]] Result<void> Connect(IInterfaceFactory& factory) override;
  void Disconnect() override;
  [[nodiscard]] Result<void> Init() override;
  void Shutdown() override;
  IInterface* QueryInterface(std::string_view name, u32 version) override {
    return FindModuleInterface<IDriverModule>(*this, name, version);
  }
  std::span<const DriverRegistration> GetDrivers() const override;
};

}  // namespace rex::hid::script
