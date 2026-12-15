// SPDX-License-Identifier: 0BSD
/**
 * @file        hid/input_record.h
 * @brief       Pad input ring for "Report a Glitch" (ported from the fork, b51a8008).
 */

#pragma once

#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>

namespace rex::hid {

/** One pad state the title read, host-endian. */
struct PadSample {
  u32 ms = 0;     /**< Milliseconds since the process start. */
  u64 frame = 0;  /**< Guest frame; 0 on v0.11 (the input module cannot see the GPU). */
  u32 user = 0;
  u16 buttons = 0;
  u8 lt = 0, rt = 0;
  i16 lx = 0, ly = 0, rx = 0, ry = 0;
  bool SameInputs(const PadSample& o) const {
    return user == o.user && buttons == o.buttons && lt == o.lt && rt == o.rt && lx == o.lx &&
           ly == o.ly && rx == o.rx && ry == o.ry;
  }
};

/**
 * Fixed-size ring of samples. A sample is stored only when a user's inputs change, so 16k entries
 * cover minutes of play; Record() is one lock and a compare, cheap enough for every GetState.
 */
class InputRing {
 public:
  static constexpr size_t kCapacity = 16384;
  InputRing() : buf_(kCapacity) {}
  void Record(const PadSample& s);
  /**
   * Samples from the last `window_ms` before `now_ms`, oldest first. Each user's state in force at
   * the window start comes first, stamped at the window start, so a replay begins from it.
   */
  std::vector<PadSample> Window(u32 now_ms, u32 window_ms) const;

 private:
  struct LastAtomic {
    std::atomic<u64> seq{0};
    std::atomic<u64> lo{0};
    std::atomic<u32> hi{0};
  };

  mutable std::mutex mutex_;
  std::vector<PadSample> buf_;
  size_t head_ = 0;
  size_t count_ = 0;
  std::array<PadSample, 4> last_{};
  std::array<bool, 4> last_valid_{};
  std::array<LastAtomic, 4> last_atomic_{};
};

/** Milliseconds since the process start (the clock of PadSample::ms). */
u32 ProcessMs();

/** "# glitch-input v1" text, ms rebased so the first sample is at 0. */
std::string SamplesToText(const std::vector<PadSample>& samples);

/** Reads SamplesToText output back; bad lines are skipped. */
std::vector<PadSample> SamplesFromText(std::string_view text);

}  // namespace rex::hid
