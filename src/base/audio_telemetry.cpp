// SPDX-License-Identifier: 0BSD
#include "apu/audio_telemetry.h"

namespace rex::apu::telemetry {

Counters& GetCounters() {
  static Counters counters;
  return counters;
}

}  // namespace rex::apu::telemetry
