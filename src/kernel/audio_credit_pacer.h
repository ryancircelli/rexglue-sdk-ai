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

}  // namespace rex::kernel::detail
