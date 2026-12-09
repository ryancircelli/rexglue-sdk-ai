// SPDX-License-Identifier: 0BSD
/**
 * @file        kernel/live_control.h
 * @brief       Commands for a running test game: settings, console commands, patch swaps, time scale
 *
 * The Metal test control channel (REX_METAL_TEST_CONTROL_DIR) hands every request it does not know itself to
 * LiveControlCommand, so a test runner can change a game while it runs:
 *
 *   cvar NAME [VALUE]        read, or set a setting (start-up settings are refused)
 *   cmd NAME [ARGS]          run a console command
 *   patch PATH               load a patch library (rex/kernel/patch.h); waits for the next frame to bind it
 *   patch off                every slot back to the original recompiled body
 *   patch status             committed version, slot count, patched slots
 *   slots [FILTER]           patchable slot names (first 200 matching)
 *   timescale [X]            read, or set guest time scale live (0.1..16; 1 = real time)
 *   peek HEXADDR [N]         N (1..256, default 4) bytes of guest virtual memory as hex
 *   savepoint ...            refused: the savepoint feature is not part of this engine
 *
 * Replies start with "ok" or "error". Unknown commands return an empty string.
 */

#pragma once

#include <string>

#include <rex/platform.h>

namespace rex::kernel {

REX_KERNEL_API std::string LiveControlCommand(const std::string& command, const std::string& args);

}  // namespace rex::kernel
