/**
 * @file        x
 * @brief       Scripted virtual pads
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "hid/script/script_input_driver.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <format>
#include <fstream>
#include <sstream>

#include <rex/chrono.h>
#include <rex/hid/script_events.h>
#include <rex/logging/log_category.h>
#include <rex/settings_registry.h>

namespace rex::hid::script {

namespace {

struct Control {
  std::string_view name;
  u32 bits;
  u16 key;  // VK_PAD_* for XInputGetKeystroke
};

constexpr Control kControls[] = {
    {"a", kPadA, 0x5800},
    {"b", kPadB, 0x5801},
    {"x", kPadX, 0x5802},
    {"y", kPadY, 0x5803},
    {"rb", kPadRightShoulder, 0x5804},
    {"lb", kPadLeftShoulder, 0x5805},
    {"lt", kControlLT, 0x5806},
    {"rt", kControlRT, 0x5807},
    {"up", kPadDPadUp, 0x5810},
    {"down", kPadDPadDown, 0x5811},
    {"left", kPadDPadLeft, 0x5812},
    {"right", kPadDPadRight, 0x5813},
    {"start", kPadStart, 0x5814},
    {"back", kPadBack, 0x5815},
    {"guide", kPadGuide, 0},  // no keystroke: the Guide overlay takes the button
    {"ls", kPadLeftThumb, 0x5816},
    {"rs", kPadRightThumb, 0x5817},
    {"stick_up", kControlMoveUp, 0x5820},
    {"stick_down", kControlMoveDown, 0x5821},
    {"stick_right", kControlMoveRight, 0x5822},
    {"stick_left", kControlMoveLeft, 0x5823},
    {"look_up", kControlLookUp, 0x5830},
    {"look_down", kControlLookDown, 0x5831},
    {"look_right", kControlLookRight, 0x5832},
    {"look_left", kControlLookLeft, 0x5833},
};

constexpr double kTapSeconds = 0.25;
constexpr i16 kFullTilt = 30000;

std::string Lower(std::string_view text) {
  std::string out(text);
  for (auto& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

std::string_view Trim(std::string_view text) {
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front()))) {
    text.remove_prefix(1);
  }
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) {
    text.remove_suffix(1);
  }
  return text;
}

bool Seconds(std::string_view text, double& out) {
  const std::string copy(text);
  if (copy.empty()) {
    return false;
  }
  char* end = nullptr;
  out = std::strtod(copy.c_str(), &end);
  return end == copy.c_str() + copy.size() && std::isfinite(out) && out >= 0;
}

double LiveNow() {
  static const auto start = std::chrono::steady_clock::now();
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

bool LiveOn(double until, double now) {
  return until < 0 || (until > 0 && now < until);
}

bool ControlBits(std::string_view names, u32& bits, bool& disconnect) {
  bits = 0;
  disconnect = false;
  size_t start = 0;
  while (start <= names.size()) {
    size_t end = names.find('+', start);
    if (end == std::string_view::npos) {
      end = names.size();
    }
    const std::string name = Lower(names.substr(start, end - start));
    start = end + 1;
    if (name == "disconnect") {
      disconnect = true;
      continue;
    }
    const Control* it = nullptr;
    for (const Control& c : kControls) {
      if (c.name == name) {
        it = &c;
        break;
      }
    }
    if (!it) {
      return false;
    }
    bits |= it->bits;
  }
  // "disconnect" stands alone.
  return disconnect ? bits == 0 : bits != 0;
}

int ParseInt(std::string_view text) {
  const std::string copy(Trim(text));
  char* end = nullptr;
  const long value = std::strtol(copy.c_str(), &end, 10);
  return !copy.empty() && end == copy.c_str() + copy.size() ? static_cast<int>(value) : -1;
}

}  // namespace

namespace {

// "[<s>:]wait_event <name> [timeout]" or "[<s>:]wait_log <text> [timeout]".
// Returns false if `entry` is not a wait; sets ok when it parsed.
bool ParseWait(std::string_view entry, Step& step, bool& ok) {
  ok = false;
  std::string_view rest = Trim(entry);
  double start = 0;
  const size_t colon = rest.find(':');
  size_t wait_at = rest.find("wait_");
  const size_t until_at = rest.find("until_log");
  if (until_at != std::string_view::npos &&
      (wait_at == std::string_view::npos || until_at < wait_at)) {
    wait_at = until_at;
  }
  if (wait_at == std::string_view::npos) {
    return false;
  }
  if (colon != std::string_view::npos && colon < wait_at) {
    if (Trim(rest.substr(colon + 1, wait_at - colon - 1)).size() != 0 ||
        !Seconds(Trim(rest.substr(0, colon)), start)) {
      return false;
    }
    rest = rest.substr(wait_at);
  } else if (wait_at != 0) {
    return false;
  }
  Step::Wait kind;
  bool interrupt = false;
  if (rest.starts_with("until_log")) {
    kind = Step::Wait::kLog;
    interrupt = true;
    rest.remove_prefix(9);
  } else if (rest.starts_with("wait_event")) {
    kind = Step::Wait::kEvent;
    rest.remove_prefix(10);
  } else if (rest.starts_with("wait_log")) {
    kind = Step::Wait::kLog;
    rest.remove_prefix(8);
  } else {
    return false;
  }
  if (!rest.empty() && !std::isspace(static_cast<unsigned char>(rest.front()))) {
    return false;  // e.g. "wait_events"
  }
  rest = Trim(rest);
  std::string target;
  double timeout = kDefaultWaitTimeout;
  if (!rest.empty() && rest.front() == '"') {
    const size_t close = rest.find('"', 1);
    if (close == std::string_view::npos) {
      return true;
    }
    target = std::string(rest.substr(1, close - 1));
    const std::string_view tail = Trim(rest.substr(close + 1));
    if (!tail.empty() && !Seconds(tail, timeout)) {
      return true;
    }
  } else {
    // A last word that is a number is the timeout.
    const size_t space = rest.find_last_of(" \t");
    double value = 0;
    if (space != std::string_view::npos && Seconds(Trim(rest.substr(space + 1)), value)) {
      timeout = value;
      rest = Trim(rest.substr(0, space));
    }
    target = std::string(rest);
  }
  if (target.empty() || (kind == Step::Wait::kEvent &&
                         target.find_first_of(" \t") != std::string::npos)) {
    return true;
  }
  step = {};
  step.wait = kind;
  step.interrupt = interrupt;
  step.target = std::move(target);
  step.timeout = timeout;
  step.start = start;
  step.end = start;
  ok = true;
  return true;
}

// Splits on ',', ';' and new lines, keeping double-quoted text whole.
std::vector<std::string_view> SplitPieces(std::string_view text) {
  std::vector<std::string_view> pieces;
  bool quoted = false;
  size_t start = 0;
  for (size_t i = 0; i <= text.size(); i++) {
    const char c = i < text.size() ? text[i] : ',';
    if (c == '"') {
      quoted = !quoted;
    } else if (!quoted && (c == ',' || c == ';' || c == '\n' || c == '\r')) {
      pieces.push_back(text.substr(start, i - start));
      start = i + 1;
    }
  }
  return pieces;
}

bool ParseTimed(std::string_view entry, Step& step) {
  step = {};
  const size_t colon = entry.find(':');
  const std::string_view times = entry.substr(0, colon);
  const size_t dash = times.find('-');
  bool ok = colon != std::string_view::npos &&
            ControlBits(entry.substr(colon + 1), step.controls, step.disconnect) &&
            Seconds(times.substr(0, dash), step.start);
  if (ok) {
    if (dash == std::string_view::npos) {
      // A tap. A disconnect needs an explicit end.
      step.end = step.start + kTapSeconds;
      ok = !step.disconnect;
    } else {
      ok = Seconds(times.substr(dash + 1), step.end) && step.end > step.start;
    }
  }
  return ok;
}

}  // namespace

std::vector<Step> ParseScript(std::string_view text, std::string* error) {
  std::vector<Step> steps;
  std::string problems;
  u32 segment = 0;
  auto bad = [&](std::string_view entry) {
    problems += std::format("{}\"{}\"", problems.empty() ? "" : ", ", Trim(entry));
  };
  for (const std::string_view piece : SplitPieces(text)) {
    if (Trim(piece).empty()) {
      continue;
    }
    Step step;
    bool ok = false;
    if (ParseWait(piece, step, ok)) {
      if (!ok) {
        bad(piece);
        continue;
      }
      step.segment = segment++;
      steps.push_back(std::move(step));
      continue;
    }
    // Timed steps, separated by spaces too.
    size_t i = 0;
    while (i < piece.size()) {
      while (i < piece.size() && std::isspace(static_cast<unsigned char>(piece[i]))) {
        i++;
      }
      size_t j = i;
      while (j < piece.size() && !std::isspace(static_cast<unsigned char>(piece[j]))) {
        j++;
      }
      if (i == j) {
        break;
      }
      const std::string_view entry = piece.substr(i, j - i);
      i = j;
      if (!ParseTimed(entry, step)) {
        bad(entry);
        continue;
      }
      step.segment = segment;
      steps.push_back(step);
    }
  }
  if (error) {
    *error = problems.empty()
                 ? std::string()
                 : "skipped " + problems +
                       " (want <s>:<control> or <s>-<s>:<control>[+<control>...], "
                       "<s>-<s>:disconnect, wait_event <name> [timeout_s], or "
                       "wait_log <text> [timeout_s])";
  }
  return steps;
}

ScriptFile ParseScriptFile(std::string_view text) {
  ScriptFile file;
  size_t start = 0;
  while (start < text.size()) {
    size_t end = text.find('\n', start);
    if (end == std::string_view::npos) {
      end = text.size();
    }
    std::string_view line = Trim(text.substr(start, end - start));
    start = end + 1;
    if (line.empty() || line.front() == '#') {
      continue;
    }
    const size_t eq = line.find('=');
    if (eq == std::string_view::npos) {
      continue;
    }
    const std::string key = Lower(Trim(line.substr(0, eq)));
    const std::string_view value = Trim(line.substr(eq + 1));
    int pad = -1;
    if (key == "pad1" || key == "p1" || key == "bo2zm_test_buttons") {
      pad = 0;
    } else if (key.size() == 4 && key.starts_with("pad") && key[3] >= '2' && key[3] <= '4') {
      pad = key[3] - '1';
    } else if (key.size() == 2 && key[0] == 'p' && key[1] >= '2' && key[1] <= '4') {
      pad = key[1] - '1';
    } else if (key.starts_with("bo2zm_test_buttons_p") && key.size() == 21 && key[20] >= '2' &&
               key[20] <= '4') {
      pad = key[20] - '1';
    } else if (key == "pads" || key == "players") {
      file.pad_count = ParseInt(value);
    } else if (key == "look_speed" || key == "bo2zm_test_look_speed") {
      file.look_speed = ParseInt(value);
    }
    if (pad >= 0) {
      file.pads[pad] = std::string(value);
    }
  }
  return file;
}

Frame Evaluate(const std::vector<Step>& steps, double seconds, u32 segment) {
  Frame frame;
  for (const auto& step : steps) {
    if (step.wait != Step::Wait::kNone || step.segment != segment || seconds < step.start ||
        seconds >= step.end) {
      continue;
    }
    if (step.disconnect) {
      frame.connected = false;
    } else {
      frame.controls |= step.controls;
    }
  }
  if (!frame.connected) {
    frame.controls = 0;
  }
  return frame;
}

void ControlsToGamepad(u32 controls, int look_percent, PadState* out) {
  *out = {};
  out->buttons = static_cast<u16>(controls & 0xFFFF);
  out->left_trigger = controls & kControlLT ? 0xFF : 0;
  out->right_trigger = controls & kControlRT ? 0xFF : 0;
  auto axis = [](u32 controls, u32 plus, u32 minus, i16 tilt) -> i16 {
    return static_cast<i16>((controls & plus ? tilt : 0) - (controls & minus ? tilt : 0));
  };
  const auto look = static_cast<i16>(32767 * std::clamp(look_percent, 1, 100) / 100);
  out->thumb_lx = axis(controls, kControlMoveRight, kControlMoveLeft, kFullTilt);
  out->thumb_ly = axis(controls, kControlMoveUp, kControlMoveDown, kFullTilt);
  out->thumb_rx = axis(controls, kControlLookRight, kControlLookLeft, look);
  out->thumb_ry = axis(controls, kControlLookUp, kControlLookDown, look);
}


ScriptInputDriver::ScriptInputDriver() : SettingOwner("hid.script") {}

ScriptInputDriver::ScriptInputDriver(std::vector<std::vector<Step>> scripts, int look_percent,
                                     Clock clock)
    : SettingOwner("hid.script"), look_percent_(look_percent), clock_(std::move(clock)) {
  SetScripts(std::move(scripts));
}

void ScriptInputDriver::SetScripts(std::vector<std::vector<Step>> scripts) {
  if (!clock_ && guest_time.Get()) {
    const u64 start = ::rex::Clock::QueryGuestTickCount();
    clock_ = [start] {
      return static_cast<double>(::rex::Clock::QueryGuestTickCount() - start) /
             static_cast<double>(::rex::Clock::GetGuestTickFrequency());
    };
  }
  if (!clock_) {
    const auto start = std::chrono::steady_clock::now();
    clock_ = [start] {
      return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    };
  }
  scripts.resize(std::min<size_t>(scripts.size(), 4));
  for (auto& steps : scripts) {
    Pad pad;
    pad.steps = std::move(steps);
    for (size_t i = 0; i < pad.steps.size(); i++) {
      const Step& step = pad.steps[i];
      if (step.wait == Step::Wait::kNone) {
        continue;
      }
      pad.waits.push_back(i);
      if (step.wait == Step::Wait::kLog) {
        WatchLogText(step.target);
      }
    }
    pads_.push_back(std::move(pad));
  }
}

Result<void> ScriptInputDriver::Initialize(IDriverContext& context) {
  REX_TRY_VOID(context.GetSettingsRegistry().Register(*this));
  if (!pads_.empty()) {
    return Ok();  // built from scripts for a test
  }
  const std::filesystem::path path = file.Get();
  if (path.empty()) {
    return Err(ErrorCategory::kConfig, "hid.script.file names no pad script");
  }
  std::ifstream in(path);
  if (!in) {
    return Err(ErrorCategory::kConfig, std::format("cannot read the pad script {}", path.string()));
  }
  std::stringstream text;
  text << in.rdbuf();
  const ScriptFile parsed = ParseScriptFile(text.str());
  int count = pads.Get() > 0 ? pads.Get() : parsed.pad_count;
  if (count < 0) {
    count = 0;
    for (int i = 0; i < 4; i++) {
      if (!parsed.pads[i].empty()) count = i + 1;
    }
  }
  count = std::clamp(count, 1, 4);
  look_percent_ = look_speed.Get() > 0 ? look_speed.Get() : parsed.look_speed > 0 ? parsed.look_speed : 50;
  std::vector<std::vector<Step>> scripts;
  for (int i = 0; i < count; i++) {
    std::string error;
    scripts.push_back(ParseScript(parsed.pads[i], &error));
    if (!error.empty()) {
      REXHID_WARN("Script pad {}: {}", i + 1, error);
    }
  }
  SetScripts(std::move(scripts));
  REXHID_INFO("Script pads: {} from {} (look speed {}%)", pads_.size(), path.string(), look_percent_);
  return Ok();
}

namespace {

std::string EventKey(const Step& step) {
  return step.wait == Step::Wait::kLog ? LogEventName(step.target) : step.target;
}

std::string Describe(const Step& step) {
  return step.wait == Step::Wait::kLog ? std::format("a log line with \"{}\"", step.target)
                                       : std::format("event \"{}\"", step.target);
}

}  // namespace

double ScriptInputDriver::Advance(size_t index, double now) {
  Pad& pad = pads_[index];
  // The lines below name the log text; they must not count as seeing it.
  IgnoreLogLinesHere quiet;
  while (true) {
    if (pad.waiting) {
      const Step& wait = pad.steps[pad.waits[pad.segment]];
      const std::string key = EventKey(wait);
      u64& used = pad.consumed[key];
      const bool fired = ScriptEventCount(key) > used;
      const bool timed_out = now - pad.wait_start >= wait.timeout;
      if (!fired && !timed_out) {
        return 0;
      }
      if (fired) {
        used++;
        REXHID_INFO("Script pad {}: got {} after {:.1f} s; going on", index + 1, Describe(wait),
                    now - pad.wait_start);
      } else {
        REXHID_WARN("Script pad {}: no {} within {:.0f} s; going on anyway", index + 1,
                    Describe(wait), wait.timeout);
      }
      pad.waiting = false;
      pad.segment++;
      pad.segment_start = now;
      pad.last_seconds = -1;
      continue;
    }
    if (pad.segment >= pad.waits.size()) {
      return now - pad.segment_start;
    }
    // The segment ends at its wait's own time or its last step, whichever is
    // later. An until_log wait ends it as soon as the log line shows up.
    const Step& wait = pad.steps[pad.waits[pad.segment]];
    double end = wait.start;
    if (wait.interrupt) {
      u64& used = pad.consumed[EventKey(wait)];
      if (ScriptEventCount(EventKey(wait)) > used && now - pad.segment_start >= wait.start) {
        pad.waiting = true;
        pad.wait_start = now;
        continue;
      }
    }
    for (const auto& step : pad.steps) {
      if (step.wait == Step::Wait::kNone && step.segment == pad.segment) {
        end = std::max(end, step.end);
      }
    }
    if (now - pad.segment_start < end) {
      return now - pad.segment_start;
    }
    pad.waiting = true;
    pad.wait_start = pad.segment_start + end;
    REXHID_INFO("Script pad {}: waiting for {} (up to {:.0f} s)", index + 1, Describe(wait),
                wait.timeout);
  }
}

bool ScriptInputDriver::Update(size_t index) {
  Pad& pad = pads_[index];
  const double now = Advance(index, clock_());
  const Frame frame = pad.waiting ? Frame{true, 0}
                                  : Evaluate(pad.steps, now, pad.segment);
  // A disconnect shorter than the gap between polls still counts.
  bool blinked = false;
  for (const auto& step : pad.steps) {
    if (step.disconnect && step.segment == pad.segment && !pad.waiting &&
        pad.last_seconds < step.start && now >= step.end) {
      blinked = true;
    }
  }
  pad.last_seconds = now;
  if (!pad.seen || frame.connected != pad.connected || blinked) {
    if (pad.seen) {
      REXHID_INFO("Script pad {}: {} at {:.2f} s", index + 1,
                  frame.connected && !blinked ? "connected" : "disconnected", now);
    }
    pad.seen = true;
    pad.connected = frame.connected;
    pad.controls = 0;
        pad.packet++;
    if (blinked) {
      // The pad left and came back between two polls: show it gone once, so
      // the game sees the unplug.
      pad.connected = false;
      return false;
    }
  }
  if (!pad.connected) {
    return false;
  }
  const u32 controls = frame.controls | LiveControls(pad, LiveNow());
  if (controls != pad.controls) {
    pad.controls = controls;
    pad.packet++;
  }
  return true;
}

ScriptInputDriver::Pad* ScriptInputDriver::PadFor(PadDeviceID id, size_t* index) {
  const u64 raw = id.value;
  if (raw < kScriptPadBase || raw >= kScriptPadBase + pads_.size()) {
    return nullptr;
  }
  *index = static_cast<size_t>(raw - kScriptPadBase);
  return &pads_[*index];
}

u64 ScriptInputDriver::GetDeviceRevision() const {
  return revision_;
}

void ScriptInputDriver::EnumerateDevices(std::vector<PadDevice>& out) {
  std::lock_guard<std::mutex> lock(mutex_);
  for (size_t i = 0; i < pads_.size(); i++) {
    if (!Update(i)) {
      continue;
    }
    PadDevice device;
    device.id = PadDeviceID{kScriptPadBase + i};
    device.name = std::format("Script pad {}", i + 1);
    device.info.type = PadType::kX360;
    device.identity.xinput_slot = static_cast<i32>(i);
    device.identity.serial = std::format("script-pad-{}", i + 1);
    device.identity.local = true;
    out.push_back(std::move(device));
  }
}

Result<PadState> ScriptInputDriver::GetDeviceState(PadDeviceID id) {
  std::lock_guard<std::mutex> lock(mutex_);
  size_t index = 0;
  Pad* pad = PadFor(id, &index);
  if (!pad || !Update(index)) {
    return std::unexpected(Error(ErrorCategory::kNotFound, "the script pad is not connected"));
  }
  PadState state;
  ControlsToGamepad(pad->controls, look_percent_, &state);
  ApplyLiveAnalog(*pad, LiveNow(), state);
  return state;
}

u32 ScriptInputDriver::LiveControls(Pad& pad, double now) {
  std::erase_if(pad.live_taps, [&](const Pad::Tap& t) { return t.seen && now >= t.end; });
  u32 bits = pad.live_held;
  for (auto& t : pad.live_taps) {
    if (now >= t.start) {
      bits |= t.bits;
      t.seen = true;
    }
  }
  for (int i = 0; i < 2; i++) {
    if (LiveOn(pad.live_trigger_until[i], now) && pad.live_trigger[i] >= 0x80) {
      bits |= i ? kControlRT : kControlLT;  // keystroke for menus that read them
    }
  }
  return bits;
}

void ScriptInputDriver::ApplyLiveAnalog(const Pad& pad, double now, PadState& state) const {
  i16* axes[4] = {&state.thumb_lx, &state.thumb_ly, &state.thumb_rx, &state.thumb_ry};
  for (int i = 0; i < 4; i++) {
    if (LiveOn(pad.live_axis_until[i], now)) {
      *axes[i] = pad.live_axis[i];
    }
  }
  u8* triggers[2] = {&state.left_trigger, &state.right_trigger};
  for (int i = 0; i < 2; i++) {
    if (LiveOn(pad.live_trigger_until[i], now)) {
      *triggers[i] = pad.live_trigger[i];
    }
  }
}

Result<void> ScriptInputDriver::Live(std::string_view verb, std::string_view args) {
  std::vector<std::string> words;
  size_t slot = 0;
  for (std::string_view rest = Trim(args); !rest.empty(); rest = Trim(rest)) {
    const size_t sp = std::min(rest.find_first_of(" \t"), rest.size());
    std::string word = Lower(rest.substr(0, sp));
    rest.remove_prefix(sp);
    if (word.size() == 2 && word[0] == 'p' && word[1] >= '1' && word[1] <= '4') {
      slot = static_cast<size_t>(word[1] - '1');
    } else {
      words.push_back(std::move(word));
    }
  }
  const auto arg = [&](size_t i) {
    return i < words.size() ? std::string_view(words[i]) : std::string_view();
  };
  u32 bits = 0;
  bool disconnect = false;
  const bool named = !arg(0).empty() && ControlBits(arg(0), bits, disconnect) && !disconnect;
  if (verb == "press" && !named) {
    // Not a pad control: the test channel's keyboard press may know it.
    return Err(ErrorCategory::kNotFound, std::format("{} is not a pad control", arg(0)));
  }
  const auto number = [](std::string_view text, double lo, double hi, double& out) {
    const std::string copy(text);
    char* end = nullptr;
    out = std::strtod(copy.c_str(), &end);
    return !copy.empty() && end == copy.c_str() + copy.size() && out >= lo && out <= hi;
  };
  const auto usage = [](std::string_view text) {
    return Err(ErrorCategory::kValidation, std::string(text));
  };
  std::lock_guard<std::mutex> lock(mutex_);
  if (slot >= pads_.size()) {
    return Err(ErrorCategory::kValidation,
               std::format("no script pad {} ({} in this game; set hid.script.pads)", slot + 1,
                           pads_.size()));
  }
  Pad& p = pads_[slot];
  const double now = LiveNow();
  if (verb == "press") {
    double ms = 150;
    if (!arg(1).empty() && !number(arg(1), 20, 10000, ms)) {
      return usage("usage: press NAMES [20..10000 ms] [pN]");
    }
    // Taps queue, with a release gap between.
    const double start = p.live_queue_end < 0 ? now : std::max(now, p.live_queue_end + 0.06);
    p.live_taps.push_back({start, start + ms / 1000.0, bits, false});
    p.live_queue_end = start + ms / 1000.0;
    return Ok();
  }
  if (verb == "hold") {
    if (!named) return usage("usage: hold NAMES [pN]");
    p.live_held |= bits;
    return Ok();
  }
  if (verb == "release") {
    if (arg(0) == "all") {
      p.live_held = 0;
      p.live_taps.clear();
      p.live_queue_end = -1;
      std::fill(std::begin(p.live_axis_until), std::end(p.live_axis_until), 0.0);
      std::fill(std::begin(p.live_trigger_until), std::end(p.live_trigger_until), 0.0);
      return Ok();
    }
    if (!named) return usage("usage: release NAMES|all [pN]");
    p.live_held &= ~bits;
    return Ok();
  }
  if (verb == "stick" || verb == "trigger") {
    const bool stick = verb == "stick";
    const int side = arg(0) == "l" ? 0 : arg(0) == "r" ? 1 : -1;
    double x = 0, y = 0, ms = 0;
    const size_t ms_at = stick ? 3 : 2;
    const bool off = arg(1) == "off";
    const bool ok = side >= 0 &&
                    (off || (stick ? number(arg(1), -1, 1, x) && number(arg(2), -1, 1, y)
                                   : number(arg(1), 0, 1, x))) &&
                    (off || arg(ms_at).empty() || number(arg(ms_at), 20, 60000, ms));
    if (!ok) {
      return usage(stick ? "usage: stick l|r X Y [ms] [pN] (X, Y -1..1, up = +Y) | stick l|r off"
                         : "usage: trigger l|r V [ms] [pN] (V 0..1) | trigger l|r off");
    }
    const double until = off ? 0 : ms > 0 ? now + ms / 1000.0 : -1;
    if (stick) {
      p.live_axis[side * 2] = static_cast<i16>(std::lround(x * 32767));
      p.live_axis[side * 2 + 1] = static_cast<i16>(std::lround(y * 32767));
      p.live_axis_until[side * 2] = p.live_axis_until[side * 2 + 1] = until;
    } else {
      p.live_trigger[side] = static_cast<u8>(std::lround(x * 255));
      p.live_trigger_until[side] = until;
    }
    return Ok();
  }
  // pad: what the live layer applies now
  std::string out = std::format("p{} of {} held 0x{:x} taps {}", slot + 1, pads_.size(),
                                p.live_held, p.live_taps.size());
  const char* names[] = {"lx", "ly", "rx", "ry"};
  for (int i = 0; i < 4; i++) {
    if (LiveOn(p.live_axis_until[i], now)) out += std::format(" {} {}", names[i], p.live_axis[i]);
  }
  for (int i = 0; i < 2; i++) {
    if (LiveOn(p.live_trigger_until[i], now)) {
      out += std::format(" {} {}", i ? "rt" : "lt", p.live_trigger[i]);
    }
  }
  REXHID_INFO("[live pad] {}", out);
  return Ok();
}

Result<PadCapabilities> ScriptInputDriver::GetDeviceCapabilities(PadDeviceID id) {
  std::lock_guard<std::mutex> lock(mutex_);
  size_t index = 0;
  Pad* pad = PadFor(id, &index);
  if (!pad || !Update(index)) {
    return std::unexpected(Error(ErrorCategory::kNotFound, "the script pad is not connected"));
  }
  PadCapabilities caps;
  caps.supported.buttons = 0xF3FF;
  caps.supported.left_trigger = 0xFF;
  caps.supported.right_trigger = 0xFF;
  caps.supported.thumb_lx = static_cast<i16>(0x7FFF);
  caps.supported.thumb_ly = static_cast<i16>(0x7FFF);
  caps.supported.thumb_rx = static_cast<i16>(0x7FFF);
  caps.supported.thumb_ry = static_cast<i16>(0x7FFF);
  return caps;
}

Result<void> ScriptInputDriver::SetDeviceVibration(PadDeviceID id, const PadVibration&) {
  std::lock_guard<std::mutex> lock(mutex_);
  size_t index = 0;
  Pad* pad = PadFor(id, &index);
  if (!pad || !Update(index)) {
    return Err(ErrorCategory::kNotFound, "the script pad is not connected");
  }
  return Ok();
}

std::string_view ScriptInputProvider::GetName() const {
  return "rexhid-script";
}

Result<void> ScriptInputProvider::Connect(IInterfaceFactory&) {
  return {};
}

void ScriptInputProvider::Disconnect() {}

Result<void> ScriptInputProvider::Init() {
  return Ok();
}

void ScriptInputProvider::Shutdown() {}

namespace {

std::unique_ptr<IDriver> CreateScript() {
  return std::make_unique<ScriptInputDriver>();
}

constexpr std::array<DriverRegistration, 1> kDrivers = {
    DriverRegistration{DriverType::kInput, "script", {}, &CreateScript}};

}  // namespace

std::span<const DriverRegistration> ScriptInputProvider::GetDrivers() const {
  return kDrivers;
}

}  // namespace rex::hid::script

REX_DECLARE_MODULE(rex::hid::script::ScriptInputProvider)
