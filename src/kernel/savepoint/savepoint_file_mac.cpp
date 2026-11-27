/**
 * @file        kernel/savepoint/savepoint_file_mac.cpp
 * @brief       Save point files: written from a parked title, loaded by a fresh launch (macOS)
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "kernel/savepoint/savepoint_internal.h"

namespace rex::kernel::savepoint {

std::string WriteFile(const std::string&, u32) {
  return "error save point files are not ported yet";
}

bool LoadFile(const std::string&) {
  return false;
}

}  // namespace rex::kernel::savepoint
