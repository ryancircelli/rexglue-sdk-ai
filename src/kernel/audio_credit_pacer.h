// SPDX-License-Identifier: 0BSD
#pragma once

#include <algorithm>
#include <chrono>

#include <rex/types.h>

namespace rex::kernel::detail {

using CreditPacerClock = std::chrono::steady_clock;
inline constexpr u64 kCreditPacerPeriodNumNs = 16'000'000ULL;
inline constexpr u64 kCreditPacerPeriodDen = 3ULL;
inline constexpr auto kCreditPacerPeriod =
    std::chrono::nanoseconds(kCreditPacerPeriodNumNs / kCreditPacerPeriodDen);

class CreditPacerCadence {
 public:
  explicit CreditPacerCadence(CreditPacerClock::time_point now)
      : origin_(now), tick_(1), next_(DeadlineFor(origin_, tick_)) {}

  CreditPacerClock::time_point Next() const { return next_; }
  bool Due(CreditPacerClock::time_point now) const { return now >= next_; }
  auto Lateness(CreditPacerClock::time_point now) const {
    return now > next_ ? now - next_ : CreditPacerClock::duration::zero();
  }
  void Advance(CreditPacerClock::time_point now) {
    ++tick_;
    next_ = DeadlineFor(origin_, tick_);
    if (next_ <= now) {
      origin_ = now;
      tick_ = 1;
      next_ = DeadlineFor(origin_, tick_);
    }
  }
  void Resume(CreditPacerClock::time_point now) {
    origin_ = now;
    tick_ = 1;
    next_ = DeadlineFor(origin_, tick_);
  }

 private:
  static CreditPacerClock::time_point DeadlineFor(CreditPacerClock::time_point origin, u64 tick) {
    return origin + std::chrono::nanoseconds((tick * kCreditPacerPeriodNumNs) / kCreditPacerPeriodDen);
  }

  CreditPacerClock::time_point origin_;
  u64 tick_;
  CreditPacerClock::time_point next_;
};

inline u32 CreditsForPacerTick(u32 depth, u32 occupied, u32 capacity, u32 target_depth) {
  if (depth > target_depth || occupied >= capacity) return 0;
  const u32 wanted = depth < 2 ? 2 : 1;
  return std::min(wanted, capacity - occupied);
}

// Spaces consecutive guest audio render callbacks on the same client so multi-frame host pulls
// or initial credit fills cannot fire back-to-back render passes microseconds apart. In steady
// state (queued_frames >= 3), callbacks advance on the exact 256-sample / 48 kHz rational cadence
// (16000/3 us = 5.3333... ms, zero drift). At low queue depth (< 3 frames), spacing tightens to
// catch up without starving the output device while preserving a post-callback floor gap.
class CallbackDispatchPacer {
 public:
  static constexpr auto kCatchUpPeriod = std::chrono::microseconds(1000);
  static constexpr auto kHalfFramePeriod =
      std::chrono::nanoseconds(kCreditPacerPeriodNumNs / (2 * kCreditPacerPeriodDen));
  static constexpr auto kMinGapHealthy = std::chrono::microseconds(1000);
  static constexpr auto kMinGapLow = std::chrono::microseconds(500);
  static constexpr auto kMinGapEmpty = std::chrono::microseconds(250);

  void Reset() {
    has_dispatched_ = false;
    has_steady_cadence_ = false;
    cadence_origin_ = {};
    cadence_tick_ = 0;
    last_start_ = {};
    last_end_ = {};
  }

  CreditPacerClock::time_point NextDeadline(CreditPacerClock::time_point now,
                                            u32 queued_frames) const {
    if (!has_dispatched_) {
      return now;
    }
    CreditPacerClock::time_point period_deadline{};
    CreditPacerClock::duration min_end_gap{};
    if (queued_frames >= 3) {
      period_deadline = has_steady_cadence_ ? DeadlineFor(cadence_origin_, cadence_tick_ + 1)
                                            : (last_start_ + kCreditPacerPeriod);
      min_end_gap = kMinGapHealthy;
    } else if (queued_frames == 2) {
      period_deadline = last_start_ + kHalfFramePeriod;
      min_end_gap = kMinGapHealthy;
    } else {
      period_deadline = last_start_ + kCatchUpPeriod;
      min_end_gap = queued_frames == 1 ? kMinGapLow : kMinGapEmpty;
    }
    return std::max(period_deadline, last_end_ + min_end_gap);
  }

  void RecordCallback(CreditPacerClock::time_point start, CreditPacerClock::time_point end,
                      u32 queued_frames_after) {
    last_start_ = start;
    last_end_ = end;
    has_dispatched_ = true;
    if (queued_frames_after >= 3) {
      if (!has_steady_cadence_) {
        cadence_origin_ = start;
        cadence_tick_ = 0;
        has_steady_cadence_ = true;
      } else {
        ++cadence_tick_;
        const auto expected = DeadlineFor(cadence_origin_, cadence_tick_);
        if (start > expected + kCreditPacerPeriod) {
          cadence_origin_ = start;
          cadence_tick_ = 0;
        }
      }
    } else {
      has_steady_cadence_ = false;
    }
  }

 private:
  static CreditPacerClock::time_point DeadlineFor(CreditPacerClock::time_point origin, u64 tick) {
    return origin +
           std::chrono::nanoseconds((tick * kCreditPacerPeriodNumNs) / kCreditPacerPeriodDen);
  }

  bool has_dispatched_ = false;
  bool has_steady_cadence_ = false;
  CreditPacerClock::time_point cadence_origin_{};
  u64 cadence_tick_ = 0;
  CreditPacerClock::time_point last_start_{};
  CreditPacerClock::time_point last_end_{};
};

}  // namespace rex::kernel::detail
