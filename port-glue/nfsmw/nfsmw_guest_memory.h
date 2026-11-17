// Forced include for the NFSMW generated code, added after the generated PCH
// (see CMakeLists.txt). The codegen's own volatile REX_LOAD_*/REX_STORE_* are
// kept as they are; the guest barrier does nothing.
#pragma once

#include "nfsmw_pch.h"

#define REX_GUEST_BARRIER() static_cast<void>(0)
