// SPDX-License-Identifier: 0BSD
/**
 * @file        hid/input_record.cpp
 * @brief       Pad input ring for "Report a Glitch" (ported from the fork, b51a8008).
 */

#include "hid/input_record.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <format>
#include <sstream>

namespace rex::hid {

void InputRing::Record(const PadSample& s) {
  if (s.user >= 4) return;
  std::lock_guard lock(mutex_);
  if (last_valid_[s.user] && last_[s.user].SameInputs(s)) return;
  last_[s.user] = s;
  last_valid_[s.user] = true;
  buf_[head_] = s;
  head_ = (head_ + 1) % kCapacity;
  count_ = std::min(count_ + 1, kCapacity);
}

std::vector<PadSample> InputRing::Window(u32 now_ms, u32 window_ms) const {
  std::lock_guard lock(mutex_);
  const u32 from = now_ms > window_ms ? now_ms - window_ms : 0;
  std::vector<PadSample> in_window;
  std::array<PadSample, 4> before{};
  std::array<bool, 4> have_before{};
  for (size_t i = 0; i < count_; i++) {
    const PadSample& s = buf_[(head_ + kCapacity - count_ + i) % kCapacity];
    if (s.ms < from) {
      before[s.user] = s;
      have_before[s.user] = true;
    } else {
      in_window.push_back(s);
    }
  }
  std::vector<PadSample> out;
  for (u32 u = 0; u < 4; u++) {
    if (have_before[u]) {
      out.push_back(before[u]);
      out.back().ms = from;
    }
  }
  out.insert(out.end(), in_window.begin(), in_window.end());
  return out;
}

u32 ProcessMs() {
  static const auto start = std::chrono::steady_clock::now();
  return static_cast<u32>(std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count());
}

std::string SamplesToText(const std::vector<PadSample>& samples) {
  std::string out = "# glitch-input v1: ms frame user buttons(hex) lt rt lx ly rx ry\n";
  const u32 base = samples.empty() ? 0 : samples.front().ms;
  for (const PadSample& s : samples) {
    out += std::format("{} {} {} {:x} {} {} {} {} {} {}\n", s.ms - std::min(s.ms, base), s.frame,
                       s.user, s.buttons, s.lt, s.rt, s.lx, s.ly, s.rx, s.ry);
  }
  return out;
}

std::vector<PadSample> SamplesFromText(std::string_view text) {
  std::vector<PadSample> out;
  std::istringstream in{std::string(text)};
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#') continue;
    unsigned long long ms, frame, user, buttons, lt, rt;
    int lx, ly, rx, ry;
    if (std::sscanf(line.c_str(), "%llu %llu %llu %llx %llu %llu %d %d %d %d", &ms, &frame, &user,
                    &buttons, &lt, &rt, &lx, &ly, &rx, &ry) != 10 ||
        user >= 4 || lt > 255 || rt > 255) {
      continue;
    }
    PadSample s;
    s.ms = static_cast<u32>(ms);
    s.frame = frame;
    s.user = static_cast<u32>(user);
    s.buttons = static_cast<u16>(buttons);
    s.lt = static_cast<u8>(lt);
    s.rt = static_cast<u8>(rt);
    s.lx = static_cast<i16>(lx);
    s.ly = static_cast<i16>(ly);
    s.rx = static_cast<i16>(rx);
    s.ry = static_cast<i16>(ry);
    out.push_back(s);
  }
  std::stable_sort(out.begin(), out.end(),
                   [](const PadSample& a, const PadSample& b) { return a.ms < b.ms; });
  return out;
}

}  // namespace rex::hid
