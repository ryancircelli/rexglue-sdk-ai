// SPDX-License-Identifier: 0BSD
// Copies of one game sharing the machine's pads (REX_INSTANCE): each copy uses the pads the shared claim file gives it.

#include "rex_test.h"

#include "input_harness.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include <rex/hid/pad.h>

using namespace rex::test_input;

namespace {

const std::filesystem::path kFile = std::filesystem::temp_directory_path() / "rex-pad-claims-unit-test.txt";

struct Copy {
  Copy(int copy, int count) {
    setenv("REX_INSTANCE", std::to_string(copy).c_str(), 1);
    setenv("REX_INSTANCE_COUNT", std::to_string(count).c_str(), 1);
    setenv("REX_PAD_CLAIMS_FILE", kFile.c_str(), 1);
  }
  ~Copy() {
    unsetenv("REX_INSTANCE");
    unsetenv("REX_INSTANCE_COUNT");
    unsetenv("REX_PAD_CLAIMS_FILE");
  }
};

rex::hid::PadDevice Pad(u64 id, const char* serial, const char* path = "") {
  auto device = MakePad(id, -1);
  device.identity.vendor = 0x045e;
  device.identity.product = 0x028e;
  device.identity.serial = serial;
  device.identity.path = path;
  return device;
}

void Show(std::vector<rex::hid::PadDevice> devices) {
  g_fake[0].devices = std::move(devices);
  g_fake[0].states.clear();
  for (const auto& device : g_fake[0].devices)
    g_fake[0].states[device.id.value] = Buttons(static_cast<u16>(device.id.value));
  g_fake[0].revision++;
}

// The pad ids (as buttons) this copy reads, OR-ed over its users.
u16 Used(rex::hid::IInputSystem& input) {
  u16 buttons = 0;
  for (u32 user = 0; user < 4; ++user)
    if (auto state = input.GetState(user)) buttons |= state->state.buttons;
  return buttons;
}

std::string FileText() {
  std::ifstream in(kFile);
  std::stringstream text;
  text << in.rdbuf();
  return text.str();
}

// Runs one copy against the current claim file with `pads` connected; returns the pad ids it uses.
u16 RunCopy(int copy, int count, std::vector<rex::hid::PadDevice> pads) {
  Copy env(copy, count);
  u16 used = 0;
  Run("fake_a", [&](rex::hid::IInputSystem& input) {
    Show(pads);
    used = Used(input);
  });
  return used;
}

}  // namespace

REX_TEST_CASE("pad claims: two copies one pad each, the rest unused", "[hid][pad_claims]") {
  std::filesystem::remove(kFile);
  const std::vector pads{Pad(1, "A"), Pad(2, "B"), Pad(4, "C")};
  CHECK(RunCopy(0, 2, pads) == 1);
  CHECK(RunCopy(1, 2, pads) == 2);
  CHECK(RunCopy(0, 2, pads) == 1);  // a restart keeps its pad
  CHECK(FileText() == "0\ts:045e:028e:A\n1\ts:045e:028e:B\n");
  std::filesystem::remove(kFile);
}

REX_TEST_CASE("pad claims: a pad that comes back goes to its copy", "[hid][pad_claims]") {
  std::filesystem::remove(kFile);
  CHECK(RunCopy(0, 2, {Pad(1, "A"), Pad(2, "B")}) == 1);
  CHECK(RunCopy(1, 2, {Pad(1, "A"), Pad(2, "B")}) == 2);
  // A leaves: a new pad C stands in for it on copy 0 (copy 0 holds none now).
  CHECK(RunCopy(0, 2, {Pad(2, "B"), Pad(8, "C")}) == 8);
  CHECK(RunCopy(1, 2, {Pad(2, "B"), Pad(8, "C")}) == 2);
  // A comes back under a new id: copy 0 uses A again (its older claim), C idles; copy 1 never gets A.
  CHECK(RunCopy(0, 2, {Pad(16, "A"), Pad(2, "B"), Pad(8, "C")}) == 16);
  CHECK(RunCopy(1, 2, {Pad(16, "A"), Pad(2, "B"), Pad(8, "C")}) == 2);
  std::filesystem::remove(kFile);
}

REX_TEST_CASE("pad claims: a receiver pad with no serial returns to its copy", "[hid][pad_claims]") {
  std::filesystem::remove(kFile);
  const std::vector pads{Pad(1, "", "rx/0"), Pad(2, "", "rx/1")};
  CHECK(RunCopy(0, 2, pads) == 1);
  CHECK(RunCopy(1, 2, pads) == 2);
  // Copy 1's pad re-pairs onto another receiver slot (new path): copy 1 gets it, though copy 0 sees it first.
  const std::vector moved{Pad(1, "", "rx/0"), Pad(4, "", "rx/3")};
  CHECK(RunCopy(0, 2, moved) == 1);
  CHECK(RunCopy(1, 2, moved) == 4);
  // Same receiver slot after a reconnect: same path, same copy.
  CHECK(RunCopy(1, 2, {Pad(1, "", "rx/0"), Pad(8, "", "rx/3")}) == 8);
  std::filesystem::remove(kFile);
}

REX_TEST_CASE("pad claims: pads are dealt out in turn up to the limit", "[hid][pad_claims]") {
  std::filesystem::remove(kFile);
  {
    std::ofstream seed(kFile);  // copies 0 and 1 already hold two pads each of a split-screen game
    seed << "0\ts:045e:028e:A\n1\ts:045e:028e:B\n0\ts:045e:028e:C\n1\ts:045e:028e:D\n";
  }
  const std::vector pads{Pad(1, "A"), Pad(2, "B"), Pad(4, "C"), Pad(8, "D")};
  CHECK(RunCopy(0, 2, pads) == 1);  // default limit 1: only its first claim
  CHECK(RunCopy(1, 3, pads) == 2);
  CHECK(RunCopy(2, 3, pads) == 0);  // a third copy gets nothing while every pad is claimed
  CHECK(RunCopy(2, 3, {Pad(1, "A"), Pad(2, "B"), Pad(16, "E")}) == 16);  // a new pad goes to the copy with fewest
  std::filesystem::remove(kFile);
}

REX_TEST_CASE("pad claims: off without REX_INSTANCE", "[hid][pad_claims]") {
  std::filesystem::remove(kFile);
  Run("fake_a", [](rex::hid::IInputSystem& input) {
    Show({Pad(1, "A"), Pad(2, "B")});
    CHECK(Used(input) == 3);
  });
  CHECK_FALSE(std::filesystem::exists(kFile));
}

REX_TEST_CASE("pad claims: a copy's own script pad is never claimed by another copy", "[hid][pad_claims]") {
  std::filesystem::remove(kFile);
  // Every copy's script pad has the same identity; each copy keeps its own (test runs drive copies with them).
  auto script = [] {
    auto pad = Pad(1, "script-pad-1");
    pad.identity.local = true;
    return std::vector<rex::hid::PadDevice>{pad};
  };
  CHECK(RunCopy(0, 2, script()) == 1);
  CHECK(RunCopy(1, 2, script()) == 1);
  CHECK(FileText().find("script-pad") == std::string::npos);
  std::filesystem::remove(kFile);
}
