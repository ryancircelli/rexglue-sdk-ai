# Carried from the v0.10 metal360 branch (not built)

rexglue-sdk v0.11.0 rewrote the subsystems these files plugged into (`src/graphics` became
`src/gpu/xenos`, `src/input` became `src/hid`, `include/rex/graphics` and `include/rex/input` were
removed, and the app layer moved from `ReXApp` to `App`/`TitleApp`). They are kept here, at their
v0.10 paths under this folder, so their history and content stay on the branch until each is ported
onto the v0.11 code. Nothing in this folder is part of the build, and none of it is a public header.

| Path (relative to this folder) | What it is | Why not ported yet |
| --- | --- | --- |
| `src/graphics/metal/**`, `include/rex/graphics/metal_runtime.h` | Metal GPU backend plugin and its `sdk-metal.patch` | Built against the v0.10 `src/graphics` command processor, shared memory and render target cache, which v0.11 replaced with `src/gpu/xenos`. Needs a re-port onto the v0.11 GPU layer. |
| `include/rex/graphics/swap_hook.h`, `src/system/graphics_swap_hook.cpp` | Present-time hook used by the Metal plugin | Only used by the Metal plugin. |
| `include/rex/graphics/trace/**`, `src/graphics/trace/**`, `tools/gputest/**` | Frame capture/replay and the GPU replay test tool | Built on the v0.10 graphics trace hooks. |
| `include/rex/input/**`, `src/input/**`, `tools/padtest/**` | Split-screen input stack: pad slot table, pad ownership/location, Steam detection, input state log, scripted input driver, pad test tool | Built on the v0.10 `InputSystem`/`InputDriver`; v0.11 replaced it with `src/hid` (`InputSource`, bindings). |
| `include/rex/ppc/{abi_poison,interpreter,oracle,reference}.h` | Codegen self-check runtime (reference twins, ABI poison checks) | The codegen emission that uses them was not ported (diagnostic, off by default). |
