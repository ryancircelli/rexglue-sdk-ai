/**
 * @file        tests/unit/xam/atomic_save_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "rex_test.h"

#include <rex/kernel/title_runtime.h>
#include <rex/kernel/types/content.h>
#include <rex/xam/content_manager.h>

#include "kernel/kernel_fixture.h"

using rex::test::Caller;
using rex::test::KernelFixture;

namespace {

constexpr rex::u32 kTitleId = 0x12345678;

rex::kernel::XCONTENT_AGGREGATE_DATA MakeSave(const char* file_name, const char16_t* display_name) {
  rex::kernel::XCONTENT_AGGREGATE_DATA data{};
  data.device_id = 1;
  data.content_type = rex::kernel::XContentType::kSavedGame;
  data.title_id = kTitleId;
  data.SetFileName(file_name);
  data.SetDisplayName(display_name);
  return data;
}

std::filesystem::path FindNamed(const std::filesystem::path& root, std::string_view name) {
  for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
    if (entry.path().filename() == name) return entry.path();
  }
  return {};
}

std::vector<std::filesystem::path> Entries(const std::filesystem::path& root) {
  std::vector<std::filesystem::path> all;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
    all.push_back(entry.path());
  }
  std::ranges::sort(all);
  return all;
}

bool HasTempFile(const std::filesystem::path& root) {
  return std::ranges::any_of(Entries(root), [](const std::filesystem::path& path) {
    return path.filename().string().find(".tmp.") != std::string::npos;
  });
}

std::string ReadAll(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

}  // namespace

REX_TEST_CASE("A rewritten save header replaces the old one and leaves no temporary file",
              "[xam][content][atomic]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const auto first = MakeSave("slot1", u"First");
    const auto second = MakeSave("slot1", u"Second");
    REQUIRE(manager.WriteContentHeaderFile(0, first));
    const auto header = FindNamed(fixture.GetRoot(), "slot1.header");
    REQUIRE_FALSE(header.empty());
    const std::string before = ReadAll(header);

    REQUIRE(manager.WriteContentHeaderFile(0, second));
    CHECK(ReadAll(header) != before);
    const auto read = manager.ReadContentHeaderFile("slot1", 0, kTitleId, first.content_type);
    REQUIRE(read);
    CHECK(read->GetDisplayName() == u"Second");
    CHECK_FALSE(HasTempFile(fixture.GetRoot()));
  });
}

REX_TEST_CASE("A header write that fails to replace keeps the old header and removes its temporary file",
              "[xam][content][atomic]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    const auto save = MakeSave("slot1", u"Slot");
    REQUIRE(manager.WriteContentHeaderFile(0, save));
    const auto header = FindNamed(fixture.GetRoot(), "slot1.header");
    REQUIRE_FALSE(header.empty());

    // A folder in the header's place makes the final rename fail after the temporary file is
    // fully written, which is the same point a kill would interrupt a real replacement.
    const auto saved_aside = header.parent_path() / "slot1.header.keep";
    std::filesystem::rename(header, saved_aside);
    std::filesystem::create_directory(header);
    const std::string before = ReadAll(saved_aside);

    CHECK_FALSE(manager.WriteContentHeaderFile(0, MakeSave("slot1", u"Lost")));
    CHECK(std::filesystem::is_directory(header));
    CHECK_FALSE(HasTempFile(fixture.GetRoot()));
    CHECK(ReadAll(saved_aside) == before);
  });
}

#if !defined(_WIN32)
REX_TEST_CASE("A header write that cannot start leaves the old header whole",
              "[xam][content][atomic]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    REQUIRE(manager.WriteContentHeaderFile(0, MakeSave("slot1", u"Slot")));
    const auto header = FindNamed(fixture.GetRoot(), "slot1.header");
    REQUIRE_FALSE(header.empty());
    const std::string before = ReadAll(header);

    namespace fs = std::filesystem;
    fs::permissions(header.parent_path(), fs::perms::owner_write, fs::perm_options::remove);
    const bool failed = !manager.WriteContentHeaderFile(0, MakeSave("slot1", u"Lost"));
    fs::permissions(header.parent_path(), fs::perms::owner_write, fs::perm_options::add);

    // Root ignores folder permissions, so only the leftovers are checked then.
    if (failed) {
      CHECK(ReadAll(header) == before);
    }
    CHECK_FALSE(HasTempFile(fixture.GetRoot()));
  });
}
#endif

REX_TEST_CASE("Repeated listings agree, read headers and write nothing", "[xam][content][atomic]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([&](Caller& c) {
    auto& manager = c.GetRuntime().GetContentManager();
    constexpr int kSaves = 12;
    for (int i = 0; i < kSaves; ++i) {
      const std::string name = "slot" + std::to_string(i);
      const auto data = MakeSave(name.c_str(), u"Unused");
      REQUIRE(manager.CreateContent("save", 0, data));
      REQUIRE(manager.CloseContent("save"));
    }
    // One save has a header with its own display name, the rest fall back to the folder name.
    REQUIRE(manager.WriteContentHeaderFile(0, MakeSave("slot3", u"Named")));

    const auto type = rex::kernel::XContentType::kSavedGame;
    const auto before = Entries(fixture.GetRoot());
    const auto first = manager.ListContent(1, 0, type, kTitleId);
    const auto second = manager.ListContent(1, 0, type, kTitleId);
    REQUIRE(first.size() == kSaves);
    REQUIRE(second.size() == first.size());
    for (size_t i = 0; i < first.size(); ++i) {
      CHECK(first[i].GetFileName() == second[i].GetFileName());
      CHECK(first[i].GetDisplayName() == second[i].GetDisplayName());
    }
    const auto named = std::ranges::find_if(
        first, [](const auto& item) { return item.GetFileName() == "slot3"; });
    REQUIRE(named != first.end());
    CHECK(named->GetDisplayName() == u"Named");
    CHECK(Entries(fixture.GetRoot()).size() == before.size());
    CHECK_FALSE(HasTempFile(fixture.GetRoot()));
  });
}
