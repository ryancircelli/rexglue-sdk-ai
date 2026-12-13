// SPDX-License-Identifier: 0BSD
/**
 * @file        rex/split_screen.h
 * @brief       In-app split screen: any game app starts N copies of itself that play System Link on this machine.
 *
 * A normal launch is one copy (solo) and nothing here runs. Guide > System > Split Screen > Launch N Copies (or the
 * launcher's REX_SPLIT_SCREEN_COPIES request) records a one-shot Request and quits cleanly; once the app has shut
 * down, Finish (called from the entry point, after the hand-over) does the work:
 *
 *   1. picks a REX_NET_SYSTEM_PORT_OFFSET whose System Link ports are free for every copy (PickPortOffset),
 *   2. makes a session folder (the copies' shared pad claims file and the Return to Solo request live there),
 *   3. starts copies 1..N-1 of its own executable with the same arguments (REX_INSTANCE=i, REX_INSTANCE_COUNT=N,
 *      REX_APU_MUTE=true unless ui.split_screen_audio is "all", REX_SPLIT_SCREEN_PARENT=<this pid>),
 *   4. replaces itself (same pid, so the app's launcher still waits on it) with copy 0, which knows its siblings'
 *      pids from REX_SPLIT_SCREEN_SIBLINGS.
 *
 * The engine already tiles REX_INSTANCE_COUNT copies over the display, keeps a user folder per copy, moves each
 * copy's System Link ports and shares the pads out (rex/instance_env.h, xam/system_link.h, hid.instance_pads).
 *
 * Teardown: copy 0 stops its siblings when it ends (SIGTERM, then SIGKILL after a grace period); a sibling whose
 * parent is gone (copy 0 crashed or was killed) quits on its own, so no copy is ever left behind. Return to Solo in
 * copy 0 stops the siblings and replaces copy 0 with a solo run; in a sibling it asks copy 0 to do that.
 *
 * Nothing is sticky: the request lives only in memory and in the environment of the copies it started, so the next
 * normal launch is solo again. The only saved choice is ui.split_screen_audio.
 */
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/instance_env.h>
#include <rex/platform.h>
#include <rex/result.h>

namespace rex::split_screen {

inline constexpr int kMinCopies = 2;
inline constexpr int kMaxCopies = kMaxInstanceCount;  // what REX_SPLIT_SCREEN_COPIES accepts
inline constexpr int kMenuMaxCopies = 4;              // what the Guide offers

/// The launcher's request for N copies (its Option-key picker), read once at startup by a solo run.
inline constexpr char kEnvRequest[] = "REX_SPLIT_SCREEN_COPIES";
/// The session folder one group of copies shares.
inline constexpr char kEnvSession[] = "REX_SPLIT_SCREEN_SESSION";
/// Pid of copy 0 (the coordinator), in copies 1..N-1.
inline constexpr char kEnvParent[] = "REX_SPLIT_SCREEN_PARENT";
/// The pids copy 0 started, comma separated, in copy 0.
inline constexpr char kEnvSiblings[] = "REX_SPLIT_SCREEN_SIBLINGS";
/// Files in the session folder.
inline constexpr char kPadClaimsFile[] = "pad-claims.txt";
inline constexpr char kReturnToSoloFile[] = "return-to-solo";
/// The saved audio choice (UISettings): "first" or "all".
inline constexpr char kAudioSetting[] = "ui.split_screen_audio";

enum class Audio { kFirstCopyOnly, kAllCopies };
/// "all" is All Copies; anything else (the default "first") is First Copy Only.
REX_API Audio ParseAudio(std::string_view value);
REX_API std::string_view AudioValue(Audio audio);

/// How this process takes part.
enum class Role {
  kSolo,         ///< a normal, single launch
  kCoordinator,  ///< copy 0 of a group this feature started
  kSibling,      ///< copy 1..N-1 of a group this feature started
  kExternal,     ///< a numbered copy some other launcher started (it owns the teardown)
};
using EnvLookup = std::function<const char*(const char*)>;
REX_API Role RoleFromEnvironment(const EnvLookup& getenv_fn);
/// Role of this process, from its environment.
REX_API Role CurrentRole();
REX_API std::string_view RoleName(Role role);

/// Copies the launcher asked for (REX_SPLIT_SCREEN_COPIES, kMinCopies..kMaxCopies) when this run is solo.
REX_API std::optional<int> StartupRequest(const EnvLookup& getenv_fn);

// ---- System Link ports ---------------------------------------------------------------------------------------------

inline constexpr uint32_t kFirstPortOffset = 30000;
inline constexpr uint32_t kPortOffsetStep = 1000;
inline constexpr int kPortOffsetTries = 22;  // 30000..51000: offset + 14001 stays a port
/// Ports the test harness probes above an offset (harness/gates/fast_test.py), checked as well.
inline constexpr uint16_t kHarnessProbePorts[] = {1000, 1001, 7777, 14001};

/// Every host port `copies` copies bind for System Link with REX_NET_SYSTEM_PORT_OFFSET = `offset`: each copy's
/// fixed System Link ports (3074, 14001, 7777) and its 16-port block for guest ports below 1024 (xam/system_link.h),
/// plus kHarnessProbePorts. Sorted, unique; empty when the offset cannot hold that many copies.
REX_API std::vector<uint16_t> PortsFor(uint32_t offset, int copies);
using PortProbe = std::function<bool(uint16_t port)>;
/// The first offset (first, first + step, ...) whose PortsFor are all free by `is_free`.
REX_API std::optional<uint32_t> PickPortOffset(int copies, const PortProbe& is_free, uint32_t first = kFirstPortOffset,
                                               uint32_t step = kPortOffsetStep, int tries = kPortOffsetTries);
/// True when a UDP socket can bind 0.0.0.0:`port` right now.
REX_API bool UdpPortFree(uint16_t port);

// ---- Environments --------------------------------------------------------------------------------------------------

struct CopySpec {
  int index = 0;
  int count = 2;
  uint32_t port_offset = kFirstPortOffset;
  Audio audio = Audio::kFirstCopyOnly;
  std::filesystem::path session;
  long parent_pid = 0;           ///< copy 0's pid, given to copies 1..N-1
  std::vector<long> siblings;    ///< given to copy 0
};

/// `base` ("KEY=VALUE" entries) with every variable this feature owns replaced for copy `spec.index`.
REX_API std::vector<std::string> CopyEnvironment(std::vector<std::string> base, const CopySpec& spec);
/// `base` without any copy variable: a solo run again.
REX_API std::vector<std::string> SoloEnvironment(std::vector<std::string> base);
/// This process's environment as "KEY=VALUE" entries.
REX_API std::vector<std::string> ProcessEnvironment();
/// Value of `name` in "KEY=VALUE" entries, if present.
REX_API std::optional<std::string> FindVariable(const std::vector<std::string>& env, std::string_view name);

REX_API std::vector<long> ParsePids(std::string_view text);
REX_API std::string FormatPids(const std::vector<long>& pids);

// ---- Requests ------------------------------------------------------------------------------------------------------

struct Request {
  int copies = 1;  ///< 1: back to solo
  Audio audio = Audio::kFirstCopyOnly;
  bool operator==(const Request&) const = default;
};
/// Records the one-shot request Finish runs (the last one wins).
REX_API void SetRequest(Request request);
REX_API std::optional<Request> TakeRequest();
REX_API std::optional<Request> PeekRequest();

/// The platform can start and stop copies (POSIX).
REX_API bool Supported();
/// Return to Solo from a sibling: leaves the request for copy 0 in the session folder.
REX_API Result<void> AskCoordinatorForSolo(const std::filesystem::path& session);

// ---- Processes -----------------------------------------------------------------------------------------------------

/// Starts `exe` with `args` (after argv[0]) and `env`, inheriting only stdin, stdout and stderr. Returns its pid.
REX_API Result<long> SpawnCopy(const std::filesystem::path& exe, std::span<const std::string> args,
                               const std::vector<std::string>& env);
/// Asks each live pid to quit (SIGTERM), reaps them, and SIGKILLs those still running after `grace`.
REX_API void StopProcesses(const std::vector<long>& pids, std::chrono::milliseconds grace);
/// Reaps any of `pids` that exited, without waiting; returns those that did.
REX_API std::vector<long> ReapExited(const std::vector<long>& pids);

// ---- Supervision ---------------------------------------------------------------------------------------------------

struct SupervisorOptions {
  EnvLookup getenv_fn;                             ///< default std::getenv
  std::function<void()> request_quit;              ///< asks the app to shut down cleanly
  std::function<bool(long parent)> parent_alive;   ///< default: getppid() == parent
  std::function<void()> force_exit;                ///< default std::_Exit(0)
  std::chrono::milliseconds poll{200};
  std::chrono::milliseconds force_exit_after{15000};  ///< a sibling that cannot shut down in this time is ended
};
/// Copy 0: reaps siblings that ended and turns a sibling's Return to Solo into a request plus request_quit.
/// A sibling: calls request_quit when copy 0 is gone, then force_exit if it is still running after force_exit_after.
/// Does nothing for a solo or external run. Returns whether a watch started.
REX_API bool StartSupervisor(SupervisorOptions options);
REX_API void StopSupervisor();

/// Called once the app has shut down (rex::app::detail::FinishHandover). Copy 0 stops its siblings; then a pending
/// request replaces this process: N copies, or solo. Returns only when there was nothing to do or it failed.
REX_API void Finish(char** argv);

}  // namespace rex::split_screen
