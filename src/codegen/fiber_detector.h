/**
 * @file        codegen/fiber_detector.h
 * @brief       Auto-detection of Xbox 360 XAPI fiber routines for host fiber shimming
 *
 * @copyright   Copyright (c) 2026 ReXGlue Contributors
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <string>
#include <unordered_map>

#include <rex/types.h>

namespace rex::codegen {

class CodegenContext;
class FunctionGraph;

/**
 * Scans discovered functions in the graph for unambiguous Xbox 360 XAPI fiber entry points
 * (SwitchToFiber, ConvertThreadToFiber, ConvertFiberToThread, DeleteFiber, CreateFiber).
 *
 * Detection is gated on uniquely matching SwitchToFiber first so binaries that do not link
 * XAPI fibers never receive any auto-detected bindings. Ambiguous matches are skipped.
 *
 * @param graph Function graph with discovered instructions and resolved calls.
 * @return Map of shim registry name to detected guest entry address.
 */
std::unordered_map<std::string, u32> DetectFiberShims(const FunctionGraph& graph);

/**
 * Runs XAPI fiber auto-detection when `config.auto_detect_fiber_shims` is enabled and stores
 * non-overridden matches in `ctx.GetAnalysisState().detected_shims`.
 */
void DetectAndRecordFiberShims(CodegenContext& ctx);

}  // namespace rex::codegen
