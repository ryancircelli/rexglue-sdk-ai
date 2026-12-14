/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2026 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license.                                          *
 * See backends/metal/licenses/XeniOS-LICENSE for the full terms.             *
 ******************************************************************************
 */

// This file provides the single implementation point for metal-cpp to avoid
// duplicate symbol errors. It should be linked by all Metal backend files
// that need Metal API access.

#include <TargetConditionals.h>

#define NS_PRIVATE_IMPLEMENTATION
#define MTL_PRIVATE_IMPLEMENTATION
#define CA_PRIVATE_IMPLEMENTATION
#include "third_party/metal-cpp/Foundation/Foundation.hpp"
#include "third_party/metal-cpp/Metal/Metal.hpp"
#include "third_party/metal-cpp/QuartzCore/QuartzCore.hpp"

#if defined(TARGET_OS_SIMULATOR) && TARGET_OS_SIMULATOR
// iOS Simulator's Metal.framework does not export MTLIOErrorDomain / MTLTensorDomain, which
// metal-cpp's MTL_PRIVATE_IMPLEMENTATION references from static initializers.
extern "C" __attribute__((visibility("default"))) NS::ErrorDomain const MTLIOErrorDomain = nullptr;
extern "C" __attribute__((visibility("default"))) NS::ErrorDomain const MTLTensorDomain = nullptr;
#endif
