# rexgpu-metal: native Metal GPU plugin

A Xenos GPU emulation plugin that draws with Metal on Apple Silicon Macs, so ReXGlue titles do not need MoltenVK.
It is built next to `rexgpu-xenos` and loaded the same way.

## Origin

- Adapted from the Metal backend of [Fable II Recomp for macOS](https://github.com/andrew17182/Fable-2-Recomp-macOS)
  (MIT, commit `6f5459e`), which adapts the [XeniOS](https://github.com/xenios-jp/XeniOS) Metal backend
  (BSD-3-Clause, commit `87b176a`) to the ReXGlue GPU plugin ABI. Its Xenos to MSL translator
  (`port/rex/graphics/metal/metal_msl_translator.cc`) is Fable II's own work.
- `port/rex/graphics/metal/metal_deferred_render_encoder.*` follows the threading design of
  [mtld3d](https://github.com/athei/mtld3d) (zlib, Alexander Theissen); no mtld3d code is used, its notice is in
  `licenses/mtld3d-LICENSE`.
- `licenses/` holds every upstream notice; `provenance.json` records what came from where.
- This copy is integrated directly into this repository's single source tree (`src/gpu/xenos/metal/`), without
  configure-time SDK copying or `patch` invocations.

## Building

```sh
xcodebuild -downloadComponent MetalToolchain   # once, if `xcrun metal` is missing
cmake --preset mac-arm64 -DREXGLUE_USE_METAL=ON
cmake --build out/build/mac-arm64 --config Release --target rexgpu-metal
```

`REXGLUE_USE_METAL` is ON by default on Apple Silicon macOS (OFF elsewhere); configuring it on an Intel Mac fails.

What configure does:

1. Downloads the pinned, hash-checked dependencies in `dependencies.json` (metal-cpp, the Metal Shader Converter
   runtime headers, XeniOS source for the built-in helper shaders) into the build directory.
2. Adds a build step that compiles the XeniOS helper shaders to metallib headers with the Xcode Metal toolchain
   (`tools/compile_metal_helpers.py`), applying the uint16 resolve destination bias override in-place via a
   compiler `-ivfsoverlay` without copying or mutating the downloaded XeniOS source tree.
3. Compiles `rexgpu-xenos-metal` directly from this single source tree (`sources.cmake`).

This is the converter-free configuration (`REX_METAL_NO_CONVERTER=1`): guest shaders are translated by the native
Xenos to MSL translator only. The DXBC to DXIL to Metal Shader Converter wrapper sources were deleted (tag `rejected/msc-converter-sources`), so
neither dxilconv nor Apple's converter library is needed.

`rexgpu-metal-msl-xlate` (not built by default) runs the translator offline on dumped Xenos shaders.

## Using it

Stage it with the game: `rexglue_configure_target(<target> GPU_PLUGINS metal)`, then run with
`--gpu_plugin=metal` (or set `gpu_plugin = "metal"` in the title's config).

## Settings

User-facing switches are SDK cvars (category `Metal`, defined in `metal_flags.cpp`). Set them in the title's
config, on the command line (`--metal_retina=false`) or through the environment (`REX_METAL_RETINA=0`).

| Setting | Default | What it does |
| --- | --- | --- |
| `metal_shadows_native` | false | Keep detected shadow-map passes at native 1x resolution when draw resolution is scaled. |
| `metal_texspace_native` | false | Keep texture-space passes at native 1x resolution when draw resolution is scaled. |
| `metal_xfer_prewarm_defaults` | false | Prewarm built-in transfer pipeline keys on startup. |
| `metal_uniform_tessellation` | false | Clamp tessellation factor range to the guest maximum on flagged terrain shaders. |
| `metal_memexport_export_only` | false | Use the export-only memexport geometry path for flagged vertex shaders. |
| `metal_encode_thread` | false | Record render encoder calls and replay them into Metal on a second thread. |
| `metal_dedupe_gpu_access` | true | Skip re-marking a shared memory range as GPU-accessed within the same submission. |
| `metal_tile_resolve_half_bits` | true | Run integer 64bpp resolves of RGBA16Float targets in the open draw pass (tile resolve). Bit-exact: see `tools/half_bits_tile_test.mm`. |
| `metal_fetch_constants_shared` | true | Upload fetch constants only after a fetch register actually changes, and share that one upload across shader stages and draws until the next change. Set false for the old per-draw upload. |
| `metal_native_shaders` | true | Optimize guest pixel shaders with metal-opt. Off also turns off everything below it. |
| `metal_native_xlate` | true | Translate guest shaders to MSL directly (native translator). |
| `metal_native_first` | true | Compile the native translation first instead of swapping it in later. |
| `metal_native_tess` | 1 | Tessellation: 0 emulation, 1 exact native, 2 Metal tessellator for all patches, 3 reference pattern. |
| `metal_native_points` | 2 | Point lists: 0 emulation, 1 per-corner expansion, 2 mesh function. |
| `metal_ns_specialize` | true | Specialize hot optimized pixel shaders by baking their constants. |
| `metal_ns_cache_toolchain` | empty | Toolchain hash of a bundled native-shader cache, for builds without metal-opt. |
| `metal_msc_min_target` | empty | Shader converter target: empty or `portable` (apple7:15.0), `native`, or e.g. `apple8:14.0`. |
| `metal_warmup_threads` | -1 | Pipeline warm-up threads at startup; -1 picks from the performance core count. |
| `metal_shader_prep` | empty | `1` or a `.json` status path: warm every shader and pipeline cache, save, exit. |
| `metal_shader_prep_timeout_s` | 1800 | Guard timeout for `metal_shader_prep`. |
| `metal_res_scale` | empty | Draw resolution scale: empty is native, 1 to 3, or `cvar` to follow `draw_resolution_scale_x/y`. |
| `metal_resolve_to_texture` | true | Resolve render targets straight into textures where possible. |
| `metal_tile_resolve` | true | Run colour resolves as tile functions inside the draw pass. |
| `metal_ssm_merge` | false | Merge stencil-only alias clears into the next draw pass (helps bandwidth-bound Macs). |
| `metal_occlusion_real` | true | Real occlusion query results; off reports a fixed sample count. |
| `metal_vsync_phase_lock` | true | Phase-lock presentation to the display refresh. |
| `metal_present_drawables` | 2 | CAMetalLayer drawable count: 2 (lower latency) or 3. |
| `metal_frame_gen` | false | 2x frame generation: an interpolated frame between guest frames (30 -> 60, or 60 -> 120 on a 120 Hz display). |
| `metal_frame_gen_mode` | auto | Frame generation backend: `auto` (= `compute`, any GPU, fastest) or `metalfx` (macOS / iOS 26: fewer artifacts at motion edges, about twice the GPU time). |
| `metal_retina` | true | Render at the display backing scale. |

Debug, trace and tuning switches (about 200, for example `TILE_RESOLVE_VERIFY`, `RTT_TRACE`,
`VSYNC_LOCK_MARGIN_MS`) are not cvars. Each is read once from `REX_METAL_<NAME>` through `MetalDebugEnv()` in
`metal_flags.cpp`.

### Capability switches

Per-title rendering policies are configured via the generic capability cvars above (`metal_shadows_native`,
`metal_texspace_native`, `metal_xfer_prewarm_defaults`, `metal_uniform_tessellation`, `metal_memexport_export_only`),
all disabled by default. The matching debug switches (`SHADOWS_NATIVE`, `TEXSPACE_NATIVE`, `NS_SPECIALIZE_LIST`, ...)
override the cvar default when set explicitly.

## Known limits

- The trace and query hooks resolve exported symbols (`rex_metal_fr_api`, `rex_metal_zpd_*`) from the host executable when present.
- No fallback for a shader the native translator cannot handle in this configuration.
