// SPDX-License-Identifier: 0BSD
/**
 * @file        tests/unit/kernel/xhttp_url_test.cpp
 * @brief       XHttp URL crack/create helpers
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <string>

#include "kernel_fixture.h"
#include "xam/xhttp_url.h"

using namespace rex::xam;

REX_TEST_CASE("xhttp: ParseUrl splits scheme host port path extra", "[xam][net]") {
  std::string u = "https://user:pw@example.com:8443/a/b?x=1";
  UrlParts p;
  REQUIRE(ParseUrl(u, p));
  CHECK(p.scheme_id == 2);
  CHECK(p.port == 8443);
  CHECK(u.substr(p.host.off, p.host.len) == "example.com");
  CHECK(u.substr(p.user.off, p.user.len) == "user");
  CHECK(u.substr(p.pass.off, p.pass.len) == "pw");
  CHECK(u.substr(p.path.off, p.path.len) == "/a/b");
  CHECK(u.substr(p.extra.off, p.extra.len) == "?x=1");
}

REX_TEST_CASE("xhttp: ParseUrl defaults and rejects", "[xam][net]") {
  UrlParts p;
  REQUIRE(ParseUrl("http://h", p));
  CHECK(p.port == 80);
  CHECK(p.path.len == 0);
  REQUIRE(ParseUrl("HTTPS://h/", p));
  CHECK(p.port == 443);
  CHECK_FALSE(ParseUrl("ftp://h/", p));
  CHECK_FALSE(ParseUrl("nourl", p));
  CHECK_FALSE(ParseUrl("http://h:99999/", p));
  CHECK_FALSE(ParseUrl("http:///x", p));
}

REX_TEST_CASE("xhttp: BuildUrl omits the default port and round trips", "[xam][net]") {
  CHECK(BuildUrl(1, "", "h", 80, "", "", "/p", "?q") == "http://h/p?q");
  CHECK(BuildUrl(2, "https", "h", 8443, "u", "w", "/p", "") == "https://u:w@h:8443/p");
}

REX_TEST_CASE("xhttp: CrackUrl points into the URL and CreateUrl rebuilds it", "[xam][net]") {
  rex::test::KernelFixture fixture;
  fixture.RunOnGuestThread([](rex::test::Caller& c) {
    const std::string text = "http://example.com:8080/a?b";
    const u32 url = c.AllocString(text);
    const u32 comps = c.Alloc(60);
    c.Store32(comps, 60);
    for (u32 off : {8u, 20u, 32u, 40u, 48u, 56u}) {
      c.Store32(comps + off, 1);  // no buffer, nonzero length: point into the URL
    }
    REQUIRE(c.XAM("NetDll_XHttpCrackUrl", {0, url, 0, 0, comps}) == 1);
    CHECK(c.Load32(comps + 12) == 1);
    CHECK((c.Load32(comps + 24) >> 16) == 8080);
    CHECK(c.Load32(comps + 16) == url + 7);
    CHECK(c.Load32(comps + 20) == 11);
    CHECK(c.Load32(comps + 44) == url + 23);
    CHECK(c.Load32(comps + 48) == 2);
    CHECK(c.Load32(comps + 28) == 0);  // no user: null, so CreateUrl does not read past it

    const u32 out = c.Alloc(64);
    const u32 len = c.Alloc(4);
    c.Store32(len, 4);
    CHECK(c.XAM("NetDll_XHttpCreateUrl", {0, comps, 0, out, len}) == 0);
    CHECK(c.Load32(len) == text.size() + 1);
    c.Store32(len, 64);
    REQUIRE(c.XAM("NetDll_XHttpCreateUrl", {0, comps, 0, out, len}) == 1);
    CHECK(c.Load32(len) == text.size());
    CHECK(c.Load32(out) == 0x68747470);  // "http"

    CHECK(c.XAM("NetDll_XHttpOpen", {0, 0, 0, 0, 0, 0}) == 0);
    CHECK(c.XAM("NetDll_WSAGetLastError") == 12007);
  });
}
