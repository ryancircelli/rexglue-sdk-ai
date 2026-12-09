// SPDX-License-Identifier: 0BSD
#pragma once

#include <algorithm>
#include <chrono>

#include <rex/types.h>

namespace rex::kernel::detail {

using CreditPacerClock = std::chrono::steady_clock;
inline constexpr auto kCreditPacerPeriod = std::chrono::nanoseconds(5'333'333);

class CreditPacerCadence {
 public:
  explicit CreditPacerCadence(CreditPacerClock::time_point now) : next_(now + kCreditPacerPeriod) {}

  CreditPacerClock::time_point Next() const { return next_; }
  bool Due(CreditPacerClock::time_point now) const { return now >= next_; }
  auto Lateness(CreditPacerClock::time_point now) const {
    return now > next_ ? now - next_ : CreditPacerClock::duration::zero();
  }
  void Advance(CreditPacerClock::time_point now) {
    next_ += kCreditPacerPeriod;
    if (next_ <= now) next_ = now + kCreditPacerPeriod;
  }
  void Resume(CreditPacerClock::time_point now) { next_ = now + kCreditPacerPeriod; }

 private:
  CreditPacerClock::time_point next_;
};

inline u32 CreditsForPacerTick(u32 depth, u32 occupied, u32 capacity, u32 target_depth) {
  if (depth > target_depth || occupied >= capacity) return 0;
  const u32 wanted = depth < 2 ? 2 : 1;
  return std::min(wanted, capacity - occupied);
}

}  // namespace rex::kernel::detail
