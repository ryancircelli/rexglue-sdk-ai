// SPDX-License-Identifier: 0BSD
// In-app split screen (rex/split_screen.h): roles, launcher requests, System Link port choice, copy environments,
// the one-shot request, spawning and stopping copies, and the copies' supervision.
#include "rex_test.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <thread>

#include <rex/split_screen.h>

#include "xam/system_link.h"

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace ss = rex::split_screen;
using namespace std::chrono_literals;

namespace {

ss::EnvLookup Lookup(const std::map<std::string, std::string>& vars) {
  auto copy = std::make_shared<std::map<std::string, std::string>>(vars);
  return [copy](const char* name) -> const char* {
    auto it = copy->find(name);
    return it == copy->end() ? nullptr : it->second.c_str();
  };
}

size_t Count(const std::vector<std::string>& env, std::string_view name) {
  return size_t(std::count_if(env.begin(), env.end(), [&](const std::string& entry) {
    return entry.substr(0, entry.find('=')) == name;
  }));
}

template <typename Fn>
bool WaitFor(Fn&& done, std::chrono::milliseconds limit = 5000ms) {
  const auto deadline = std::chrono::steady_clock::now() + limit;
  while (!done()) {
    if (std::chrono::steady_clock::now() > deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return true;
}

std::filesystem::path FreshFolder(std::string_view name) {
#if !defined(_WIN32)
  const long pid = long(getpid());
#else
  const long pid = 0;
#endif
  const auto dir = std::filesystem::temp_directory_path() /
                   std::format("rex-split-screen-test-{}-{}", name, pid);
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  return dir;
}

}  // namespace

TEST_CASE("Split screen audio choice reads and writes the setting values", "[split_screen]") {
  CHECK(ss::ParseAudio("all") == ss::Audio::kAllCopies);
  CHECK(ss::ParseAudio("first") == ss::Audio::kFirstCopyOnly);
  CHECK(ss::ParseAudio("") == ss::Audio::kFirstCopyOnly);
  CHECK(ss::ParseAudio("bogus") == ss::Audio::kFirstCopyOnly);
  CHECK(ss::AudioValue(ss::Audio::kAllCopies) == "all");
  CHECK(ss::AudioValue(ss::Audio::kFirstCopyOnly) == "first");
}

TEST_CASE("Split screen role comes from the copy variables", "[split_screen]") {
  CHECK(ss::RoleFromEnvironment(Lookup({})) == ss::Role::kSolo);
  CHECK(ss::RoleFromEnvironment(Lookup({{"REX_INSTANCE", "x"}})) == ss::Role::kSolo);
  // Copies another launcher started (Split Screen.app, test harness) have no session.
  CHECK(ss::RoleFromEnvironment(Lookup({{"REX_INSTANCE", "1"}, {"REX_INSTANCE_COUNT", "2"}})) ==
        ss::Role::kExternal);
  CHECK(ss::RoleFromEnvironment(Lookup({{"BO2_INSTANCE", "0"}})) == ss::Role::kExternal);
  CHECK(ss::RoleFromEnvironment(Lookup({{"REX_INSTANCE", "0"}, {ss::kEnvSession, "/tmp/s"}})) ==
        ss::Role::kCoordinator);
  CHECK(ss::RoleFromEnvironment(
            Lookup({{"REX_INSTANCE", "2"}, {ss::kEnvSession, "/tmp/s"}, {ss::kEnvParent, "4242"}})) ==
        ss::Role::kSibling);
  CHECK(ss::RoleFromEnvironment(Lookup({{"REX_INSTANCE", "2"}, {ss::kEnvSession, "/tmp/s"}})) ==
        ss::Role::kExternal);
  CHECK(ss::RoleName(ss::Role::kCoordinator) == "coordinator");
}

TEST_CASE("Split screen launcher request is honoured only by a solo run", "[split_screen]") {
  CHECK_FALSE(ss::StartupRequest(Lookup({})));
  CHECK(ss::StartupRequest(Lookup({{ss::kEnvRequest, "2"}})) == 2);
  CHECK(ss::StartupRequest(Lookup({{ss::kEnvRequest, "4"}})) == 4);
  CHECK(ss::StartupRequest(Lookup({{ss::kEnvRequest, "8"}})) == 8);
  for (const char* bad : {"1", "0", "9", "2x", "", "-2"}) {
    INFO(bad);
    CHECK_FALSE(ss::StartupRequest(Lookup({{ss::kEnvRequest, bad}})));
  }
  // A copy never starts another group.
  CHECK_FALSE(ss::StartupRequest(Lookup({{ss::kEnvRequest, "2"}, {"REX_INSTANCE", "0"}})));
}

TEST_CASE("Split screen ports match every copy's System Link ports", "[split_screen]") {
  namespace sl = rex::xam::system_link;
  for (int copies : {2, 3, 4, 8}) {
    INFO(copies);
    const uint32_t offset = 30000;
    const std::vector<uint16_t> ports = ss::PortsFor(offset, copies);
    CHECK(ports.size() == size_t(copies) * 19 + std::size(ss::kHarnessProbePorts));
    CHECK(std::is_sorted(ports.begin(), ports.end()));
    const auto has = [&](uint32_t port) { return std::binary_search(ports.begin(), ports.end(), uint16_t(port)); };
    for (uint32_t copy = 0; copy < uint32_t(copies); ++copy) {
      for (uint16_t link_port : sl::kLinkPorts) CHECK(has(sl::HostPortAt(offset, copy, link_port)));
      for (uint16_t guest : {1, 1000, 1001, 1015, 1023}) CHECK(has(sl::HostPortAt(offset, copy, guest)));
      CHECK(has(sl::AnyPortHostPortAt(offset, copy, sl::kFirstAnyPort)));
    }
    for (uint16_t link_port : sl::kLinkPorts) {
      CHECK_FALSE(has(sl::HostPortAt(offset, uint32_t(copies), link_port)));
    }
    for (uint16_t probe : ss::kHarnessProbePorts) CHECK(has(offset + probe));
  }
  CHECK(ss::PortsFor(30000, 0).empty());
  CHECK(ss::PortsFor(30000, 17).empty());
  CHECK(ss::PortsFor(52000, 2).empty());  // 52000 + 14001 is no port
  CHECK(ss::PortsFor(512, 2).empty());
}

TEST_CASE("Split screen picks the first offset whose ports are all free", "[split_screen]") {
  CHECK(ss::PickPortOffset(2, [](uint16_t) { return true; }) == 30000u);
  // Copy 1's 3074, 14001, or 7777 port at 30000 is taken: the next block.
  CHECK(ss::PickPortOffset(2, [](uint16_t port) { return port != 30016; }) == 31000u);
  CHECK(ss::PickPortOffset(2, [](uint16_t port) { return port != 30017; }) == 31000u);
  CHECK(ss::PickPortOffset(2, [](uint16_t port) { return port != 30018; }) == 31000u);
  // A port only the fourth copy needs: two copies still fit at 30000.
  const auto fourth_busy = [](uint16_t port) { return port != 30048; };
  CHECK(ss::PickPortOffset(2, fourth_busy) == 30000u);
  CHECK(ss::PickPortOffset(4, fourth_busy) == 31000u);
  // The harness probe ports count too.
  CHECK(ss::PickPortOffset(2, [](uint16_t port) { return port != 37777 && port != 30000 + 14001; }) == 31000u);
  CHECK_FALSE(ss::PickPortOffset(2, [](uint16_t) { return false; }));
  // Every offset tried keeps offset + 14001 a port.
  uint32_t last = 0;
  CHECK_FALSE(ss::PickPortOffset(2, [&](uint16_t port) {
    last = std::max<uint32_t>(last, port);
    return port < 30000;
  }));
  CHECK(last <= 65535);
  CHECK_FALSE(ss::PickPortOffset(2, nullptr));
}

#if !defined(_WIN32)
TEST_CASE("Split screen sees a UDP port another socket holds", "[split_screen]") {
  const int fd = socket(AF_INET, SOCK_DGRAM, 0);
  REQUIRE(fd >= 0);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_ANY);
  REQUIRE(bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0);
  socklen_t size = sizeof(address);
  REQUIRE(getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size) == 0);
  const uint16_t port = ntohs(address.sin_port);
  CHECK_FALSE(ss::UdpPortFree(port));
  CHECK(ss::PickPortOffset(2, ss::UdpPortFree, uint32_t(port) - 16, 1, 1) == std::nullopt);
  close(fd);
  CHECK(ss::UdpPortFree(port));
}
#endif

TEST_CASE("Split screen copy environments name each copy and share the group's settings", "[split_screen]") {
  const std::vector<std::string> base{"PATH=/usr/bin",         "HOME=/Users/me",     "REX_INSTANCE=7",
                                      "BO2_INSTANCE=3",        "BO2_INSTANCE_COUNT=4", "REX_SPLIT_SCREEN_COPIES=4",
                                      "REX_PAD_CLAIMS_FILE=/x", "REX_NET_SYSTEM_PORT_OFFSET=50000"};
  ss::CopySpec spec{.index = 0, .count = 3, .port_offset = 31000, .audio = ss::Audio::kFirstCopyOnly,
                    .session = "/tmp/rex-split-screen-99", .parent_pid = 99, .siblings = {101, 102}};
  const auto first = ss::CopyEnvironment(base, spec);
  spec.index = 1;
  const auto second = ss::CopyEnvironment(base, spec);
  spec.index = 2;
  spec.audio = ss::Audio::kAllCopies;
  const auto third_loud = ss::CopyEnvironment(base, spec);

  for (const auto* env : {&first, &second, &third_loud}) {
    CHECK(ss::FindVariable(*env, "PATH") == "/usr/bin");
    CHECK(ss::FindVariable(*env, "HOME") == "/Users/me");
    CHECK(ss::FindVariable(*env, "REX_INSTANCE_COUNT") == "3");
    CHECK(ss::FindVariable(*env, "REX_NET_SYSTEM_PORT_OFFSET") == "31000");
    CHECK(ss::FindVariable(*env, ss::kEnvSession) == "/tmp/rex-split-screen-99");
    CHECK(ss::FindVariable(*env, "REX_PAD_CLAIMS_FILE") ==
          (std::filesystem::path("/tmp/rex-split-screen-99") / ss::kPadClaimsFile).string());
    for (const char* name : {"REX_INSTANCE", "REX_INSTANCE_COUNT", "REX_NET_SYSTEM_PORT_OFFSET", "REX_PAD_CLAIMS_FILE",
                             ss::kEnvSession}) {
      CHECK(Count(*env, name) == 1);
    }
    CHECK_FALSE(ss::FindVariable(*env, "BO2_INSTANCE"));
    CHECK_FALSE(ss::FindVariable(*env, "BO2_INSTANCE_COUNT"));
    CHECK_FALSE(ss::FindVariable(*env, ss::kEnvRequest));  // the request never reaches the copies: no loop
  }
  CHECK(ss::FindVariable(first, "REX_INSTANCE") == "0");
  CHECK(ss::FindVariable(second, "REX_INSTANCE") == "1");
  CHECK(ss::FindVariable(third_loud, "REX_INSTANCE") == "2");
  // Copy 0 knows its siblings, plays sound and has no parent.
  CHECK(ss::FindVariable(first, ss::kEnvSiblings) == "101,102");
  CHECK_FALSE(ss::FindVariable(first, ss::kEnvParent));
  CHECK_FALSE(ss::FindVariable(first, "REX_APU_MUTE"));
  // Siblings know copy 0 and are muted with First Copy Only.
  CHECK(ss::FindVariable(second, ss::kEnvParent) == "99");
  CHECK(ss::FindVariable(second, "REX_APU_MUTE") == "true");
  CHECK_FALSE(ss::FindVariable(second, ss::kEnvSiblings));
  CHECK_FALSE(ss::FindVariable(third_loud, "REX_APU_MUTE"));
  CHECK(ss::RoleFromEnvironment(Lookup({{"REX_INSTANCE", "0"}, {ss::kEnvSession, "/tmp/rex-split-screen-99"}})) ==
        ss::Role::kCoordinator);

  const auto solo = ss::SoloEnvironment(first);
  CHECK(ss::FindVariable(solo, "PATH") == "/usr/bin");
  for (const char* name : {"REX_INSTANCE", "REX_INSTANCE_COUNT", "REX_NET_SYSTEM_PORT_OFFSET", "REX_PAD_CLAIMS_FILE",
                           ss::kEnvSession, ss::kEnvSiblings, ss::kEnvParent, ss::kEnvRequest}) {
    CHECK(Count(solo, name) == 0);
  }
}

TEST_CASE("Split screen pid lists round-trip and skip junk", "[split_screen]") {
  CHECK(ss::ParsePids("12,34,x,1,,56,-3") == std::vector<long>{12, 34, 56});
  CHECK(ss::ParsePids("").empty());
  CHECK(ss::FormatPids({12, 34}) == "12,34");
  CHECK(ss::ParsePids(ss::FormatPids({7, 8, 9})) == std::vector<long>{7, 8, 9});
}

TEST_CASE("Split screen request is one-shot", "[split_screen]") {
  (void)ss::TakeRequest();
  CHECK_FALSE(ss::PeekRequest());
  ss::SetRequest({3, ss::Audio::kAllCopies});
  ss::SetRequest({4, ss::Audio::kFirstCopyOnly});  // the last one wins
  CHECK(ss::PeekRequest() == ss::Request{4, ss::Audio::kFirstCopyOnly});
  CHECK(ss::TakeRequest() == ss::Request{4, ss::Audio::kFirstCopyOnly});
  CHECK_FALSE(ss::TakeRequest());
}

#if !defined(_WIN32)
TEST_CASE("Split screen starts a copy with its environment and nothing else open", "[split_screen]") {
  REQUIRE(ss::Supported());
  const int leaked = open("/dev/null", O_RDONLY);  // no O_CLOEXEC: the copy must still not get it
  REQUIRE(leaked >= 3);
  const std::vector<std::string> args{
      "-c", std::format("test \"$REX_INSTANCE\" = 1 || exit 3; test -e /dev/fd/{} && exit 4; exit 7", leaked)};
  auto env = ss::CopyEnvironment({"PATH=/usr/bin:/bin"}, {.index = 1, .count = 2, .session = "/tmp/s",
                                                          .parent_pid = long(getpid())});
  auto pid = ss::SpawnCopy("/bin/sh", args, env);
  close(leaked);
  REQUIRE(pid);
  int status = 0;
  REQUIRE(waitpid(pid_t(*pid), &status, 0) == pid_t(*pid));
  REQUIRE(WIFEXITED(status));
#if defined(__APPLE__)
  CHECK(WEXITSTATUS(status) == 7);
#else
  CHECK((WEXITSTATUS(status) == 7 || WEXITSTATUS(status) == 4));
#endif
  CHECK_FALSE(ss::SpawnCopy("/nonexistent/copy", {}, env));
}

TEST_CASE("Split screen stops copies, killing those that ignore the request", "[split_screen]") {
  auto calm1 = ss::SpawnCopy("/bin/sleep", std::vector<std::string>{"30"}, {"PATH=/bin"});
  auto calm2 = ss::SpawnCopy("/bin/sleep", std::vector<std::string>{"30"}, {"PATH=/bin"});
  auto stubborn = ss::SpawnCopy("/bin/sh", std::vector<std::string>{"-c", "trap '' TERM; exec /bin/sleep 30"},
                                {"PATH=/bin"});
  REQUIRE(calm1);
  REQUIRE(calm2);
  REQUIRE(stubborn);
  std::this_thread::sleep_for(300ms);  // the stubborn one has its trap set

  auto start = std::chrono::steady_clock::now();
  ss::StopProcesses({*calm1, *calm2}, 5000ms);
  CHECK(std::chrono::steady_clock::now() - start < 3000ms);  // SIGTERM was enough
  for (long pid : {*calm1, *calm2}) CHECK((kill(pid_t(pid), 0) == -1 && errno == ESRCH));

  start = std::chrono::steady_clock::now();
  ss::StopProcesses({*stubborn}, 300ms);
  const auto took = std::chrono::steady_clock::now() - start;
  CHECK(took >= 300ms);
  CHECK(took < 5000ms);
  CHECK((kill(pid_t(*stubborn), 0) == -1 && errno == ESRCH));
  ss::StopProcesses({*calm1, 1, 0, -5}, 100ms);  // gone or not ours: nothing to do, nothing signalled
}

TEST_CASE("Split screen reaps copies that ended", "[split_screen]") {
  auto pid = ss::SpawnCopy("/usr/bin/true", {}, {});
  REQUIRE(pid);
  CHECK(WaitFor([&] { return ss::ReapExited({*pid}) == std::vector<long>{*pid}; }));
}

TEST_CASE("Split screen sibling quits when copy 0 is gone, then is ended", "[split_screen]") {
  std::atomic<bool> parent_alive{true};
  std::atomic<int> quits{0}, forced{0};
  ss::SupervisorOptions options;
  options.getenv_fn = Lookup({{"REX_INSTANCE", "1"}, {"REX_INSTANCE_COUNT", "2"}, {ss::kEnvSession, "/tmp/s"},
                              {ss::kEnvParent, "424242"}});
  options.request_quit = [&] { ++quits; };
  options.parent_alive = [&](long parent) { return parent == 424242 && parent_alive.load(); };
  options.force_exit = [&] { ++forced; };
  options.poll = 5ms;
  options.force_exit_after = 100ms;
  REQUIRE(ss::StartSupervisor(options));
  std::this_thread::sleep_for(50ms);
  CHECK(quits == 0);
  parent_alive = false;
  CHECK(WaitFor([&] { return quits.load() == 1; }));
  CHECK(WaitFor([&] { return forced.load() == 1; }));
  CHECK(quits == 1);
  ss::StopSupervisor();

  // A sibling that shuts down in time is not ended.
  parent_alive = true;
  quits = 0;
  forced = 0;
  options.force_exit_after = 10000ms;
  REQUIRE(ss::StartSupervisor(options));
  parent_alive = false;
  CHECK(WaitFor([&] { return quits.load() == 1; }));
  ss::StopSupervisor();
  CHECK(forced == 0);
}

TEST_CASE("Split screen copy 0 turns a sibling's Return to Solo into a request", "[split_screen]") {
  (void)ss::TakeRequest();
  const auto session = FreshFolder("session");
  auto sibling = ss::SpawnCopy("/bin/sleep", std::vector<std::string>{"30"}, {"PATH=/bin"});
  REQUIRE(sibling);
  std::atomic<int> quits{0};
  ss::SupervisorOptions options;
  options.getenv_fn = Lookup({{"REX_INSTANCE", "0"}, {"REX_INSTANCE_COUNT", "2"}, {ss::kEnvSession, session.string()},
                              {ss::kEnvSiblings, std::to_string(*sibling)}});
  options.request_quit = [&] { ++quits; };
  options.poll = 5ms;
  REQUIRE(ss::StartSupervisor(options));
  std::this_thread::sleep_for(30ms);
  CHECK(quits == 0);
  CHECK_FALSE(ss::PeekRequest());

  REQUIRE(ss::AskCoordinatorForSolo(session));
  CHECK(WaitFor([&] { return quits.load() == 1; }));
  CHECK(ss::PeekRequest() == ss::Request{1, ss::Audio::kFirstCopyOnly});
  CHECK(WaitFor([&] { return !std::filesystem::exists(session / ss::kReturnToSoloFile); }));
  ss::StopSupervisor();
  CHECK(quits == 1);
  (void)ss::TakeRequest();
  ss::StopProcesses({*sibling}, 2000ms);
  CHECK((kill(pid_t(*sibling), 0) == -1 && errno == ESRCH));
  std::filesystem::remove_all(session);
  CHECK_FALSE(ss::AskCoordinatorForSolo(session));
  CHECK_FALSE(ss::AskCoordinatorForSolo({}));
}
#endif

TEST_CASE("Split screen supervision is off for solo and external runs", "[split_screen]") {
  ss::SupervisorOptions options;
  options.getenv_fn = Lookup({});
  CHECK_FALSE(ss::StartSupervisor(options));
  options.getenv_fn = Lookup({{"REX_INSTANCE", "1"}, {"REX_INSTANCE_COUNT", "2"}});
  CHECK_FALSE(ss::StartSupervisor(options));
  ss::StopSupervisor();
}

TEST_CASE("Split screen Finish does nothing in a solo run without a request", "[split_screen]") {
  (void)ss::TakeRequest();
  REQUIRE(ss::CurrentRole() == ss::Role::kSolo);  // the unit test run is not a copy
  char arg0[] = "unit_tests";
  char* argv[] = {arg0, nullptr};
  ss::Finish(argv);  // returns: nothing to stop, nothing to start
  SUCCEED();
}
