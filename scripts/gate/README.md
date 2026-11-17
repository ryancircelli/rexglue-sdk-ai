# Gate scripts for the v0.11 engine

    scripts/gate/gate-nfsmw.sh <sdk-tree> <out-dir>   # last line: GATE nfsmw: PASS|FAIL <details>
    scripts/gate/gate-bo2.sh   <sdk-tree> <out-dir>   # last line: GATE bo2: PASS|FAIL <details>

Same pass criteria and verdict format as the v0.10 gates (/tmp/bo2/metal360-sdk-branch/gate/GATE-NOTES.md);
the control numbers still come from that folder's frozen v0.10 trunk run. What changed for v0.11:

- The SDK is not copied into the game tree: the game builds with `-DREXSDK_DIR=<sdk-tree>`.
- Glue comes from `<sdk-tree>/port-glue/<game>` (override GATE_NFS_GLUE / GATE_BO2_GLUE), laid over a trunk
  skeleton (`git archive`, no sdk/) for tools/mac/pack_app.py and core/. Generated code comes from
  GATE_NFSMW_GENERATED / GATE_BO2_GENERATED (default: the metal-port lead's v0.11 codegen output) and is never
  regenerated (nocodegen.py).
- Flags: `--gpu.driver=metal`, `--hid.drivers=sdl3,script --hid.script.file=<route>`, env
  `REX_UI_SDL_START_MINIMIZED=true` (and `--window_start_minimized` alias), `REX_AUDIO_MUTE=true`. v0.10's
  `--gpu_plugin`, `--hid_virtual_pad_script`, `--input_log_state` are gone; the "Input state" line count is
  informational only (SlotTable/state log is deferred).
- The Metal frame log is written under `./logs`, so nfsmw-run.sh starts in the run's out dir.
- BO2: update root points at a folder without default_mp.xexp (GATE_BO2_UPDATE_ROOT) because the xexp path
  SIGBUSes on v0.11. The internet-play layer is off until PAS-48 lands; the verdict line says so.
- Builds only through buildq; runs only through runq, minimized and muted.
