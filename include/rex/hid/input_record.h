// SPDX-License-Identifier: 0BSD
/**
 * @file        hid/input_record.h
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>

#include <rex/module.h>
#include <rex/types.h>

namespace rex::hid {

/** The always-on pad input recorder the Guide's "Report a Glitch" reads. Served by the input module. */
REX_DECLARE_INTERFACE(IInputRecord, 1)
  /**
   * The pad input the title read in the last `window_ms`, each user's state in force at the window
   * start first, as "# glitch-input v1" text: one "ms frame user buttons(hex) lt rt lx ly rx ry"
   * line per change, ms rebased so the first line is 0.
   */
  [[nodiscard]] virtual std::string RecentInputText(u32 window_ms) = 0;
};

}  // namespace rex::hid
