// SPDX-License-Identifier: 0BSD
/**
 * @file        rex/xam/launch_data.h
 * @brief       Initial XAM loader launch data supplied by the host application.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>
#include <vector>

#include <rex/platform.h>
#include <rex/types.h>

namespace rex::xam {

/**
 * Sets the launch data the title reads with XamLoaderGetLaunchData, as if a previous program had stored it.
 * Call before the title attaches (the XAM state copies it when it is created).
 *
 * @param data The launch data bytes.
 * @param flags The launch flags.
 * @param path The launch path, or empty to keep the default.
 */
REX_API void SetInitialLaunchData(std::vector<u8> data, u32 flags, std::string path);

}  // namespace rex::xam
