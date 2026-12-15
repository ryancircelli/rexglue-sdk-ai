/**
 * @file        ppc/vm/vm_title.h
 *
 * @copyright   Copyright (c) 2026 ryancircelli
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/platform.h>

/** Exported from librexppc-vm (the shared VM title library). */
#define REX_PPC_VM_API REX_DETAIL_EXPORT

/**
 * Runs any title with every guest instruction in the VM: no recompiled code and no game library.
 * Same signature and arguments as `rex_ios_run_title` from REX_TITLE_DYLIB, so a host that dlopens
 * `librexppc-vm.dylib` can start a title it has no `libgame_<id>.dylib` for. argv[0] is the module
 * name; the rest are the usual app arguments (--game_data_root=, --user_data_root=, --gpu.driver=
 * and so on), with the full window, GPU, audio and input requirements of a title app.
 *
 * Extra arguments, all optional:
 *   --vm-game=<folder or .m360>  same as --game_data_root=
 *   --vm-home=<dir>              app root and user data under it
 *   --vm-seconds=N               stop after N seconds and print the report (0 = run until exit)
 *   --vm-report=<file>           also write the report to a file
 *   --vm-count                   count executed guest instructions
 *   --vm-headless                no window, audio or input; no GPU unless --vm-gpu
 *   --vm-gpu                     with --vm-headless, still attach the Xenos driver (--gpu.driver=)
 *   --vm-scan                    decode every .pdata function statically, print coverage, exit
 *
 * @return The app's exit code.
 */
extern "C" REX_PPC_VM_API int rex_ios_run_title_vm(int argc, char** argv);
