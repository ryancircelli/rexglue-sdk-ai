# Metal shader translation golden test

A byte-for-byte regression check for the Metal driver's Xenos → DXBC → MSL shader translators.
Use it to prove that a refactor of the translators, or of the types they use, changes no output.

- `gen_fixtures.py` builds synthetic Xenos microcode in `fixtures/`, assembled from the documented
  instruction layouts. The fixtures contain no game-derived shaders. They cover vertex and pixel
  shaders, ALU operations (vector and scalar, co-issued, saturating, predicated), vertex fetches
  (full and mini), and texture fetches (1D, 2D, 3D, cube, LOD bias, offsets, filter overrides,
  register LOD, gradient, weight and LOD queries). They also cover memexport (eA/eD), control flow
  (loops, bool-constant and predicated execs, calls, jumps), kill, depth export and four color
  targets.
- `cases.txt` pairs each fixture with shader modifications and tool options (resolution scale,
  gamma, point and rectangle expansion, clip planes, depth/stencil modes, param gen).
- `run_golden.py` runs `msl_xlate_tool` on every case and compares the SHA-256 of each output with
  `golden.txt`. The outputs are the exit status, stdout (log timestamps stripped), MSL source,
  binding sidecar JSON, DXBC container and microcode disassembly. Cases where the MSL translator
  falls back still compare the DXBC and the fallback reason.

`msl_xlate_tool` links the `rexgpu-xenos-metal` object files, so it runs the same translator code
the driver ships. It is built with `REXGLUE_BUILD_TESTS` and runs as the CTest test
`metal_shader_translation_golden`:

    cmake --build --preset mac-arm64-release --target msl_xlate_tool
    ctest --test-dir out/build/mac-arm64 -C Release -R metal_shader_translation_golden

Change the golden file only when a change to translator output is intended. Regenerate it and
review the diff of `golden.txt`:

    python3 run_golden.py --tool out/mac-arm64/Release/msl_xlate_tool \
        --fixtures fixtures --golden golden.txt --update

Add `--keep <dir>` to keep every output for diffing.
