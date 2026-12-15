// SPDX-License-Identifier: 0BSD
// Title shader prebuild (ShaderPrebuild::LoadTitlePrebuild): Level 1 metallib and Level 2
// binary archive from an .m360's meta/shader_prebuild, and the fallbacks when either is
// missing or rejected. Needs a Metal device and the Metal Toolchain (xcrun metal).

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "rex/graphics/metal/metal_shader_prebuild.h"
#include "rex/cvar.h"

using rex::gpu::v10::metal::ShaderPrebuild;
namespace fs = std::filesystem;

namespace {

constexpr uint32_t kTitle = 0x454107D9;

// Stand-ins for two translated shaders (CompileNativeXlate's result.source).
const std::string kVsSource =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V { float4 p [[position]]; };\n"
    "vertex V xe_vs(uint vid [[vertex_id]]) { V o; o.p = float4(float(vid), 0, 0, 1); return o; }\n";
const std::string kPsSource =
    "#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V { float4 p [[position]]; };\n"
    "fragment float4 xe_ps(V i [[stage_in]]) { return float4(1.0f); }\n";

std::vector<uint8_t> FileBytes(const fs::path& file) {
  std::ifstream f(file, std::ios::binary);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), {});
}

std::vector<uint8_t> Bytes(const std::string& s) { return std::vector<uint8_t>(s.begin(), s.end()); }

struct Fixture {
  fs::path dir = fs::temp_directory_path() / ("rex-prebuild-test-" + std::to_string(getpid()));
  MTL::Device* device = MTL::CreateSystemDefaultDevice();
  std::map<std::string, std::vector<uint8_t>> meta;  // the .m360's meta mount

  Fixture() { fs::create_directories(dir); }
  ~Fixture() {
    std::error_code ec;
    fs::remove_all(dir, ec);
    if (device) device->release();
  }
  ShaderPrebuild::MetaReader Reader() {
    return [this](const std::string& rel) -> std::optional<std::vector<uint8_t>> {
      auto it = meta.find(rel);
      if (it == meta.end()) return std::nullopt;
      return it->second;
    };
  }
  // prebuild_ios.py's Level 1: each source compiled with its entry renamed, one library.
  bool BuildMetallib(std::vector<uint8_t>& out) {
    std::string airs;
    for (auto [source, entry, vertex] : {std::tuple{&kVsSource, "xe_vs", true},
                                         std::tuple{&kPsSource, "xe_ps", false}}) {
      const fs::path metal = dir / (std::string(entry) + ".metal");
      std::ofstream(metal) << *source;
      const std::string air = (dir / (std::string(entry) + ".air")).string();
      const std::string cmd = "xcrun -sdk macosx metal -std=metal3.2 -fmetal-math-mode=safe -D" +
                              std::string(entry) + "=" +
                              ShaderPrebuild::SourceFunctionName(vertex, *source) + " -c " +
                              metal.string() + " -o " + air + " 2>/dev/null";
      if (std::system(cmd.c_str()) != 0) return false;
      airs += " " + air;
    }
    const fs::path lib = dir / "t.metallib";
    if (std::system(("xcrun -sdk macosx metallib" + airs + " -o " + lib.string() + " 2>/dev/null").c_str()) != 0) {
      return false;
    }
    out = FileBytes(lib);
    return !out.empty();
  }
  MTL::RenderPipelineDescriptor* Pipeline(MTL::Library* library) {
    auto* desc = MTL::RenderPipelineDescriptor::alloc()->init();
    auto fn = [&](bool vertex, const std::string& source) {
      return library->newFunction(NS::String::string(
          ShaderPrebuild::SourceFunctionName(vertex, source).c_str(), NS::UTF8StringEncoding));
    };
    MTL::Function* vs = fn(true, kVsSource);
    MTL::Function* ps = fn(false, kPsSource);
    desc->setVertexFunction(vs);
    desc->setFragmentFunction(ps);
    desc->colorAttachments()->object(0)->setPixelFormat(MTL::PixelFormatRGBA8Unorm);
    vs->release();
    ps->release();
    return desc;
  }
  // A Level 2 archive this device accepts (serialized here instead of metal-tt, for speed).
  bool BuildArchive(const std::vector<uint8_t>& metallib, std::vector<uint8_t>& out) {
    NS::Error* error = nullptr;
    dispatch_data_t data = dispatch_data_create(metallib.data(), metallib.size(), nullptr,
                                                DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    MTL::Library* library = device->newLibrary(data, &error);
    dispatch_release(data);
    if (!library) return false;
    auto* archive_desc = MTL::BinaryArchiveDescriptor::alloc()->init();
    MTL::BinaryArchive* archive = device->newBinaryArchive(archive_desc, &error);
    archive_desc->release();
    MTL::RenderPipelineDescriptor* desc = Pipeline(library);
    const fs::path path = dir / "t.binarchive";
    const bool ok = archive && archive->addRenderPipelineFunctions(desc, &error) &&
                    archive->serializeToURL(NS::URL::fileURLWithPath(NS::String::string(
                                                path.c_str(), NS::UTF8StringEncoding)),
                                            &error);
    desc->release();
    if (archive) archive->release();
    library->release();
    out = FileBytes(path);
    return ok && !out.empty();
  }
  std::string Key(const std::string& file) { return "shader_prebuild/" + file; }
};

}  // namespace

TEST_CASE("Title prebuild names match prebuild_ios.py", "[gpu][m360]") {
  CHECK(ShaderPrebuild::TitleArchiveName(kTitle, "applegpu_g17p") ==
        "454107D9.applegpu_g17p.binarchive");
  const std::string vs = ShaderPrebuild::SourceFunctionName(true, "abc");
  CHECK(vs.size() == 3 + 16);
  CHECK(vs.rfind("vs_", 0) == 0);
  CHECK(ShaderPrebuild::SourceFunctionName(false, "abc") == "ps_" + vs.substr(3));
  CHECK(ShaderPrebuild::SourceFunctionName(true, "abd") != vs);
}

TEST_CASE("Title prebuild loads Level 1 + Level 2 from .m360 meta/shader_prebuild", "[gpu][m360]") {
  Fixture f;
  REQUIRE(f.device);
  const std::string arch = ShaderPrebuild::GpuArchName(f.device);
  REQUIRE(!arch.empty());
  std::vector<uint8_t> metallib, archive;
  if (!f.BuildMetallib(metallib)) SKIP("Metal Toolchain (xcrun metal) unavailable");
  REQUIRE(f.BuildArchive(metallib, archive));
  f.meta[f.Key("454107D9.ios.metallib")] = metallib;
  f.meta[f.Key(ShaderPrebuild::TitleArchiveName(kTitle, arch))] = archive;
  f.meta[f.Key("454107D9.ios-prebuild.json")] = Bytes("{\"title_id\": \"454107D9\", \"v\": 1}");

  ShaderPrebuild prebuild;
  prebuild.Initialize(f.device, f.dir / "cache", "abi", kTitle, f.Reader());
  REQUIRE(prebuild.enabled());
  CHECK(prebuild.title_library_loaded());

  // Level 1: a translation whose source matches gets the prebuilt function.
  MTL::Library* library = nullptr;
  MTL::Function* function = nullptr;
  REQUIRE(prebuild.LookupSource(true, kVsSource, &library, &function));
  CHECK(std::string(function->name()->utf8String()) ==
        ShaderPrebuild::SourceFunctionName(true, kVsSource));
  function->release();
  library->release();
  CHECK_FALSE(prebuild.LookupSource(false, kVsSource, &library, &function));  // stage differs
  CHECK_FALSE(prebuild.LookupSource(true, kVsSource + " ", &library, &function));  // source differs
  CHECK(prebuild.lookup_hits() == 1);

  // Level 2: staged once into the cache, installed for the plain and ".ns1" pipeline sets.
  const std::vector<fs::path> archives = prebuild.ArchivesForSet("rtv-bindless");
  REQUIRE(archives.size() == 1);
  CHECK(fs::exists(archives[0]));
  CHECK(archives[0].string().find((f.dir / "cache").string()) == 0);
  CHECK(FileBytes(archives[0]) == archive);
  CHECK(prebuild.ArchivesForSet("rtv-bindless.ns1") == archives);
  // Specialized pixel functions (".ns2") are never prebuilt.
  CHECK(prebuild.ArchivesForSet("rtv-bindless.ns2").empty());
  CHECK(prebuild.id().size() == 16);

  // The staged archive serves the pipeline without compiling it.
  {
    NS::Error* error = nullptr;
    dispatch_data_t data = dispatch_data_create(metallib.data(), metallib.size(), nullptr,
                                                DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    MTL::Library* lib = f.device->newLibrary(data, &error);
    dispatch_release(data);
    REQUIRE(lib);
    auto* archive_desc = MTL::BinaryArchiveDescriptor::alloc()->init();
    archive_desc->setUrl(NS::URL::fileURLWithPath(
        NS::String::string(archives[0].c_str(), NS::UTF8StringEncoding)));
    MTL::BinaryArchive* staged = f.device->newBinaryArchive(archive_desc, &error);
    archive_desc->release();
    REQUIRE(staged);
    MTL::RenderPipelineDescriptor* desc = f.Pipeline(lib);
    desc->setBinaryArchives(NS::Array::array(staged));
    MTL::RenderPipelineState* state = f.device->newRenderPipelineState(
        desc, MTL::PipelineOptionFailOnBinaryArchiveMiss, nullptr, &error);
    CHECK(state);
    if (state) state->release();
    desc->release();
    staged->release();
    lib->release();
  }

  // A later launch reuses the staged copy (same manifest) without reading the archive again.
  f.meta.erase(f.Key(ShaderPrebuild::TitleArchiveName(kTitle, arch)));
  ShaderPrebuild again;
  again.Initialize(f.device, f.dir / "cache", "abi", kTitle, f.Reader());
  REQUIRE(again.ArchivesForSet("rtv-bindless").size() == 1);
  CHECK(again.ArchivesForSet("rtv-bindless")[0] == archives[0]);
  CHECK(again.id() == prebuild.id());
}

TEST_CASE("Title prebuild falls back cleanly when an artifact is missing or rejected", "[gpu][m360]") {
  Fixture f;
  REQUIRE(f.device);
  const std::string arch = ShaderPrebuild::GpuArchName(f.device);
  std::vector<uint8_t> metallib;
  if (!f.BuildMetallib(metallib)) SKIP("Metal Toolchain (xcrun metal) unavailable");
  MTL::Library* library = nullptr;
  MTL::Function* function = nullptr;

  SECTION("rejected binary archive: Level 1 only") {
    f.meta[f.Key("454107D9.ios.metallib")] = metallib;
    f.meta[f.Key(ShaderPrebuild::TitleArchiveName(kTitle, arch))] = Bytes("not a binary archive");
    ShaderPrebuild prebuild;
    prebuild.Initialize(f.device, f.dir / "cache", "abi", kTitle, f.Reader());
    REQUIRE(prebuild.enabled());
    CHECK(prebuild.ArchivesForSet("rtv-bindless").empty());
    REQUIRE(prebuild.LookupSource(false, kPsSource, &library, &function));
    function->release();
    library->release();
  }
  SECTION("no archive for this GPU: Level 1 only") {
    f.meta[f.Key("454107D9.ios.metallib")] = metallib;
    f.meta[f.Key("454107D9.applegpu_g1zz.binarchive")] = Bytes("another GPU");
    ShaderPrebuild prebuild;
    prebuild.Initialize(f.device, f.dir / "cache", "abi", kTitle, f.Reader());
    REQUIRE(prebuild.enabled());
    CHECK(prebuild.ArchivesForSet("rtv-bindless").empty());
    CHECK(prebuild.LookupSource(true, kVsSource, &library, &function));
    function->release();
    library->release();
  }
  SECTION("rejected metallib: runtime compile, archive ignored") {
    f.meta[f.Key("454107D9.ios.metallib")] = Bytes("not a metallib");
    f.meta[f.Key(ShaderPrebuild::TitleArchiveName(kTitle, arch))] = Bytes("ignored");
    ShaderPrebuild prebuild;
    prebuild.Initialize(f.device, f.dir / "cache", "abi", kTitle, f.Reader());
    CHECK_FALSE(prebuild.enabled());
    CHECK_FALSE(prebuild.LookupSource(true, kVsSource, &library, &function));
    CHECK(prebuild.ArchivesForSet("rtv-bindless").empty());
  }
  SECTION("another title's prebuild or none: off") {
    f.meta[f.Key("415608C3.ios.metallib")] = metallib;
    ShaderPrebuild prebuild;
    prebuild.Initialize(f.device, f.dir / "cache", "abi", kTitle, f.Reader());
    CHECK_FALSE(prebuild.enabled());
    ShaderPrebuild no_reader;
    no_reader.Initialize(f.device, f.dir / "cache", "abi", kTitle, {});
    CHECK_FALSE(no_reader.enabled());
  }
}

// A shipped .m360 exactly as packed (peggle.m360, title 58410889): its meta/shader_prebuild entries
// and manifest. Native-first publishes a prebuilt pixel function as the translation's optimized
// function, so the pipeline cache looks its pipelines up in the ".ns1" archive set. With the title
// archive installed in the plain set only, every seed pipeline missed and was compiled, behind the
// "warming shaders" progress bar, even on the GPU the archive was built for.
TEST_CASE("Title prebuild from a real .m360 layout serves the .ns1 pipeline set", "[gpu][m360]") {
  constexpr uint32_t kPeggle = 0x58410889;
  // meta/shader_prebuild/58410889.ios-prebuild.json as packed (archive_set is the producer's
  // stated set; the reader installs into every set native-first pipelines use).
  const std::string manifest = R"({
 "title_id": "58410889",
 "shader_count": 9,
 "translations": 9,
 "translations_prebuilt": 9,
 "pipeline_count": 8,
 "seed_pipelines": 12,
 "seed_standard_pipelines": 8,
 "native_archive_coverage": {
  "standard_pipelines_covered": 8,
  "percent_of_standard": 100.0,
  "skipped_unknown_format": 0,
  "applegpu_g17p": {
   "pipelines_in_archive": 8,
   "pipelines_requested": 8
  }
 },
 "metallib_file": "58410889.ios.metallib",
 "binary_archives": {
  "applegpu_g17p": "58410889.applegpu_g17p.binarchive"
 },
 "archive_set": "rtv-bindless",
 "ios_min": "17.0",
 "native_ios_min": "27.0"
})";
  CHECK(ShaderPrebuild::TitleArchiveName(kPeggle, "applegpu_g17p") ==
        "58410889.applegpu_g17p.binarchive");

  Fixture f;
  REQUIRE(f.device);
  const std::string arch = ShaderPrebuild::GpuArchName(f.device);
  REQUIRE(!arch.empty());
  std::vector<uint8_t> metallib, archive;
  if (!f.BuildMetallib(metallib))
    SKIP("Metal Toolchain (xcrun metal) unavailable");
  REQUIRE(f.BuildArchive(metallib, archive));
  // The meta-mount paths the packer wrote (TOC shader_prebuild_files), this GPU's arch name in
  // place of applegpu_g17p.
  f.meta["shader_prebuild/58410889.ios.metallib"] = metallib;
  f.meta["shader_prebuild/58410889." + arch + ".binarchive"] = archive;
  f.meta["shader_prebuild/58410889.ios-prebuild.json"] = Bytes(manifest);

  ShaderPrebuild prebuild;
  prebuild.Initialize(f.device, f.dir / "cache", "abi", kPeggle, f.Reader());
  REQUIRE(prebuild.enabled());
  REQUIRE(prebuild.title_library_loaded());
  const std::vector<fs::path> plain = prebuild.ArchivesForSet("rtv-bindless");
  const std::vector<fs::path> ns1 = prebuild.ArchivesForSet("rtv-bindless.ns1");
  REQUIRE(ns1.size() == 1);
  CHECK(plain == ns1);
  CHECK(fs::exists(ns1[0]));

  // A native-first seed pipeline (both functions from the title metallib) is an archive hit from
  // the ".ns1" set's segment: a lookup, no compile.
  NS::Error* error = nullptr;
  dispatch_data_t data = dispatch_data_create(metallib.data(), metallib.size(), nullptr,
                                              DISPATCH_DATA_DESTRUCTOR_DEFAULT);
  MTL::Library* lib = f.device->newLibrary(data, &error);
  dispatch_release(data);
  REQUIRE(lib);
  auto* archive_desc = MTL::BinaryArchiveDescriptor::alloc()->init();
  archive_desc->setUrl(
      NS::URL::fileURLWithPath(NS::String::string(ns1[0].c_str(), NS::UTF8StringEncoding)));
  MTL::BinaryArchive* segment = f.device->newBinaryArchive(archive_desc, &error);
  archive_desc->release();
  REQUIRE(segment);
  MTL::RenderPipelineDescriptor* desc = f.Pipeline(lib);
  desc->setBinaryArchives(NS::Array::array(segment));
  MTL::RenderPipelineState* state = f.device->newRenderPipelineState(
      desc, MTL::PipelineOptionFailOnBinaryArchiveMiss, nullptr, &error);
  CHECK(state);
  if (state)
    state->release();
  desc->release();
  segment->release();
  lib->release();
}

// App Store builds (Guideline 2.5.2): with gpu.metal.allow_external_prebuild off, no GPU binary that came with
// user content is read, neither the .m360's meta/shader_prebuild nor a metal_shader_prebuild folder path.
TEST_CASE("External prebuilds are never read when allow_external_prebuild is off", "[gpu][m360]") {
  Fixture f;
  REQUIRE(f.device);
  // A folder path holding a valid index (archive lines load lazily, so no toolchain is needed).
  const fs::path folder = f.dir / "external";
  fs::create_directories(folder);
  std::ofstream(folder / "index.tsv") << "archive\trtv-bindless\tx.binarchive\n";
  int reads = 0;
  ShaderPrebuild::MetaReader counting = [&](const std::string& rel) -> std::optional<std::vector<uint8_t>> {
    ++reads;
    return f.Reader()(rel);
  };
  f.meta[f.Key("454107D9.ios.metallib")] = Bytes("would be a metallib");
  struct Restore {
    ~Restore() {
      rex::cvar::SetFlagByName("metal_allow_external_prebuild", "true");
      rex::cvar::SetFlagByName("metal_shader_prebuild", "");
    }
  } restore;
  REQUIRE(rex::cvar::SetFlagByName("metal_shader_prebuild", folder.string()));

#if !(defined(REX_APPSTORE_MODE) && REX_APPSTORE_MODE)
  CHECK(ShaderPrebuild::AllowExternal());  // default: sideload and macOS builds read both
  ShaderPrebuild allowed;
  allowed.Initialize(f.device, f.dir / "cache", "abi", kTitle, counting);
  CHECK(reads > 0);
  REQUIRE(allowed.enabled());
  CHECK(allowed.ArchivesForSet("rtv-bindless") == std::vector<fs::path>{folder / "x.binarchive"});
  reads = 0;
#endif

  REQUIRE(rex::cvar::SetFlagByName("metal_allow_external_prebuild", "false"));
  CHECK_FALSE(ShaderPrebuild::AllowExternal());
  ShaderPrebuild blocked;
  blocked.Initialize(f.device, f.dir / "cache", "abi", kTitle, counting);
  CHECK(reads == 0);
  CHECK_FALSE(blocked.title_library_loaded());
  for (const fs::path& p : blocked.ArchivesForSet("rtv-bindless")) {
    CHECK(p.string().find(folder.string()) != 0);
  }
}

TEST_CASE("Title prebuild manifests without msl_wave are pre-wave-7", "[gpu][m360]") {
  CHECK(ShaderPrebuild::ManifestMslWave(Bytes("{\"title_id\": \"454107D9\"}")) == 0);
  CHECK(ShaderPrebuild::ManifestMslWave(Bytes("{\n \"msl_wave\": 7,\n \"x\": 1}")) == 7);
  CHECK(ShaderPrebuild::ManifestMslWave(Bytes("{\"msl_wave\":12}")) == 12);
  CHECK(ShaderPrebuild::ManifestMslWave(Bytes("{\"msl_wave\": \"7\"}")) == 0);
  CHECK(ShaderPrebuild::ManifestMslWave(Bytes("{\"msl_wave\"")) == 0);

  Fixture f;
  REQUIRE(f.device);
  std::vector<uint8_t> metallib;
  if (!f.BuildMetallib(metallib)) SKIP("Metal Toolchain (xcrun metal) unavailable");
  f.meta[f.Key("454107D9.ios.metallib")] = metallib;
  f.meta[f.Key("454107D9.ios-prebuild.json")] = Bytes("{\"title_id\": \"454107D9\"}");
  ShaderPrebuild old_prebuild;
  old_prebuild.Initialize(f.device, f.dir / "cache", "abi", kTitle, f.Reader());
  CHECK(old_prebuild.title_library_pre_wave7());
  f.meta[f.Key("454107D9.ios-prebuild.json")] = Bytes("{\"title_id\": \"454107D9\", \"msl_wave\": 7}");
  ShaderPrebuild new_prebuild;
  new_prebuild.Initialize(f.device, f.dir / "cache", "abi", kTitle, f.Reader());
  CHECK(new_prebuild.title_library_loaded());
  CHECK_FALSE(new_prebuild.title_library_pre_wave7());
}

// Live check of a shipped prebuild: REX_TEST_TITLE_PREBUILD=<TID>:<prebuild dir>:<dir of .metal
// translations named <vs|ps>_*.metal> (msl_xlate_tool output, --msl-v2 1 for a pre-wave-7 prebuild).
TEST_CASE("A shipped title prebuild serves every seed translation", "[gpu][m360]") {
  const char* spec = std::getenv("REX_TEST_TITLE_PREBUILD");
  if (!spec) SKIP("REX_TEST_TITLE_PREBUILD not set");
  const std::string s(spec);
  const size_t a = s.find(':'), b = s.find(':', a + 1);
  REQUIRE(b != std::string::npos);
  const uint32_t title = uint32_t(std::stoul(s.substr(0, a), nullptr, 16));
  const fs::path prebuild_dir = s.substr(a + 1, b - a - 1), msl_dir = s.substr(b + 1);
  Fixture f;
  REQUIRE(f.device);
  ShaderPrebuild prebuild;
  prebuild.Initialize(f.device, f.dir / "cache", "abi", title,
                      [&](const std::string& rel) -> std::optional<std::vector<uint8_t>> {
                        const fs::path p = prebuild_dir / fs::path(rel).filename();
                        if (!fs::exists(p)) return std::nullopt;
                        return FileBytes(p);
                      });
  REQUIRE(prebuild.title_library_loaded());
  int sources = 0, hits = 0;
  for (const auto& e : fs::directory_iterator(msl_dir)) {
    const std::string name = e.path().filename().string();
    if (e.path().extension() != ".metal" || name.size() < 3) continue;
    ++sources;
    const std::vector<uint8_t> bytes = FileBytes(e.path());
    MTL::Library* library = nullptr;
    MTL::Function* function = nullptr;
    if (prebuild.LookupSource(name.rfind("vs_", 0) == 0, std::string(bytes.begin(), bytes.end()),
                              &library, &function)) {
      ++hits;
      function->release();
      library->release();
    }
  }
  std::printf("title prebuild %08X: %d/%d translations served, pre-wave-7 %d\n", title, hits, sources,
              int(prebuild.title_library_pre_wave7()));
  CHECK(sources > 0);
  CHECK(hits == sources);
}
