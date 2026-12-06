// SPDX-License-Identifier: 0BSD
// Several copies of one game on one machine (rex/instance_env.h): copy numbers, the display grid, own folders.

#include "rex_test.h"

#include <rex/instance_env.h>

REX_TEST_CASE("instance numbers are whole numbers in range", "[app][instance]") {
  CHECK(rex::ParseInstanceNumber("0", 0, 15) == 0);
  CHECK(rex::ParseInstanceNumber("15", 0, 15) == 15);
  CHECK(rex::ParseInstanceNumber("16", 0, 15) == -1);
  CHECK(rex::ParseInstanceNumber("-1", 0, 15) == -1);
  CHECK(rex::ParseInstanceNumber("2x", 0, 15) == -1);
  CHECK(rex::ParseInstanceNumber("", 0, 15) == -1);
  CHECK(rex::ParseInstanceNumber(nullptr, 0, 15) == -1);
  CHECK(rex::ParseInstanceNumber("8", 2, rex::kMaxInstanceCount) == 8);
  CHECK(rex::ParseInstanceNumber("9", 2, rex::kMaxInstanceCount) == -1);
}

REX_TEST_CASE("copies tile the display as a near-square grid", "[app][instance]") {
  const rex::InstanceRect area{0, 25, 1512, 957};
  // 2: side by side, full height.
  auto a = rex::InstanceTile(area, 0, 2), b = rex::InstanceTile(area, 1, 2);
  CHECK((a.x == 0 && a.y == 25 && a.w == 756 && a.h == 957));
  CHECK((b.x == 756 && b.y == 25 && b.w == 756 && b.h == 957));
  // 4: 2x2; copy 3 is bottom right.
  auto d = rex::InstanceTile(area, 3, 4);
  CHECK((d.x == 756 && d.y == 25 + 478 && d.w == 756 && d.h == 957 - 478));
  // 8: 3 columns, 3 rows; every tile inside the area, edges shared exactly.
  for (int count = 2; count <= rex::kMaxInstanceCount; ++count) {
    long covered = 0;
    for (int i = 0; i < count; ++i) {
      const auto t = rex::InstanceTile(area, i, count);
      CHECK(t.x >= area.x);
      CHECK(t.y >= area.y);
      CHECK(t.x + t.w <= area.x + area.w);
      CHECK(t.y + t.h <= area.y + area.h);
      covered += long(t.w) * t.h;
    }
    CHECK(covered <= long(area.w) * area.h);
  }
  auto last = rex::InstanceTile(area, 7, 8);
  CHECK((last.x == 504 && last.y == 25 + 638 && last.w == 504 && last.h == 957 - 638));
}

REX_TEST_CASE("each copy has its own folder below a root, once", "[app][instance]") {
  const std::filesystem::path root = "/support/bo2";
  CHECK(rex::InstanceFolder(root, 3) == root / "instances" / "3");
  CHECK(rex::InstanceFolder(root / "instances" / "3", 3) == root / "instances" / "3");
  CHECK(rex::InstanceFolder(root / "instances" / "3" / "", 3) == root / "instances" / "3");
  CHECK(rex::InstanceFolder(root / "instances" / "2", 3) == root / "instances" / "2" / "instances" / "3");
}

REX_TEST_CASE("Copies share the main folder (patch files live there)", "[instance]") {
  CHECK(rex::SharedFolder("/s/bo2/instances/1") == std::filesystem::path("/s/bo2"));
  CHECK(rex::SharedFolder("/s/bo2/instances/1/") == std::filesystem::path("/s/bo2"));
  CHECK(rex::SharedFolder(rex::InstanceFolder("/s/bo2", 0)) == std::filesystem::path("/s/bo2"));
  CHECK(rex::SharedFolder("/s/bo2") == std::filesystem::path("/s/bo2"));
  CHECK(rex::SharedFolder("/s/instances/x") == std::filesystem::path("/s/instances/x"));
}
