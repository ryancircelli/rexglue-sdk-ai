// SPDX-License-Identifier: 0BSD
/**
 * @file        tests/unit/filesystem/m360_test.cpp
 * @brief       Unit tests for clean-room .m360 container reader and VFS mounts
 *
 * @license     0BSD / BSD 3-Clause License
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include "rex_test.h"

#include <catch2/generators/catch_generators.hpp>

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
#include "filesystem/m360_synth.h"

namespace rex::filesystem::test {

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
      R"({"version":2,"game_id":"t","title_id":"","display_name":"T","disc_count":1,"mounts":["game"],"dlc_count":0,"entries":[{"mount":"game","path":"default.xex","offset":4096,"size":999999}]})");
  auto oob_res = M360Archive::Open(oob);
  REQUIRE_FALSE(oob_res);
  CHECK(CodeOf(oob_res.error()) == FileSystemError::kCorrupt);

  // Path traversal attempt in entry path.
  const auto traversal = WriteSyntheticM360(
      GetTemp() / "traversal.m360", {{"game", "default.xex", "hello"}}, 4096,
      R"({"version":2,"game_id":"t","title_id":"","display_name":"T","disc_count":1,"mounts":["game"],"dlc_count":0,"entries":[{"mount":"game","path":"../escape.xex","offset":4096,"size":5}]})");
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

namespace {

/** Deterministic "game-like" mix: text, structured floats, already-compressed noise, zero runs. */
std::string MakeMixedData(size_t size, u32 seed) {
  std::mt19937 rng(seed);
  static constexpr std::array<std::string_view, 8> kWords = {
      "zombie ", "weapon_", "mp_tomb ", "shader ", "texture/", "0x415608C3 ", "{\"lod\":", "\n"};
  std::string out;
  out.reserve(size);
  while (out.size() < size) {
    const size_t segment = 16 * 1024 + rng() % (32 * 1024);
    const u32 kind = rng() % 10;
    const size_t end = std::min(size, out.size() + segment);
    if (kind < 3) {
      while (out.size() < end) out += kWords[rng() % kWords.size()];
    } else if (kind < 6) {
      float v = 0.0f;
      while (out.size() + 4 <= end) {
        v += static_cast<float>(rng() % 16) * 0.125f;
        out.append(reinterpret_cast<const char*>(&v), 4);
      }
    } else if (kind < 9) {
      while (out.size() < end) out.push_back(static_cast<char>(rng() & 0xFFu));
    } else {
      out.append(end - out.size(), '\0');
    }
    out.resize(std::min(out.size(), end));
  }
  out.resize(size);
  return out;
}

bool SliceMatches(const M360Archive& archive, const M360Entry& entry, const std::string& data,
                  u64 offset, size_t len) {
  std::vector<u8> buf(len);
  auto got = archive.ReadSlice(entry, offset, buf);
  if (!got) return false;
  const size_t expect = offset >= data.size() ? 0 : std::min<size_t>(len, data.size() - offset);
  return *got == expect && std::memcmp(buf.data(), data.data() + offset, expect) == 0;
}

const M360Entry* FindEntry(const M360Archive& archive, std::string_view path) {
  for (const M360Entry& e : archive.GetEntries()) {
    if (e.path == path) return &e;
  }
  return nullptr;
}

}  // namespace

REX_TEST_CASE("M360 LZ4 block decoder handles spec vectors and rejects malformed input",
              "[filesystem][m360]") {
  // "abc", then a 20-byte overlapping match at offset 3, then 5 trailing literals.
  const std::array<u8, 13> block = {0x3F, 'a', 'b', 'c', 0x03, 0x00, 0x01,
                                    0x50, 'X', 'Y', 'Z', '1', '2'};
  std::array<u8, 28> out{};
  const auto n = M360DecodeLZ4Block(block, out);
  REQUIRE(n);
  CHECK(*n == 28);
  CHECK(std::string_view(reinterpret_cast<const char*>(out.data()), 28) ==
        "abcabcabcabcabcabcabcabXYZ12");

  std::array<u8, 27> small{};
  CHECK_FALSE(M360DecodeLZ4Block(block, small));                   // output overflow
  CHECK_FALSE(M360DecodeLZ4Block(std::span(block).first(5), out));  // truncated offset
  const std::array<u8, 6> zero_offset = {0x10, 'a', 0x00, 0x00, 0x00, 0x00};
  CHECK_FALSE(M360DecodeLZ4Block(zero_offset, out));
  const std::array<u8, 4> far_offset = {0x10, 'a', 0x05, 0x00};
  CHECK_FALSE(M360DecodeLZ4Block(far_offset, out));
  CHECK_FALSE(M360DecodeLZ4Block({}, out));

#if defined(__APPLE__)
  // The portable decoder (used off Apple) must match libcompression-encoded real blocks.
  const std::string mixed = MakeMixedData(2 * 1024 * 1024 + 777, 11);
  const std::string stream = EncodeBlocks(mixed, "lz4", kM360DefaultBlockSize);
  const size_t count = (mixed.size() + kM360DefaultBlockSize - 1) / kM360DefaultBlockSize;
  size_t pos = 4 + 4 * count;
  size_t checked = 0;
  for (size_t b = 0; b < count; ++b) {
    u32 word = 0;
    std::memcpy(&word, stream.data() + 4 + 4 * b, 4);
    const size_t len = word & ~kM360RawBlockFlag;
    if (!(word & kM360RawBlockFlag)) {
      const std::string_view expect =
          std::string_view(mixed).substr(b * kM360DefaultBlockSize, kM360DefaultBlockSize);
      std::vector<u8> decoded(expect.size());
      const auto got = M360DecodeLZ4Block(
          std::span(reinterpret_cast<const u8*>(stream.data()) + pos, len), decoded);
      REQUIRE(got);
      CHECK(*got == expect.size());
      CHECK(std::memcmp(decoded.data(), expect.data(), expect.size()) == 0);
      ++checked;
    }
    pos += len;
  }
  CHECK(checked > 0);
#endif

  // Random garbage must never crash or write out of bounds.
  std::mt19937 rng(7);
  std::vector<u8> junk(512);
  std::vector<u8> dst(4096);
  for (int i = 0; i < 20000; ++i) {
    junk.resize(1 + rng() % 512);
    for (u8& b : junk) b = static_cast<u8>(rng());
    (void)M360DecodeLZ4Block(junk, dst);
  }
}

REX_TEST_CASE_METHOD(Fixture, "M360 v2 decodes interop LZ4 and Python stdlib raw-deflate blocks",
                     "[filesystem][m360]") {
  const std::string lz4_logical = "abcabcabcabcabcabcabcabXYZ12";
  const std::string lz4_block = {0x3F, 'a', 'b', 'c', 0x03, 0x00, 0x01,
                                 0x50, 'X', 'Y', 'Z', '1', '2'};
  std::vector<SynthEntry> entries = {
      {"game", "lz4.bin", lz4_logical, "lz4", 4096, BuildBlockStream({{lz4_block, false}})},
  };
#if defined(__APPLE__)
  // zlib.compressobj(9, zlib.DEFLATED, -15) of b'M360 python stdlib raw deflate interop! ' * 40
  const std::array<u8, 58> deflate = {
      0xf3, 0x35, 0x36, 0x33, 0x50, 0x28, 0xa8, 0x2c, 0xc9, 0xc8, 0xcf, 0x53, 0x28, 0x2e, 0x49,
      0xc9, 0xc9, 0x4c, 0x52, 0x28, 0x4a, 0x2c, 0x57, 0x48, 0x49, 0x4d, 0xcb, 0x49, 0x2c, 0x49,
      0x55, 0xc8, 0xcc, 0x2b, 0x49, 0x2d, 0xca, 0x2f, 0x50, 0x54, 0xf0, 0x1d, 0x55, 0x37, 0xaa,
      0x6e, 0x54, 0xdd, 0xa8, 0xba, 0x51, 0x75, 0xa3, 0xea, 0x90, 0xd4, 0x01, 0x00};
  std::string zlib_logical;
  for (int i = 0; i < 40; ++i) zlib_logical += "M360 python stdlib raw deflate interop! ";
  entries.push_back({"game", "zlib.bin", zlib_logical, "zlib", 4096,
                     BuildBlockStream({{std::string(deflate.begin(), deflate.end()), false}})});
#endif
  const auto path = WriteSyntheticM360(GetTemp() / "interop.m360", entries);
  REQUIRE(M360Archive::IsM360File(path));
  REQUIRE(GetFileSystem().ConfigureStandardMounts(path, {}, MountFlags::kNone));
  CHECK(ReadText(*Open("game:\\lz4.bin").file) == lz4_logical);
#if defined(__APPLE__)
  CHECK(ReadText(*Open("game:\\zlib.bin").file) == zlib_logical);
  auto zf = Open("game:\\zlib.bin");
  std::array<u8, 6> mid{};
  auto r = zf.file->Read(mid, 45);
  REQUIRE(r);
  CHECK(std::string_view(reinterpret_cast<const char*>(mid.data()), *r) == "python");
#endif
}

#if defined(__APPLE__)
REX_TEST_CASE_METHOD(Fixture,
                     "M360 v2 zlib/lz4/lzfse entries read byte-identical across blocks and threads",
                     "[filesystem][m360]") {
  const std::string codec = GENERATE(std::string("zlib"), std::string("lz4"), std::string("lzfse"));
  // 12 MiB + odd tail: exceeds the 4 MiB block cache so eviction is exercised.
  const std::string big = MakeMixedData(12 * 1024 * 1024 + 12345, 42);
  const std::string tiny = "tiny compressible compressible compressible compressible payload";
  const std::string plain = MakeMixedData(200000, 9);

  // The encoder must produce both compressed and raw-fallback blocks for this data.
  const std::string stream = EncodeBlocks(big, codec, kM360DefaultBlockSize);
  size_t raw_blocks = 0;
  const size_t block_count = (big.size() + kM360DefaultBlockSize - 1) / kM360DefaultBlockSize;
  for (size_t b = 0; b < block_count; ++b) {
    u32 word = 0;
    std::memcpy(&word, stream.data() + 4 + 4 * b, 4);
    raw_blocks += (word & kM360RawBlockFlag) ? 1 : 0;
  }
  CHECK(raw_blocks > 0);
  CHECK(raw_blocks < block_count);

  const auto path = WriteSyntheticM360(GetTemp() / std::format("v2_{}.m360", codec),
                                       {
                                           {"game", "big.ff", big, codec},
                                           {"game", "tiny.txt", tiny, codec, 4096},
                                           {"game", "empty.bin", "", codec},
                                           {"game", "plain.bin", plain, "none"},
                                           {"meta", "legacy.bin", "LEGACY"},
                                       });
  auto opened = M360Archive::Open(path);
  REQUIRE(opened);
  const M360Archive& archive = **opened;
  CHECK(archive.GetMetadata().version == kM360Version);
  const M360Entry* big_e = FindEntry(archive, "big.ff");
  REQUIRE(big_e);
  CHECK(big_e->size == big.size());
  CHECK(big_e->stored_size < big.size());

  auto whole = archive.ReadEntry(*big_e);
  REQUIRE(whole);
  CHECK(std::memcmp(whole->data(), big.data(), big.size()) == 0);
  CHECK(archive.ReadEntry(*FindEntry(archive, "tiny.txt")).value() ==
        std::vector<u8>(tiny.begin(), tiny.end()));
  CHECK(archive.ReadEntry(*FindEntry(archive, "empty.bin")).value().empty());
  CHECK(archive.ReadEntry(*FindEntry(archive, "plain.bin")).value() ==
        std::vector<u8>(plain.begin(), plain.end()));

  // Boundary-straddling and unaligned reads, including the tail and past EOF.
  const u64 bs = kM360DefaultBlockSize;
  for (const auto& [off, len] : std::vector<std::pair<u64, size_t>>{
           {0, 1}, {bs - 1, 2}, {bs - 7, 3 * bs + 11}, {5 * bs, bs}, {5 * bs + 1, bs},
           {big.size() - 3, 100}, {big.size(), 10}, {big.size() + 99, 10}, {123457, 999983}}) {
    CHECK(SliceMatches(archive, *big_e, big, off, len));
  }

  // Concurrent random reads through the VFS stream path.
  REQUIRE(GetFileSystem().ConfigureStandardMounts(path, {}, MountFlags::kNone));
  auto stat = GetFileSystem().Stat("game:\\big.ff");
  REQUIRE(stat);
  CHECK(stat->size == big.size());
  CHECK(ReadText(*Open("game:\\tiny.txt").file) == tiny);
  std::atomic<bool> all_ok{true};
  std::vector<std::thread> threads;
  for (u32 t = 0; t < 8; ++t) {
    threads.emplace_back([&, t] {
      std::mt19937_64 rng(1000 + t);
      for (int i = 0; i < 400 && all_ok; ++i) {
        const u64 off = rng() % big.size();
        const size_t len = 1 + rng() % (i % 4 == 0 ? 300000 : 9000);
        if (!SliceMatches(archive, *big_e, big, off, len)) all_ok = false;
      }
    });
  }
  for (auto& th : threads) th.join();
  CHECK(all_ok.load());
}
#endif

REX_TEST_CASE_METHOD(Fixture, "M360 v2 rejects malformed compression metadata and corrupt blocks",
                     "[filesystem][m360]") {
  const auto open_toc = [&](std::string_view name, std::string_view toc) {
    return M360Archive::Open(
        WriteSyntheticM360(GetTemp() / name, {{"game", "a.bin", "hello"}}, 4096, toc));
  };
  constexpr std::string_view kEntry = R"("mount":"game","path":"a","offset":4096,"size":5)";
  for (const auto& [name, fields] : std::vector<std::tuple<std::string, std::string>>{
           {"nostored.m360", R"("compression":"lz4")"},
           {"bs.m360", R"("compression":"lz4","stored_size":5,"block_size":3000)"},
           {"small.m360", R"("compression":"lz4","stored_size":7)"},
           {"plainsize.m360", R"("compression":"none","stored_size":9)"},
           {"crcstr.m360", R"("crc32":"xyz")"},
           {"crcbig.m360", R"("crc32":4294967296)"},
       }) {
    const auto toc = std::format(R"({{"version":2,"entries":[{{{},{}}}]}})", kEntry, fields);
    auto res = open_toc(name, toc);
    REQUIRE_FALSE(res);
    CHECK(CodeOf(res.error()) == FileSystemError::kCorrupt);
  }

  // Block-level corruption is only detected on read and must return a clean error.
  const std::string logical(10000, 'Q');
  const auto expect_read_error = [&](std::string_view name, std::string stored, u32 bs = 4096) {
    const auto path = WriteSyntheticM360(GetTemp() / name,
                                         {{"game", "bad.bin", logical, "lz4", bs, stored},
                                          {"game", "ok.bin", "still fine"}});
    auto archive = M360Archive::Open(path);
    REQUIRE(archive);
    const M360Entry* bad = FindEntry(**archive, "bad.bin");
    REQUIRE(bad);
    std::vector<u8> buf(logical.size());
    auto whole = (*archive)->ReadSlice(*bad, 0, buf);
    REQUIRE_FALSE(whole);
    CHECK(CodeOf(whole.error()) == FileSystemError::kCorrupt);
    auto partial = (*archive)->ReadSlice(*bad, 4097, std::span(buf).first(100));
    REQUIRE_FALSE(partial);
    // Other entries keep working.
    CHECK((*archive)->ReadEntry(*FindEntry(**archive, "ok.bin")).value().size() == 10);
  };
  const std::string garbage(100, '\xFF');
  const std::string raw4k(4096, 'Q');
  const std::string tail(10000 - 8192, 'Q');
  // Undecodable compressed block in the middle.
  expect_read_error("garbled.m360",
                    BuildBlockStream({{raw4k, true}, {garbage, false}, {tail, true}}));
  // Block count in the stream disagrees with size / block_size.
  expect_read_error("count.m360", BuildBlockStream({{raw4k, true}, {raw4k, true}}) + tail);
  // "Compressed" block that is not smaller than its logical size.
  expect_read_error("notsmaller.m360",
                    BuildBlockStream({{raw4k, true}, {raw4k, false}, {tail, true}}));
  // Raw block whose length disagrees with its logical size.
  expect_read_error("rawlen.m360",
                    BuildBlockStream({{raw4k, true}, {garbage, true}, {tail, true}}));
}

namespace {
void PatchFileBytes(const std::filesystem::path& path, std::streamoff at, std::string_view bytes) {
  std::fstream f(path, std::ios::binary | std::ios::in | std::ios::out);
  REQUIRE(f.is_open());
  f.seekp(at);
  f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  REQUIRE(f.good());
}
}  // namespace

REX_TEST_CASE_METHOD(Fixture, "M360 reports newer versions and codecs as forward-compatible errors",
                     "[filesystem][m360]") {
  // Header + TOC both say version 3: recognized as M360, rejected with an upgrade message.
  const auto v3 = WriteSyntheticM360(
      GetTemp() / "v3.m360", {{"game", "a.bin", "hello"}}, 4096,
      R"({"version":3,"entries":[{"mount":"game","path":"a.bin","offset":4096,"size":5}]})");
  PatchFileBytes(v3, 4, std::string_view("\x03", 1));
  CHECK(M360Archive::IsM360File(v3));
  auto v3_res = M360Archive::Open(v3);
  REQUIRE_FALSE(v3_res);
  CHECK(CodeOf(v3_res.error()) == FileSystemError::kUnsupported);
  CHECK(v3_res.error().message == "M360 archive version 3 requires a newer version of Metal360");

  // Version 1 is no longer a supported target: plain corruption, not an upgrade hint.
  const auto v1 = WriteSyntheticM360(GetTemp() / "v1.m360", {{"game", "a.bin", "hello"}});
  PatchFileBytes(v1, 4, std::string_view("\x01", 1));
  CHECK_FALSE(M360Archive::IsM360File(v1));
  auto v1_res = M360Archive::Open(v1);
  REQUIRE_FALSE(v1_res);
  CHECK(CodeOf(v1_res.error()) == FileSystemError::kCorrupt);

  // A codec this build has never heard of.
  const auto zstd =
      WriteSyntheticM360(GetTemp() / "zstd.m360", {{"game", "a.bin", std::string(9000, 'z'), "zstd"}});
  auto zstd_res = M360Archive::Open(zstd);
  REQUIRE_FALSE(zstd_res);
  CHECK(CodeOf(zstd_res.error()) == FileSystemError::kUnsupported);
  CHECK(zstd_res.error().message.find("M360 compression codec 'zstd' requires a newer version of Metal360") !=
        std::string::npos);
}

#if !defined(__APPLE__)
REX_TEST_CASE_METHOD(Fixture, "M360 lzfse entries open but fail reads off Apple platforms",
                     "[filesystem][m360]") {
  const std::string logical(100, 'L');
  const auto path = WriteSyntheticM360(
      GetTemp() / "lzfse_off_apple.m360",
      {{"game", "a.bin", logical, "lzfse", 4096, BuildBlockStream({{std::string(10, 'x'), false}})}});
  auto archive = M360Archive::Open(path);
  REQUIRE(archive);
  auto read = (*archive)->ReadEntry((*archive)->GetEntries().front());
  REQUIRE_FALSE(read);
  CHECK(CodeOf(read.error()) == FileSystemError::kUnsupported);
  CHECK(read.error().message.find("requires a newer version of Metal360") != std::string::npos);
}
#endif

REX_TEST_CASE_METHOD(Fixture, "M360 per-entry crc32 verifies intact data and detects corruption",
                     "[filesystem][m360]") {
  const auto crc_of = [](std::string_view s) {
    return M360Archive::ComputeCRC32(
        std::span<const u8>(reinterpret_cast<const u8*>(s.data()), s.size()));
  };
  const std::string hello = "hello crc world";
  const std::string packed(20000, 'P');
  const auto path = WriteSyntheticM360(
      GetTemp() / "crc.m360", {
                                  {"game", "plain.bin", hello, "", 0, {}, crc_of(hello)},
                                  {"game", "packed.bin", packed, "lz4", 4096, {}, crc_of(packed)},
                                  {"game", "nocrc.bin", "no crc here"},
                              });
  auto archive = M360Archive::Open(path);
  REQUIRE(archive);
  const M360Entry* plain = FindEntry(**archive, "plain.bin");
  REQUIRE(plain);
  CHECK(plain->crc32 == crc_of(hello));
  CHECK_FALSE(FindEntry(**archive, "nocrc.bin")->crc32.has_value());
  CHECK((*archive)->VerifyEntry(*plain));
  CHECK((*archive)->VerifyEntry(*FindEntry(**archive, "nocrc.bin")));
  CHECK((*archive)->VerifyAllEntries());

  // Wrong stored checksum -> kCorrupt, and VerifyAllEntries surfaces it.
  const auto bad_crc = WriteSyntheticM360(GetTemp() / "crc_bad.m360",
                                          {{"game", "a.bin", hello, "", 0, {}, crc_of(hello) ^ 1u}});
  auto bad_archive = M360Archive::Open(bad_crc);
  REQUIRE(bad_archive);
  auto bad = (*bad_archive)->VerifyAllEntries();
  REQUIRE_FALSE(bad);
  CHECK(CodeOf(bad.error()) == FileSystemError::kCorrupt);

  // Flipped payload byte on disk (TOC is untouched, so the archive still opens).
  const auto flipped = WriteSyntheticM360(GetTemp() / "crc_flip.m360",
                                          {{"game", "a.bin", hello, "", 0, {}, crc_of(hello)}});
  PatchFileBytes(flipped, 4096 + 3, "X");
  auto flipped_archive = M360Archive::Open(flipped);
  REQUIRE(flipped_archive);
  auto flip_res = (*flipped_archive)->VerifyEntry((*flipped_archive)->GetEntries().front());
  REQUIRE_FALSE(flip_res);
  CHECK(CodeOf(flip_res.error()) == FileSystemError::kCorrupt);
  CHECK(flip_res.error().message.find("CRC32 mismatch") != std::string::npos);

  // An 8-character hex string is accepted too.
  const auto hex = WriteSyntheticM360(
      GetTemp() / "crc_hex.m360", {{"game", "a.bin", hello}}, 4096,
      std::format(R"({{"version":2,"entries":[{{"mount":"game","path":"a.bin","offset":4096,"size":{},"crc32":"{:08x}"}}]}})",
                  hello.size(), crc_of(hello)));
  auto hex_archive = M360Archive::Open(hex);
  REQUIRE(hex_archive);
  CHECK((*hex_archive)->GetEntries().front().crc32 == crc_of(hello));
  CHECK((*hex_archive)->VerifyAllEntries());
}

REX_TEST_CASE_METHOD(Fixture,
                     "M360 shared archive cache reuses live TOC and block cache and invalidates on change",
                     "[filesystem][m360]") {
  const std::string payload = MakeMixedData(256 * 1024, 77);
  const auto path = WriteSyntheticM360(
      GetTemp() / "shared.m360",
      {
          {"game", "default.xex", payload, "lz4"},
          {"meta", "shader_seed/415608C3.xsh", "SEED_V1"},
          {"meta", "shader_seed/415608C3.metal.xpso", "XPSO_V1"},
      });

  const M360OpenCacheStats s0 = M360Archive::GetOpenCacheStats();
  auto a1 = M360Archive::Open(path);
  REQUIRE(a1);
  const M360OpenCacheStats s1 = M360Archive::GetOpenCacheStats();
  CHECK(s1.cold_parses == s0.cold_parses + 1);

  // Repeated Open() calls while a1 is alive must reuse the exact same archive instance
  // (including non-canonical paths and symlinks).
  const std::filesystem::path non_canonical = path.parent_path() / "." / path.filename();
  auto a2 = M360Archive::Open(path);
  auto a3 = M360Archive::Open(non_canonical);
  REQUIRE(a2);
  REQUIRE(a3);
  CHECK(a2->get() == a1->get());
  CHECK(a3->get() == a1->get());

  std::error_code sym_ec;
  const std::filesystem::path link_path = GetTemp() / "shared_link.m360";
  std::filesystem::create_symlink(path, link_path, sym_ec);
  if (!sym_ec) {
    auto a_link = M360Archive::Open(link_path);
    REQUIRE(a_link);
    CHECK(a_link->get() == a1->get());
  }

  // Repeated ReadLayeredMetaFile calls during startup reuse the live cached archive with 0 parses.
  for (int i = 0; i < 4; ++i) {
    auto meta = M360Archive::ReadLayeredMetaFile(path, "shader_seed/415608C3.xsh");
    REQUIRE(meta);
    CHECK(std::string(meta->begin(), meta->end()) == "SEED_V1");
  }
  const M360OpenCacheStats s2 = M360Archive::GetOpenCacheStats();
  CHECK(s2.cold_parses == s1.cold_parses);
  CHECK(s2.live_hits >= s1.live_hits + 6);

#if defined(__APPLE__)
  // Shared block cache: decoding a block via a1 yields an immediate cache hit via a2.
  const M360Entry* e1 = FindEntry(**a1, "default.xex");
  const M360Entry* e2 = FindEntry(**a2, "default.xex");
  REQUIRE(e1);
  REQUIRE(e2);
  CHECK(e1 == e2);
  (*a1)->ClearBlockCache();
  std::array<u8, 128> slice{};
  REQUIRE((*a1)->ReadSlice(*e1, 0, slice));
  const M360BlockCacheStats bc1 = (*a1)->GetBlockCacheStats();
  REQUIRE((*a2)->ReadSlice(*e2, 256, slice));
  const M360BlockCacheStats bc2 = (*a2)->GetBlockCacheStats();
  CHECK(bc2.hits == bc1.hits + 1);
  CHECK(bc2.misses == bc1.misses);
#endif

  // Dropping all external shared_ptr references must expire the weak cache entry (no FD/RAM leak).
  std::weak_ptr<M360Archive> weak_obs = *a1;
  a1->reset();
  a2->reset();
  a3->reset();
  CHECK(weak_obs.expired());

  // Re-opening after expiration reuses the bounded parsed-TOC cache without a full cold parse.
  auto a_reopen = M360Archive::Open(path);
  REQUIRE(a_reopen);
  const M360OpenCacheStats s3 = M360Archive::GetOpenCacheStats();
  CHECK(s3.cold_parses == s2.cold_parses);
  CHECK(s3.toc_hits == s2.toc_hits + 1);

  // Modifying the archive size while a_reopen is still alive invalidates the cache entry.
  WriteSyntheticM360(path,
                     {
                         {"game", "default.xex", payload, "lz4"},
                         {"game", "extra.bin", "NEW_ENTRY_PAYLOAD"},
                         {"meta", "shader_seed/415608C3.xsh", "SEED_V2"},
                     });
  auto a_resized = M360Archive::Open(path);
  REQUIRE(a_resized);
  CHECK(a_resized->get() != a_reopen->get());
  const M360OpenCacheStats s4 = M360Archive::GetOpenCacheStats();
  CHECK(s4.cold_parses == s3.cold_parses + 1);
  auto meta_v2 = M360Archive::ReadLayeredMetaFile(path, "shader_seed/415608C3.xsh");
  REQUIRE(meta_v2);
  CHECK(std::string(meta_v2->begin(), meta_v2->end()) == "SEED_V2");

  // Modifying content with the exact same file size + advanced mtime also invalidates the cache.
  const auto old_mtime = std::filesystem::last_write_time(path);
  WriteSyntheticM360(path,
                     {
                         {"game", "default.xex", payload, "lz4"},
                         {"game", "extra.bin", "NEW_ENTRY_PAYLOAD"},
                         {"meta", "shader_seed/415608C3.xsh", "SEED_V3"},
                     });
  std::filesystem::last_write_time(path, old_mtime + std::chrono::seconds(2));
  auto a_touched = M360Archive::Open(path);
  REQUIRE(a_touched);
  CHECK(a_touched->get() != a_resized->get());
  const M360OpenCacheStats s5 = M360Archive::GetOpenCacheStats();
  CHECK(s5.cold_parses == s4.cold_parses + 1);
  auto meta_v3 = M360Archive::ReadLayeredMetaFile(path, "shader_seed/415608C3.xsh");
  REQUIRE(meta_v3);
  CHECK(std::string(meta_v3->begin(), meta_v3->end()) == "SEED_V3");

  // Concurrent Open() storm from 8 threads on a brand-new archive shares a single live instance.
  const auto race_path = WriteSyntheticM360(
      GetTemp() / "concurrent_open.m360", {{"game", "default.xex", "CONCURRENT_OPEN_DATA"}});
  constexpr size_t kThreads = 8;
  std::array<std::shared_ptr<M360Archive>, kThreads> results{};
  std::atomic<size_t> ready{0};
  std::atomic<bool> go{false};
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (size_t t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t] {
      ready.fetch_add(1, std::memory_order_acq_rel);
      while (!go.load(std::memory_order_acquire)) {
      }
      auto opened = M360Archive::Open(race_path);
      if (opened) {
        results[t] = std::move(*opened);
      }
    });
  }
  while (ready.load(std::memory_order_acquire) < kThreads) {
  }
  go.store(true, std::memory_order_release);
  for (auto& th : threads) th.join();
  REQUIRE(results[0] != nullptr);
  for (size_t t = 1; t < kThreads; ++t) {
    CHECK(results[t].get() == results[0].get());
  }
}

#if defined(__APPLE__)
REX_TEST_CASE_METHOD(
    Fixture,
    "M360 v2 LZ4 block LRU cache stays strictly bounded and accelerates clustered and sequential reads",
    "[filesystem][m360]") {
  // Build a highly compressible 10 MiB payload (160 x 64 KiB blocks) so every block is LZ4-coded.
  std::string data;
  data.reserve(10 * 1024 * 1024);
  for (size_t i = 0; data.size() < 10 * 1024 * 1024; ++i) {
    data += std::format("zone/mp_tomb/asset_{:06d}_shader_vertex_stream_block_payload_0123456789\n",
                        i % 2048);
  }
  data.resize(10 * 1024 * 1024);

  const auto path =
      WriteSyntheticM360(GetTemp() / "lz4_cache_perf.m360", {{"game", "packed.ff", data, "lz4"}});
  auto opened = M360Archive::Open(path);
  REQUIRE(opened);
  const M360Archive& archive = **opened;
  const M360Entry& entry = archive.GetEntries().front();
  REQUIRE(entry.stored_size < entry.size / 2);

  // 1) Clustered random 4 KiB reads inside a 2 MiB (32-block) hot window: uncached vs warm cached.
  constexpr size_t kClusterBytes = 2 * 1024 * 1024;
  constexpr size_t kReadSize = 4096;
  constexpr int kUncachedIters = 256;
  constexpr int kCachedIters = 10000;
  std::mt19937_64 rng(2026);
  std::vector<u64> offsets(kCachedIters);
  for (u64& off : offsets) {
    off = rng() % (kClusterBytes - kReadSize);
  }

  std::vector<u8> buf(kReadSize);
  using clock = std::chrono::steady_clock;

  // Baseline: force a cold LZ4 block decompression on every read (pre-cache behavior).
  double uncached_total_us = 0.0;
  for (int i = 0; i < kUncachedIters; ++i) {
    archive.ClearBlockCache();
    const auto t0 = clock::now();
    auto r = archive.ReadSlice(entry, offsets[i], buf);
    const auto t1 = clock::now();
    REQUIRE(r);
    REQUIRE(*r == kReadSize);
    REQUIRE(std::memcmp(buf.data(), data.data() + offsets[i], kReadSize) == 0);
    uncached_total_us += std::chrono::duration<double, std::micro>(t1 - t0).count();
  }
  const double uncached_us = uncached_total_us / kUncachedIters;

  // Warm the 32-block cluster, then time 10,000 clustered random 4 KiB reads.
  archive.ClearBlockCache();
  for (u64 off = 0; off < kClusterBytes; off += kM360DefaultBlockSize) {
    REQUIRE(archive.ReadSlice(entry, off, buf));
  }
  const M360BlockCacheStats before_warm = archive.GetBlockCacheStats();
  bool warm_ok = true;
  const auto warm_t0 = clock::now();
  for (int i = 0; i < kCachedIters; ++i) {
    auto r = archive.ReadSlice(entry, offsets[i], buf);
    if (!r || *r != kReadSize) {
      warm_ok = false;
      break;
    }
  }
  const auto warm_t1 = clock::now();
  REQUIRE(warm_ok);
  for (int i = 0; i < 256; ++i) {
    REQUIRE(SliceMatches(archive, entry, data, offsets[i], kReadSize));
  }
  const M360BlockCacheStats after_warm = archive.GetBlockCacheStats();
  const double cached_us =
      std::chrono::duration<double, std::micro>(warm_t1 - warm_t0).count() / kCachedIters;
  const double clustered_speedup = uncached_us / std::max(cached_us, 1e-6);

  // Every read in the warm 2 MiB cluster must hit RAM (zero misses).
  CHECK(after_warm.misses == before_warm.misses);
  CHECK(after_warm.hits >= before_warm.hits + kCachedIters);
  CHECK(after_warm.cached_blocks <= kM360BlockCacheMaxSlots);
  CHECK(after_warm.cached_bytes <= kM360BlockCacheBytes);

  // 2) Sequential 4 KiB reads across 4 MiB (1024 reads -> 64 decompressions + 960 RAM hits).
  constexpr size_t kSeqBytes = 4 * 1024 * 1024;
  constexpr size_t kSeqReads = kSeqBytes / kReadSize;
  std::vector<u8> seq_out(kSeqBytes);
  archive.ClearBlockCache();
  bool seq_ok = true;
  const auto seq_t0 = clock::now();
  for (u64 off = 0; off < kSeqBytes; off += kReadSize) {
    auto r = archive.ReadSlice(entry, off, std::span<u8>(seq_out.data() + off, kReadSize));
    if (!r || *r != kReadSize) {
      seq_ok = false;
      break;
    }
  }
  const auto seq_t1 = clock::now();
  REQUIRE(seq_ok);
  CHECK(std::memcmp(seq_out.data(), data.data(), kSeqBytes) == 0);
  const double seq_us =
      std::chrono::duration<double, std::micro>(seq_t1 - seq_t0).count() / kSeqReads;
  const double seq_speedup = uncached_us / std::max(seq_us, 1e-6);

  // 3) Eviction & strict memory bound verification across all 10 MiB (160 blocks > 64 slots).
  for (u64 off = 0; off < data.size(); off += kM360DefaultBlockSize) {
    REQUIRE(SliceMatches(archive, entry, data, off + 13, 512));
  }
  const M360BlockCacheStats after_evict = archive.GetBlockCacheStats();
  CHECK(after_evict.evictions > 0);
  CHECK(after_evict.cached_blocks <= kM360BlockCacheMaxSlots);
  CHECK(after_evict.cached_bytes <= kM360BlockCacheBytes);

  // 4) Multi-thread concurrent clustered + evicting stress (8 threads, 100% byte-identical).
  std::atomic<bool> mt_ok{true};
  std::vector<std::thread> reader_threads;
  reader_threads.reserve(8);
  for (u32 t = 0; t < 8; ++t) {
    reader_threads.emplace_back([&, t] {
      std::mt19937_64 trng(5000 + t);
      for (int i = 0; i < 600 && mt_ok.load(std::memory_order_relaxed); ++i) {
        const bool clustered = (i % 3) != 0;
        const u64 max_off = clustered ? kClusterBytes : data.size();
        const u64 off = trng() % max_off;
        const size_t len = (i % 7 == 0) ? kM360DefaultBlockSize : (1 + trng() % 8192);
        if (!SliceMatches(archive, entry, data, off, len)) {
          mt_ok.store(false, std::memory_order_relaxed);
        }
      }
    });
  }
  for (auto& th : reader_threads) th.join();
  CHECK(mt_ok.load());
  const M360BlockCacheStats after_mt = archive.GetBlockCacheStats();
  CHECK(after_mt.cached_blocks <= kM360BlockCacheMaxSlots);
  CHECK(after_mt.cached_bytes <= kM360BlockCacheBytes);

  std::printf("[m360-cache] lz4 4K uncached %6.2f us/read | clustered cached %5.3f us/read "
              "(%5.1fx faster) | seq 4K %5.2f us/read (%4.1fx faster) | "
              "cache=%zu/%zu slots, %zu/%zu bytes\n",
              uncached_us, cached_us, clustered_speedup, seq_us, seq_speedup,
              after_mt.cached_blocks, kM360BlockCacheMaxSlots, after_mt.cached_bytes,
              kM360BlockCacheBytes);

  CHECK(clustered_speedup > 5.0);
  CHECK(cached_us < 2.0);
  CHECK(seq_speedup > 5.0);

  archive.ClearBlockCache();
  const M360BlockCacheStats cleared = archive.GetBlockCacheStats();
  CHECK(cleared.cached_blocks == 0);
  CHECK(cleared.cached_bytes == 0);
  CHECK(cleared.hits == 0);
  CHECK(cleared.misses == 0);
}

REX_TEST_CASE_METHOD(Fixture, "M360 v2 compression ratio and throughput on mixed data",
                     "[filesystem][m360][m360-bench]") {
  const std::string data = MakeMixedData(48 * 1024 * 1024, 2026);
  const auto bench = [&](const std::string& codec) {
    const auto path = WriteSyntheticM360(GetTemp() / std::format("bench_{}.m360", codec),
                                         {{"game", "data.bin", data, codec}});
    auto archive = M360Archive::Open(path);
    REQUIRE(archive);
    const M360Entry& e = (*archive)->GetEntries().front();
    std::vector<u8> buf(kM360DefaultBlockSize);
    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();
    for (u64 off = 0; off < e.size; off += buf.size()) {
      REQUIRE((*archive)->ReadSlice(e, off, buf));
    }
    const auto t1 = clock::now();
    std::mt19937_64 rng(5);
    std::vector<u8> small(4096);
    constexpr int kRandomReads = 20000;
    for (int i = 0; i < kRandomReads; ++i) {
      REQUIRE((*archive)->ReadSlice(e, rng() % e.size, small));
    }
    const auto t2 = clock::now();
    constexpr size_t kClusterBytes = 2 * 1024 * 1024;
    for (int i = 0; i < kRandomReads; ++i) {
      REQUIRE((*archive)->ReadSlice(e, rng() % (kClusterBytes - small.size()), small));
    }
    const auto t3 = clock::now();
    const double seq_s = std::chrono::duration<double>(t1 - t0).count();
    const double rnd_us = std::chrono::duration<double, std::micro>(t2 - t1).count() / kRandomReads;
    const double clu_us = std::chrono::duration<double, std::micro>(t3 - t2).count() / kRandomReads;
    std::printf("[m360-bench] %-5s stored %6.2f%% of %zu bytes | 64K sequential %7.0f MB/s | "
                "4K random %6.2f us/read | 4K clustered(2M) %5.3f us/read\n",
                codec.c_str(), 100.0 * static_cast<double>(e.stored_size) / e.size, data.size(),
                static_cast<double>(e.size) / seq_s / 1e6, rnd_us, clu_us);
    return e.stored_size;
  };
  CHECK(bench("none") == data.size());
  CHECK(bench("zlib") < data.size());
  CHECK(bench("lz4") < data.size());
}
#endif

namespace {

// A TOC shaped like a real game: one big res/ folder of textures (the hot, wide directory), a
// nested folder, a few root files, and one update-slice overlay of a game-slice name.
std::vector<SynthEntry> LookupTocEntries(size_t textures) {
  std::vector<SynthEntry> entries;
  for (size_t i = 0; i < textures; ++i) {
    entries.push_back({"game", std::format("res/tex_{:05}.png", i), std::format("tex{}", i)});
  }
  for (size_t i = 0; i < 100; ++i) {
    entries.push_back({"game", std::format("res/Sub Dir/Item_{:03}.bin", i), std::format("item{}", i)});
  }
  entries.push_back({"game", "default.xex", "XEX"});
  entries.push_back({"game", "res/shared.txt", "FROM_GAME"});
  entries.push_back({"update", "res/shared.txt", "FROM_UPDATE"});
  entries.push_back({"update", "res/only_update.txt", "ONLY_UPDATE"});
  return entries;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "M360 VFS lookups resolve every spelling of a path and miss cleanly",
                     "[filesystem][m360][lookup]") {
  const auto archive_path = WriteSyntheticM360(GetTemp() / "lookup.m360", LookupTocEntries(4000));
  REQUIRE(GetFileSystem().ConfigureStandardMounts(archive_path, {}, MountFlags::kNone));

  // Every spelling of one file names the same node: case, slash direction, doubled and
  // trailing separators, "." and "..", device aliases.
  for (const char* spelling : {
           "game:\\res\\tex_01234.png",
           "GAME:\\RES\\TEX_01234.PNG",
           "game:/res/tex_01234.png",
           "game:\\\\res\\\\tex_01234.png",
           "game:\\res\\.\\tex_01234.png",
           "game:\\res\\Sub Dir\\..\\tex_01234.png",
           "d:\\Res\\Tex_01234.Png",
           "\\Device\\Harddisk0\\Partition1\\res\\tex_01234.png",
           "\\DEVICE\\HARDDISK0\\PARTITION1\\RES\\TEX_01234.PNG",
       }) {
    INFO(spelling);
    auto stat = GetFileSystem().Stat(spelling);
    REQUIRE(stat);
    CHECK(stat->size == 7);
    CHECK(ReadText(*Open(spelling).file) == "tex1234");
  }
  CHECK(GetFileSystem().Stat("game:\\res\\Sub Dir\\item_099.BIN"));
  CHECK(GetFileSystem().Stat("game:\\res\\"));           // trailing separator, a directory
  CHECK(GetFileSystem().Stat("game:\\res\\Sub Dir\\/"));
  CHECK(GetFileSystem().Stat("game:\\"));

  // Misses: the mipmap probe every texture makes, a miss in a missing folder, and a file used
  // as a folder.
  const auto code_of_open = [&](std::string_view path) {
    auto opened = GetFileSystem().Open(path, {});
    REQUIRE_FALSE(opened);
    return CodeOf(opened.error());
  };
  CHECK(code_of_open("game:\\res\\tex_01234_MipmapLevel2.png") == FileSystemError::kNotFound);
  CHECK(code_of_open("GAME:\\RES\\TEX_01234_MIPMAPLEVEL2.PNG") == FileSystemError::kNotFound);
  CHECK(code_of_open("game:\\nope\\tex_01234.png") == FileSystemError::kPathNotFound);
  CHECK(code_of_open("game:\\res\\tex_01234.png\\child") == FileSystemError::kPathNotFound);
  CHECK(code_of_open("game:\\res\\tex_04000.png") == FileSystemError::kNotFound);
  CHECK_FALSE(GetFileSystem().Stat("game:\\res\\tex_01234_MipmapLevel2.png"));
  CHECK_FALSE(GetFileSystem().Stat("nomount:\\res\\tex_01234.png"));
}

REX_TEST_CASE_METHOD(Fixture, "M360 update: overlays are separate from game: in one archive",
                     "[filesystem][m360][lookup]") {
  const auto archive_path = WriteSyntheticM360(GetTemp() / "overlay.m360", LookupTocEntries(64));
  REQUIRE(GetFileSystem().ConfigureStandardMounts(archive_path, {}, MountFlags::kNone));

  CHECK(ReadText(*Open("game:\\res\\SHARED.txt").file) == "FROM_GAME");
  CHECK(ReadText(*Open("update:\\RES\\shared.TXT").file) == "FROM_UPDATE");
  CHECK(ReadText(*Open("update:\\res\\only_update.txt").file) == "ONLY_UPDATE");
  CHECK_FALSE(GetFileSystem().Stat("game:\\res\\only_update.txt"));
  CHECK_FALSE(GetFileSystem().Stat("update:\\res\\tex_00001.png"));
}

REX_TEST_CASE_METHOD(Fixture, "M360 provider resolves 4000 names through the child index",
                     "[filesystem][m360][lookup]") {
  const auto archive_path = WriteSyntheticM360(GetTemp() / "provider.m360", LookupTocEntries(4000));
  auto archive = M360Archive::Open(archive_path);
  REQUIRE(archive);
  MountEntry entry{"\\Device\\Harddisk0\\Partition1", ProviderType::kM360Archive, archive_path,
                   MountFlags::kNone, {}, "game"};
  auto provider = M360Provider::CreateFromArchive(entry, *archive);
  REQUIRE(provider);
  Provider& p = **provider;
  for (size_t i = 0; i < 4000; i += 7) {
    const std::string name = std::format("tex_{:05}.png", i);
    Node* exact = p.Resolve("res\\" + name);
    REQUIRE(exact);
    CHECK(exact->GetName() == name);
    CHECK(p.Resolve("\\RES/" + name) == exact);
    CHECK(p.Resolve("//res//" + name + "//") == exact);
    CHECK_FALSE(p.Resolve("res\\" + name + "_MipmapLevel2.png"));
  }
  CHECK(p.Resolve("") == &p.GetRoot());
  CHECK(p.Resolve("\\") == &p.GetRoot());
  CHECK(p.Resolve("res\\sub dir\\ITEM_005.bin"));
  CHECK_FALSE(p.Resolve("res\\sub dir\\item_100.bin"));
}

REX_TEST_CASE_METHOD(Fixture, "Wide host folder index follows create, rename and delete",
                     "[filesystem][lookup]") {
  for (int i = 0; i < 48; ++i) {
    WriteHost(GetTemp() / std::format("File_{:02}.txt", i), std::format("v{}", i));
  }
  MountTemp("\\Device\\Wide");
  auto& fs = GetFileSystem();
  CHECK(ReadText(*Open("\\Device\\Wide\\FILE_17.TXT").file) == "v17");

  REQUIRE(fs.Rename("\\Device\\Wide\\File_17.txt", "\\Device\\Wide\\Renamed.txt", false));
  CHECK_FALSE(fs.Stat("\\Device\\Wide\\file_17.txt"));
  CHECK(ReadText(*Open("\\Device\\Wide\\RENAMED.TXT").file) == "v17");

  REQUIRE(fs.Remove("\\Device\\Wide\\File_03.txt"));
  CHECK_FALSE(fs.Stat("\\Device\\Wide\\file_03.txt"));
  CHECK(fs.Stat("\\Device\\Wide\\file_04.txt"));

  OpenOptions create;
  create.access = Access::kReadAccess | Access::kWriteAccess;
  create.disposition = Disposition::kCreate;
  { auto made = Open("\\Device\\Wide\\Brand_New.bin", create); }
  CHECK(fs.Stat("\\Device\\Wide\\BRAND_NEW.BIN"));

  // A removed name can be taken again by a different spelling.
  REQUIRE(fs.Rename("\\Device\\Wide\\Brand_New.bin", "\\Device\\Wide\\file_03.TXT", false));
  CHECK(fs.Stat("\\Device\\Wide\\FILE_03.txt"));
  CHECK_FALSE(fs.Stat("\\Device\\Wide\\brand_new.bin"));
}

// Lookup microbenchmark: 100k positive and 100k negative lookups on a 4,000+ entry TOC, through
// the raw provider and the FileSystem. Prints ns/lookup; run with [lookup-bench].
REX_TEST_CASE_METHOD(Fixture, "M360 lookup microbenchmark", "[filesystem][m360][lookup-bench]") {
  constexpr size_t kTextures = 4000;
  constexpr int kLookups = 100000;
  const auto archive_path =
      WriteSyntheticM360(GetTemp() / "lookup_bench.m360", LookupTocEntries(kTextures));
  auto archive = M360Archive::Open(archive_path);
  REQUIRE(archive);
  MountEntry entry{"\\Device\\Harddisk0\\Partition1", ProviderType::kM360Archive, archive_path,
                   MountFlags::kNone, {}, "game"};
  auto provider = M360Provider::CreateFromArchive(entry, *archive);
  REQUIRE(provider);
  REQUIRE(GetFileSystem().ConfigureStandardMounts(archive_path, {}, MountFlags::kNone));

  std::vector<std::string> hit_rel, miss_rel, hit_guest, miss_guest;
  for (size_t i = 0; i < kTextures; ++i) {
    const std::string stem = std::format("tex_{:05}", i);
    hit_rel.push_back("\\res\\" + stem + ".png");
    miss_rel.push_back("\\res\\" + stem + "_MipmapLevel2.png");
    hit_guest.push_back("GAME:\\res\\" + stem + ".PNG");
    miss_guest.push_back("GAME:\\res\\" + stem + "_MipmapLevel2.png");
  }
  using clock = std::chrono::steady_clock;
  const auto ns_per = [&](auto&& fn) {
    const auto t0 = clock::now();
    for (int i = 0; i < kLookups; ++i) {
      fn(static_cast<size_t>(i) % kTextures);
    }
    return std::chrono::duration<double, std::nano>(clock::now() - t0).count() / kLookups;
  };
  Provider& p = **provider;
  size_t found = 0;
  const double provider_hit = ns_per([&](size_t i) { found += p.Resolve(hit_rel[i]) != nullptr; });
  const double provider_miss = ns_per([&](size_t i) { found += p.Resolve(miss_rel[i]) != nullptr; });
  IFileSystem& fs = GetFileSystem();
  const double fs_stat_hit = ns_per([&](size_t i) { found += fs.Stat(hit_guest[i]).has_value(); });
  const double fs_stat_miss = ns_per([&](size_t i) { found += fs.Stat(miss_guest[i]).has_value(); });
  const double fs_open_hit = ns_per([&](size_t i) { found += fs.Open(hit_guest[i], {}).has_value(); });
  const double fs_open_miss =
      ns_per([&](size_t i) { found += fs.Open(miss_guest[i], {}).has_value(); });
  CHECK(found == static_cast<size_t>(kLookups) * 3);  // every hit found, every miss missed
  std::printf(
      "[lookup-bench] %d lookups, %zu-entry res/ | provider hit %7.1f ns, miss %7.1f ns | "
      "Stat hit %7.1f ns, miss %7.1f ns | Open hit %7.1f ns, miss %7.1f ns\n",
      kLookups, kTextures, provider_hit, provider_miss, fs_stat_hit, fs_stat_miss, fs_open_hit,
      fs_open_miss);
}

}  // namespace rex::filesystem::test
