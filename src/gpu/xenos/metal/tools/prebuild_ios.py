#!/usr/bin/env python3
# SPDX-License-Identifier: 0BSD
"""Offline iOS shader prebuild from a title's shader seed (<TID>.xsh + <TID>.metal.xpso).

Level 1: every translation the seed's standard pipelines use is translated with msl_xlate_tool
(the driver's own translators), compiled for iOS AIR and linked into one <TID>.ios.metallib. Each
function is named <vs|ps>_<XXH3-64 of its MSL source>, the key MetalPipelineCache looks up after
translating at runtime, so a different translator or translator config is a miss, never a wrong
shader.

Level 2: a Metal pipeline script built from the seed's pipeline descriptions (the descriptor
CreatePipelineFromHandle builds) is compiled by metal-tt into <TID>.<gpu arch>.binarchive per GPU
(native GPU code; the runtime installs it as a binary archive segment). Its --native-ios-min must
be the iOS release the devices run: the GPU compiler plugin version is part of Metal's lookup key.

The engine reads both from an .m360's meta/shader_prebuild/ (or <executable>/shader_prebuild/);
<TID>.ios-prebuild.json is the manifest (its bytes key the on-device staging).

  prebuild_ios.py --seed-dir D --out-dir O --msl-xlate-tool T [--title-id HEX] [--ios-min 17.0]
                  [--gpu-arch applegpu_g17p ...] [--no-native-archive] [--jobs N]
  prebuild_ios.py --self-test
"""

import argparse
import concurrent.futures
import hashlib
import json
import os
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

XSH_MAGIC = 0x48534558  # 'XESH'
XSH_VERSION = 0x20201219  # ShaderStoredHeader::kVersion
XPSO_MAGIC = 0x53504558  # 'XEPS'
XPSO_API_MAGIC = 0x4C544D58  # kMetalPipelineStorageMagic ('XMTL')
XPSO_VERSION = 0x20260530  # max(MetalPipelineDescription::kVersion, Modification::kVersion)
# MetalPipelineStoredDescription: description_hash + MetalPipelineDescription (packed).
XPSO_RECORD = struct.Struct("<Q5Q4I4I4I2I4I")
KIND_STANDARD = 0
ARCHIVE_SET = "rtv-bindless"  # pipeline cache archive set 0 (plain pipelines)

# MTLPixelFormat values the pipeline cache stores -> pipeline script names. Unknown values keep
# the pipeline out of the native archive (counted in the coverage), never guessed.
PIXEL_FORMATS = {
    0: "Invalid", 10: "R8Unorm", 20: "R16Unorm", 25: "R16Float", 30: "RG8Unorm",
    53: "R32Uint", 55: "R32Float", 60: "RG16Unorm", 65: "RG16Float", 70: "RGBA8Unorm",
    71: "RGBA8Unorm_sRGB", 80: "BGRA8Unorm", 81: "BGRA8Unorm_sRGB", 90: "RGB10A2Unorm",
    92: "RG11B10Float", 105: "RG32Float", 110: "RGBA16Unorm", 115: "RGBA16Float",
    123: "RGBA32Uint", 125: "RGBA32Float", 250: "Depth16Unorm", 252: "Depth32Float",
    253: "Stencil8", 255: "Depth24Unorm_Stencil8", 260: "Depth32Float_Stencil8",
}
# xenos::BlendFactor / BlendOp -> MTL names, as metal_pipeline_cache.cc's tables (index 17+ = 0).
_RGB_FACTORS = ["Zero", "One", "Zero", "Zero", "SourceColor", "OneMinusSourceColor",
                "SourceAlpha", "OneMinusSourceAlpha", "DestinationColor",
                "OneMinusDestinationColor", "DestinationAlpha", "OneMinusDestinationAlpha",
                "BlendColor", "OneMinusBlendColor", "BlendAlpha", "OneMinusBlendAlpha",
                "SourceAlphaSaturated"]
_ALPHA_FACTORS = ["Zero", "One", "Zero", "Zero", "SourceAlpha", "OneMinusSourceAlpha",
                  "SourceAlpha", "OneMinusSourceAlpha", "DestinationAlpha",
                  "OneMinusDestinationAlpha", "DestinationAlpha", "OneMinusDestinationAlpha",
                  "BlendAlpha", "OneMinusBlendAlpha", "BlendAlpha", "OneMinusBlendAlpha",
                  "SourceAlphaSaturated"]
_BLEND_OPS = ["Add", "Subtract", "Min", "Max", "ReverseSubtract", "Add", "Add", "Add"]


MSL_WAVE = 7  # msl_xlate_tool's emitter generation; bump with MslShaderTranslator::kVersion


def rgb_factor(v):
    return _RGB_FACTORS[v] if v < len(_RGB_FACTORS) else "Zero"


def alpha_factor(v):
    return _ALPHA_FACTORS[v] if v < len(_ALPHA_FACTORS) else "Zero"


def read_xsh(path):
    """{ucode hash: (is_pixel, little-endian ucode bytes)}; stops at a corrupt tail like the engine."""
    data = pathlib.Path(path).read_bytes()
    magic, version_swapped = struct.unpack_from("<II", data, 0)
    if magic != XSH_MAGIC or int.from_bytes(version_swapped.to_bytes(4, "little"), "big") != XSH_VERSION:
        raise SystemExit(f"{path}: not a shader storage file of version {XSH_VERSION:08X}")
    shaders, off = {}, 8
    while off + 12 <= len(data):
        ucode_hash, packed = struct.unpack_from("<QI", data, off)
        count = packed & 0x7FFFFFFF
        end = off + 12 + count * 4
        if end > len(data):
            break
        big = data[off + 12:end]
        # Stored as guest (big-endian) dwords; msl_xlate_tool reads host-endian ones.
        little = b"".join(big[i:i + 4][::-1] for i in range(0, len(big), 4))
        shaders[ucode_hash] = (bool(packed >> 31), little)
        off = end
    return shaders


def read_xpso(path):
    data = pathlib.Path(path).read_bytes()
    magic, api, version_swapped = struct.unpack_from("<III", data, 0)
    if (magic, api) != (XPSO_MAGIC, XPSO_API_MAGIC) or \
            int.from_bytes(version_swapped.to_bytes(4, "little"), "big") != XPSO_VERSION:
        raise SystemExit(f"{path}: not a Metal pipeline storage file of version {XPSO_VERSION:08X}")
    out = []
    for off in range(12, len(data) - XPSO_RECORD.size + 1, XPSO_RECORD.size):
        r = XPSO_RECORD.unpack_from(data, off)
        out.append({
            "vs": r[1], "vs_mod": r[2], "ps": r[3], "ps_mod": r[4], "kind": r[10],
            "sample_count": r[11], "depth": r[12], "stencil": r[13], "colors": list(r[14:18]),
            "color_mask": r[18], "blendcontrol": list(r[20:24]),
        })
    return out


def color_attachments(desc):
    """CreatePipelineFromHandle's color attachments (ApplyBlendStateToDescriptor)."""
    out = []
    for i in range(4):
        fmt = desc["colors"][i]
        att = {"pixel_format": PIXEL_FORMATS[fmt]}
        rt_mask = (desc["color_mask"] >> (i * 4)) & 0xF
        if fmt == 0 or rt_mask == 0:
            att["write_mask"] = 0
            out.append(att)
            continue
        # Guest RGBA bits 0..3 -> MTLColorWriteMask Red=8, Green=4, Blue=2, Alpha=1.
        att["write_mask"] = sum(m for b, m in ((1, 8), (2, 4), (4, 2), (8, 1)) if rt_mask & b)
        bc = desc["blendcontrol"][i]
        blend = (rgb_factor(bc & 0x1F), rgb_factor((bc >> 8) & 0x1F), _BLEND_OPS[(bc >> 5) & 7],
                 alpha_factor((bc >> 16) & 0x1F), alpha_factor((bc >> 24) & 0x1F),
                 _BLEND_OPS[(bc >> 21) & 7])
        if blend != ("One", "Zero", "Add", "One", "Zero", "Add"):
            att.update(blending_enabled=True, source_rgb_blend_factor=blend[0],
                       destination_rgb_blend_factor=blend[1], rgb_blend_operation=blend[2],
                       source_alpha_blend_factor=blend[3], destination_alpha_blend_factor=blend[4],
                       alpha_blend_operation=blend[5])
        out.append(att)
    return out


def render_pipeline(desc, vs_name, ps_name, msaa_2x):
    """Pipeline script entry; None when a format has no known name."""
    if any(f not in PIXEL_FORMATS for f in desc["colors"] + [desc["depth"], desc["stencil"]]):
        return None
    samples = desc["sample_count"]
    if samples == 2 and not msaa_2x:
        samples = 4
    p = {"vertex_function": f"alias:lib#{vs_name}"}
    if ps_name:
        p["fragment_function"] = f"alias:lib#{ps_name}"
    p.update(raster_sample_count=max(1, samples), alpha_to_coverage_enabled=False,
             depth_attachment_pixel_format=PIXEL_FORMATS[desc["depth"]],
             stencil_attachment_pixel_format=PIXEL_FORMATS[desc["stencil"]],
             color_attachments=color_attachments(desc))
    return p


def run(args, **kw):
    return subprocess.run(args, capture_output=True, text=True, **kw)


def translate(job):
    """Translate + compile one (is_pixel, hash, modification) to AIR. Returns a result dict."""
    (is_pixel, ucode_hash, mod), ucode, opts, work = job
    stem = f"{'ps' if is_pixel else 'vs'}_{ucode_hash:016X}_{mod:X}"
    ucode_path = work / (stem + (".bin.frag" if is_pixel else ".bin"))  # the tool keys on ".frag"
    ucode_path.write_bytes(ucode)
    metal_path, info_path = work / (stem + ".metal"), work / (stem + ".info.json")
    r = run([opts.msl_xlate_tool, str(ucode_path), f"{mod:X}", str(metal_path),
             "--scale", str(opts.scale), "--gamma-unorm8", str(int(opts.gamma_unorm8)),
             "--msaa-2x", str(int(opts.msaa_2x)), "--effects-footprint", "auto",
             "--prebuild-info", str(info_path)])
    if r.returncode != 0 or not info_path.exists():
        return {"key": stem, "error": (r.stdout + r.stderr).strip()[:200] or f"exit {r.returncode}"}
    info = json.loads(info_path.read_text())
    name = f"{'ps' if is_pixel else 'vs'}_{info['source_xxh3']}"
    air = work / (stem + ".air")
    # The runtime's compile options (CompileNativeXlate / CompileMslWithToolchain); -D renames
    # the entry point so every translation gets its own function in one library.
    cmd = ["xcrun", "-sdk", "iphoneos", "metal", f"-target", f"air64-apple-ios{opts.ios_min}",
           "-std=metal3.2", "-fmetal-math-mode=safe", f"-D{info['entry']}={name}"]
    if not is_pixel:
        cmd.append("-fpreserve-invariance")
    r = run(cmd + ["-c", str(metal_path), "-o", str(air)])
    if r.returncode != 0:
        return {"key": stem, "error": "metal: " + r.stderr.strip()[:300]}
    return {"key": stem, "name": name, "air": air}


def tool_version(tool, flag="--version"):
    r = run(["xcrun", "-sdk", "iphoneos", tool, flag])
    return (r.stdout or r.stderr).strip().splitlines()[0] if (r.stdout or r.stderr) else "unknown"


def archive_descriptor_count(archive, work):
    """Pipelines in a metal-tt archive (metal-source's descriptor dump), for the coverage check."""
    out = work / ("dump-" + archive.name)
    r = run(["xcrun", "metal-source", "--flatbuffers=json", f"-o={out}", str(archive)])
    if r.returncode != 0:
        return None
    count = len(list((out / "descriptor").glob("*.airp-json")))
    shutil.rmtree(out, ignore_errors=True)
    return count


def prebuild(opts, title_id, seed_dir, out_dir):
    t_start = time.monotonic()
    shaders = read_xsh(seed_dir / f"{title_id}.xsh")
    descs = read_xpso(seed_dir / f"{title_id}.metal.xpso")
    standard = [d for d in descs if d["kind"] == KIND_STANDARD and d["vs"] in shaders and
                (not d["ps"] or d["ps"] in shaders)]
    keys = sorted({(False, d["vs"], d["vs_mod"]) for d in standard} |
                  {(True, d["ps"], d["ps_mod"]) for d in standard if d["ps"]})
    out_dir.mkdir(parents=True, exist_ok=True)
    work = pathlib.Path(tempfile.mkdtemp(prefix=f"prebuild-ios-{title_id}-"))
    try:
        jobs = [(k, shaders[k[1]][1], opts, work) for k in keys]
        with concurrent.futures.ThreadPoolExecutor(opts.jobs) as pool:
            results = dict(zip(keys, pool.map(translate, jobs)))
        failed = {r["key"]: r["error"] for r in results.values() if "error" in r}
        names = {k: r["name"] for k, r in results.items() if "name" in r}
        airs = {r["name"]: r["air"] for r in results.values() if "name" in r}  # same source: one
        t_l1 = time.monotonic()
        metallib = out_dir / f"{title_id}.ios.metallib"
        r = run(["xcrun", "-sdk", "iphoneos", "metallib", *map(str, airs.values()), "-o", str(metallib)])
        if r.returncode != 0:
            raise SystemExit("metallib failed: " + r.stderr.strip()[:500])
        t_l1_done = time.monotonic()
        print(f"[{title_id}] Level 1: {len(names)}/{len(keys)} translations -> {len(airs)} functions,"
              f" {metallib.name} {metallib.stat().st_size} bytes ({t_l1_done - t_start:.1f} s)")
        for key, err in sorted(failed.items())[:10]:
            print(f"  not prebuilt: {key}: {err}")

        pipelines, skipped_formats = [], 0
        for d in standard:
            vs = names.get((False, d["vs"], d["vs_mod"]))
            ps = names.get((True, d["ps"], d["ps_mod"])) if d["ps"] else ""
            if not vs or ps is None:
                continue
            p = render_pipeline(d, vs, ps, opts.msaa_2x)
            if p is None:
                skipped_formats += 1
                continue
            pipelines.append(p)
        # Identical descriptions (same functions and state) appear once in the script.
        unique = list({json.dumps(p, sort_keys=True): p for p in pipelines}.values())
        archives, coverage = {}, {}
        for arch in ([] if opts.no_native_archive else opts.gpu_arch):
            t_arch = time.monotonic()
            script = work / f"{title_id}.{arch}.mtlp-json"
            script.write_text(json.dumps({
                "libraries": {"paths": [{"label": "lib", "path": str(metallib)}]},
                "pipelines": {"render_pipelines": unique}}, indent=1))
            archive = out_dir / f"{title_id}.{arch}.binarchive"
            r = run(["xcrun", "-sdk", "iphoneos", "metal-tt", "-arch", arch,
                     "-ios-version-min", opts.native_ios_min, str(metallib), str(script),
                     "-o", str(archive)])
            if r.returncode != 0:
                print(f"[{title_id}] Level 2 {arch}: metal-tt failed: {r.stderr.strip()[:500]}")
                archive.unlink(missing_ok=True)
                continue
            shutil.copy(script, out_dir / script.name)  # kept for inspection / re-runs
            got = archive_descriptor_count(archive, work)
            archives[arch] = archive.name
            coverage[arch] = {"pipelines_in_archive": got, "pipelines_requested": len(unique)}
            print(f"[{title_id}] Level 2 {arch}: {archive.name} {archive.stat().st_size} bytes,"
                  f" {got}/{len(unique)} pipelines in archive ({time.monotonic() - t_arch:.1f} s)")
        covered = len(pipelines)
        manifest = {
            "title_id": title_id,
            "shader_count": len(airs),
            "translations": len(keys), "translations_prebuilt": len(names),
            "pipeline_count": len(unique),
            "seed_pipelines": len(descs), "seed_standard_pipelines": len(standard),
            "native_archive_coverage": {
                "standard_pipelines_covered": covered,
                "percent_of_standard": round(100.0 * covered / max(1, len(standard)), 2),
                "skipped_unknown_format": skipped_formats, **coverage},
            "metallib_file": metallib.name,
            "binary_archives": archives,
            "archive_set": ARCHIVE_SET,
            "ios_min": opts.ios_min, "native_ios_min": opts.native_ios_min,
            # The emitter the function names hash (ShaderPrebuild): absent means the pre-wave-7
            # emitter, which the runtime keeps for these older prebuilds.
            "msl_wave": MSL_WAVE,
            "translator_config": {"scale": opts.scale, "gamma_unorm8": opts.gamma_unorm8,
                                  "msaa_2x": opts.msaa_2x, "effects_footprint": "auto"},
            "compiler_version": {"metal": tool_version("metal"), "metal-tt": tool_version("metal-tt", "-version")},
            "files": {f: {"size": (out_dir / f).stat().st_size,
                          "sha256": hashlib.sha256((out_dir / f).read_bytes()).hexdigest()}
                      for f in [metallib.name, *archives.values()]},
            "seconds": {"level1": round(t_l1_done - t_start, 1),
                        "translate_and_compile": round(t_l1 - t_start, 1),
                        "total": round(time.monotonic() - t_start, 1)},
        }
        (out_dir / f"{title_id}.ios-prebuild.json").write_text(json.dumps(manifest, indent=1) + "\n")
        print(f"[{title_id}] done in {manifest['seconds']['total']} s -> {out_dir}")
        return manifest
    finally:
        if not opts.keep_work:
            shutil.rmtree(work, ignore_errors=True)


def self_test():
    # Blend / write mask mapping (ApplyBlendStateToDescriptor).
    opaque = {"colors": [70, 0, 0, 0], "color_mask": 0xF, "blendcontrol": [0x00010001, 0, 0, 0],
              "depth": 260, "stencil": 260, "sample_count": 2}
    att = color_attachments(opaque)
    assert att[0] == {"pixel_format": "RGBA8Unorm", "write_mask": 15}, att[0]
    assert att[1] == {"pixel_format": "Invalid", "write_mask": 0}
    # src alpha, inv src alpha, add for both; RT0 writes red+alpha only (guest bits 0 and 3).
    alpha = dict(opaque, color_mask=0x9, blendcontrol=[6 | (7 << 8) | (6 << 16) | (7 << 24), 0, 0, 0])
    a = color_attachments(alpha)[0]
    assert a["write_mask"] == 8 | 1 and a["blending_enabled"], a
    assert a["source_rgb_blend_factor"] == "SourceAlpha" and a["destination_rgb_blend_factor"] == "OneMinusSourceAlpha"
    assert rgb_factor(31) == "Zero" and alpha_factor(4) == "SourceAlpha" and _BLEND_OPS[4] == "ReverseSubtract"
    p = render_pipeline(opaque, "vs_X", "", msaa_2x=False)
    assert p["raster_sample_count"] == 4 and "fragment_function" not in p, p
    assert render_pipeline(opaque, "vs_X", "ps_Y", msaa_2x=True)["raster_sample_count"] == 2
    assert render_pipeline(dict(opaque, depth=9999), "vs_X", "", True) is None
    # Storage parsers on synthetic files.
    with tempfile.TemporaryDirectory() as d:
        d = pathlib.Path(d)
        ucode = bytes(range(8))
        (d / "T.xsh").write_bytes(struct.pack("<II", XSH_MAGIC, int.from_bytes(XSH_VERSION.to_bytes(4, "big"), "little")) +
                                  struct.pack("<QI", 0xAB, 2 | (1 << 31)) + ucode)
        assert read_xsh(d / "T.xsh") == {0xAB: (True, bytes([3, 2, 1, 0, 7, 6, 5, 4]))}
        rec = XPSO_RECORD.pack(1, 0xAB, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 260, 260, 70, 0, 0, 0, 0xF, 0, 1, 0, 0, 0)
        (d / "T.metal.xpso").write_bytes(struct.pack("<III", XPSO_MAGIC, XPSO_API_MAGIC,
                                                     int.from_bytes(XPSO_VERSION.to_bytes(4, "big"), "little")) + rec)
        [x] = read_xpso(d / "T.metal.xpso")
        assert x["vs"] == 0xAB and x["kind"] == 0 and x["colors"] == [70, 0, 0, 0] and x["blendcontrol"][0] == 1
    print("prebuild_ios self-test: ok")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--seed-dir", type=pathlib.Path)
    ap.add_argument("--title-id", help="hex title id (default: every <TID>.metal.xpso in --seed-dir)")
    ap.add_argument("--out-dir", type=pathlib.Path)
    ap.add_argument("--msl-xlate-tool")
    ap.add_argument("--ios-min", default="17.0", help="Level 1 AIR deployment target")
    # The deployment target picks the GPU compiler plugin version in the archive's lookup key
    # (iOS 18: 2.0, 26: 2.0.1, 27: 3.0); a device on another release loads the archive but every
    # lookup misses (a normal compile). Match the devices' iOS release; applegpu_g17p needs 18+.
    ap.add_argument("--native-ios-min", default="27.0",
                    help="Level 2 deployment target: the iOS release the devices run")
    ap.add_argument("--gpu-arch", action="append", help="metal-tt GPU arch (repeatable; default applegpu_g17p)")
    ap.add_argument("--no-native-archive", action="store_true", help="Level 1 only")
    ap.add_argument("--jobs", type=int, default=os.cpu_count())
    # Translator config: must equal the device's (MetalPipelineCache::InitializeShaderTranslation),
    # or every function misses (safely) at runtime.
    ap.add_argument("--scale", type=int, default=1, help="draw resolution scale")
    ap.add_argument("--gamma-unorm8", type=int, default=1)
    ap.add_argument("--msaa-2x", type=int, default=1, help="device supportsTextureSampleCount(2)")
    ap.add_argument("--keep-work", action="store_true")
    ap.add_argument("--self-test", action="store_true")
    opts = ap.parse_args()
    if opts.self_test:
        self_test()
        return
    if not (opts.seed_dir and opts.out_dir and opts.msl_xlate_tool):
        ap.error("--seed-dir, --out-dir and --msl-xlate-tool are required")
    opts.gpu_arch = opts.gpu_arch or ["applegpu_g17p"]
    opts.msl_xlate_tool = str(pathlib.Path(opts.msl_xlate_tool).resolve())
    if opts.title_id:
        titles = [opts.title_id.upper()]
    else:
        titles = sorted(p.name.split(".")[0] for p in opts.seed_dir.glob("*.metal.xpso")
                        if re.fullmatch(r"[0-9A-F]{8}", p.name.split(".")[0]))
    if not titles:
        ap.error(f"no <TID>.metal.xpso in {opts.seed_dir}")
    for title_id in titles:
        prebuild(opts, title_id, opts.seed_dir, opts.out_dir)


if __name__ == "__main__":
    main()
