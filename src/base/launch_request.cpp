// SPDX-License-Identifier: 0BSD
/**
 * @file        launch_request.cpp
 * @brief       A title's request for another executable of its package (rex/launch_request.h).
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/launch_request.h>

#include <rex/logging/log_category.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <string_view>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace rex {
namespace {
std::mutex g_mutex;
std::optional<LaunchRequest> g_request;
std::optional<LaunchRequest> g_staged_incoming;  // in-process handoff for platforms without execv
std::optional<LaunchRequest> g_incoming;         // what TakeIncomingLaunch read
std::atomic<bool> g_relaunch_queued{false};
constexpr char kEnvName[] = "REX_HANDOVER_FILE";
constexpr char kMagic[8] = {'R', 'X', 'H', 'O', 'V', 'R', '0', '2'};
}  // namespace

void RequestLaunch(LaunchRequest request) {
  std::lock_guard lock(g_mutex);
  g_request = std::move(request);
}

void QueueRelaunch() { g_relaunch_queued.store(true, std::memory_order_release); }

bool ConsumeRelaunch() { return g_relaunch_queued.exchange(false, std::memory_order_acq_rel); }

std::optional<LaunchRequest> TakeLaunchRequest() {
  std::lock_guard lock(g_mutex);
  auto request = std::move(g_request);
  g_request.reset();
  return request;
}

bool WriteLaunchFile(const std::filesystem::path& path, const LaunchRequest& request) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) return false;
  const u32 header[4] = {request.flags, request.data_present ? 1u : 0u, u32(request.data.size()),
                         u32(request.path.size())};
  out.write(kMagic, sizeof(kMagic));
  out.write(reinterpret_cast<const char*>(header), sizeof(header));
  out.write(reinterpret_cast<const char*>(request.data.data()), std::streamsize(request.data.size()));
  out.write(request.path.data(), std::streamsize(request.path.size()));
  return bool(out);
}

std::optional<LaunchRequest> ReadLaunchFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::nullopt;
  char magic[sizeof(kMagic)];
  u32 header[4];
  in.read(magic, sizeof(magic));
  in.read(reinterpret_cast<char*>(header), sizeof(header));
  if (!in || std::string_view(magic, sizeof(magic)) != std::string_view(kMagic, sizeof(kMagic)) ||
      header[2] > (1u << 20) || header[3] > 4096) {
    return std::nullopt;
  }
  LaunchRequest request;
  request.flags = header[0];
  request.data_present = header[1] != 0;
  request.data.resize(header[2]);
  request.path.resize(header[3]);
  in.read(reinterpret_cast<char*>(request.data.data()), std::streamsize(request.data.size()));
  in.read(request.path.data(), std::streamsize(request.path.size()));
  if (!in) return std::nullopt;
  return request;
}

std::optional<LaunchRequest> TakeIncomingLaunch() {
  const char* env = std::getenv(kEnvName);
  if (env && *env) {
    const std::filesystem::path path(env);
#if !defined(_WIN32)
    unsetenv(kEnvName);
#endif
    auto request = ReadLaunchFile(path);
    std::error_code ec;
    std::filesystem::remove(path, ec);
    if (!request) REXLOG_WARN("Handover file {} is unreadable; starting without launch data", path.string());
    std::lock_guard lock(g_mutex);
    g_incoming = request;
    return request;
  }
  std::lock_guard lock(g_mutex);
  if (g_staged_incoming) {
    auto request = std::move(g_staged_incoming);
    g_staged_incoming.reset();
    g_incoming = request;
    return request;
  }
  g_incoming.reset();
  return std::nullopt;
}

std::optional<LaunchRequest> IncomingLaunch() {
  std::lock_guard lock(g_mutex);
  return g_incoming;
}

void StageIncomingLaunch(LaunchRequest request) {
  std::lock_guard lock(g_mutex);
  g_staged_incoming = std::move(request);
}

void ClearIncomingLaunch() {
  std::lock_guard lock(g_mutex);
  g_staged_incoming.reset();
  g_incoming.reset();
}

void HandOver(const std::filesystem::path& binary, const LaunchRequest& request, char** argv) {
#if defined(_WIN32) || REX_PLATFORM_IOS
  // iOS: TitleApp::OnTitleExit stages the request for the Swift host before this point.
  REXLOG_ERROR("Handover to {} is not supported on this platform; ending the run", binary.string());
  (void)request, (void)argv;
#else
  std::error_code ec;
  if (!std::filesystem::exists(binary, ec)) {
    REXLOG_ERROR("Handover to {}: {} does not exist; ending the run", request.path, binary.string());
    return;
  }
  const auto file = std::filesystem::temp_directory_path(ec) / ("rex-handover-" + std::to_string(getpid()) + ".bin");
  if (!WriteLaunchFile(file, request)) {
    REXLOG_ERROR("Cannot write the handover file {}; ending the run", file.string());
    return;
  }
  setenv(kEnvName, file.c_str(), 1);
  // The old title's sockets and files must not reach the next executable: a UDP socket still bound
  // here made the new title's own bind fail.
  const long max_fd = std::min<long>(sysconf(_SC_OPEN_MAX), 65536);
  for (long fd = 3; fd < max_fd; ++fd) {
    const int flags = fcntl(int(fd), F_GETFD);
    if (flags >= 0) fcntl(int(fd), F_SETFD, flags | FD_CLOEXEC);
  }
  std::string exe = binary.string();
  std::vector<char*> args{exe.data()};
  for (char** a = argv && *argv ? argv + 1 : argv; a && *a; ++a) args.push_back(*a);
  args.push_back(nullptr);
  REXLOG_WARN("Handing over to {} ({})", request.path, exe);  // warn: flushes every sink before execv
  execv(exe.c_str(), args.data());
  REXLOG_ERROR("execv {} failed; ending the run", exe);
  std::filesystem::remove(file, ec);
#endif
}

}  // namespace rex
