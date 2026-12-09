// SPDX-License-Identifier: 0BSD
#include "rex/graphics/metal/metal_archive_segments.h"
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>
using namespace rex::graphics::metal;
#define CHECK(x) do { if (!(x)) { std::cerr << "failed line " << __LINE__ << '\n'; std::abort(); } } while (0)

// One launch's saves: each save closes the open segment and the next adds go
// to NextArchiveSegmentPath of it.
static std::vector<std::string> SaveChunks(std::string first, int chunks) {
  std::vector<std::string> names;
  std::filesystem::path path = "/c/" + first;
  for (int i = 0; i < chunks; ++i) {
    names.push_back(path.filename().string());
    path = NextArchiveSegmentPath(path);
  }
  return names;
}

static std::vector<ArchiveSegmentName> Parse(const std::vector<std::string>& files) {
  std::vector<ArchiveSegmentName> out;
  for (const std::string& f : files) {
    auto n = ParseArchiveSegmentName(f, "k.ns1.seg");
    if (n) out.push_back(*n);
  }
  return out;
}

int main() {
  // Rollover: a clean-engine BO2 warm-up adds ~1,500 pipelines at ~125 KB
  // each; a segment rolled at kArchiveSegmentRollAdds stays under the cap.
  CHECK(uint64_t(kArchiveSegmentRollAdds) * 125 * 1024 < kMaxArchiveSegmentBytes);
  // One launch's warm-up is ~5 chunks; the segment budget must hold several
  // launches before a compaction (the old 16 compacted every ~3 launches).
  CHECK(kMaxArchiveSegments >= 8 * (1500 / kArchiveSegmentRollAdds + 1));

  // Names.
  CHECK(NextArchiveSegmentPath("/c/k.ns1.seg000007.binarchive") == "/c/k.ns1.seg000008.binarchive");
  CHECK(NextArchiveSegmentPath("/c/k.ns1.seg000007.full.binarchive") == "/c/k.ns1.seg000008.binarchive");
  CHECK(NextArchiveSegmentPath("/c/k.ns1.seg999999.binarchive") == "/c/k.ns1.seg1000000.binarchive");
  CHECK(!ParseArchiveSegmentName("k.ns1.seg000003.binarchive.tmp-12", "k.ns1.seg"));
  CHECK(!ParseArchiveSegmentName("k.ns2.seg000003.binarchive", "k.ns1.seg"));
  CHECK(!ParseArchiveSegmentName("k.ns1.seg.binarchive", "k.ns1.seg"));
  {
    auto n = ParseArchiveSegmentName("k.ns1.seg000012.full.binarchive", "k.ns1.seg");
    CHECK(n && n->index == 12 && n->full);
    n = ParseArchiveSegmentName("k.ns1.seg000012.binarchive", "k.ns1.seg");
    CHECK(n && n->index == 12 && !n->full);
  }

  // A compacting launch saved in chunks: segments 1..48 exist, the launch's
  // first chunk is 49.full, later chunks 50, 51 are plain. The next launch
  // keeps 49.full and the chunks after it (the old code kept only one
  // compacting segment, which could never fit under the cap).
  std::vector<std::string> files;
  for (int i = 1; i <= int(kMaxArchiveSegments); ++i) {
    char name[64];
    std::snprintf(name, sizeof(name), "k.ns1.seg%06d.binarchive", i);
    files.push_back(name);
  }
  CHECK(Parse(files).size() >= kMaxArchiveSegments);  // this launch compacts
  std::vector<std::string> chunks = SaveChunks("k.ns1.seg000049.full.binarchive", 3);
  CHECK((chunks == std::vector<std::string>{"k.ns1.seg000049.full.binarchive", "k.ns1.seg000050.binarchive",
                                            "k.ns1.seg000051.binarchive"}));
  files.insert(files.end(), chunks.begin(), chunks.end());
  std::vector<ArchiveSegmentName> names = Parse(files);  // already in index order
  size_t first = FirstKeptArchiveSegment(names);
  CHECK(names[first].index == 49 && names[first].full);
  CHECK(names.size() - first == 3);                     // 49.full, 50, 51 kept
  CHECK(names.size() - first < kMaxArchiveSegments);    // no compaction next launch

  // A later launch adds chunks 52, 53: still 49.full first, nothing removed after it.
  for (const std::string& c : SaveChunks("k.ns1.seg000052.binarchive", 2)) files.push_back(c);
  names = Parse(files);
  first = FirstKeptArchiveSegment(names);
  CHECK(names[first].index == 49 && names.size() - first == 5);

  // No full segment: keep everything.
  CHECK(FirstKeptArchiveSegment(Parse({"k.ns1.seg000001.binarchive", "k.ns1.seg000002.binarchive"})) == 0);
  std::cout << "metal_archive_segments_tests: ok\n";
  return 0;
}
