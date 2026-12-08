// SPDX-License-Identifier: 0BSD
/**
 * @file        tests/unit/kernel/crypt_backfill_test.cpp
 * @brief       SHA-224, AES-CTR, ModExp and XeKeys results ported from the stub backfill
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <string>
#include <vector>

#include "kernel_fixture.h"

using rex::test::Caller;
using rex::test::CopyToGuest;
using rex::test::KernelFixture;
using rex::test::ReadBytes;

namespace {
std::string Hex(const std::vector<u8>& bytes) {
  std::string hex;
  for (u8 byte : bytes) {
    hex += "0123456789abcdef"[byte >> 4];
    hex += "0123456789abcdef"[byte & 15];
  }
  return hex;
}

u32 StoreQwords(Caller& c, std::initializer_list<u64> words) {
  const u32 address = c.Alloc(static_cast<u32>(words.size() * 8));
  u32 offset = 0;
  for (u64 word : words) {
    c.Store32(address + offset, static_cast<u32>(word >> 32));
    c.Store32(address + offset + 4, static_cast<u32>(word));
    offset += 8;
  }
  return address;
}

u64 LoadQword(Caller& c, u32 address) {
  return (static_cast<u64>(c.Load32(address)) << 32) | c.Load32(address + 4);
}
}  // namespace

REX_TEST_CASE("SHA224 runs on the SHA256 streaming exports with its own IV", "[kernel][crypt]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const std::array<std::pair<std::string, std::string>, 2> vectors = {{
        {"", "d14a028c2a3a2bc9476102bb288234c415a2b01f828ea62ac5b3e42f"},
        {"abc", "23097d223405d8228642a477bda255b32aadbce4bda0b3f7e36c9da7"},
    }};
    for (const auto& [message, expected] : vectors) {
      const u32 state = c.Alloc(0x100);
      const u32 digest = c.Alloc(32);
      c.Kernel("XeCryptSha224Init", {state});
      if (!message.empty()) {
        c.Kernel("XeCryptSha256Update", {state, c.AllocString(message), message.size()});
      }
      c.Kernel("XeCryptSha256Final", {state, digest, 28});
      CHECK(Hex(ReadBytes(c, digest, 28)) == expected);
    }
  });
}

REX_TEST_CASE("AES-CTR matches NIST SP 800-38A F.5.1 and advances the counter", "[kernel][crypt]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u8 kKey[] = {0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6,
                           0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c};
    constexpr u8 kCounter[] = {0xf0, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7,
                               0xf8, 0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff};
    constexpr u8 kPlain[] = {0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96,
                             0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a};
    const u32 state = c.Alloc(0x200);
    const u32 counter = CopyToGuest(c, kCounter);
    const u32 out = c.Alloc(16);
    c.Kernel("XeCryptAesKey", {state, CopyToGuest(c, kKey)});
    c.Kernel("XeCryptAesCtr", {state, CopyToGuest(c, kPlain), 16, out, counter});
    CHECK(Hex(ReadBytes(c, out, 16)) == "874d6191b620e3261bef6864990db6ce");
    CHECK(Hex(ReadBytes(c, counter + 13, 3)) == "fdff00");
  });
}

REX_TEST_CASE("ModExp known answers, even modulus refused, in place over base", "[kernel][crypt]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 out = StoreQwords(c, {0});
    CHECK(c.Kernel("XeCryptBnQwNeModExp",
                   {out, StoreQwords(c, {4}), StoreQwords(c, {13}), StoreQwords(c, {497}), 1}) == 1);
    CHECK(LoadQword(c, out) == 445);  // 4^13 mod 497
    CHECK(c.Kernel("XeCryptBnQwNeModExp",
                   {out, StoreQwords(c, {4}), StoreQwords(c, {13}), StoreQwords(c, {496}), 1}) == 0);
    CHECK(LoadQword(c, out) == 0);

    // pow(b, e, m) with qwords low first.
    const u32 buf = StoreQwords(c, {0xfedcba9876543210ull, 0x0123456789abcdefull});
    CHECK(c.Kernel("XeCryptBnQwNeModExp",
                   {buf, buf, StoreQwords(c, {0x10001, 1}),
                    StoreQwords(c, {0xb492b66be98f5c7bull, 0xc3a5c85c97cb3127ull}), 2}) == 1);
    CHECK(LoadQword(c, buf) == 0xb3777f54a32a81f7ull);
    CHECK(LoadQword(c, buf + 8) == 0x288cbaf29777ac5full);
  });
}

REX_TEST_CASE("XeKeys DES using an obscured key matches plain DES with the clear key",
              "[kernel][crypt]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    constexpr u8 kKey[16] = {0x13, 0x34, 0x57, 0x79, 0x9B, 0xBC, 0xDF, 0xF1,
                             0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF};
    constexpr u8 kPlain[16] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF,
                               0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF};
    const u32 obscured = c.Alloc(16);
    REQUIRE(c.Kernel("XeKeysObscureKey", {CopyToGuest(c, kKey), obscured}) == 0);

    const u32 out = c.Alloc(16);
    const u32 feed = c.Alloc(8);
    REQUIRE(c.Kernel("XeKeysDesCbcUsingKey",
                     {obscured, CopyToGuest(c, kPlain), 16, out, feed, 1}) == 0);
    const u32 state = c.Alloc(0x100);
    const u32 expected = c.Alloc(16);
    const u32 expected_feed = c.Alloc(8);
    c.Kernel("XeCryptDesKey", {state, CopyToGuest(c, kKey)});
    c.Kernel("XeCryptDesCbc", {state, CopyToGuest(c, kPlain), 16, expected, expected_feed, 1});
    CHECK(ReadBytes(c, out, 16) == ReadBytes(c, expected, 16));
    CHECK(ReadBytes(c, feed, 8) == ReadBytes(c, expected_feed, 8));

    std::array<u8, 24> three{};
    std::copy(std::begin(kKey), std::end(kKey), three.begin());
    std::copy(kKey, kKey + 8, three.begin() + 16);
    const u32 feed3 = c.Alloc(8);
    REQUIRE(c.Kernel("XeKeysDes2CbcUsingKey",
                     {obscured, CopyToGuest(c, kPlain), 16, out, feed3, 1}) == 0);
    const u32 expected_feed3 = c.Alloc(8);
    c.Kernel("XeCryptDes3Key", {state, CopyToGuest(c, three)});
    c.Kernel("XeCryptDes3Cbc", {state, CopyToGuest(c, kPlain), 16, expected, expected_feed3, 1});
    CHECK(ReadBytes(c, out, 16) == ReadBytes(c, expected, 16));

    CHECK(c.Kernel("XeKeysDesCbcUsingKey", {obscured, CopyToGuest(c, kPlain), 12, out, feed, 1}) ==
          0xC000000D);
    CHECK(c.Kernel("XeKeysDesCbc", {0, CopyToGuest(c, kPlain), 16, out, feed, 1}) == 0xC0000001);
  });
}

REX_TEST_CASE("XeKeysAesCbc encrypts with key 0x19 only", "[kernel][crypt]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    std::array<u8, 32> plain{};
    const u32 out = c.Alloc(32);
    const u32 feed = c.Alloc(16);
    CHECK(c.Kernel("XeKeysAesCbc", {0x18, CopyToGuest(c, plain), 32, out, feed, 1}) == 0xC0000001);
    CHECK(c.Kernel("XeKeysAesCbc", {0x19, CopyToGuest(c, plain), 31, out, feed, 1}) == 0xC8000004);
    REQUIRE(c.Kernel("XeKeysAesCbc", {0x19, CopyToGuest(c, plain), 32, out, feed, 1}) == 0);
    const u32 back = c.Alloc(32);
    const u32 feed2 = c.Alloc(16);
    REQUIRE(c.Kernel("XeKeysAesCbc", {0x19, out, 32, back, feed2, 0}) == 0);
    CHECK(ReadBytes(c, back, 32) == std::vector<u8>(plain.begin(), plain.end()));
  });
}

REX_TEST_CASE("XeKeys queries answer with no console keys", "[kernel][crypt]") {
  KernelFixture fixture;
  fixture.RunOnGuestThread([](Caller& c) {
    const u32 out = c.Alloc(0x200);
    c.Store32(out, 0xFFFFFFFF);
    CHECK(c.Kernel("XeKeysGetStatus", {out}) == 0);
    CHECK(c.Load32(out) == 0);
    c.Store32(out, 0xFFFFFFFF);
    CHECK(c.Kernel("XeKeysExGetKey", {0x44, c.Alloc(16), out}) == 0xC0000225);
    CHECK(c.Load32(out) == 0);
    c.Store32(out, 0xFFFFFFFF);
    CHECK(c.Kernel("XeKeysGetConsoleCertificate", {out}) == 0xC0000001);
    CHECK(c.Load32(out) == 0);
    CHECK(c.Kernel("XeKeysSecurityInitialize") == 0);
    CHECK(c.Kernel("XeKeysFcrtSave") == 0xC0000022);
    CHECK(c.Kernel("XeKeysRevokeIsDeviceRevoked") == 0);
    CHECK(c.Kernel("XeKeysVerifyPIRSSignature") == 1);
    CHECK(c.Kernel("XeCryptBnDwLeDhEqualBase") == 0);
    CHECK(c.Kernel("DevAuthShouldAlwaysEnforce") == 0);
  });
}
