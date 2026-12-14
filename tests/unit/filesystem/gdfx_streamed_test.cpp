// SPDX-License-Identifier: BSD-3-Clause
/**
 * @file        tests/unit/filesystem/gdfx_streamed_test.cpp
 * @brief       Unit tests for zero-mmap pread() GDFX container loading and reading
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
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

#include "filesystem/container.h"
#include "filesystem/container_provider.h"
#include "filesystem/file_system.h"
#include "filesystem/fixture.h"

namespace rex::filesystem::test {

namespace {

constexpr u64 kSectorSize = 2048;
constexpr u64 kMagicSector = 32;
constexpr std::string_view kGdfxMagic = "MICROSOFT*XBOX*MEDIA";

void PutLE16(std::vector<u8>& buf, size_t offset, u16 value) {
  std::memcpy(buf.data() + offset, &value, sizeof(value));
}

void PutLE32(std::vector<u8>& buf, size_t offset, u32 value) {
  std::memcpy(buf.data() + offset, &value, sizeof(value));
}

struct GdfxEntrySpec {
  u16 left_ordinal = 0;
  u16 right_ordinal = 0;
  u32 sector = 0;
  u32 length = 0;
  u8 attributes = 0;
  std::string name;
};

size_t AppendEntry(std::vector<u8>& table, const GdfxEntrySpec& spec) {
  const size_t offset = table.size();
  const size_t raw_size = 14 + spec.name.size();
  const size_t aligned_size = static_cast<size_t>(RoundUpNonZero(u64{raw_size}, u64{4}));
  table.resize(offset + aligned_size, 0xFF);
  PutLE16(table, offset + 0, spec.left_ordinal);
  PutLE16(table, offset + 2, spec.right_ordinal);
  PutLE32(table, offset + 4, spec.sector);
  PutLE32(table, offset + 8, spec.length);
  table[offset + 12] = spec.attributes;
  table[offset + 13] = static_cast<u8>(spec.name.size());
  std::memcpy(table.data() + offset + 14, spec.name.data(), spec.name.size());
  return offset;
}

std::vector<u8> MakePattern(size_t size, u8 seed) {
  std::vector<u8> out(size);
  for (size_t i = 0; i < size; ++i) {
    out[i] = static_cast<u8>((i * 37u + seed) & 0xFFu);
  }
  return out;
}

std::filesystem::path WriteSyntheticGdfx(const std::filesystem::path& path, u64 game_offset,
                                         const std::vector<u8>& root_file_data,
                                         const std::vector<u8>& nested_file_data,
                                         const std::vector<u8>& big_file_data) {
  // Layout (relative to game_offset):
  //   sector 32: volume descriptor ("MICROSOFT*XBOX*MEDIA" + root_sector + root_size)
  //   sector 33: root directory table (entries: "sub" dir, "alpha.bin" left, "big.dat" right)
  //   sector 34: "sub" directory table (entry: "nested.txt")
  //   sector 35: alpha.bin data
  //   sector 36: nested.txt data
  //   sector 37..: big.dat data
  constexpr u32 kRootSector = 33;
  constexpr u32 kSubDirSector = 34;
  constexpr u32 kAlphaSector = 35;
  constexpr u32 kNestedSector = 36;
  constexpr u32 kBigSector = 37;

  std::vector<u8> sub_table;
  AppendEntry(sub_table, {.sector = kNestedSector,
                          .length = static_cast<u32>(nested_file_data.size()),
                          .attributes = 0x80,
                          .name = "nested.txt"});

  std::vector<u8> root_table;
  // Entry 0 (ordinal 0): "sub" directory, left -> alpha.bin, right -> big.dat
  const size_t sub_off = AppendEntry(root_table, {.sector = kSubDirSector,
                                                  .length = static_cast<u32>(sub_table.size()),
                                                  .attributes = 0x10,
                                                  .name = "sub"});
  const size_t alpha_off = AppendEntry(root_table, {.sector = kAlphaSector,
                                                    .length = static_cast<u32>(root_file_data.size()),
                                                    .attributes = 0x80,
                                                    .name = "alpha.bin"});
  const size_t big_off = AppendEntry(root_table, {.sector = kBigSector,
                                                  .length = static_cast<u32>(big_file_data.size()),
                                                  .attributes = 0x80,
                                                  .name = "big.dat"});
  PutLE16(root_table, sub_off + 0, static_cast<u16>(alpha_off / 4));
  PutLE16(root_table, sub_off + 2, static_cast<u16>(big_off / 4));

  const u64 big_sectors =
      big_file_data.empty() ? 1 : (RoundUpNonZero(u64{big_file_data.size()}, kSectorSize) / kSectorSize);
  const u64 total_size = game_offset + ((kBigSector + big_sectors) * kSectorSize);
  std::vector<u8> image(static_cast<size_t>(total_size), 0);

  const u64 volume_offset = game_offset + (kMagicSector * kSectorSize);
  std::memcpy(image.data() + volume_offset, kGdfxMagic.data(), kGdfxMagic.size());
  PutLE32(image, static_cast<size_t>(volume_offset + 20), kRootSector);
  PutLE32(image, static_cast<size_t>(volume_offset + 24), static_cast<u32>(root_table.size()));

  std::memcpy(image.data() + game_offset + (kRootSector * kSectorSize), root_table.data(),
              root_table.size());
  std::memcpy(image.data() + game_offset + (kSubDirSector * kSectorSize), sub_table.data(),
              sub_table.size());
  std::memcpy(image.data() + game_offset + (kAlphaSector * kSectorSize), root_file_data.data(),
              root_file_data.size());
  std::memcpy(image.data() + game_offset + (kNestedSector * kSectorSize), nested_file_data.data(),
              nested_file_data.size());
  std::memcpy(image.data() + game_offset + (kBigSector * kSectorSize), big_file_data.data(),
              big_file_data.size());

  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  REQUIRE(out.good());
  out.write(reinterpret_cast<const char*>(image.data()), static_cast<std::streamsize>(image.size()));
  REQUIRE(out.good());
  return path;
}

}  // namespace

REX_TEST_CASE("GDFX zero-mmap pread() path matches mmap() across enumeration, reads, and extract",
              "[filesystem][gdfx]") {
  TempFolder temp;
  const std::vector<u8> alpha = MakePattern(137, 0x11);
  const std::vector<u8> nested = MakePattern(519, 0x42);
  const std::vector<u8> big = MakePattern(11000, 0x7A);

  for (const u64 game_offset : {u64{0x00000000}, u64{0x0000FB20}}) {
    const auto iso_path =
        WriteSyntheticGdfx(temp.path / (game_offset == 0 ? "zero.iso" : "fb20.iso"), game_offset,
                           alpha, nested, big);

    auto mapped = Container::Open(iso_path);
    auto streamed = Container::OpenStreamed(iso_path);
    REQUIRE(mapped);
    REQUIRE(streamed);

    CHECK(streamed->GetType() == ContainerType::kGDFX);
    CHECK(streamed->GetHeader() == nullptr);
    CHECK(streamed->GetTotalSize() == mapped->GetTotalSize());
    REQUIRE(streamed->GetNodes().size() == mapped->GetNodes().size());

    // Directory enumeration must match mmap() node-for-node.
    for (size_t i = 0; i < mapped->GetNodes().size(); ++i) {
      const auto& m_node = mapped->GetNodes()[i];
      const auto& s_node = streamed->GetNodes()[i];
      CHECK(s_node.info.name == m_node.info.name);
      CHECK(s_node.info.size == m_node.info.size);
      CHECK(s_node.info.attributes == m_node.info.attributes);
      CHECK(s_node.parent == m_node.parent);
      CHECK(s_node.children == m_node.children);
      CHECK(streamed->GetNodePath(s_node) == mapped->GetNodePath(m_node));
    }

    // Nested file lookup, full read, partial/offset read, EOF, and empty View().
    const ContainerNode* s_nested = streamed->Find("sub\\nested.txt");
    const ContainerNode* m_nested = mapped->Find("sub\\nested.txt");
    REQUIRE(s_nested != nullptr);
    REQUIRE(m_nested != nullptr);
    CHECK(HasFlags(s_nested->info.attributes, FileAttributes::kReadOnly));
    CHECK(streamed->View(*s_nested).empty());
    CHECK_FALSE(mapped->View(*m_nested).empty());

    std::vector<u8> s_buf(nested.size());
    std::vector<u8> m_buf(nested.size());
    auto s_read = streamed->Read(*s_nested, 0, s_buf);
    auto m_read = mapped->Read(*m_nested, 0, m_buf);
    REQUIRE(s_read);
    REQUIRE(m_read);
    CHECK(*s_read == nested.size());
    CHECK(s_buf == m_buf);
    CHECK(s_buf == nested);

    // Partial/offset read across sector boundaries in big.dat.
    const ContainerNode* s_big = streamed->Find("big.dat");
    const ContainerNode* m_big = mapped->Find("big.dat");
    REQUIRE(s_big != nullptr);
    REQUIRE(m_big != nullptr);
    CHECK(streamed->View(*s_big).empty());

    std::vector<u8> s_slice(4099);
    std::vector<u8> m_slice(4099);
    auto s_part = streamed->Read(*s_big, 1999, s_slice);
    auto m_part = mapped->Read(*m_big, 1999, m_slice);
    REQUIRE(s_part);
    REQUIRE(m_part);
    CHECK(*s_part == s_slice.size());
    CHECK(s_slice == m_slice);

    // Read past EOF returns kEndOfFile.
    std::array<u8, 8> eof_buf{};
    auto eof_res = streamed->Read(*s_nested, nested.size(), eof_buf);
    REQUIRE_FALSE(eof_res);
    CHECK(CodeOf(eof_res.error()) == FileSystemError::kEndOfFile);

    // Extract works via pread() and matches byte-for-byte.
    const auto out_dir = temp.path / (game_offset == 0 ? "out_zero" : "out_fb20");
    REQUIRE(streamed->Extract(out_dir));
    std::ifstream f_nested(out_dir / "sub" / "nested.txt", std::ios::binary);
    std::vector<u8> extracted((std::istreambuf_iterator<char>(f_nested)),
                              std::istreambuf_iterator<char>());
    CHECK(extracted == nested);
  }
}

REX_TEST_CASE("GDFX zero-mmap pread() is thread-safe and enforces read-only access",
              "[filesystem][gdfx]") {
  TempFolder temp;
  const std::vector<u8> alpha = MakePattern(400, 0x22);
  const std::vector<u8> nested = MakePattern(900, 0x55);
  const std::vector<u8> big = MakePattern(16384, 0x99);
  const auto iso_path = WriteSyntheticGdfx(temp.path / "concurrent.iso", 0, alpha, nested, big);

  auto streamed = Container::OpenStreamed(iso_path);
  REQUIRE(streamed);
  const ContainerNode* big_node = streamed->Find("big.dat");
  REQUIRE(big_node != nullptr);

  // Concurrent stateless pread() calls from 4 threads.
  std::vector<std::thread> threads;
  std::array<bool, 4> ok{};
  for (size_t t = 0; t < 4; ++t) {
    threads.emplace_back([&, t] {
      bool all_good = true;
      for (size_t iter = 0; iter < 16; ++iter) {
        const u64 off = (t * 2500 + iter * 131) % (big.size() - 512);
        std::vector<u8> buf(512);
        auto res = streamed->Read(*big_node, off, buf);
        if (!res || *res != buf.size() ||
            !std::equal(buf.begin(), buf.end(), big.begin() + static_cast<std::ptrdiff_t>(off))) {
          all_good = false;
          break;
        }
      }
      ok[t] = all_good;
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  for (bool pass : ok) {
    CHECK(pass);
  }

  // Mount through FileSystem (ContainerProvider) and verify read-only write denial.
  FileSystem fs;
  MountEntry mount{.path = "game:", .type = ProviderType::kDiscImage, .source = iso_path};
  REQUIRE(fs.Mount(mount));

  OpenOptions create_opts;
  create_opts.access = Access::kWriteAccess;
  create_opts.disposition = Disposition::kCreate;
  auto create_res = fs.Open("game:\\new_file.bin", create_opts);
  REQUIRE_FALSE(create_res);
  CHECK(CodeOf(create_res.error()) == FileSystemError::kAccessDenied);

  OpenOptions read_opts;
  read_opts.access = Access::kReadAccess;
  read_opts.disposition = Disposition::kOpen;
  auto opened = fs.Open("game:\\sub\\nested.txt", read_opts);
  REQUIRE(opened);
  std::array<u8, 4> payload = {1, 2, 3, 4};
  auto write_res = opened->file->Write(payload, 0);
  REQUIRE_FALSE(write_res);
  CHECK(CodeOf(write_res.error()) == FileSystemError::kAccessDenied);

  // OpenStreamed rejects missing and non-GDFX files cleanly.
  auto missing = Container::OpenStreamed(temp.path / "does_not_exist.iso");
  REQUIRE_FALSE(missing);
  CHECK(CodeOf(missing.error()) == FileSystemError::kNotFound);

  const auto garbage_path = temp.path / "garbage.bin";
  {
    std::ofstream out(garbage_path, std::ios::binary);
    out.write("not a gdfx image", 16);
  }
  auto garbage = Container::OpenStreamed(garbage_path);
  REQUIRE_FALSE(garbage);
  CHECK(CodeOf(garbage.error()) == FileSystemError::kCorrupt);
}

}  // namespace rex::filesystem::test
