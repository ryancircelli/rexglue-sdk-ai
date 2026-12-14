// SPDX-License-Identifier: 0BSD
/**
 * @file        split_screen.cpp
 * @brief       In-app split screen: requests, ports, copy environments, spawning, supervision (rex/split_screen.h).
 */

#include <rex/split_screen.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <format>
#include <fstream>
#include <mutex>
#include <set>
#include <thread>

#include <rex/logging/log_category.h>
#include <rex/platform.h>
#include <rex/platform/file.h>

#if !defined(_WIN32) && !REX_PLATFORM_IOS
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#if defined(__APPLE__) && !REX_PLATFORM_IOS
#include <crt_externs.h>
#endif

namespace rex::split_screen {

namespace {

// System Link layout (xam/system_link.h): copy i's fixed System Link ports (3074, 14001, 7777) occupy slots
// 0..kLinkPortSlots-1 at offset + 16 i, and its block for guest ports below 1024 starts at offset + 256 + 16 i.
// A unit test checks these against system_link::HostPortAt.
constexpr uint32_t kPortsPerCopy = 16;
constexpr uint32_t kLinkPortSlots = 3;
constexpr uint32_t kSystemLinkCopies = 16;
constexpr uint32_t kPrivilegedBlockStart = kPortsPerCopy * kSystemLinkCopies;

// Variables a copy's environment gets from this feature; a solo run has none of them.
constexpr std::string_view kCopyVariables[] = {
    "REX_INSTANCE", "REX_INSTANCE_COUNT", "BO2_INSTANCE", "BO2_INSTANCE_COUNT", "REX_NET_SYSTEM_PORT_OFFSET",
    "REX_PAD_CLAIMS_FILE", kEnvRequest, kEnvSession, kEnvParent, kEnvSiblings,
};

std::mutex g_request_mutex;
std::optional<Request> g_request;

const char* SystemGetenv(const char* name) {
  return std::getenv(name);
}

int ParseWhole(const char* text, int low, int high) {
  return ParseInstanceNumber(text, low, high);
}

std::string_view VariableName(std::string_view entry) {
  return entry.substr(0, entry.find('='));
}

void RemoveVariables(std::vector<std::string>& env, std::span<const std::string_view> names) {
  std::erase_if(env, [&](const std::string& entry) {
    return std::find(names.begin(), names.end(), VariableName(entry)) != names.end();
  });
}

void SetVariable(std::vector<std::string>& env, std::string_view name, std::string_view value) {
  const std::string_view one[] = {name};
  RemoveVariables(env, one);
  env.push_back(std::format("{}={}", name, value));
}

}  // namespace

Audio ParseAudio(std::string_view value) {
  return value == "all" ? Audio::kAllCopies : Audio::kFirstCopyOnly;
}

std::string_view AudioValue(Audio audio) {
  return audio == Audio::kAllCopies ? "all" : "first";
}

Role RoleFromEnvironment(const EnvLookup& getenv_fn) {
  const EnvLookup& get = getenv_fn ? getenv_fn : EnvLookup(SystemGetenv);
  const char* instance = get("REX_INSTANCE");
  if (!instance) instance = get("BO2_INSTANCE");
  const int index = ParseWhole(instance, 0, kMaxInstanceIndex);
  if (index < 0) return Role::kSolo;
  const char* session = get(kEnvSession);
  if (!session || !*session) return Role::kExternal;
  if (index == 0) return Role::kCoordinator;
  const char* parent = get(kEnvParent);
  return parent && std::strtol(parent, nullptr, 10) > 1 ? Role::kSibling : Role::kExternal;
}

Role CurrentRole() {
  return RoleFromEnvironment(SystemGetenv);
}

std::string_view RoleName(Role role) {
  switch (role) {
    case Role::kSolo: return "solo";
    case Role::kCoordinator: return "coordinator";
    case Role::kSibling: return "sibling";
    case Role::kExternal: return "external";
  }
  return "solo";
}

std::optional<int> StartupRequest(const EnvLookup& getenv_fn) {
  const EnvLookup& get = getenv_fn ? getenv_fn : EnvLookup(SystemGetenv);
  if (RoleFromEnvironment(get) != Role::kSolo) return std::nullopt;
  const int copies = ParseWhole(get(kEnvRequest), kMinCopies, kMaxCopies);
  return copies < 0 ? std::nullopt : std::optional<int>(copies);
}

std::vector<uint16_t> PortsFor(uint32_t offset, int copies) {
  if (copies < 1 || copies > int(kSystemLinkCopies)) return {};
  const uint32_t highest_probe = *std::max_element(std::begin(kHarnessProbePorts), std::end(kHarnessProbePorts));
  if (offset < 1024 || offset + std::max(2 * kPrivilegedBlockStart, highest_probe + 1) > 65536) return {};
  std::set<uint16_t> ports;
  for (uint32_t copy = 0; copy < uint32_t(copies); ++copy) {
    for (uint32_t slot = 0; slot < kLinkPortSlots; ++slot) {
      ports.insert(uint16_t(offset + kPortsPerCopy * copy + slot));
    }
    for (uint32_t slot = 0; slot < kPortsPerCopy; ++slot) {
      ports.insert(uint16_t(offset + kPrivilegedBlockStart + kPortsPerCopy * copy + slot));
    }
  }
  for (uint16_t probe : kHarnessProbePorts) ports.insert(uint16_t(offset + probe));
  return {ports.begin(), ports.end()};
}

std::optional<uint32_t> PickPortOffset(int copies, const PortProbe& is_free, uint32_t first, uint32_t step,
                                       int tries) {
  if (!is_free || step == 0) return std::nullopt;
  for (int attempt = 0; attempt < tries; ++attempt) {
    const uint64_t offset = uint64_t(first) + uint64_t(step) * uint64_t(attempt);
    if (offset > 65535) break;
    const std::vector<uint16_t> ports = PortsFor(uint32_t(offset), copies);
    if (ports.empty()) continue;
    if (std::all_of(ports.begin(), ports.end(), [&](uint16_t port) { return is_free(port); })) {
      return uint32_t(offset);
    }
  }
  return std::nullopt;
}

bool UdpPortFree(uint16_t port) {
#if defined(_WIN32) || REX_PLATFORM_IOS
  (void)port;
  return false;
#else
  const int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return false;
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_ANY);
  const bool bound = bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
  close(fd);
  return bound;
#endif
}

std::vector<std::string> CopyEnvironment(std::vector<std::string> base, const CopySpec& spec) {
  base = SoloEnvironment(std::move(base));
  SetVariable(base, "REX_INSTANCE", std::to_string(spec.index));
  SetVariable(base, "REX_INSTANCE_COUNT", std::to_string(spec.count));
  SetVariable(base, "REX_NET_SYSTEM_PORT_OFFSET", std::to_string(spec.port_offset));
  SetVariable(base, kEnvSession, spec.session.string());
  SetVariable(base, "REX_PAD_CLAIMS_FILE", (spec.session / kPadClaimsFile).string());
  if (spec.index == 0) {
    if (!spec.siblings.empty()) SetVariable(base, kEnvSiblings, FormatPids(spec.siblings));
  } else {
    SetVariable(base, kEnvParent, std::to_string(spec.parent_pid));
    if (spec.audio == Audio::kFirstCopyOnly) SetVariable(base, "REX_APU_MUTE", "true");
  }
  return base;
}

std::vector<std::string> SoloEnvironment(std::vector<std::string> base) {
  RemoveVariables(base, kCopyVariables);
  return base;
}

std::vector<std::string> ProcessEnvironment() {
  std::vector<std::string> out;
#if REX_PLATFORM_IOS
  return out;
#else
#if defined(__APPLE__)
  char** env = *_NSGetEnviron();
#elif defined(_WIN32)
  char** env = _environ;
#else
  extern char** environ;
  char** env = environ;
#endif
  for (char** entry = env; entry && *entry; ++entry) out.emplace_back(*entry);
  return out;
#endif
}

std::optional<std::string> FindVariable(const std::vector<std::string>& env, std::string_view name) {
  for (const std::string& entry : env) {
    if (VariableName(entry) == name && entry.size() > name.size()) return entry.substr(name.size() + 1);
  }
  return std::nullopt;
}

std::vector<long> ParsePids(std::string_view text) {
  std::vector<long> pids;
  while (!text.empty()) {
    const size_t comma = text.find(',');
    const std::string item(text.substr(0, comma));
    char* end = nullptr;
    const long pid = std::strtol(item.c_str(), &end, 10);
    if (!item.empty() && end && !*end && pid > 1) pids.push_back(pid);
    if (comma == std::string_view::npos) break;
    text.remove_prefix(comma + 1);
  }
  return pids;
}

std::string FormatPids(const std::vector<long>& pids) {
  std::string out;
  for (long pid : pids) out += (out.empty() ? "" : ",") + std::to_string(pid);
  return out;
}

void SetRequest(Request request) {
  std::lock_guard lock(g_request_mutex);
  g_request = request;
}

std::optional<Request> TakeRequest() {
  std::lock_guard lock(g_request_mutex);
  auto out = g_request;
  g_request.reset();
  return out;
}

std::optional<Request> PeekRequest() {
  std::lock_guard lock(g_request_mutex);
  return g_request;
}

bool Supported() {
#if defined(_WIN32) || REX_PLATFORM_IOS
  return false;
#else
  return true;
#endif
}

Result<void> AskCoordinatorForSolo(const std::filesystem::path& session) {
  std::error_code ec;
  if (session.empty() || !std::filesystem::is_directory(session, ec)) {
    return Err<void>(ErrorCategory::kIO, std::format("split screen session {} is gone", session.string()));
  }
  std::ofstream(session / kReturnToSoloFile) << "solo\n";
  if (!std::filesystem::exists(session / kReturnToSoloFile, ec)) {
    return Err<void>(ErrorCategory::kIO, std::format("cannot write {}", (session / kReturnToSoloFile).string()));
  }
  return Ok();
}

// ---- Processes -------------------------------------------------------------------------------------------------------

namespace {

#if !defined(_WIN32) && !REX_PLATFORM_IOS
struct CStrings {
  explicit CStrings(const std::vector<std::string>& items) : storage(items) {
    for (std::string& item : storage) pointers.push_back(item.data());
    pointers.push_back(nullptr);
  }
  std::vector<std::string> storage;
  std::vector<char*> pointers;
};

std::vector<std::string> Argv(const std::filesystem::path& exe, std::span<const std::string> args) {
  std::vector<std::string> argv{exe.string()};
  argv.insert(argv.end(), args.begin(), args.end());
  return argv;
}

// The new image gets a clean signal state: nothing blocked, the ending signals back to their defaults.
void ResetSignals(posix_spawnattr_t& attr, short& flags) {
  sigset_t none, defaults;
  sigemptyset(&none);
  sigemptyset(&defaults);
  for (int sig : {SIGINT, SIGTERM, SIGHUP, SIGPIPE, SIGCHLD, SIGALRM, SIGXCPU, SIGXFSZ}) sigaddset(&defaults, sig);
  posix_spawnattr_setsigmask(&attr, &none);
  posix_spawnattr_setsigdefault(&attr, &defaults);
  flags |= POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
}

void MarkDescriptorsCloseOnExec() {
  const long max_fd = std::min<long>(sysconf(_SC_OPEN_MAX), 65536);
  for (long fd = 3; fd < max_fd; ++fd) {
    const int flags = fcntl(int(fd), F_GETFD);
    if (flags >= 0) fcntl(int(fd), F_SETFD, flags | FD_CLOEXEC);
  }
}

// Replaces this process (same pid) with `exe`. Returns only on failure.
void ExecImage(const std::filesystem::path& exe, std::span<const std::string> args,
               const std::vector<std::string>& env) {
  CStrings argv(Argv(exe, args)), envp(env);
  REXLOG_WARN("split screen: restarting as {} (REX_INSTANCE={}, REX_INSTANCE_COUNT={})", exe.string(),
              FindVariable(env, "REX_INSTANCE").value_or("unset"),
              FindVariable(env, "REX_INSTANCE_COUNT").value_or("unset"));  // warn: flushes the sinks
#if defined(__APPLE__)
  posix_spawnattr_t attr;
  posix_spawn_file_actions_t actions;
  if (posix_spawnattr_init(&attr) == 0 && posix_spawn_file_actions_init(&actions) == 0) {
    short flags = POSIX_SPAWN_SETEXEC | POSIX_SPAWN_CLOEXEC_DEFAULT;
    ResetSignals(attr, flags);
    posix_spawnattr_setflags(&attr, flags);
    for (int fd : {0, 1, 2}) {
      if (fcntl(fd, F_GETFD) >= 0) posix_spawn_file_actions_addinherit_np(&actions, fd);
    }
    pid_t ignored = 0;
    const int err = posix_spawn(&ignored, argv.storage[0].c_str(), &actions, &attr, argv.pointers.data(),
                                envp.pointers.data());
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    REXLOG_ERROR("split screen: cannot restart as {}: {}", exe.string(), std::strerror(err));
    return;
  }
#endif
  MarkDescriptorsCloseOnExec();
  execve(argv.storage[0].c_str(), argv.pointers.data(), envp.pointers.data());
  REXLOG_ERROR("split screen: cannot restart as {}: {}", exe.string(), std::strerror(errno));
}
#endif

}  // namespace

Result<long> SpawnCopy(const std::filesystem::path& exe, std::span<const std::string> args,
                       const std::vector<std::string>& env) {
#if defined(_WIN32) || REX_PLATFORM_IOS
  (void)args;
  (void)env;
  return Err<long>(ErrorCategory::kPlatform, std::format("cannot start {}: not supported here", exe.string()));
#else
  CStrings argv(Argv(exe, args)), envp(env);
  posix_spawnattr_t attr;
  posix_spawn_file_actions_t actions;
  posix_spawnattr_init(&attr);
  posix_spawn_file_actions_init(&actions);
  short flags = 0;
  ResetSignals(attr, flags);
#if defined(__APPLE__)
  flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
  for (int fd : {0, 1, 2}) {
    if (fcntl(fd, F_GETFD) >= 0) posix_spawn_file_actions_addinherit_np(&actions, fd);
  }
#else
  MarkDescriptorsCloseOnExec();
#endif
  posix_spawnattr_setflags(&attr, flags);
  pid_t pid = 0;
  const int err =
      posix_spawn(&pid, argv.storage[0].c_str(), &actions, &attr, argv.pointers.data(), envp.pointers.data());
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attr);
  if (err != 0) {
    return Err<long>(ErrorCategory::kPlatform, std::format("cannot start {}: {}", exe.string(), std::strerror(err)));
  }
  return long(pid);
#endif
}

std::vector<long> ReapExited(const std::vector<long>& pids) {
  std::vector<long> gone;
#if !defined(_WIN32) && !REX_PLATFORM_IOS
  for (long pid : pids) {
    int status = 0;
    const pid_t got = waitpid(pid_t(pid), &status, WNOHANG);
    if (got == pid_t(pid) || (got < 0 && errno == ECHILD)) gone.push_back(pid);
  }
#else
  (void)pids;
#endif
  return gone;
}

void StopProcesses(const std::vector<long>& pids, std::chrono::milliseconds grace) {
#if !defined(_WIN32) && !REX_PLATFORM_IOS
  std::vector<long> live = pids;
  std::erase_if(live, [](long pid) { return pid <= 1; });
  // Only our own children: a pid that is not one (already reaped elsewhere) may belong to someone else by now.
  const std::vector<long> already = ReapExited(live);
  std::erase_if(live, [&](long pid) { return std::find(already.begin(), already.end(), pid) != already.end(); });
  for (long pid : live) kill(pid_t(pid), SIGTERM);
  const auto deadline = std::chrono::steady_clock::now() + grace;
  while (!live.empty() && std::chrono::steady_clock::now() < deadline) {
    const std::vector<long> gone = ReapExited(live);
    std::erase_if(live, [&](long pid) { return std::find(gone.begin(), gone.end(), pid) != gone.end(); });
    if (!live.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  for (long pid : live) {
    REXLOG_WARN("split screen: copy pid {} did not quit in {} ms; killing it", pid, grace.count());
    kill(pid_t(pid), SIGKILL);
    int status = 0;
    while (waitpid(pid_t(pid), &status, 0) < 0 && errno == EINTR) {}
  }
#else
  (void)pids;
  (void)grace;
#endif
}

// ---- Supervision -----------------------------------------------------------------------------------------------------

namespace {

struct Supervisor {
  std::mutex mutex;
  std::condition_variable wake;
  bool stop = false;
  std::thread thread;
  bool coordinator_ready = false;   // live_siblings holds copy 0's own list
  std::vector<long> live_siblings;  // copy 0: siblings not yet seen ending
  ~Supervisor() { StopSupervisor(); }
};

Supervisor& TheSupervisor() {
  static Supervisor supervisor;
  return supervisor;
}

// Waits one poll; false once StopSupervisor asked the thread to end.
bool Sleep(Supervisor& state, std::chrono::milliseconds poll) {
  std::unique_lock<std::mutex> guard(state.mutex);
  return !state.wake.wait_for(guard, poll, [&] { return state.stop; });
}

void WatchSiblings(Supervisor& s, SupervisorOptions options, std::filesystem::path session) {
  bool asked = false;
  do {
    std::vector<long> live;
    {
      std::lock_guard lock(s.mutex);
      live = s.live_siblings;
    }
    if (const std::vector<long> gone = ReapExited(live); !gone.empty()) {
      std::lock_guard lock(s.mutex);
      for (long pid : gone) {
        REXLOG_INFO("split screen: copy pid {} ended", pid);
        std::erase(s.live_siblings, pid);
      }
    }
    std::error_code ec;
    if (!asked && std::filesystem::exists(session / kReturnToSoloFile, ec)) {
      std::filesystem::remove(session / kReturnToSoloFile, ec);
      REXLOG_INFO("split screen: a copy asked to return to solo");
      SetRequest({1, Audio::kFirstCopyOnly});
      asked = true;
      if (options.request_quit) options.request_quit();
    }
  } while (Sleep(s, options.poll));
}

void WatchParent(Supervisor& s, SupervisorOptions options, long parent) {
  std::optional<std::chrono::steady_clock::time_point> asked;
  do {
    if (!asked && !options.parent_alive(parent)) {
      REXLOG_WARN("split screen: copy 0 (pid {}) is gone; this copy quits too", parent);
      asked = std::chrono::steady_clock::now();
      if (options.request_quit) options.request_quit();
    }
    if (asked && std::chrono::steady_clock::now() - *asked >= options.force_exit_after) {
      REXLOG_ERROR("split screen: still running {} ms after copy 0 ended; ending now", options.force_exit_after.count());
      options.force_exit();
      return;
    }
  } while (Sleep(s, options.poll));
}

}  // namespace

bool StartSupervisor(SupervisorOptions options) {
  if (!Supported()) return false;
  if (!options.getenv_fn) options.getenv_fn = SystemGetenv;
  if (!options.force_exit) options.force_exit = [] { std::_Exit(0); };
  if (!options.parent_alive) {
#if !defined(_WIN32) && !REX_PLATFORM_IOS
    options.parent_alive = [](long parent) { return long(getppid()) == parent; };
#else
    options.parent_alive = [](long) { return true; };
#endif
  }
  if (options.poll.count() <= 0) options.poll = std::chrono::milliseconds(200);
  StopSupervisor();
  Supervisor& s = TheSupervisor();
  const Role role = RoleFromEnvironment(options.getenv_fn);
  const char* session = options.getenv_fn(kEnvSession);
  std::lock_guard lock(s.mutex);
  s.stop = false;
  if (role == Role::kCoordinator) {
    const char* siblings = options.getenv_fn(kEnvSiblings);
    s.live_siblings = ParsePids(siblings ? siblings : "");
    s.coordinator_ready = true;
    REXLOG_INFO("split screen: copy 0 watching copies {}", FormatPids(s.live_siblings));
    s.thread = std::thread(WatchSiblings, std::ref(s), std::move(options), std::filesystem::path(session));
    return true;
  }
  if (role == Role::kSibling) {
    const long parent = std::strtol(options.getenv_fn(kEnvParent), nullptr, 10);
    REXLOG_INFO("split screen: watching copy 0 (pid {})", parent);
    s.thread = std::thread(WatchParent, std::ref(s), std::move(options), parent);
    return true;
  }
  return false;
}

void StopSupervisor() {
  Supervisor& s = TheSupervisor();
  std::thread thread;
  {
    std::lock_guard lock(s.mutex);
    s.stop = true;
    thread.swap(s.thread);
  }
  s.wake.notify_all();
  if (thread.joinable()) {
    if (thread.get_id() == std::this_thread::get_id()) {
      thread.detach();
    } else {
      thread.join();
    }
  }
}

namespace {

std::vector<long> CoordinatorSiblings() {
  Supervisor& s = TheSupervisor();
  std::lock_guard lock(s.mutex);
  if (s.coordinator_ready) return s.live_siblings;
  const char* siblings = std::getenv(kEnvSiblings);
  return ParsePids(siblings ? siblings : "");
}

void ForgetSiblings() {
  Supervisor& s = TheSupervisor();
  std::lock_guard lock(s.mutex);
  s.live_siblings.clear();
  s.coordinator_ready = false;
}

#if !defined(_WIN32) && !REX_PLATFORM_IOS
// Starts copies 1..N-1, then becomes copy 0. Falls back to a solo run when the copies cannot start.
void LaunchCopies(const Request& request, const std::filesystem::path& exe, std::span<const std::string> args) {
  const std::vector<std::string> env = ProcessEnvironment();
  const auto offset = PickPortOffset(request.copies, UdpPortFree);
  if (!offset) {
    REXLOG_ERROR("split screen: no free System Link ports for {} copies; starting solo again", request.copies);
    ExecImage(exe, args, SoloEnvironment(env));
    return;
  }
  std::error_code ec;
  const std::filesystem::path session =
      std::filesystem::temp_directory_path(ec) / std::format("rex-split-screen-{}", long(getpid()));
  std::filesystem::remove_all(session, ec);
  std::filesystem::create_directories(session, ec);
  if (ec) {
    REXLOG_ERROR("split screen: cannot create {}: {}; starting solo again", session.string(), ec.message());
    ExecImage(exe, args, SoloEnvironment(env));
    return;
  }
  CopySpec spec{.index = 0, .count = request.copies, .port_offset = *offset, .audio = request.audio,
                .session = session, .parent_pid = long(getpid()), .siblings = {}};
  for (int index = 1; index < request.copies; ++index) {
    spec.index = index;
    auto pid = SpawnCopy(exe, args, CopyEnvironment(env, spec));
    if (!pid) {
      REXLOG_ERROR("split screen: copy {}: {}; starting solo again", index, pid.error().GetDescription());
      StopProcesses(spec.siblings, std::chrono::seconds(10));
      std::filesystem::remove_all(session, ec);
      ExecImage(exe, args, SoloEnvironment(env));
      return;
    }
    REXLOG_INFO("split screen: started copy {} of {} (pid {})", index, request.copies, *pid);
    spec.siblings.push_back(*pid);
  }
  spec.index = 0;
  REXLOG_INFO("split screen: {} copies, System Link port offset {}, audio {}", request.copies, *offset,
              AudioValue(request.audio));
  ExecImage(exe, args, CopyEnvironment(env, spec));
  // Still here: copy 0 could not start, so neither may its siblings run on.
  StopProcesses(spec.siblings, std::chrono::seconds(10));
  std::filesystem::remove_all(session, ec);
}
#endif

}  // namespace

void Finish(char** argv) {
  StopSupervisor();
  const Role role = CurrentRole();
  const std::optional<Request> request = TakeRequest();
  if (role == Role::kCoordinator) {
    const std::vector<long> siblings = CoordinatorSiblings();
    if (!siblings.empty()) REXLOG_INFO("split screen: stopping copies {}", FormatPids(siblings));
    StopProcesses(siblings, std::chrono::seconds(10));
    ForgetSiblings();
    if (const char* session = std::getenv(kEnvSession); session && *session) {
      std::error_code ec;
      std::filesystem::remove_all(session, ec);
    }
  }
  if (!request || (role != Role::kSolo && role != Role::kCoordinator)) return;
#if !defined(_WIN32) && !REX_PLATFORM_IOS
  const std::filesystem::path exe = rex::platform::GetExecutablePath();
  std::vector<std::string> args;
  for (char** a = argv && *argv ? argv + 1 : argv; a && *a; ++a) args.emplace_back(*a);
  if (request->copies < kMinCopies) {
    ExecImage(exe, args, SoloEnvironment(ProcessEnvironment()));
    return;
  }
  if (role != Role::kSolo) return;  // a group starts only from a solo run
  LaunchCopies(*request, exe, args);
#else
  (void)argv;
#endif
}

}  // namespace rex::split_screen
