// SPDX-License-Identifier: 0BSD
/**
 * @file        tests/unit/filesystem/m360_test.cpp
 * @brief       Unit tests for clean-room .m360 container reader and VFS mounts
 *
 * @license     0BSD / BSD 3-Clause License
 */

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "rex_test.h"

#include <rex/filesystem/file_open.h>
#include <rex/filesystem/file_stat.h>
#include <rex/filesystem/file_system_error.h>
#include <rex/filesystem/mount.h>
#include <rex/math.h>
#include <rex/types.h>
#include <rex/ui/shader_progress_c.h>

#include "filesystem/m360_archive.h"
#include "filesystem/m360_provider.h"
#include "filesystem/fixture.h"

namespace rex::filesystem::test {

namespace {

struct SynthEntry {
  std::string mount;
  std::string path;
  std::string data;
};

void StoreLE16(u8* dst, u16 v) {
  dst[0] = static_cast<u8>(v & 0xFFu);
  dst[1] = static_cast<u8>((v >> 8) & 0xFFu);
}

void StoreLE32(u8* dst, u32 v) {
  dst[0] = static_cast<u8>(v & 0xFFu);
  dst[1] = static_cast<u8>((v >> 8) & 0xFFu);
  dst[2] = static_cast<u8>((v >> 16) & 0xFFu);
  dst[3] = static_cast<u8>((v >> 24) & 0xFFu);
}

void StoreLE64(u8* dst, u64 v) {
  StoreLE32(dst, static_cast<u32>(v & 0xFFFFFFFFu));
  StoreLE32(dst + 4, static_cast<u32>(v >> 32));
}

std::string EscapeJson(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char c : s) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
    }
    out.push_back(c);
  }
  return out;
}

std::filesystem::path WriteSyntheticM360(const std::filesystem::path& out_path,
                                         const std::vector<SynthEntry>& entries,
                                         u32 align = 4096,
                                         std::string_view override_toc = {},
                                         bool corrupt_crc = false,
                                         size_t truncate_bytes = 0) {
  std::vector<u8> buf(align, 0);
  std::vector<std::string> mounts;
  std::string entries_json = "[";
  for (size_t i = 0; i < entries.size(); ++i) {
    const auto& e = entries[i];
    if (std::ranges::find(mounts, e.mount) == mounts.end()) {
      mounts.push_back(e.mount);
    }
    u64 offset = 0;
    const u64 size = e.data.size();
    if (size > 0) {
      const size_t aligned = static_cast<size_t>(RoundUpNonZero(u64{buf.size()}, u64{align}));
      buf.resize(aligned, 0);
      offset = buf.size();
      buf.insert(buf.end(), e.data.begin(), e.data.end());
    }
    if (i > 0) {
      entries_json += ",";
    }
    entries_json += std::format(R"({{"mount":"{}","path":"{}","offset":{},"size":{}}})",
                                EscapeJson(e.mount), EscapeJson(e.path), offset, size);
  }
  entries_json += "]";

  const size_t toc_offset = static_cast<size_t>(RoundUpNonZero(u64{buf.size()}, u64{align}));
  buf.resize(toc_offset, 0);

  std::string mounts_json = "[";
  for (size_t i = 0; i < mounts.size(); ++i) {
    if (i > 0) mounts_json += ",";
    mounts_json += std::format(R"("{}")", EscapeJson(mounts[i]));
  }
  mounts_json += "]";

  std::string toc = override_toc.empty()
                        ? std::format(
                              R"({{"version":1,"game_id":"test","title_id":"415608C3","display_name":"Test Title","disc_count":1,"mounts":{},"dlc_count":1,"entries":{}}})",
                              mounts_json, entries_json)
                        : std::string(override_toc);

  const u32 crc = M360Archive::ComputeCRC32(
      std::span<const u8>(reinterpret_cast<const u8*>(toc.data()), toc.size()));
  buf.insert(buf.end(), toc.begin(), toc.end());

  const u64 total_size = buf.size();
  buf[0] = 'M';
  buf[1] = '3';
  buf[2] = '6';
  buf[3] = '0';
  StoreLE16(buf.data() + 4, 1);
  StoreLE16(buf.data() + 6, 0);
  StoreLE64(buf.data() + 8, toc_offset);
  StoreLE64(buf.data() + 16, toc.size());
  StoreLE32(buf.data() + 24, corrupt_crc ? (crc ^ 0x12345678u) : crc);
  StoreLE32(buf.data() + 28, align);
  StoreLE64(buf.data() + 32, total_size);

  if (truncate_bytes > 0 && truncate_bytes < buf.size()) {
    buf.resize(buf.size() - truncate_bytes);
  }

  std::ofstream out(out_path, std::ios::binary | std::ios::trunc);
  REQUIRE(out.is_open());
  out.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
  REQUIRE(out.good());
  return out_path;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "M360 mounts game, update, and content with case-insensitive lookup",
                     "[filesystem][m360]") {
  const std::filesystem::path archive_path = WriteSyntheticM360(
      GetTemp() / "sample.m360",
      {
          {"game", "default_mp.xex", "XEX2_PAYLOAD_BYTES_0123456789"},
          {"game", "zone/English/zm_tomb.ff", "TAff0100_ZOMBIES_ORIGINS"},
          {"game", "empty.bin", ""},
          {"update", "default_mp.xexp", "XEXP_TU2_PATCH"},
          {"update", "common_patch_mp.ff", "PATCH_FF_DATA"},
          {"content",
           "0000000000000000/415608C3/00000002/303D76C31440625195B6B338D4F88241661B782E41/dlc1_load_zm.ff",
           "DLC1_REVOLUTION_DATA"},
          {"meta", "cover.png", "\x89PNG\r\n\x1a\n"},
      });

  CHECK(M360Archive::IsM360File(archive_path));

  REQUIRE(GetFileSystem().ConfigureStandardMounts(archive_path, {}, MountFlags::kNone));

  // Case-insensitive reads on game:, d:, update:, content:.
  CHECK(ReadText(*Open("game:\\DEFAULT_MP.XEX").file) == "XEX2_PAYLOAD_BYTES_0123456789");
  CHECK(ReadText(*Open("d:\\ZONE\\english\\ZM_TOMB.FF").file) == "TAff0100_ZOMBIES_ORIGINS");
  CHECK(ReadText(*Open("game:\\empty.bin").file).empty());
  CHECK(ReadText(*Open("update:\\DEFAULT_MP.XEXP").file) == "XEXP_TU2_PATCH");
  CHECK(ReadText(*Open("update:\\common_patch_mp.ff").file) == "PATCH_FF_DATA");
  CHECK(ReadText(
            *Open("content:\\0000000000000000\\415608C3\\00000002\\"
                  "303d76c31440625195b6b338d4f88241661b782e41\\DLC1_LOAD_ZM.FF")
                 .file) == "DLC1_REVOLUTION_DATA");

  // Offset and partial reads.
  auto xex = Open("game:\\default_mp.xex");
  std::array<u8, 7> slice{};
  auto read = xex.file->Read(slice, 5);
  REQUIRE(read);
  CHECK(*read == 7);
  CHECK(std::string_view(reinterpret_cast<const char*>(slice.data()), *read) == "PAYLOAD");

  // Read past EOF returns 0 bytes.
  auto past_eof = xex.file->Read(slice, 1024);
  REQUIRE(past_eof);
  CHECK(*past_eof == 0);

  // Directory enumeration & wildcards.
  auto listing = GetFileSystem().List("game:\\", "*.xex");
  REQUIRE(listing);
  std::vector<std::string> names;
  while (auto entry = (*listing)->Next()) {
    names.push_back(entry->name);
  }
  REQUIRE(names.size() == 1);
  CHECK(names[0] == "default_mp.xex");

  // Read-only enforcement: writes, creation, deletion, rename all denied.
  auto create_res = GetFileSystem().Open(
      "game:\\new.txt", {.disposition = Disposition::kCreate, .access = Access::kWriteAccess});
  REQUIRE_FALSE(create_res);
  CHECK(CodeOf(create_res.error()) == FileSystemError::kAccessDenied);

  const std::array<u8, 4> payload = {1, 2, 3, 4};
  auto write_res = xex.file->Write(payload, 0);
  REQUIRE_FALSE(write_res);
  CHECK(CodeOf(write_res.error()) == FileSystemError::kAccessDenied);

  auto remove_res = GetFileSystem().Remove("game:\\default_mp.xex");
  REQUIRE_FALSE(remove_res);
  CHECK(CodeOf(remove_res.error()) == FileSystemError::kAccessDenied);

  // Concurrent pread() stress across multiple threads on the same open file & archive.
  std::array<std::thread, 4> readers;
  std::atomic<bool> all_ok{true};
  for (std::thread& reader : readers) {
    reader = std::thread([&] {
      for (int iter = 0; iter < 64; ++iter) {
        std::array<u8, 10> buf{};
        auto r = xex.file->Read(buf, 19);
        if (!r || *r != 10 ||
            std::string_view(reinterpret_cast<const char*>(buf.data()), 10) != "0123456789") {
          all_ok.store(false);
        }
      }
    });
  }
  for (std::thread& reader : readers) reader.join();
  CHECK(all_ok.load());
}

REX_TEST_CASE_METHOD(Fixture, "M360 rejects truncated, bad-CRC, out-of-bounds, and traversal archives",
                     "[filesystem][m360]") {
  // Truncated archive (e.g., partial iCloud download).
  const auto truncated = WriteSyntheticM360(
      GetTemp() / "truncated.m360", {{"game", "default.xex", "hello"}}, 4096, {}, false, 16);
  auto trunc_res = M360Archive::Open(truncated);
  REQUIRE_FALSE(trunc_res);
  CHECK(CodeOf(trunc_res.error()) == FileSystemError::kCorrupt);

  // Corrupt TOC CRC32.
  const auto bad_crc = WriteSyntheticM360(
      GetTemp() / "bad_crc.m360", {{"game", "default.xex", "hello"}}, 4096, {}, true, 0);
  auto crc_res = M360Archive::Open(bad_crc);
  REQUIRE_FALSE(crc_res);
  CHECK(CodeOf(crc_res.error()) == FileSystemError::kCorrupt);

  // Out-of-bounds entry slice (offset + size > toc_offset).
  const auto oob = WriteSyntheticM360(
      GetTemp() / "oob.m360", {{"game", "default.xex", "hello"}}, 4096,
      R"({"version":1,"game_id":"t","title_id":"","display_name":"T","disc_count":1,"mounts":["game"],"dlc_count":0,"entries":[{"mount":"game","path":"default.xex","offset":4096,"size":999999}]})");
  auto oob_res = M360Archive::Open(oob);
  REQUIRE_FALSE(oob_res);
  CHECK(CodeOf(oob_res.error()) == FileSystemError::kCorrupt);

  // Path traversal attempt in entry path.
  const auto traversal = WriteSyntheticM360(
      GetTemp() / "traversal.m360", {{"game", "default.xex", "hello"}}, 4096,
      R"({"version":1,"game_id":"t","title_id":"","display_name":"T","disc_count":1,"mounts":["game"],"dlc_count":0,"entries":[{"mount":"game","path":"../escape.xex","offset":4096,"size":5}]})");
  auto trav_res = M360Archive::Open(traversal);
  REQUIRE_FALSE(trav_res);
  CHECK(CodeOf(trav_res.error()) == FileSystemError::kCorrupt);

  // ConfigureStandardMounts surfaces corruption rather than falling back to GDFX.
  auto mount_res = GetFileSystem().ConfigureStandardMounts(truncated, {}, MountFlags::kNone);
  REQUIRE_FALSE(mount_res);
  CHECK(CodeOf(mount_res.error()) == FileSystemError::kCorrupt);
}

REX_TEST_CASE_METHOD(Fixture, "Host update_root overrides M360 update slice when present",
                     "[filesystem][m360]") {
  const auto archive = WriteSyntheticM360(GetTemp() / "override.m360",
                                          {
                                              {"game", "default.xex", "BASE"},
                                              {"update", "patch.ff", "ARCHIVE_UPDATE"},
                                          });
  const auto host_update = GetTemp() / "host_update";
  WriteHost(host_update / "patch.ff", "HOST_UPDATE");

  REQUIRE(GetFileSystem().ConfigureStandardMounts(archive, host_update, MountFlags::kNone));
  CHECK(ReadText(*Open("game:\\default.xex").file) == "BASE");
  CHECK(ReadText(*Open("update:\\patch.ff").file) == "HOST_UPDATE");
}

REX_TEST_CASE_METHOD(Fixture, "M360 layers sibling sidecar archives lexicographically and unions mounts",
                     "[filesystem][m360]") {
  const auto dir = GetTemp() / "layered";
  std::filesystem::create_directories(dir);

  const auto base = WriteSyntheticM360(dir / "bo2.m360",
                                       {
                                           {"game", "default_mp.xex", "BASE_XEX"},
                                           {"game", "common.ff", "BASE_COMMON"},
                                           {"game", "base_only.txt", "FROM_BASE"},
                                       });
  // Unrelated sibling archive must be ignored.
  WriteSyntheticM360(dir / "nfsmw.m360", {{"game", "base_only.txt", "WRONG_GAME"}});

  // Dash sidecar (sorts before dot sidecar because '-' < '.' in ASCII):
  // overrides common.ff and provides update: slice.
  WriteSyntheticM360(dir / "bo2-01-tu2.m360",
                     {
                         {"game", "common.ff", "TU2_COMMON"},
                         {"game", "override_me.txt", "FROM_TU2"},
                         {"update", "default_mp.xexp", "TU2_XEXP"},
                     });

  // Dot sidecar (sorts after dash sidecar): overrides override_me.txt and adds content: DLC slice.
  WriteSyntheticM360(
      dir / "bo2.dlc1.m360",
      {
          {"game", "override_me.txt", "FROM_DLC1"},
          {"content",
           "0000000000000000/415608C3/00000002/303D76C31440625195B6B338D4F88241661B782E41/dlc1.ff",
           "DLC1_BYTES"},
      });

  const auto sidecars = M360Archive::FindSidecarLayers(base);
  REQUIRE(sidecars.size() == 2);
  CHECK(sidecars[0].filename() == "bo2-01-tu2.m360");
  CHECK(sidecars[1].filename() == "bo2.dlc1.m360");

  REQUIRE(GetFileSystem().ConfigureStandardMounts(base, {}, MountFlags::kNone));
  CHECK(ReadText(*Open("game:\\default_mp.xex").file) == "BASE_XEX");
  CHECK(ReadText(*Open("game:\\base_only.txt").file) == "FROM_BASE");
  CHECK(ReadText(*Open("game:\\COMMON.FF").file) == "TU2_COMMON");
  CHECK(ReadText(*Open("game:\\override_me.txt").file) == "FROM_DLC1");
  CHECK(ReadText(*Open("update:\\default_mp.xexp").file) == "TU2_XEXP");
  CHECK(ReadText(*Open("content:\\0000000000000000\\415608C3\\00000002\\"
                       "303D76C31440625195B6B338D4F88241661B782E41\\dlc1.ff")
                      .file) == "DLC1_BYTES");
}

REX_TEST_CASE_METHOD(Fixture, "M360 tolerates trailing bytes from interrupted tail-append merge",
                     "[filesystem][m360]") {
  const auto path = WriteSyntheticM360(GetTemp() / "crash_safe.m360",
                                       {{"game", "default.xex", "INTACT_BASE"}});
  // Simulate an interrupted tail-append merge that wrote extra payload bytes past old total_size
  // before swapping the 64-byte header at offset 0.
  {
    std::ofstream append(path, std::ios::binary | std::ios::app);
    REQUIRE(append.is_open());
    const std::string garbage(8192, 'X');
    append.write(garbage.data(), static_cast<std::streamsize>(garbage.size()));
    REQUIRE(append.good());
  }
  REQUIRE(GetFileSystem().ConfigureStandardMounts(path, {}, MountFlags::kNone));
  CHECK(ReadText(*Open("game:\\default.xex").file) == "INTACT_BASE");
}

REX_TEST_CASE_METHOD(Fixture, "Optional real M360 archive smoke verification via REX_TEST_M360_PATH",
                     "[filesystem][m360][m360-real]") {
  const char* env_path = std::getenv("REX_TEST_M360_PATH");
  if (!env_path || !*env_path) {
    SUCCEED();
    return;
  }
  const std::filesystem::path real_path(env_path);
  REQUIRE(M360Archive::IsM360File(real_path));
  auto archive = M360Archive::Open(real_path);
  REQUIRE(archive);
  REQUIRE(GetFileSystem().ConfigureStandardMounts(real_path, {}, MountFlags::kNone));

  auto xex_stat = GetFileSystem().Stat("game:\\default_mp.xex");
  REQUIRE(xex_stat);
  CHECK(xex_stat->size > 0);
  // Verify XEX2 magic via pread().
  auto xex = Open("game:\\default_mp.xex");
  std::array<u8, 4> xex_magic{};
  auto read = xex.file->Read(xex_magic, 0);
  REQUIRE(read);
  CHECK(*read == 4);
  CHECK(std::string_view(reinterpret_cast<const char*>(xex_magic.data()), 4) == "XEX2");

  auto xexp_stat = GetFileSystem().Stat("update:\\default_mp.xexp");
  REQUIRE(xexp_stat);
  CHECK(xexp_stat->size > 0);

  auto dlc_list =
      GetFileSystem().List("content:\\0000000000000000\\415608C3\\00000002", "");
  REQUIRE(dlc_list);
  size_t dlc_dirs = 0;
  while (auto entry = (*dlc_list)->Next()) {
    if (HasFlags(entry->attributes, FileAttributes::kDirectory)) {
      ++dlc_dirs;
    }
  }
  CHECK(dlc_dirs == 8);
}

REX_TEST_CASE_METHOD(Fixture, "M360 reads embedded meta/shader_seed with sidecar override",
                     "[filesystem][m360]") {
  const auto base_path = WriteSyntheticM360(
      GetTemp() / "bo2.m360",
      {
          {"game", "default_mp.xex", "BASE_XEX"},
          {"meta", "cover.png", "\x89PNG_BASE"},
          {"meta", "shader_seed/415608C3.xsh", "XSH_BASE_BYTES"},
          {"meta", "shader_seed/415608C3.metal.xpso", "XPSO_BASE_BYTES"},
      });

  // ConfigureStandardMounts must mount game: cleanly without exposing or failing on meta.
  REQUIRE(GetFileSystem().ConfigureStandardMounts(base_path, {}, MountFlags::kNone));
  CHECK(ReadText(*Open("game:\\default_mp.xex").file) == "BASE_XEX");

  // Direct meta/shader_seed reads from base archive (case-insensitive).
  auto xsh_base = M360Archive::ReadLayeredMetaFile(base_path, "shader_seed/415608c3.xsh");
  REQUIRE(xsh_base);
  CHECK(std::string(xsh_base->begin(), xsh_base->end()) == "XSH_BASE_BYTES");

  auto xpso_base = M360Archive::ReadLayeredMetaFile(base_path, "shader_seed/415608C3.metal.xpso");
  REQUIRE(xpso_base);
  CHECK(std::string(xpso_base->begin(), xpso_base->end()) == "XPSO_BASE_BYTES");

  auto missing = M360Archive::ReadLayeredMetaFile(base_path, "shader_seed/DEADBEEF.xsh");
  CHECK_FALSE(missing);

  // Add a sibling sidecar overriding 415608C3.xsh while keeping base 415608C3.metal.xpso.
  WriteSyntheticM360(GetTemp() / "bo2-shaders.m360",
                     {
                         {"meta", "shader_seed/415608C3.xsh", "XSH_SIDECAR_OVERRIDE"},
                     });

  auto xsh_layered = M360Archive::ReadLayeredMetaFile(base_path, "shader_seed/415608C3.xsh");
  REQUIRE(xsh_layered);
  CHECK(std::string(xsh_layered->begin(), xsh_layered->end()) == "XSH_SIDECAR_OVERRIDE");

  auto xpso_layered = M360Archive::ReadLayeredMetaFile(base_path, "shader_seed/415608C3.metal.xpso");
  REQUIRE(xpso_layered);
  CHECK(std::string(xpso_layered->begin(), xpso_layered->end()) == "XPSO_BASE_BYTES");
}

// The names ShaderPrebuild::LoadTitlePrebuild reads (tools prebuild_ios.py writes them).
REX_TEST_CASE_METHOD(Fixture, "M360 reads embedded meta/shader_prebuild iOS artifacts, sidecar-appended",
                     "[filesystem][m360]") {
  const auto base_path = WriteSyntheticM360(
      GetTemp() / "nfsmw.m360",
      {
          {"game", "default.xex", "BASE_XEX"},
          {"meta", "shader_seed/454107D9.metal.xpso", "XPSO"},
      });
  CHECK_FALSE(M360Archive::ReadLayeredMetaFile(base_path, "shader_prebuild/454107D9.ios.metallib"));

  // The prebuild arrives in a sibling sidecar (as a tail-appended prebuild would).
  WriteSyntheticM360(GetTemp() / "nfsmw-prebuild.m360",
                     {
                         {"meta", "shader_prebuild/454107D9.ios.metallib", "MTLB_LEVEL1"},
                         {"meta", "shader_prebuild/454107D9.applegpu_g17p.binarchive", "ARCHIVE_G17P"},
                         {"meta", "shader_prebuild/454107D9.ios-prebuild.json", "{\"title_id\": \"454107D9\"}"},
                     });
  auto text = [&](const char* rel) {
    auto bytes = M360Archive::ReadLayeredMetaFile(base_path, rel);
    return bytes ? std::string(bytes->begin(), bytes->end()) : std::string("<missing>");
  };
  CHECK(text("shader_prebuild/454107D9.ios.metallib") == "MTLB_LEVEL1");
  CHECK(text("shader_prebuild/454107d9.APPLEGPU_G17P.binarchive") == "ARCHIVE_G17P");
  CHECK(text("shader_prebuild/454107D9.ios-prebuild.json") == "{\"title_id\": \"454107D9\"}");
  // Another GPU's archive is absent: Level 1 only.
  CHECK(text("shader_prebuild/454107D9.applegpu_g16p.binarchive") == "<missing>");
  CHECK(text("shader_seed/454107D9.metal.xpso") == "XPSO");
}

REX_TEST_CASE("Shader compile progress C-ABI get/update/reset", "[base][m360]") {
  rex_shader_progress_reset();
  RexShaderCompileProgress p{99, 99, 99, 99};
  rex_shader_progress_get(&p);
  CHECK(p.pipelines_pending == 0u);
  CHECK(p.seed_queued == 0u);
  CHECK(p.seed_pending == 0u);
  CHECK(p.active == 0u);

  // Null pointer must be a safe no-op.
  rex_shader_progress_get(nullptr);

  rex_shader_progress_update(12u, 250u, 80u);
  rex_shader_progress_get(&p);
  CHECK(p.pipelines_pending == 12u);
  CHECK(p.seed_queued == 250u);
  CHECK(p.seed_pending == 80u);
  CHECK(p.active == 1u);

  // Active remains 1 when only pipelines_pending > 0.
  rex_shader_progress_update(3u, 250u, 0u);
  rex_shader_progress_get(&p);
  CHECK(p.pipelines_pending == 3u);
  CHECK(p.seed_pending == 0u);
  CHECK(p.active == 1u);

  // Active transitions to 0 when both pending counters reach 0.
  rex_shader_progress_update(0u, 250u, 0u);
  rex_shader_progress_get(&p);
  CHECK(p.pipelines_pending == 0u);
  CHECK(p.seed_queued == 250u);
  CHECK(p.seed_pending == 0u);
  CHECK(p.active == 0u);

  rex_shader_progress_reset();
  rex_shader_progress_get(&p);
  CHECK(p.pipelines_pending == 0u);
  CHECK(p.seed_queued == 0u);
  CHECK(p.seed_pending == 0u);
  CHECK(p.active == 0u);
}

}  // namespace rex::filesystem::test
