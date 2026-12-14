// SPDX-License-Identifier: 0BSD
/**
 * @file        launch_request.h
 * @brief       A title's request for another executable of its package (XamLoaderLaunchTitle).
 *
 * XAM records the request here when the title asks the loader for an executable; the app reads it
 * after the title has ended and hands over to the binary that runs it (rex/app/launch_handover.h).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <rex/platform.h>
#include <rex/types.h>

namespace rex {

/// What a title asked the loader to start, with the launch data it stored.
struct LaunchRequest {
  std::string path;  ///< Guest path of the executable ("game:\default_mp.xex").
  u32 flags = 0;
  bool data_present = false;
  std::vector<u8> data;
};

/// Records the request (the last one wins).
REX_API void RequestLaunch(LaunchRequest request);

/// Queues a deferred relaunch of the current executable (consumed by rex_guest_check_relaunch).
REX_API void QueueRelaunch();

/// Returns true and clears the flag if a deferred relaunch was queued.
REX_API bool ConsumeRelaunch();

/// The recorded request, cleared; empty when the title did not ask for one.
REX_API std::optional<LaunchRequest> TakeLaunchRequest();

/// Replaces this process with `binary` (same arguments after argv[0]), passing the request's flags and
/// launch data in a temporary file named by REX_HANDOVER_FILE. Returns only when that failed.
REX_API void HandOver(const std::filesystem::path& binary, const LaunchRequest& request, char** argv);

/// The launch a previous executable handed to this process (REX_HANDOVER_FILE), read once and the
/// file removed; empty when the process was started normally.
REX_API std::optional<LaunchRequest> TakeIncomingLaunch();

/// The launch TakeIncomingLaunch returned, kept for the rest of the run (a game package restarting its
/// own executable hands the same launch data on); empty when the process was started normally.
REX_API std::optional<LaunchRequest> IncomingLaunch();

/// Stages an incoming launch request in memory for the next in-process run (used on platforms
/// without execv, such as iOS companion-XEX switching). Consumed once by TakeIncomingLaunch().
REX_API void StageIncomingLaunch(LaunchRequest request);

/// Clears any staged or remembered incoming launch data (e.g. when returning to the host launcher).
REX_API void ClearIncomingLaunch();

/// The handover file format (exposed for tests).
REX_API bool WriteLaunchFile(const std::filesystem::path& path, const LaunchRequest& request);
REX_API std::optional<LaunchRequest> ReadLaunchFile(const std::filesystem::path& path);

}  // namespace rex
