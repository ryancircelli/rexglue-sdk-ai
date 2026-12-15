#include "xam/xam_bodies.h"

#include <cstdlib>
#include <cstring>
#include <vector>

namespace rex::xam {

const bool g_trace_xam_calls = [] {
  const char* value = std::getenv("REX_NET_SYSTEM_LINK_TRACE");
  return value && (std::strcmp(value, "true") == 0 || std::strcmp(value, "1") == 0);
}();

namespace {

XAMBodyRegistrar* g_first = nullptr;
XAMBodyRegistrar* g_last = nullptr;

}  // namespace

std::span<const XAMBody> XAMExports::GetBodies() const {
  static const std::vector<XAMBody> kBodies = [] {
    std::vector<XAMBody> collected;
    for (const XAMBodyRegistrar* registrar = g_first; registrar; registrar = registrar->next_) {
      collected.push_back(registrar->body_);
    }
    return collected;
  }();
  return kBodies;
}

XAMBodyRegistrar::XAMBodyRegistrar(std::string_view name, PPCFunc* function) noexcept
    : body_{name, function} {
  (g_last ? g_last->next_ : g_first) = this;
  g_last = this;
}

}  // namespace rex::xam
