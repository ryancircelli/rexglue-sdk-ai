/**
 * Fable II recomp: native Xenos -> MSL translator. See metal_msl_translator.h
 * and docs/native-translator.md.
 *
 * Every emitted sequence mirrors the corresponding DxbcShaderTranslator code
 * (src/graphics/pipeline/shader/dxbc_translator*.cpp in the private SDK tree):
 * same operations, same order, same intermediate rounding. Where the DXBC
 * path lowers to a specific AIR intrinsic through DXIL and Metal Shader
 * Converter, the MSL here uses the variant that lowers to the same intrinsic
 * (fast:: for exp2/log2/rsqrt/sqrt/fract/floor/trunc/min/max/saturate, plain
 * fdiv for rcp/div, fma() for DXBC mad, no contraction elsewhere).
 */

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include "rex/graphics/metal/metal_msl_translator.h"

#include <cfloat>
#include <cmath>
#include <cstddef>
#include <algorithm>
#include <array>
#include <functional>
#include <cctype>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

#include <fmt/format.h>

#include "rex/math.h"

namespace rex {
namespace gpu::v10 {
namespace metal {

using namespace ucode;

namespace {

// Exact float literal.
std::string F(float value) {
  if (!std::isfinite(value)) {
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return fmt::format("as_type<float>(0x{:08X}u)", bits);
  }
  std::string s = fmt::format("{:.9g}", value);
  if (s.find_first_of(".en") == std::string::npos) {
    s += ".0";
  }
  // Only a negative literal needs parentheses (after a binary operator).
  return s[0] == '-' ? "(" + s + "f)" : s + "f";
}

std::string U(uint32_t value) { return fmt::format("{}u", value); }

const char kComp[] = {'x', 'y', 'z', 'w'};

bool IsSimpleIdent(const std::string& s) {
  if (s.empty()) {
    return false;
  }
  for (unsigned char c : s) {
    if (!std::isalnum(c) && c != '_') {
      return false;
    }
  }
  return true;
}

const char* FloatVecType(uint32_t count) {
  switch (count) {
    case 1:
      return "float";
    case 2:
      return "float2";
    case 3:
      return "float3";
    default:
      return "float4";
  }
}

std::string Mask(uint32_t mask) {
  std::string s;
  for (uint32_t i = 0; i < 4; ++i) {
    if (mask & (1u << i)) {
      s += kComp[i];
    }
  }
  return s;
}

// Top-level argument buffer slots (MetalCommandProcessor::GraphicsRootABSlot).
constexpr uint32_t kSlotSRVSpace1 = 1;  // 2D array view heap
constexpr uint32_t kSlotSRVSpace2 = 2;  // 3D view heap
constexpr uint32_t kSlotSRVSpace3 = 3;  // cube view heap
constexpr uint32_t kSlotSampler = 9;
constexpr uint32_t kSlotCBVSystem = 10;
constexpr uint32_t kSlotCBVBoolLoop = 12;
constexpr uint32_t kSlotCBVPixelFloat = 21;
constexpr uint32_t kSlotCBVPixelFetch = 22;
constexpr uint32_t kSlotCBVPixelDescriptorIndices = 23;
constexpr uint32_t kSlotSRVSpace0 = 0;  // shared memory (system view table)
constexpr uint32_t kSlotUAVSpace0 = 5;  // shared memory as UAV
constexpr uint32_t kSlotCBVVertexFloat = 11;
constexpr uint32_t kSlotCBVVertexFetch = 13;
constexpr uint32_t kSlotCBVVertexDescriptorIndices = 14;

bool IsIdentChar(char c) { return std::isalnum((unsigned char)c) || c == '_'; }

// Whether `ident` (which may contain '.') occurs in `code` as a whole token.
bool UsesIdent(const std::string& code, const std::string& ident) {
  for (size_t pos = code.find(ident); pos != std::string::npos;
       pos = code.find(ident, pos + 1)) {
    size_t end = pos + ident.size();
    if ((pos == 0 || !IsIdentChar(code[pos - 1])) &&
        (end == code.size() || !IsIdentChar(code[end]))) {
      return true;
    }
  }
  return false;
}

// The top-level argument buffer (XeTop) and the descriptor structs `code`
// uses: members it never reads become plain 8-byte slots (same layout), and
// the slots after the last one it reads are left out.
std::string TopDeclaration(const std::string& code) {
  static const struct {
    uint32_t slot;
    const char* type;
    const char* name;
  } kMembers[] = {
      {kSlotSRVSpace0, "constant XeBuf*", "srv0"},
      {kSlotSRVSpace1, "constant XeTex2DA*", "t2d"},
      {kSlotSRVSpace2, "constant XeTex3D*", "t3d"},
      {kSlotSRVSpace3, "constant XeTexCube*", "tcube"},
      {kSlotUAVSpace0, "constant XeBuf*", "uav0"},
      {kSlotSampler, "constant XeSmp*", "smp"},
      {kSlotCBVSystem, "constant uint*", "sys"},
      {kSlotCBVVertexFloat, "constant float4*", "vs_float"},
      {kSlotCBVBoolLoop, "constant uint*", "bool_loop"},
      {kSlotCBVVertexFetch, "constant uint*", "vs_fetch"},
      {kSlotCBVVertexDescriptorIndices, "constant uint*", "vs_desc"},
      {kSlotCBVPixelFloat, "constant float4*", "ps_float"},
      {kSlotCBVPixelFetch, "constant uint*", "ps_fetch"},
      {kSlotCBVPixelDescriptorIndices, "constant uint*", "ps_desc"},
  };
  static const char* const kStructs[][2] = {
      {"XeTex2DA", "struct XeTex2DA { uint64_t va; texture2d_array<float> t; uint64_t meta; };\n"},
      {"XeTex3D", "struct XeTex3D { uint64_t va; texture3d<float> t; uint64_t meta; };\n"},
      {"XeTexCube", "struct XeTexCube { uint64_t va; texturecube<float> t; uint64_t meta; };\n"},
      {"XeSmp", "struct XeSmp { sampler s; uint64_t a; uint64_t b; };\n"},
      // Raw buffer descriptor (shared memory): address, view, size in bytes.
      {"XeBuf", "struct XeBuf { device uint* va; uint64_t view; uint64_t size; };\n"},
  };
  std::string members;
  uint32_t next = 0;
  for (const auto& m : kMembers) {
    if (!UsesIdent(code, std::string("xe_tl.") + m.name)) {
      continue;
    }
    if (m.slot > next) {
      members += fmt::format(" uint64_t u{}[{}];", next, m.slot - next);
    }
    members += fmt::format(" {} {};", m.type, m.name);
    next = m.slot + 1;
  }
  if (members.empty()) {
    members = " uint64_t u0;";
  }
  std::string s;
  for (const auto& st : kStructs) {
    if (UsesIdent(code, st[0]) || UsesIdent(members, st[0])) {
      s += st[1];
    }
  }
  return s + "struct XeTop {" + members + " };\n";
}

}  // namespace

std::string MslShaderTranslator::Operand::Masked(uint32_t mask) const {
  std::string sw;
  bool identity = (mask == 0b1111u);
  for (uint32_t i = 0; i < 4; ++i) {
    if (mask & (1u << i)) {
      sw += swizzle[i];
      if (swizzle[i] != kComp[i]) {
        identity = false;
      }
    }
  }
  std::string s = identity ? base : (base + "." + sw);
  if (abs) {
    s = "abs(" + s + ")";
  }
  if (neg) {
    s = "(-" + s + ")";
  }
  return s;
}

std::string MslShaderTranslator::Operand::Vec() const {
  return Masked(0b1111u);
}

std::string MslShaderTranslator::Operand::Comp(uint32_t i) const {
  std::string s = base + "." + swizzle[i & 3];
  if (abs) {
    s = "abs(" + s + ")";
  }
  if (neg) {
    s = "(-" + s + ")";
  }
  return s;
}

MslShaderTranslator::MslShaderTranslator(const MslTranslatorConfig& config)
    : config_(config) {}

MslShaderTranslator::~MslShaderTranslator() = default;

void MslShaderTranslator::Reset() {
  ShaderTranslator::Reset();
  fail_reason_.clear();
  body_.clear();
  hoisted_.clear();
  hoisted_names_.clear();
  indent_ = 1;
  temp_counter_ = 0;
  uses_position_ = false;
  uses_front_face_ = false;
  uses_point_coord_ = false;
  uses_sample_mask_out_ = false;
  writes_depth_out_ = false;
  depth_out_less_equal_ = false;
  vertex_pse_written_ = false;
  uses_helper_frc_ = false;
  uses_helper_weights_frc_ = false;
  uses_helper_shared_load_ = false;
  uses_helper_f32_to_f16_ = false;
  uses_helper_shared_memexport_ = false;
  uses_helper_bswap_ = false;
  uses_helper_mul_ = false;
  uses_helper_dp_ = 0;
  uses_helper_pwl_to_linear_ = false;
  uses_helper_linear_to_pwl_ = false;
  uses_helper_tex_post_ = false;
  uses_local_ps_ = false;
  uses_local_p0_ = false;
  uses_local_a0_ = false;
  uses_local_aL_ = false;
  uses_local_grad_h_lod_ = false;
  uses_local_grad_v_ = false;
  uses_local_vfetch_ = false;
  uses_local_smem_ = false;
  cf_exec_bool_constant_ = kBoolNone;
  cf_exec_bool_constant_condition_ = false;
  cf_exec_predicated_ = false;
  cf_exec_predicate_condition_ = false;
  cf_instruction_predicate_if_open_ = false;
  cf_instruction_predicate_condition_ = false;
  cf_exec_predicate_written_ = false;
  jump_skip_targets_.clear();
  pending_flag_targets_.clear();
  loops_.clear();
  backward_jump_ends_.clear();
  loop_counter_ = 0;
  declared_flag_targets_.clear();
  flag_guard_open_ = false;
  current_cf_index_ = 0;
  open_blocks_ = 0;
}

uint32_t MslShaderTranslator::GetModificationRegisterCount() const {
  Modification m = modification();
  return is_vertex_shader() ? m.vertex.dynamic_addressable_register_count
                            : m.pixel.dynamic_addressable_register_count;
}

void MslShaderTranslator::Fail(const std::string& reason) {
  if (fail_reason_.empty()) {
    fail_reason_ = reason;
  }
}

template <typename... Args>
void MslShaderTranslator::Line(const char* format, const Args&... args) {
  body_.append(size_t(indent_) * 2, ' ');
  body_ += fmt::format(fmt::runtime(format), args...);
  body_ += '\n';
}

void MslShaderTranslator::Open(const std::string& header) {
  Line("{} {{", header);
  ++indent_;
  ++open_blocks_;
}

void MslShaderTranslator::Close() {
  if (!open_blocks_) {
    Fail("internal: unbalanced block");
    return;
  }
  --indent_;
  --open_blocks_;
  Line("}}");
}

std::string MslShaderTranslator::NewTemp(const char* prefix) {
  return fmt::format("{}{}", prefix, temp_counter_++);
}

std::string MslShaderTranslator::Hoist(const char* type, const char* prefix,
                                       const std::string& expr) {
  auto [it, added] = hoisted_names_.try_emplace(std::string(type) + ' ' + expr);
  if (added) {
    it->second = NewTemp(prefix);
    hoisted_ += fmt::format("  {} {} = {};\n", type, it->second, expr);
  }
  return it->second;
}

std::string MslShaderTranslator::SysU(size_t offset) const {
  return fmt::format("xe_sys[{}]", offset / sizeof(uint32_t));
}

std::string MslShaderTranslator::SysF(size_t offset) const {
  return fmt::format("as_type<float>(xe_sys[{}])", offset / sizeof(uint32_t));
}

std::string MslShaderTranslator::FetchWord(uint32_t fetch_constant,
                                           uint32_t word) {
  return fmt::format("xe_fetch[{}]", fetch_constant * 6 + word);
}

std::string MslShaderTranslator::BoolConstant(uint32_t index) const {
  return fmt::format("((xe_bool_loop[{}] & {}) != 0u)", index >> 5,
                     U(uint32_t(1) << (index & 31)));
}

MslTranslationResult MslShaderTranslator::Translate(
    DxbcShader& shader, uint64_t modification,
    const std::vector<MslBakedDword>& baked) {
  MslTranslationResult result = Translate(shader, modification);
  if (!result.ok || baked.empty()) {
    return result;
  }
  // Every constant-buffer read in the emitted code is `<buffer>[<literal>]`.
  static const char* kNames[] = {"xe_sys[", "xe_bool_loop[", "xe_fetch["};
  std::unordered_map<uint64_t, const MslBakedDword*> lookup;
  for (const MslBakedDword& b : baked) {
    if (b.buffer <= MslBakedDword::kFetch && b.mask) {
      lookup[(uint64_t(b.buffer) << 32) | b.index] = &b;
    }
  }
  std::unordered_set<const MslBakedDword*> used;
  std::string out;
  out.reserve(result.source.size() + baked.size() * 32);
  const std::string& src = result.source;
  size_t pos = 0;
  while (pos < src.size()) {
    size_t best = std::string::npos;
    uint32_t best_buffer = 0;
    for (uint32_t k = 0; k < 3; ++k) {
      size_t f = src.find(kNames[k], pos);
      if (f < best) {
        best = f;
        best_buffer = k;
      }
    }
    if (best == std::string::npos) {
      out.append(src, pos, std::string::npos);
      break;
    }
    out.append(src, pos, best - pos);
    size_t num_start = best + std::strlen(kNames[best_buffer]);
    size_t num_end = num_start;
    while (num_end < src.size() && src[num_end] >= '0' && src[num_end] <= '9') {
      ++num_end;
    }
    // Must be preceded by a non-identifier character (not e.g. "my_xe_sys[").
    bool word_start = best == 0 || !(std::isalnum((unsigned char)src[best - 1]) ||
                                     src[best - 1] == '_');
    if (!word_start || num_end == num_start || num_end >= src.size() ||
        src[num_end] != ']') {
      out.append(src, best, num_start - best);
      pos = num_start;
      continue;
    }
    uint32_t index = uint32_t(std::stoul(src.substr(num_start, num_end - num_start)));
    std::string access = src.substr(best, num_end + 1 - best);
    auto it = lookup.find((uint64_t(best_buffer) << 32) | index);
    if (it != lookup.end()) {
      used.insert(it->second);
    }
    if (it == lookup.end()) {
      out += access;
    } else if (it->second->mask == 0xFFFFFFFFu) {
      out += fmt::format("{}u", it->second->value);
    } else {
      out += fmt::format("(({} & {}u) | {}u)", access, ~it->second->mask,
                         it->second->value & it->second->mask);
    }
    pos = num_end + 1;
  }
  result.source = std::move(out);
  for (const MslBakedDword& b : baked) {
    if (used.count(&b)) {
      result.baked_used.push_back(b);
    }
  }
  return result;
}

MslTranslationResult MslShaderTranslator::Translate(DxbcShader& shader,
                                                    uint64_t modification) {
  MslTranslationResult result;
  if (shader.type() != xenos::ShaderType::kPixel &&
      shader.type() != xenos::ShaderType::kVertex) {
    result.reason = "unsupported shader type";
    return result;
  }
  if (!shader.is_ucode_analyzed()) {
    result.reason = "ucode not analyzed";
    return result;
  }
  // A private translation object: does not touch the shader's translations.
  struct LocalTranslation : public Shader::Translation {
    LocalTranslation(Shader& s, uint64_t m) : Translation(s, m) {}
  } translation(shader, modification);
  dxbc_shader_ = &shader;
  jump_flags_mode_ = false;
  TranslateAnalyzedShader(translation);
  if (failed() && fail_reason_ == "crossing forward jumps") {
    jump_flags_mode_ = true;
    TranslateAnalyzedShader(translation);
  }
  jump_flags_mode_ = false;
  dxbc_shader_ = nullptr;
  if (failed()) {
    result.reason = fail_reason_;
    return result;
  }
  const std::vector<uint8_t>& bytes = translation.translated_binary();
  result.source.assign(bytes.begin(), bytes.end());
  result.entry_point =
      shader.type() == xenos::ShaderType::kVertex
          ? (IsNativeDomainType(Modification(modification)
                                        .vertex.host_vertex_shader_type)
                 ? (config_.domain_cpu_pattern ? "xe_native_ds_cpu"
                                               : "xe_native_ds")
                 : (config_.points_mesh ? "xe_native_ms_points" :
                    config_.expand_points
                        ? "xe_native_vs_points"
                        : (config_.expand_rects ? "xe_native_vs_rects"
                                                : "xe_native_vs")))
          : "xe_native_ps";
  result.ok = !result.source.empty();
  if (!result.ok) {
    result.reason = "empty output";
  }
  return result;
}

// ---------------------------------------------------------------------------
// Prologue
// ---------------------------------------------------------------------------

void MslShaderTranslator::StartTranslation() {
  const Shader& shader = current_shader();
  Modification m = modification();
  // Backward jumps become `while (true)` loops from the target label to the
  // last backward jump to it; find them before the label is reached.
  for (uint32_t i = 0; i < shader.cf_pair_index_bound(); ++i) {
    ucode::ControlFlowInstruction cf_ab[2];
    ucode::UnpackControlFlowInstructions(shader.ucode_data().data() + i * 3,
                                         cf_ab);
    for (uint32_t j = 0; j < 2; ++j) {
      uint32_t cf_index = i * 2 + j;
      uint32_t target;
      if (cf_ab[j].opcode() == ucode::ControlFlowOpcode::kCondJmp) {
        target = cf_ab[j].cond_jmp.address();
      } else {
        continue;
      }
      if (target <= cf_index) {
        uint32_t& end = backward_jump_ends_[target];
        end = std::max(end, cf_index);
      }
    }
  }
  if (shader.uses_register_dynamic_addressing()) {
    Fail("dynamic register addressing");
  }
#if defined(TARGET_OS_SIMULATOR) && TARGET_OS_SIMULATOR
  // iOS Simulator does not support nested argument buffer pointers; bind the 6 descriptor tables directly.
  constexpr const char* kSimHeapEntryParams =
      ", constant XeTex2DA* xe_t2d [[buffer(0)]], constant XeSmp* xe_smp [[buffer(1)]], "
      "constant XeTex3D* xe_t3d [[buffer(10)]], constant XeTexCube* xe_tcube [[buffer(11)]], "
      "constant XeBuf* xe_srv0 [[buffer(12)]], constant XeBuf* xe_uav0 [[buffer(13)]]";
  constexpr const char* kSimHeapHelperParams =
      ", constant XeTex2DA* xe_t2d, constant XeSmp* xe_smp, "
      "constant XeTex3D* xe_t3d, constant XeTexCube* xe_tcube, "
      "constant XeBuf* xe_srv0, constant XeBuf* xe_uav0";
  constexpr const char* kSimHeapHelperArgs =
      ", xe_t2d, xe_smp, xe_t3d, xe_tcube, xe_srv0, xe_uav0";
#else
  constexpr const char* kSimHeapEntryParams = "";
  constexpr const char* kSimHeapHelperParams = "";
  constexpr const char* kSimHeapHelperArgs = "";
#endif
  if (is_vertex_shader()) {
    StartVertexShader();
    return;
  }
  DeclareMemExport();
  // Float24 depth (docs/no-converter.md): converted in the epilogue like
  // CompletePixelShader_DSV_DepthTo24Bit, from the position's depth. The DXBC
  // declares SV_Position with sample interpolation for this; the converter's
  // output nevertheless converts the pixel-centre depth (measured with 4x MSAA
  // in tools/shaderlab/xlate_diff.mm: only edge pixels hold per-sample
  // depths), and so does this code, bit for bit.
  if (DsvWritingFloat24() && !shader.writes_depth()) {
    uses_position_ = true;
  }
  if (DsvApplyingPolygonOffset()) {
    Fail("shader polygon offset");
  }

  // Guest registers: interpolators or zero.
  uint32_t interpolator_mask = m.pixel.interpolator_mask;
  uint32_t param_gen_interpolator =
      (m.pixel.param_gen_enable &&
       m.pixel.param_gen_interpolator < register_count())
          ? m.pixel.param_gen_interpolator
          : UINT32_MAX;
  for (uint32_t i = 0; i < register_count(); ++i) {
    if (i < xenos::kMaxInterpolators && (interpolator_mask & (1u << i)) &&
        i != param_gen_interpolator) {
      Line("float4 r{} = xe_in.v{};", i,
           rex::bit_count(interpolator_mask & ((1u << i) - 1)));
    } else {
      Line("float4 r{} = float4(0.0f);", i);
    }
  }
  if (param_gen_interpolator != UINT32_MAX) {
    const uint32_t rt_scale_x =
        m.pixel.render_target_native_scale ? 1u
                                           : config_.draw_resolution_scale_x;
    const uint32_t rt_scale_y =
        m.pixel.render_target_native_scale ? 1u
                                           : config_.draw_resolution_scale_y;
    uses_position_ = true;
    std::string pg = fmt::format("r{}", param_gen_interpolator);
    Line("{}.xy = fast::floor(xe_in.pos.xy);", pg);
    if (rt_scale_x > 1) {
      Line("{}.x = {}.x * {};", pg, pg, F(1.0f / rt_scale_x));
    }
    if (rt_scale_y > 1) {
      Line("{}.y = {}.y * {};", pg, pg, F(1.0f / rt_scale_y));
    }
    if (m.pixel.param_gen_point) {
      // Point: always front-facing, the point flag in the sign of Y, and the
      // sprite coordinates (saturated) in ZW.
      Line("{}.x = abs({}.x);", pg, pg);
      Line("{}.y = -abs({}.y);", pg, pg);
      Line("{}.zw = fast::saturate(xe_in.point_coord.xy);", pg);
      uses_point_coord_ = true;
    } else {
      Line("{}.xy = abs({}.xy);", pg, pg);
      Open(fmt::format(
          "if ((xe_sys[{}] & {}) != 0u)",
          offsetof(SystemConstants, flags) / 4,
          U(DxbcShaderTranslator::kSysFlag_PrimitivePolygonal)));
      uses_front_face_ = true;
      Line("{}.x = xe_in.front_face ? {}.x : -{}.x;", pg, pg, pg);
      Close();
      Line("{}.z = as_type<float>(extract_bits(xe_sys[{}], {}, 1) << 31);", pg,
           offsetof(SystemConstants, flags) / 4,
           uint32_t(DxbcShaderTranslator::kSysFlag_PrimitiveLine_Shift));
      Line("{}.w = 0.0f;", pg);
    }
  }

  // Internal color/depth outputs (state locals are emitted on demand in
  // CompleteTranslation before the body).
  uint32_t writes_color = shader.writes_color_targets();
  for (uint32_t i = 0; i < 4; ++i) {
    if (writes_color & (1u << i)) {
      Line("float4 xe_oc{} = float4(0.0f);", i);
    }
  }
  if (shader.writes_depth()) {
    Line("float xe_odepth = 0.0f;");
  }
  // The guest program; `break` ends it (exec end).
  Open("do");
}

// ---------------------------------------------------------------------------
// Control flow
// ---------------------------------------------------------------------------

void MslShaderTranslator::UpdateExecConditionals(
    ParsedExecInstruction::Type type, uint32_t bool_constant_index,
    bool condition) {
  bool merge = false;
  if (type == ParsedExecInstruction::Type::kConditional) {
    merge = cf_exec_bool_constant_ == bool_constant_index &&
            cf_exec_bool_constant_condition_ == condition;
  } else if (type == ParsedExecInstruction::Type::kPredicated) {
    merge = !cf_exec_predicate_written_ && cf_exec_predicated_ &&
            cf_exec_predicate_condition_ == condition;
  } else {
    merge = cf_exec_bool_constant_ == kBoolNone && !cf_exec_predicated_;
  }
  if (merge) {
    return;
  }
  CloseExecConditionals();
  if (type == ParsedExecInstruction::Type::kConditional) {
    Open(fmt::format("if ({}{})", condition ? "" : "!",
                     BoolConstant(bool_constant_index)));
    cf_exec_bool_constant_ = bool_constant_index;
    cf_exec_bool_constant_condition_ = condition;
  } else if (type == ParsedExecInstruction::Type::kPredicated) {
    uses_local_p0_ = true;
    Open(fmt::format("if ({}p0)", condition ? "" : "!"));
    cf_exec_predicated_ = true;
    cf_exec_predicate_condition_ = condition;
  }
}

void MslShaderTranslator::CloseExecConditionals() {
  CloseInstructionPredication();
  if (cf_exec_bool_constant_ != kBoolNone || cf_exec_predicated_) {
    Close();
    cf_exec_bool_constant_ = kBoolNone;
    cf_exec_predicated_ = false;
  }
  cf_exec_predicate_written_ = false;
}

void MslShaderTranslator::UpdateInstructionPredication(bool predicated,
                                                       bool condition) {
  if (!predicated) {
    CloseInstructionPredication();
    return;
  }
  if (cf_instruction_predicate_if_open_) {
    if (cf_instruction_predicate_condition_ == condition) {
      return;
    }
    CloseInstructionPredication();
  }
  if (!cf_exec_predicate_written_ && cf_exec_predicated_ &&
      cf_exec_predicate_condition_ == condition) {
    return;
  }
  uses_local_p0_ = true;
  Open(fmt::format("if ({}p0)", condition ? "" : "!"));
  cf_instruction_predicate_if_open_ = true;
  cf_instruction_predicate_condition_ = condition;
}

void MslShaderTranslator::CloseInstructionPredication() {
  if (cf_instruction_predicate_if_open_) {
    Close();
    cf_instruction_predicate_if_open_ = false;
  }
}

std::string MslShaderTranslator::FlagGuardExpr() const {
  std::string e;
  for (uint32_t t : pending_flag_targets_) {
    e += (e.empty() ? "" : " || ") + fmt::format("xe_j{}", t);
  }
  return e;
}

void MslShaderTranslator::OpenFlagGuard() {
  if (!pending_flag_targets_.empty()) {
    Open(fmt::format("if (!({}))", FlagGuardExpr()));
    flag_guard_open_ = true;
  }
}

void MslShaderTranslator::CloseFlagGuard() {
  CloseExecConditionals();
  if (flag_guard_open_) {
    Close();
    flag_guard_open_ = false;
  }
}

void MslShaderTranslator::ProcessLabel(uint32_t cf_index) {
  auto backward = backward_jump_ends_.find(cf_index);
  if (cf_index == 0) {
    if (backward != backward_jump_ends_.end()) {
      OpenBackwardLoop(cf_index, backward->second);
    }
    return;
  }
  CloseExecConditionals();
  if (jump_flags_mode_) {
    CloseFlagGuard();
    pending_flag_targets_.erase(
        std::remove(pending_flag_targets_.begin(), pending_flag_targets_.end(),
                    cf_index),
        pending_flag_targets_.end());
    // Inside a loop the jump may run again: a flag set in one iteration must
    // not skip the next one.
    if (!loops_.empty() &&
        std::find(declared_flag_targets_.begin(), declared_flag_targets_.end(),
                  cf_index) != declared_flag_targets_.end()) {
      Line("xe_j{} = false;", cf_index);
    }
    OpenFlagGuard();
    if (backward != backward_jump_ends_.end()) {
      OpenBackwardLoop(cf_index, backward->second);
    }
    return;
  }
  // Close the forward-jump blocks that end here. A label that is the target
  // of a block which is not innermost means the jumps cross (retried in flag
  // mode).
  while (!jump_skip_targets_.empty() &&
         jump_skip_targets_.back() == cf_index) {
    Close();
    jump_skip_targets_.pop_back();
  }
  for (uint32_t target : jump_skip_targets_) {
    if (target == cf_index) {
      Fail("crossing forward jumps");
    }
  }
  if (backward != backward_jump_ends_.end()) {
    OpenBackwardLoop(cf_index, backward->second);
  }
}

void MslShaderTranslator::OpenBackwardLoop(uint32_t cf_index,
                                           uint32_t end_address) {
  // Like a counted loop (ProcessLoopStartInstruction): forward jumps pending
  // here must end after the loop, and in flag mode the loop gets its own flag
  // scope. Every backward jump to this label is `continue`; the last one also
  // leaves the loop when not taken.
  std::vector<uint32_t> outer_flags;
  bool outer_guard_open = false;
  if (jump_flags_mode_) {
    for (uint32_t t : pending_flag_targets_) {
      if (t <= end_address) {
        Fail("forward jump into a backward-jump loop");
        return;
      }
    }
    CloseFlagGuard();
    OpenFlagGuard();
    outer_flags = pending_flag_targets_;
    outer_guard_open = flag_guard_open_;
    pending_flag_targets_.clear();
    flag_guard_open_ = false;
  }
  for (uint32_t t : jump_skip_targets_) {
    if (t <= end_address) {
      Fail("forward jump into a backward-jump loop");
      return;
    }
  }
  LoopFrame f;
  f.id = uint32_t(loops_.size() + loop_counter_++);
  f.constant = UINT32_MAX;
  f.skip_address = end_address + 1;
  f.body_address = cf_index;
  f.jump_depth = uint32_t(jump_skip_targets_.size());
  f.outer_flags = std::move(outer_flags);
  f.outer_guard_open = outer_guard_open;
  f.backward = true;
  f.end_address = end_address;
  Open("while (true)");
  loops_.push_back(f);
}

void MslShaderTranslator::ProcessExecInstructionBegin(
    const ParsedExecInstruction& instr) {
  UpdateExecConditionals(instr.type, instr.bool_constant_index,
                         instr.condition);
}

void MslShaderTranslator::ProcessExecInstructionEnd(
    const ParsedExecInstruction& instr) {
  if (instr.is_end) {
    if (!loops_.empty()) {
      Fail("exec end inside a loop");
      return;
    }
    CloseInstructionPredication();
    Line("break;");
  }
}

void MslShaderTranslator::ProcessLoopStartInstruction(
    const ParsedLoopStartInstruction& instr) {
  // Mirrors the DXBC translator: count in bits 0:7 of the loop constant
  // (bool/loop buffer dwords 8+), initial aL in 8:15 unless repeating, aL
  // step (signed) in 16:23; a zero count skips the loop. Structured as a
  // while loop over the body, which must be the CF range up to its endloop.
  CloseExecConditionals();
  // Flag mode: pending jumps must end after the loop. The loop runs under
  // the current guard and gets its own flag scope (labels inside the loop
  // never close the outer guard).
  std::vector<uint32_t> outer_flags;
  bool outer_guard_open = false;
  if (jump_flags_mode_) {
    for (uint32_t t : pending_flag_targets_) {
      if (t < instr.loop_skip_address) {
        Fail("forward jump into a loop");
        return;
      }
    }
    CloseFlagGuard();
    OpenFlagGuard();
    outer_flags = pending_flag_targets_;
    outer_guard_open = flag_guard_open_;
    pending_flag_targets_.clear();
    flag_guard_open_ = false;
  }
  // A loop nested inside forward-jump ranges is fine when those ranges end
  // after it (structured nesting).
  for (uint32_t t : jump_skip_targets_) {
    if (t < instr.loop_skip_address) {
      Fail("forward jump into a loop");
      return;
    }
  }
  if (instr.loop_skip_address <= current_cf_index_) {
    Fail("loop skip address");
    return;
  }
  LoopFrame f;
  f.id = uint32_t(loops_.size() + loop_counter_++);
  f.constant = instr.loop_constant_index;
  f.skip_address = instr.loop_skip_address;
  f.body_address = current_cf_index_ + 1;
  f.jump_depth = uint32_t(jump_skip_targets_.size());
  f.outer_flags = std::move(outer_flags);
  f.outer_guard_open = outer_guard_open;
  uses_local_aL_ = true;
  std::string lc = fmt::format("xe_bool_loop[{}]", 8 + instr.loop_constant_index);
  Line("uint xe_lc{} = {} & 255u;", f.id, lc);
  Line("int xe_aL_saved{} = xe_aL;", f.id);
  Open(fmt::format("if (xe_lc{} != 0u)", f.id));
  if (!instr.is_repeat) {
    Line("xe_aL = int(extract_bits({}, 8, 8));", lc);
  }
  Open("while (true)");
  loops_.push_back(f);
}

void MslShaderTranslator::ProcessLoopEndInstruction(
    const ParsedLoopEndInstruction& instr) {
  CloseExecConditionals();
  if (loops_.empty() || loops_.back().backward ||
      loops_.back().constant != instr.loop_constant_index ||
      loops_.back().body_address != instr.loop_body_address ||
      loops_.back().skip_address != current_cf_index_ + 1) {
    Fail("unstructured loop");
    return;
  }
  if (jump_flags_mode_ ? !pending_flag_targets_.empty()
                       : jump_skip_targets_.size() != loops_.back().jump_depth) {
    Fail("forward jump out of a loop");
    return;
  }
  if (jump_flags_mode_ && flag_guard_open_) {
    Close();
    flag_guard_open_ = false;
  }
  LoopFrame f = loops_.back();
  loops_.pop_back();
  Line("xe_lc{} = xe_lc{} - 1u;", f.id, f.id);
  if (instr.is_predicated_break) {
    uses_local_p0_ = true;
    Line("if (xe_lc{} == 0u || {}p0) {{ break; }}", f.id,
         instr.predicate_condition ? "" : "!");
  } else {
    Line("if (xe_lc{} == 0u) {{ break; }}", f.id);
  }
  Line("xe_aL = xe_aL + extract_bits(as_type<int>(xe_bool_loop[{}]), 16, 8);",
       8 + instr.loop_constant_index);
  Close();  // while
  Close();  // if count
  Line("xe_aL = xe_aL_saved{};", f.id);
  if (jump_flags_mode_) {
    pending_flag_targets_ = f.outer_flags;
    flag_guard_open_ = f.outer_guard_open;
  }
}

void MslShaderTranslator::ProcessCallInstruction(const ParsedCallInstruction&) {
  Fail("call");
}
void MslShaderTranslator::ProcessReturnInstruction(
    const ParsedReturnInstruction&) {
  Fail("return");
}

void MslShaderTranslator::ProcessJumpInstruction(
    const ParsedJumpInstruction& instr) {
  // Forward jumps: the skipped range becomes `if (!taken) { ... }` (or a flag
  // guard in flag mode). Backward jumps: `continue` in the `while (true)`
  // opened at the target label (OpenBackwardLoop).
  CloseExecConditionals();
  std::string taken;
  switch (instr.type) {
    case ParsedJumpInstruction::Type::kUnconditional:
      taken = "true";
      break;
    case ParsedJumpInstruction::Type::kConditional:
      taken = fmt::format("{}{}", instr.condition ? "" : "!",
                          BoolConstant(instr.bool_constant_index));
      break;
    case ParsedJumpInstruction::Type::kPredicated:
      uses_local_p0_ = true;
      taken = fmt::format("{}p0", instr.condition ? "" : "!");
      if (is_pixel_shader() && instr.target_address > current_cf_index_) {
        // Keep the whole quad on the same path so later derivatives are valid.
        std::string quad_jump = NewTemp("qj");
        // quad_shuffle_xor is not defined for bool; reduce as uint.
        Line("uint {} = {} ? 1u : 0u;", quad_jump, taken);
        Line("{} = {} & quad_shuffle_xor({}, 1);", quad_jump, quad_jump,
             quad_jump);
        Line("{} = {} & quad_shuffle_xor({}, 2);", quad_jump, quad_jump,
             quad_jump);
        taken = fmt::format("({} != 0u)", quad_jump);
      }
      break;
  }
  if (instr.target_address <= current_cf_index_) {
    if (loops_.empty() || !loops_.back().backward ||
        loops_.back().body_address != instr.target_address) {
      Fail("unstructured backward jump");
      return;
    }
    LoopFrame& f = loops_.back();
    if (current_cf_index_ != f.end_address) {
      // An earlier backward jump to the same label: inside forward-jump
      // blocks of the loop is fine for `continue`, but not in flag mode,
      // where the flags of the loop scope would not be reset.
      if (jump_flags_mode_ && !pending_flag_targets_.empty()) {
        Fail("backward jump under a jump flag");
        return;
      }
      Line("if ({}) {{ continue; }}", taken);
      return;
    }
    if (jump_flags_mode_ ? !pending_flag_targets_.empty()
                         : jump_skip_targets_.size() != f.jump_depth) {
      Fail("forward jump out of a backward-jump loop");
      return;
    }
    if (jump_flags_mode_ && flag_guard_open_) {
      Close();
      flag_guard_open_ = false;
    }
    LoopFrame done = f;
    loops_.pop_back();
    Line("if ({}) {{ continue; }}", taken);
    Line("break;");
    Close();  // while
    if (jump_flags_mode_) {
      pending_flag_targets_ = done.outer_flags;
      flag_guard_open_ = done.outer_guard_open;
    }
    return;
  }
  if (jump_flags_mode_) {
    // Evaluated where the jump is (inside the current guard).
    const uint32_t t = instr.target_address;
    if (std::find(declared_flag_targets_.begin(), declared_flag_targets_.end(),
                  t) == declared_flag_targets_.end()) {
      declared_flag_targets_.push_back(t);
    }
    Line("if ({}) {{ xe_j{} = true; }}", taken, t);
    CloseFlagGuard();
    if (std::find(pending_flag_targets_.begin(), pending_flag_targets_.end(),
                  t) == pending_flag_targets_.end()) {
      pending_flag_targets_.push_back(t);
    }
    OpenFlagGuard();
    return;
  }
  if (!jump_skip_targets_.empty() &&
      instr.target_address > jump_skip_targets_.back()) {
    Fail("crossing forward jumps");
  }
  jump_skip_targets_.push_back(instr.target_address);
  Open(fmt::format("if (!({}))", taken));
}

void MslShaderTranslator::ProcessAllocInstruction(
    const ParsedAllocInstruction& instr, uint8_t export_eM) {
  // DxbcShaderTranslator::ProcessAllocInstruction.
  bool start_memexport = instr.type == ucode::AllocType::kMemory &&
                         current_shader().memexport_eM_written();
  if (export_eM || start_memexport) {
    CloseExecConditionals();
  }
  if (export_eM) {
    ExportToMemory(export_eM);
    Line("xe_me_written = 0u;");
    for (uint32_t i = 0; i < 5; ++i) {
      if (export_eM & (1u << i)) {
        Line("xe_eM{} = float4(0.0f);", i);
      }
    }
  }
  if (start_memexport) {
    Line("xe_eA = float4(0.0f);");
  }
}

void MslShaderTranslator::ProcessVertexFetchInstruction(
    const ParsedVertexFetchInstruction& instr) {
  // Mirrors DxbcShaderTranslator::ProcessVertexFetchInstruction.
  if (!is_vertex_shader()) {
    Fail("vertex fetch in a pixel shader");
    return;
  }
  UpdateInstructionPredication(instr.is_predicated, instr.predicate_condition);
  uint32_t used = instr.result.GetUsedResultComponents();
  uint32_t needed_words =
      xenos::GetVertexFormatNeededWords(instr.attributes.data_format, used);
  if (!needed_words && instr.is_mini_fetch) {
    StoreResult(instr.result, "float4(0.0f)");
    return;
  }
  const uint32_t fc = instr.operands[1].storage_index;
  std::string fc0 = fmt::format("xe_fetch[{}]", fc * 2);
  std::string fc1 = fmt::format("xe_fetch[{}]", fc * 2 + 1);
  if (!instr.is_mini_fetch) {
    uses_local_vfetch_ = true;
    if (instr.attributes.stride) {
      Operand index = LoadOperand(instr.operands[0]);
      std::string idx;
      if (instr.attributes.is_index_rounded) {
        idx = fmt::format("fast::floor({} + 0.5f)", index.Comp(0));
      } else {
        idx = fmt::format("fast::floor({})", index.Comp(0));
      }
      Line("xe_vfetch_address = int({}) * {} + int({} & {});", idx,
           int32_t(instr.attributes.stride * sizeof(uint32_t)), fc0,
           U(~uint32_t(3)));
    } else {
      Line("xe_vfetch_address = int({} & {});", fc0, U(~uint32_t(3)));
    }
  }
  if (!needed_words) {
    StoreResult(instr.result, "float4(0.0f)");
    return;
  }
  // Load the needed words from the hoisted shared-memory buffer descriptor,
  // bounds-checked against both the fetch buffer end and shared memory size.
  uses_local_vfetch_ = true;
  uses_local_smem_ = true;
  uses_helper_shared_load_ = true;
  uses_helper_bswap_ = true;
  std::string w = NewTemp("vw");
  Line("uint4 {} = uint4(0u);", w);
  int32_t base_words = instr.attributes.offset;
  std::string end =
      Hoist("uint", "vend", fmt::format("(({} >> 2u) & 0xFFFFFFu) * 4u + ({} & {})",
                                        fc1, fc0, U(~uint32_t(3))));
  for (uint32_t i = 0; i < 4; ++i) {
    if (needed_words & (1u << i)) {
      int32_t byte_off = (base_words + int32_t(i)) * 4;
      if (byte_off == 0) {
        Line("{}.{} = xe_vload(xe_smem, uint(xe_vfetch_address), {});", w,
             kComp[i], end);
      } else {
        Line("{}.{} = xe_vload(xe_smem, uint(xe_vfetch_address + {}), {});", w,
             kComp[i], byte_off, end);
      }
    }
  }
  // Endian swap.
  std::string wm = Mask(needed_words);
  if (needed_words == 0b1111u) {
    Line("{} = xe_bswap({}, {} & 3u);", w, w, fc1);
  } else {
    Line("{}.{} = xe_bswap({}.{}, {} & 3u);", w, wm, w, wm, fc1);
  }
  // Unpack.
  uint32_t format_count = uint32_t(
      xenos::GetVertexFormatComponentCount(instr.attributes.data_format));
  uint32_t used_format = used & ((1u << format_count) - 1);
  // Fast path: 32-bit float formats with no exponent adjust need no temp unpack.
  if (!instr.attributes.exp_adjust &&
      (instr.attributes.data_format == xenos::VertexFormat::k_32_FLOAT ||
       instr.attributes.data_format == xenos::VertexFormat::k_32_32_FLOAT ||
       instr.attributes.data_format == xenos::VertexFormat::k_32_32_32_FLOAT ||
       instr.attributes.data_format == xenos::VertexFormat::k_32_32_32_32_FLOAT)) {
    StoreResult(instr.result, fmt::format("as_type<float4>({})", w));
    return;
  }
  std::string r = NewTemp("vr");
  Line("float4 {} = float4(0.0f);", r);
  // r.<lanes> = f(r.<lanes>, k) once per distinct constant text k over the
  // components in `lanes` (one vector line instead of one per component).
  auto per_lane = [&](uint32_t lanes, auto&& k_of, auto&& emit) {
    std::vector<std::pair<std::string, uint32_t>> groups;
    for (uint32_t i = 0; i < 4; ++i) {
      if (!(lanes & (1u << i))) continue;
      std::string k = k_of(i);
      auto it = std::find_if(groups.begin(), groups.end(),
                             [&](const auto& g) { return g.first == k; });
      if (it == groups.end()) {
        groups.emplace_back(k, 1u << i);
      } else {
        it->second |= 1u << i;
      }
    }
    for (const auto& [k, m] : groups) {
      emit(m == 0b1111u ? r : fmt::format("{}.{}", r, Mask(m)), rex::bit_count(m), k);
    }
  };
  // A scalar constant as an n-wide operand.
  auto splat = [](uint32_t n, const std::string& k) {
    return n == 1 ? k : fmt::format("{}({})", FloatVecType(n), k);
  };
  auto scale = [&](const std::string& v, uint32_t, const std::string& k) {
    Line("{} = {} * {};", v, v, k);
  };
  uint32_t widths[4] = {}, offsets[4] = {};
  const char* word_of = "xxxx";
  using VF = xenos::VertexFormat;
  switch (instr.attributes.data_format) {
    case VF::k_8_8_8_8:
      widths[0] = widths[1] = widths[2] = widths[3] = 8;
      offsets[1] = 8; offsets[2] = 16; offsets[3] = 24;
      break;
    case VF::k_2_10_10_10:
      widths[0] = widths[1] = widths[2] = 10; widths[3] = 2;
      offsets[1] = 10; offsets[2] = 20; offsets[3] = 30;
      break;
    case VF::k_10_11_11:
      widths[0] = widths[1] = 11; widths[2] = 10;
      offsets[1] = 11; offsets[2] = 22;
      break;
    case VF::k_11_11_10:
      widths[0] = 10; widths[1] = widths[2] = 11;
      offsets[1] = 10; offsets[2] = 21;
      break;
    case VF::k_16_16:
      widths[0] = widths[1] = 16;
      offsets[1] = 16;
      break;
    case VF::k_16_16_16_16:
      widths[0] = widths[1] = widths[2] = widths[3] = 16;
      offsets[1] = offsets[3] = 16;
      word_of = "xxyy";
      break;
    default:
      break;
  }
  if (widths[0]) {
    for (uint32_t i = 0; i < 4; ++i) {
      if (!(used_format & (1u << i))) continue;
      if (instr.attributes.is_signed) {
        Line("{}.{} = float(extract_bits(as_type<int>({}.{}), {}, {}));", r,
             kComp[i], w, word_of[i], offsets[i], widths[i]);
      } else {
        Line("{}.{} = float(extract_bits({}.{}, {}, {}));", r, kComp[i], w,
             word_of[i], offsets[i], widths[i]);
      }
    }
    if (!instr.attributes.is_integer) {
      if (instr.attributes.is_signed) {
        if (instr.attributes.signed_rf_mode ==
            xenos::SignedRepeatingFractionMode::kZeroClampMinusOne) {
          uint32_t wide = 0;
          for (uint32_t i = 0; i < 4; ++i) {
            wide |= uint32_t(widths[i] > 2) << i;
          }
          per_lane(used_format & wide, [&](uint32_t i) {
            return F(1.0f / float((uint32_t(1) << (widths[i] - 1)) - 1));
          }, scale);
          per_lane(used_format, [](uint32_t) { return std::string(); },
                   [&](const std::string& v, uint32_t n, const std::string&) {
                     Line("{} = fast::max({}, {});", v, v, splat(n, "-1.0f"));
                   });
        } else {
          per_lane(used_format, [&](uint32_t i) {
            return std::to_string(widths[i]);
          }, [&](const std::string& v, uint32_t n, const std::string& k) {
            float zero = 1.0f / float((uint32_t(1) << std::stoul(k)) - 1);
            Line("{} = fma({}, {}, {});", v, v, splat(n, F(2.0f * zero)),
                 splat(n, F(zero)));
          });
        }
      } else {
        uint32_t wide = 0;
        for (uint32_t i = 0; i < 4; ++i) {
          wide |= uint32_t(widths[i] > 1) << i;
        }
        per_lane(used_format & wide, [&](uint32_t i) {
          return F(1.0f / float((uint32_t(1) << widths[i]) - 1));
        }, scale);
      }
    }
  } else {
    switch (instr.attributes.data_format) {
      case VF::k_16_16_FLOAT:
      case VF::k_16_16_16_16_FLOAT: {
        const char* wo = "xxyy";
        for (uint32_t i = 0; i < 4; ++i) {
          if (!(used_format & (1u << i))) continue;
          Line("{}.{} = float(as_type<half>(ushort(extract_bits({}.{}, {}, 16))));",
               r, kComp[i], w, wo[i], (i & 1) ? 16 : 0);
        }
      } break;
      case VF::k_32:
      case VF::k_32_32:
      case VF::k_32_32_32_32:
        for (uint32_t i = 0; i < 4; ++i) {
          if (!(used_format & (1u << i))) continue;
          if (instr.attributes.is_signed) {
            Line("{}.{} = float(as_type<int>({}.{}));", r, kComp[i], w,
                 kComp[i]);
          } else {
            Line("{}.{} = float({}.{});", r, kComp[i], w, kComp[i]);
          }
          if (!instr.attributes.is_integer) {
            if (instr.attributes.is_signed) {
              if (instr.attributes.signed_rf_mode ==
                  xenos::SignedRepeatingFractionMode::kZeroClampMinusOne) {
                Line("{}.{} = {}.{} * {};", r, kComp[i], r, kComp[i],
                     F(1.0f / 2147483647.0f));
              } else {
                Line("{}.{} = fma({}.{}, {}, {});", r, kComp[i], r, kComp[i],
                     F(1.0f / 2147483647.5f), F(0.5f / 2147483647.5f));
              }
            } else {
              Line("{}.{} = {}.{} * {};", r, kComp[i], r, kComp[i],
                   F(1.0f / 4294967295.0f));
            }
          }
        }
        break;
      case VF::k_32_FLOAT:
      case VF::k_32_32_FLOAT:
      case VF::k_32_32_32_32_FLOAT:
      case VF::k_32_32_32_FLOAT:
        for (uint32_t i = 0; i < 4; ++i) {
          if (used_format & (1u << i)) {
            Line("{}.{} = as_type<float>({}.{});", r, kComp[i], w, kComp[i]);
          }
        }
        break;
      default:
        Fail("unknown vertex format");
        return;
    }
  }
  if (instr.attributes.exp_adjust) {
    per_lane(used_format, [&](uint32_t) {
      return F(std::ldexp(1.0f, instr.attributes.exp_adjust));
    }, scale);
  }
  StoreResult(instr.result, r);
}

void MslShaderTranslator::ExportToMemory(uint8_t export_eM) {
  // Mirrors DxbcShaderTranslator::ExportToMemory (dxbc_translator_memexport).
  if (!export_eM) {
    return;
  }
  uses_helper_f32_to_f16_ = true;
  uses_helper_shared_memexport_ = true;
  auto each = [&](const std::function<void(uint32_t)>& f) {
    for (uint32_t i = 0; i < 5; ++i) {
      if (export_eM & (1u << i)) f(i);
    }
  };
  Open("if (xe_me_en != 0u)");
  Line("uint4 xe_ma = as_type<uint4>(xe_eA);");
  Open("if ((xe_ma.x >> 30u) == 1u && (xe_ma.y >> 23u) == 0x96u && "
       "(xe_ma.z >> 23u) == 0x96u && (xe_ma.w >> 23u) == 0x96u)");
  // Working copies.
  each([&](uint32_t i) { Line("float4 xe_mf{} = xe_eM{};", i, i); });
  Open("if (extract_bits(as_type<int>(xe_ma.z), 19, 1) != 0)");
  each([&](uint32_t i) { Line("xe_mf{}.xz = xe_mf{}.zx;", i, i); });
  Close();
  each([&](uint32_t i) { Line("uint4 xe_mu{} = as_type<uint4>(xe_mf{});", i, i); });
  Line("uint xe_mfmt = extract_bits(xe_ma.z, 8, 6);");
  Line("bool xe_msigned = extract_bits(xe_ma.z, 16, 1) != 0u;");
  Line("bool xe_minteger = extract_bits(xe_ma.z, 17, 1) != 0u;");
  Line("uint xe_msize = 0xFFFFFFFFu;");
  auto flush_nan = [&](const std::string& m) {
    each([&](uint32_t i) {
      Line("xe_mf{}.{} = select(xe_mf{}.{}, 0.0f, xe_mf{}.{} != xe_mf{}.{});", i, m, i,
           m, i, m, i, m);
    });
  };
  auto pack = [&](std::array<uint32_t, 4> widths, uint32_t size_log2) {
    uint32_t comps = 0;
    std::array<uint32_t, 4> offsets = {};
    for (uint32_t i = 0; i < 4; ++i) {
      if (widths[i]) comps |= 1u << i;
      if (i) offsets[i] = offsets[i - 1] + widths[i - 1];
    }
    std::string m = Mask(comps);
    flush_nan(m);
    Open("if (xe_msigned)");
    Open("if (xe_minteger)");
    each([&](uint32_t e) {
      for (uint32_t i = 0; i < 4; ++i) {
        if (!widths[i]) continue;
        float mx = float((uint32_t(1) << (widths[i] - 1)) - 1);
        Line("xe_mf{}.{} = fast::min({}, fast::max({}, xe_mf{}.{}));", e, kComp[i],
             F(mx), F(-1.0f - mx), e, kComp[i]);
      }
    });
    Close();
    Open("else");
    each([&](uint32_t e) {
      for (uint32_t i = 0; i < 4; ++i) {
        if (!widths[i]) continue;
        Line("xe_mf{}.{} = fast::min(1.0f, fast::max(-1.0f, xe_mf{}.{}));", e,
             kComp[i], e, kComp[i]);
        if (widths[i] > 2) {
          Line("xe_mf{}.{} = xe_mf{}.{} * {};", e, kComp[i], e, kComp[i],
               F(float((uint32_t(1) << (widths[i] - 1)) - 1)));
        }
      }
    });
    Close();
    each([&](uint32_t e) {
      for (uint32_t i = 0; i < 4; ++i) {
        if (!widths[i]) continue;
        Line("xe_mu{}.{} = as_type<uint>(int(xe_mf{}.{} + as_type<float>((as_type<uint>("
             "xe_mf{}.{}) & 0x80000000u) | 0x3F000000u)));",
             e, kComp[i], e, kComp[i], e, kComp[i]);
      }
    });
    Close();
    Open("else");
    Open("if (xe_minteger)");
    each([&](uint32_t e) {
      for (uint32_t i = 0; i < 4; ++i) {
        if (!widths[i]) continue;
        Line("xe_mf{}.{} = fast::min({}, fast::max(0.0f, xe_mf{}.{}));", e, kComp[i],
             F(float((uint32_t(1) << widths[i]) - 1)), e, kComp[i]);
      }
    });
    Close();
    Open("else");
    each([&](uint32_t e) {
      for (uint32_t i = 0; i < 4; ++i) {
        if (!widths[i]) continue;
        Line("xe_mf{}.{} = fast::saturate(xe_mf{}.{});", e, kComp[i], e, kComp[i]);
        if (widths[i] > 1) {
          Line("xe_mf{}.{} = xe_mf{}.{} * {};", e, kComp[i], e, kComp[i],
               F(float((uint32_t(1) << widths[i]) - 1)));
        }
      }
    });
    Close();
    each([&](uint32_t e) {
      for (uint32_t i = 0; i < 4; ++i) {
        if (!widths[i]) continue;
        Line("xe_mu{}.{} = uint(xe_mf{}.{} + 0.5f);", e, kComp[i], e, kComp[i]);
      }
    });
    Close();
    each([&](uint32_t e) {
      for (uint32_t i = 1; i < 4; ++i) {
        if (!widths[i]) continue;
        Line("xe_mu{}.x = insert_bits(xe_mu{}.x, xe_mu{}.{}, {}, {});", e, e, e,
             kComp[i], offsets[i], widths[i]);
      }
    });
    Line("xe_msize = {}u;", size_log2);
  };
  using CF = xenos::ColorFormat;
  auto case_of = [&](std::initializer_list<CF> fs) {
    std::string c;
    for (CF f : fs) {
      c += (c.empty() ? "" : " || ") + fmt::format("xe_mfmt == {}u", uint32_t(f));
    }
    return c;
  };
  bool first = true;
  auto branch = [&](std::initializer_list<CF> fs) {
    Open(fmt::format("{}if ({})", first ? "" : "else ", case_of(fs)));
    first = false;
  };
  branch({CF::k_8, CF::k_8_A, CF::k_8_B});
  pack({8, 0, 0, 0}, 0);
  Close();
  branch({CF::k_1_5_5_5});
  pack({5, 5, 5, 1}, 1);
  Close();
  branch({CF::k_5_6_5});
  pack({5, 6, 5, 0}, 1);
  Close();
  branch({CF::k_6_5_5});
  pack({5, 5, 6, 0}, 1);
  Close();
  branch({CF::k_8_8_8_8, CF::k_8_8_8_8_A, CF::k_8_8_8_8_AS_16_16_16_16});
  pack({8, 8, 8, 8}, 2);
  Close();
  branch({CF::k_2_10_10_10, CF::k_2_10_10_10_AS_16_16_16_16});
  pack({10, 10, 10, 2}, 2);
  Close();
  branch({CF::k_8_8});
  pack({8, 8, 0, 0}, 1);
  Close();
  branch({CF::k_4_4_4_4});
  pack({4, 4, 4, 4}, 1);
  Close();
  branch({CF::k_10_11_11, CF::k_10_11_11_AS_16_16_16_16});
  pack({11, 11, 10, 0}, 2);
  Close();
  branch({CF::k_11_11_10, CF::k_11_11_10_AS_16_16_16_16});
  pack({10, 11, 11, 0}, 2);
  Close();
  branch({CF::k_16});
  pack({16, 0, 0, 0}, 1);
  Close();
  branch({CF::k_16_16});
  pack({16, 16, 0, 0}, 2);
  Close();
  branch({CF::k_16_16_16_16});
  {
    flush_nan("xyzw");
    Open("if (xe_msigned)");
    Open("if (xe_minteger)");
    each([&](uint32_t e) {
      Line("xe_mf{} = fast::min(float4({}), fast::max(float4({}), xe_mf{}));", e,
           F(float(INT16_MAX)), F(float(INT16_MIN)), e);
    });
    Close();
    Open("else");
    each([&](uint32_t e) {
      Line("xe_mf{} = fast::min(float4(1.0f), fast::max(float4(-1.0f), xe_mf{}));", e, e);
      Line("xe_mf{} = xe_mf{} * {};", e, e, F(float(INT16_MAX)));
    });
    Close();
    each([&](uint32_t e) {
      Line("xe_mu{} = as_type<uint4>(int4(xe_mf{} + as_type<float4>((as_type<uint4>("
           "xe_mf{}) & 0x80000000u) | 0x3F000000u)));",
           e, e, e);
    });
    Close();
    Open("else");
    Open("if (xe_minteger)");
    each([&](uint32_t e) {
      Line("xe_mf{} = fast::min(float4({}), fast::max(float4(0.0f), xe_mf{}));", e,
           F(float(UINT16_MAX)), e);
    });
    Close();
    Open("else");
    each([&](uint32_t e) {
      Line("xe_mf{} = fast::saturate(xe_mf{});", e, e);
      Line("xe_mf{} = xe_mf{} * {};", e, e, F(float(UINT16_MAX)));
    });
    Close();
    each([&](uint32_t e) { Line("xe_mu{} = uint4(xe_mf{} + 0.5f);", e, e); });
    Close();
    each([&](uint32_t e) {
      Line("xe_mu{}.xy = insert_bits(xe_mu{}.xz, xe_mu{}.yw, 16, 16);", e, e, e);
    });
    Line("xe_msize = 3u;");
  }
  Close();
  auto f16_ext = [&](const std::string& m) {
    each([&](uint32_t e) {
      Line("{{ float4 o = xe_mf{};", e);
      Line("  uint4 h = xe_f32_to_f16(xe_mf{});", e);
      Line("  bool4 ovf = (h & 0x7C00u) == 0x7C00u;");
      Line("  o = fast::max(fast::min(o, float4(131008.0f)), float4(-131008.0f)) * 0.5f;");
      Line("  uint4 hx = xe_f32_to_f16(o) + 0x0400u;");
      Line("  xe_mu{}.{} = select(h, hx, ovf).{}; }}", e, m, m);
    });
  };
  branch({CF::k_16_FLOAT});
  f16_ext("x");
  Line("xe_msize = 1u;");
  Close();
  branch({CF::k_16_16_FLOAT});
  f16_ext("xy");
  each([&](uint32_t e) {
    Line("xe_mu{}.x = insert_bits(xe_mu{}.x, xe_mu{}.y, 16, 16);", e, e, e);
  });
  Line("xe_msize = 2u;");
  Close();
  branch({CF::k_16_16_16_16_FLOAT});
  f16_ext("xyzw");
  each([&](uint32_t e) {
    Line("xe_mu{}.xy = insert_bits(xe_mu{}.xz, xe_mu{}.yw, 16, 16);", e, e, e);
  });
  Line("xe_msize = 3u;");
  Close();
  branch({CF::k_32_FLOAT});
  Line("xe_msize = 2u;");
  Close();
  branch({CF::k_32_32_FLOAT});
  Line("xe_msize = 3u;");
  Close();
  branch({CF::k_32_32_32_32_FLOAT});
  Line("xe_msize = 4u;");
  Close();
  // Endian swap.
  Line("uint xe_mend = extract_bits(xe_ma.z, 0, 3);");
  Open(fmt::format("if (xe_mend == {}u)", uint32_t(xenos::Endian128::k8in64)));
  each([&](uint32_t e) { Line("xe_mu{} = xe_mu{}.yxwz;", e, e); });
  Line("xe_mend = {}u;", uint32_t(xenos::Endian128::k8in32));
  Close();
  Open(fmt::format("if (xe_mend == {}u)", uint32_t(xenos::Endian128::k8in128)));
  each([&](uint32_t e) { Line("xe_mu{} = xe_mu{}.wzyx;", e, e); });
  Line("xe_mend = {}u;", uint32_t(xenos::Endian128::k8in32));
  Close();
  Open(fmt::format("if (xe_mend == {}u || xe_mend == {}u)",
                   uint32_t(xenos::Endian128::k8in16),
                   uint32_t(xenos::Endian128::k8in32)));
  each([&](uint32_t e) {
    Line("xe_mu{} = ((xe_mu{} & 0x00FF00FFu) * 256u) + ((xe_mu{} >> 8u) & 0x00FF00FFu);",
         e, e, e);
  });
  Close();
  Open(fmt::format("if (xe_mend == {}u || xe_mend == {}u)",
                   uint32_t(xenos::Endian128::k8in32),
                   uint32_t(xenos::Endian128::k16in32)));
  each([&](uint32_t e) {
    Line("xe_mu{} = (xe_mu{} >> 16u) | (xe_mu{} << 16u);", e, e, e);
  });
  Close();
  // Addresses.
  Line("int xe_mbase = int(extract_bits(xe_ma.y, 0, 23));");
  Line("int xe_mcount = int(extract_bits(xe_ma.w, 0, 23));");
  Open("if (xe_mbase < xe_mcount && xe_msize <= 4u)");
  Line("uint xe_mbytes = xe_ma.x << 2u;");
  each([&](uint32_t e) {
    if (e == 0) {
      Line("bool xe_mst0 = (xe_me_written & 1u) != 0u;");
    } else {
      Line("bool xe_mst{} = (xe_mbase + {} < xe_mcount) && ((xe_me_written & {}u) != 0u);",
           e, e, 1u << e);
    }
    Line("uint xe_maddr{} = xe_mbytes + (uint(xe_mbase + {}) << xe_msize);", e, e);
    Open(fmt::format("if (xe_mst{})", e));
    Open("if (xe_msize <= 1u)");
    Line("uint w = 8u << xe_msize;");
    Line("uint sh = (xe_maddr{} & 3u) << 3u;", e);
#if defined(TARGET_OS_SIMULATOR) && TARGET_OS_SIMULATOR
    Line("xe_shared_and(xe_uav0, xe_maddr{} & ~3u, ~(((w == 32u) ? 0xFFFFFFFFu : "
         "((1u << w) - 1u)) << sh));", e);
    Line("xe_shared_or(xe_uav0, xe_maddr{} & ~3u, (xe_mu{}.x & ((1u << w) - 1u)) << sh);",
         e, e);
    Close();
    Open("else");
    Line("uint n = 1u << (xe_msize - 2u);");
    Line("for (uint k = 0u; k < n; ++k) {{ xe_shared_store(xe_uav0, xe_maddr{} + k * "
         "4u, xe_mu{}[k]); }}",
         e, e);
#else
    Line("xe_shared_and(xe_tl.uav0, xe_maddr{} & ~3u, ~(((w == 32u) ? 0xFFFFFFFFu : "
         "((1u << w) - 1u)) << sh));", e);
    Line("xe_shared_or(xe_tl.uav0, xe_maddr{} & ~3u, (xe_mu{}.x & ((1u << w) - 1u)) << sh);",
         e, e);
    Close();
    Open("else");
    Line("uint n = 1u << (xe_msize - 2u);");
    Line("for (uint k = 0u; k < n; ++k) {{ xe_shared_store(xe_tl.uav0, xe_maddr{} + k * "
         "4u, xe_mu{}[k]); }}",
         e, e);
#endif
    Close();
    Close();
  });
  Close();
  Close();
  Close();
}

void MslShaderTranslator::DeclareMemExport() {
  uint8_t eM = current_shader().memexport_eM_written();
  if (!eM) {
    return;
  }
  // Memory export allowed: the shared memory is bound as a UAV. Helper pixels
  // (derivative-only invocations) must not export, as on the console.
  Line("uint xe_me_en = ((xe_sys[{}] & {}) != 0u{}) ? 0xFFFFFFFFu : 0u;",
       offsetof(SystemConstants, flags) / 4,
       U(DxbcShaderTranslator::kSysFlag_SharedMemoryIsUAV),
       is_vertex_shader() ? "" : " && !simd_is_helper_thread()");
  Line("uint xe_me_written = 0u;");
  Line("float4 xe_eA = float4(0.0f);");
  for (uint32_t i = 0; i < 5; ++i) {
    if (eM & (1u << i)) {
      Line("float4 xe_eM{} = float4(0.0f);", i);
    }
  }
}

void MslShaderTranslator::StartVertexShader() {
  Modification m = modification();
  // Domain shaders with patch indexing: quads (Fable II terrain) and
  // triangles (Halo 3 water, 4D5307E6) (docs/native-translator.md, "Geometry
  // and tessellation emulation"). The entry supplies xe_patch_index and
  // xe_uv (quads) or xe_bary (triangles).
  const bool domain_quad = m.vertex.host_vertex_shader_type ==
                           Shader::HostVertexShaderType::kQuadDomainPatchIndexed;
  const bool domain_tri =
      m.vertex.host_vertex_shader_type ==
      Shader::HostVertexShaderType::kTriangleDomainPatchIndexed;
  if (m.vertex.host_vertex_shader_type !=
          Shader::HostVertexShaderType::kVertex &&
      !domain_quad && !domain_tri) {
    Fail("host vertex shader type (domain / emulated primitive)");
  }
  if (domain_tri && config_.domain_cpu_pattern) {
    // The reference tessellator's patterns are quad-domain only.
    Fail("reference tessellator pattern for a triangle domain");
  }
  if (m.vertex.output_point_size && !config_.expand_points &&
      !config_.points_mesh) {
    Fail("point size output");
  }
  // Memory export is allowed: the mesh function runs the body once per
  // point (threads past the draw's point count skip it), as the emulation's
  // object stage does.
  if (config_.points_mesh && m.vertex.user_clip_plane_count) {
    Fail("mesh point expansion with clip planes");
  }
  if ((config_.expand_points || config_.expand_rects || config_.points_mesh) &&
      (domain_quad || domain_tri)) {
    Fail("point/rectangle expansion of a domain shader");
  }
  if (config_.expand_rects &&
      (m.vertex.output_point_size || current_shader().memexport_eM_written())) {
    // The body runs three times per vertex: no side effects allowed.
    Fail("rectangle expansion with point size or memory export");
  }
  if (m.vertex.vertex_kill_and || m.vertex.user_clip_plane_cull) {
    Fail("cull distances");
  }
  for (uint32_t i = 0; i < register_count(); ++i) {
    Line("float4 r{} = float4(0.0f);", i);
  }
  uint32_t count = rex::bit_count(m.vertex.interpolator_mask);
  for (uint32_t i = 0; i < count; ++i) {
    Line("float4 xe_o{} = float4(0.0f);", i);
  }
  Line("float4 xe_pos = float4(0.0f);");
  DeclareMemExport();
  if (domain_quad) {
    // DxbcShaderTranslator::StartDomainShader, kQuadDomainPatchIndexed:
    // r0.x = patch index (from the hull shader), r0.yz = domain location,
    // r1.x = 0 (identity UV swizzle).
    if (register_count() >= 1) {
      Line("r0.x = xe_patch_index;");
      Line("r0.y = xe_uv.x;");
      Line("r0.z = xe_uv.y;");
    }
    if (register_count() >= 2) {
      Line("r1.x = 0.0f;");
    }
  } else if (domain_tri) {
    // DxbcShaderTranslator::StartDomainShader, kTriangleDomainPatchIndexed:
    // r0.xyz = domain location ZYX, r1.x = patch index, r1.y = 0 (identity
    // barycentric swizzle: the host tessellator orders them consistently).
    if (register_count() >= 1) {
      Line("r0.xyz = xe_bary.zyx;");
    }
    if (register_count() >= 2) {
      Line("r1.x = xe_patch_index;");
      Line("r1.y = 0.0f;");
    }
  } else if (register_count() >= 1) {
    // DxbcShaderTranslator::StartVertexShader_LoadVertexIndex.
    uses_helper_bswap_ = true;
    Line("uint xe_vi = xe_vertex_id - xe_base_vertex;");
    Line("uint xe_idx = xe_vi & ((xe_vi != {}) ? 0xFFFFFFFFu : 0u);",
         SysU(offsetof(SystemConstants, line_loop_closing_index)));
    Line("xe_idx = xe_bswap(xe_idx, {});",
         SysU(offsetof(SystemConstants, vertex_index_endian)));
    Line("xe_idx = (xe_idx + {}) & {};",
         SysU(offsetof(SystemConstants, vertex_index_offset)),
         U(xenos::kVertexIndexMask));
    Line("xe_idx = min(max(xe_idx, {}), {});",
         SysU(offsetof(SystemConstants, vertex_index_min)),
         SysU(offsetof(SystemConstants, vertex_index_max)));
    Line("r0.x = float(xe_idx);");
  }
  Open("do");
}

void MslShaderTranslator::CompleteVertexShader() {
  // DxbcShaderTranslator::CompleteVertexOrDomainShader.
  Modification m = modification();
  const size_t flags = offsetof(SystemConstants, flags) / 4;
  Open(fmt::format("if ((xe_sys[{}] & {}) == 0u)", flags,
                   U(DxbcShaderTranslator::kSysFlag_WNotReciprocal)));
  Line("xe_pos.w = 1.0f / xe_pos.w;");
  Close();
  Open(fmt::format("if ((xe_sys[{}] & {}) != 0u)", flags,
                   U(DxbcShaderTranslator::kSysFlag_XYDividedByW)));
  Line("xe_pos.xy = xe_pos.xy * xe_pos.ww;");
  Close();
  Open(fmt::format("if ((xe_sys[{}] & {}) != 0u)", flags,
                   U(DxbcShaderTranslator::kSysFlag_ZDividedByW)));
  Line("xe_pos.z = xe_pos.z * xe_pos.w;");
  Close();
  for (uint32_t i = 0; i < m.vertex.user_clip_plane_count; ++i) {
    size_t o = offsetof(SystemConstants, user_clip_planes) + sizeof(float) * 4 * i;
    Line("xe_out.clip[{}] = dot(xe_pos, float4({}, {}, {}, {}));", i, SysF(o),
         SysF(o + 4), SysF(o + 8), SysF(o + 12));
  }
  size_t sc = offsetof(SystemConstants, ndc_scale);
  size_t of = offsetof(SystemConstants, ndc_offset);
  Line("xe_pos.xyz = xe_pos.xyz * float3({}, {}, {});", SysF(sc), SysF(sc + 4),
       SysF(sc + 8));
  Line("xe_pos.xyz = fma(float3({}, {}, {}), xe_pos.www, xe_pos.xyz);",
       SysF(of), SysF(of + 4), SysF(of + 8));
  if (current_shader().writes_point_size_edge_flag_kill_vertex() & 0b100) {
    Line("if ((as_type<uint>(xe_pse.z) & 0x7FFFFFFFu) != 0u) {{ xe_pos.w = "
         "as_type<float>(0x7FC00000u); }}");
  }
  // As the converter's vertex code does: +-Infinity or NaN in XYZ becomes the
  // canonical NaN (W is passed through).
  Line("xe_out.pos = float4(select(xe_pos.xyz, float3(as_type<float>(0x7FC00000u)), "
       "(as_type<uint3>(xe_pos.xyz) & 0x7F800000u) == 0x7F800000u), xe_pos.w);");
  uint32_t count = rex::bit_count(m.vertex.interpolator_mask);
  for (uint32_t i = 0; i < count; ++i) {
    Line("xe_out.o{} = xe_o{};", i, i);
  }
  if (config_.points_mesh) {
    // As below, but the corners are made in the mesh function: hand over the
    // radius and the kill flag (dxbc_geometry_shader.cc, kPointList).
    size_t cd = offsetof(SystemConstants, point_constant_diameter);
    size_t nr = offsetof(SystemConstants, point_screen_diameter_to_ndc_radius);
    Line("xe_pm_kill = any(xe_out.pos != xe_out.pos);");
    Line("float2 xe_psz = float2({}, {});", SysF(cd), SysF(cd + 4));
    if (m.vertex.output_point_size) {
      Line("if (xe_pse.x >= 0.0f) {{ xe_psz = xe_pse.xx; }}");
    }
    Line("xe_pm_kill = xe_pm_kill || !(0.0f < xe_psz.x) || !(0.0f < xe_psz.y);");
    Line("xe_pm_rad = xe_psz * float2({}, {});", SysF(nr), SysF(nr + 4));
    Line("xe_pm_rad = xe_pm_rad * xe_out.pos.ww;");
  }
  if (config_.expand_points) {
    // dxbc_geometry_shader.cc, kPointList, in the same operation order: the
    // whole sprite is dropped for a NaN position or a size that is not > 0;
    // radius = (diameter * screen-to-NDC) * W; corners TL, TR, BL, BR.
    size_t cd = offsetof(SystemConstants, point_constant_diameter);
    size_t nr = offsetof(SystemConstants, point_screen_diameter_to_ndc_radius);
    Line("float4 xe_pp = xe_out.pos;");
    Line("bool xe_pkill = any(xe_pp != xe_pp);");
    Line("float2 xe_psz = float2({}, {});", SysF(cd), SysF(cd + 4));
    if (m.vertex.output_point_size) {
      Line("if (xe_pse.x >= 0.0f) {{ xe_psz = xe_pse.xx; }}");
    }
    Line("xe_pkill = xe_pkill || !(0.0f < xe_psz.x) || !(0.0f < xe_psz.y);");
    Line("float2 xe_prad = xe_psz * float2({}, {});", SysF(nr), SysF(nr + 4));
    Line("xe_prad = xe_prad * xe_pp.ww;");
    Line("xe_out.pos.x = xe_pp.x + (((xe_corner & 1u) != 0u) ? xe_prad.x : "
         "-xe_prad.x);");
    Line("xe_out.pos.y = xe_pp.y + (((xe_corner >> 1u) != 0u) ? -xe_prad.y : "
         "xe_prad.y);");
    if (config_.point_coordinates) {
      Line("xe_out.point_coord = float2(float(xe_corner & 1u), "
           "float(xe_corner >> 1u));");
    }
    // A degenerate sprite: nothing is rasterized, as nothing is emitted.
    Line("if (xe_pkill) {{ xe_out.pos = float4(0.0f); }}");
  }
}

// ---------------------------------------------------------------------------
// Operands and results
// ---------------------------------------------------------------------------

MslShaderTranslator::Operand MslShaderTranslator::LoadOperand(
    const InstructionOperand& operand) {
  Operand result;
  if (operand.storage_addressing_mode !=
          InstructionStorageAddressingMode::kAbsolute &&
      operand.storage_source != InstructionStorageSource::kConstantFloat) {
    Fail("relative register addressing");
    result.base = "float4(0.0f)";
    return result;
  }
  switch (operand.storage_source) {
    case InstructionStorageSource::kRegister:
      if (operand.storage_index >= register_count()) {
        Fail("register out of range");
      }
      result.base = fmt::format("r{}", operand.storage_index);
      break;
    case InstructionStorageSource::kConstantFloat: {
      if (operand.storage_addressing_mode !=
          InstructionStorageAddressingMode::kAbsolute) {
        // Dynamically indexed: the buffer holds all 256 constants
        // (ConstantRegisterMap::float_dynamic_addressing), as in DXBC.
        if (!current_shader().constant_register_map().float_dynamic_addressing) {
          Fail("relative constant without dynamic addressing");
        }
        const bool loop_rel = operand.storage_addressing_mode ==
                              InstructionStorageAddressingMode::kLoopRelative;
        if (loop_rel) {
          uses_local_aL_ = true;
        } else {
          uses_local_a0_ = true;
        }
        result.base = fmt::format("xe_float[{} + {}]",
                                  loop_rel ? "xe_aL" : "a0",
                                  operand.storage_index);
        break;
      }
      uint32_t packed = current_shader()
                            .constant_register_map()
                            .GetPackedFloatConstantIndex(operand.storage_index);
      if (packed == UINT32_MAX) {
        Fail("unmapped float constant");
        result.base = "float4(0.0f)";
        return result;
      }
      result.base = fmt::format("xe_float[{}]", packed);
    } break;
    default:
      Fail("unsupported operand source");
      result.base = "float4(0.0f)";
      return result;
  }
  for (uint32_t i = 0; i < 4; ++i) {
    SwizzleSource c = operand.GetComponent(i);
    if (c > SwizzleSource::kW) {
      Fail("constant swizzle in operand");
      c = SwizzleSource::kX;
    }
    result.swizzle[i] = kComp[uint32_t(c)];
  }
  result.abs = operand.is_absolute_value;
  result.neg = operand.is_negated;
  return result;
}

bool MslShaderTranslator::ResolveResultTarget(const InstructionResult& result,
                                              std::string& dest,
                                              bool& scalar_dest,
                                              bool& is_clamped) {
  is_clamped = result.is_clamped;
  scalar_dest = false;
  switch (result.storage_target) {
    case InstructionStorageTarget::kNone:
      return false;
    case InstructionStorageTarget::kRegister:
      if (result.storage_addressing_mode !=
          InstructionStorageAddressingMode::kAbsolute) {
        Fail("relative result addressing");
        return false;
      }
      if (result.storage_index >= register_count()) {
        Fail("register out of range");
        return false;
      }
      dest = fmt::format("r{}", result.storage_index);
      return true;
    case InstructionStorageTarget::kColor:
      dest = fmt::format("xe_oc{}", result.storage_index);
      return true;
    case InstructionStorageTarget::kInterpolator: {
      uint32_t mask = modification().vertex.interpolator_mask;
      uint32_t bit = 1u << result.storage_index;
      if (!(mask & bit)) {
        return false;  // not needed by the pixel shader
      }
      dest = fmt::format("xe_o{}", rex::bit_count(mask & (bit - 1)));
      return true;
    }
    case InstructionStorageTarget::kPosition:
      dest = "xe_pos";
      return true;
    case InstructionStorageTarget::kExportAddress:
      if (!current_shader().memexport_eM_written()) {
        return false;
      }
      dest = "xe_eA";
      return true;
    case InstructionStorageTarget::kExportData:
      dest = fmt::format("xe_eM{}", result.storage_index);
      Line("xe_me_written |= {};", U(1u << result.storage_index));
      return true;
    case InstructionStorageTarget::kPointSizeEdgeFlagKillVertex:
      dest = "xe_pse";
      vertex_pse_written_ = true;
      return true;
    case InstructionStorageTarget::kDepth:
      dest = "xe_odepth";
      scalar_dest = true;
      is_clamped = true;
      return true;
    default:
      Fail("unsupported result target");
      return false;
  }
}

void MslShaderTranslator::StoreConstantComponents(const std::string& dest,
                                                  uint32_t constant_mask,
                                                  uint32_t constant_1_mask) {
  if (!constant_mask) {
    return;
  }
  uint32_t count = rex::bit_count(constant_mask);
  if (count == 1) {
    uint32_t i = 0;
    rex::bit_scan_forward(constant_mask, &i);
    Line("{}.{} = {};", dest, kComp[i], F(float((constant_1_mask >> i) & 1)));
    return;
  }
  std::string lhs = (constant_mask == 0b1111u) ? dest : (dest + "." + Mask(constant_mask));
  if ((constant_1_mask & constant_mask) == 0u) {
    Line("{} = {}(0.0f);", lhs, FloatVecType(count));
  } else if ((constant_1_mask & constant_mask) == constant_mask) {
    Line("{} = {}(1.0f);", lhs, FloatVecType(count));
  } else {
    std::string vals;
    for (uint32_t i = 0; i < 4; ++i) {
      if (constant_mask & (1u << i)) {
        if (!vals.empty()) vals += ", ";
        vals += ((constant_1_mask >> i) & 1u) ? "1.0f" : "0.0f";
      }
    }
    Line("{} = {}({});", lhs, FloatVecType(count), vals);
  }
}

// value4 is a float4 expression holding the result before the result swizzle.
void MslShaderTranslator::StoreResult(const InstructionResult& result,
                                      const std::string& value4) {
  uint32_t used_write_mask = result.GetUsedWriteMask();
  if (!used_write_mask) {
    return;
  }
  std::string dest;
  bool is_clamped = false;
  bool scalar_dest = false;
  if (!ResolveResultTarget(result, dest, scalar_dest, is_clamped)) {
    return;
  }
  uint32_t constant_mask = 0, constant_1_mask = 0;
  std::string swizzle;
  std::string written;
  for (uint32_t i = 0; i < 4; ++i) {
    if (!(used_write_mask & (1u << i))) {
      continue;
    }
    SwizzleSource c = result.components[i];
    if (c >= SwizzleSource::kX && c <= SwizzleSource::kW) {
      swizzle += kComp[uint32_t(c)];
      written += kComp[i];
    } else {
      constant_mask |= 1u << i;
      if (c == SwizzleSource::k1) {
        constant_1_mask |= 1u << i;
      }
    }
  }
  if (scalar_dest) {
    // Depth: X only.
    if (constant_mask & 1) {
      Line("xe_odepth = {};", F(float(constant_1_mask & 1)));
    } else {
      std::string v = IsSimpleIdent(value4)
                          ? (value4 + "." + swizzle.substr(0, 1))
                          : fmt::format("({}).{}", value4, swizzle.substr(0, 1));
      Line("xe_odepth = {};", is_clamped ? "fast::saturate(" + v + ")" : v);
    }
    return;
  }
  if (!written.empty()) {
    std::string v;
    if (swizzle == "xyzw") {
      v = value4;
    } else if (IsSimpleIdent(value4)) {
      v = value4 + "." + swizzle;
    } else {
      v = fmt::format("({}).{}", value4, swizzle);
    }
    if (is_clamped) {
      v = "fast::saturate(" + v + ")";
    }
    if (written == "xyzw") {
      Line("{} = {};", dest, v);
    } else {
      Line("{}.{} = {};", dest, written, v);
    }
  }
  StoreConstantComponents(dest, constant_mask, constant_1_mask);
  if (result.storage_target ==
          InstructionStorageTarget::kPointSizeEdgeFlagKillVertex &&
      (used_write_mask & 1)) {
    Line("xe_pse.x = as_type<float>(min(max(as_type<int>({}), "
         "as_type<int>(xe_pse.x)), as_type<int>({})));",
         SysU(offsetof(SystemConstants, point_vertex_diameter_min)),
         SysU(offsetof(SystemConstants, point_vertex_diameter_max)));
  }
}

void MslShaderTranslator::StoreScalarResult(const InstructionResult& result,
                                            const std::string& scalar_expr) {
  uint32_t used_write_mask = result.GetUsedWriteMask();
  if (!used_write_mask) {
    return;
  }
  std::string dest;
  bool is_clamped = false;
  bool scalar_dest = false;
  if (!ResolveResultTarget(result, dest, scalar_dest, is_clamped)) {
    return;
  }
  uint32_t constant_mask = 0, constant_1_mask = 0;
  std::string written;
  for (uint32_t i = 0; i < 4; ++i) {
    if (!(used_write_mask & (1u << i))) {
      continue;
    }
    SwizzleSource c = result.components[i];
    if (c >= SwizzleSource::kX && c <= SwizzleSource::kW) {
      written += kComp[i];
    } else {
      constant_mask |= 1u << i;
      if (c == SwizzleSource::k1) {
        constant_1_mask |= 1u << i;
      }
    }
  }
  if (scalar_dest) {
    if (constant_mask & 1) {
      Line("xe_odepth = {};", F(float(constant_1_mask & 1)));
    } else {
      Line("xe_odepth = {};",
           is_clamped ? ("fast::saturate(" + scalar_expr + ")") : scalar_expr);
    }
    return;
  }
  if (!written.empty()) {
    std::string v =
        is_clamped ? ("fast::saturate(" + scalar_expr + ")") : scalar_expr;
    if (written.size() == 1) {
      Line("{}.{} = {};", dest, written, v);
    } else if (written.size() == 4) {
      Line("{} = float4({});", dest, v);
    } else {
      Line("{}.{} = {}({});", dest, written,
           FloatVecType(uint32_t(written.size())), v);
    }
  }
  StoreConstantComponents(dest, constant_mask, constant_1_mask);
  if (result.storage_target ==
          InstructionStorageTarget::kPointSizeEdgeFlagKillVertex &&
      (used_write_mask & 1)) {
    Line("xe_pse.x = as_type<float>(min(max(as_type<int>({}), "
         "as_type<int>(xe_pse.x)), as_type<int>({})));",
         SysU(offsetof(SystemConstants, point_vertex_diameter_min)),
         SysU(offsetof(SystemConstants, point_vertex_diameter_max)));
  }
}

void MslShaderTranslator::StoreMaskedResult(const InstructionResult& result,
                                            uint32_t written_mask,
                                            const std::string& value_expr) {
  uint32_t used_write_mask = result.GetUsedWriteMask();
  if (!used_write_mask) {
    return;
  }
  std::string dest;
  bool is_clamped = false;
  bool scalar_dest = false;
  if (!ResolveResultTarget(result, dest, scalar_dest, is_clamped)) {
    return;
  }
  uint32_t constant_mask = 0, constant_1_mask = 0;
  for (uint32_t i = 0; i < 4; ++i) {
    if (!(used_write_mask & (1u << i))) {
      continue;
    }
    SwizzleSource c = result.components[i];
    if (c < SwizzleSource::kX || c > SwizzleSource::kW) {
      constant_mask |= 1u << i;
      if (c == SwizzleSource::k1) {
        constant_1_mask |= 1u << i;
      }
    }
  }
  if (scalar_dest) {
    if (constant_mask & 1) {
      Line("xe_odepth = {};", F(float(constant_1_mask & 1)));
    } else {
      Line("xe_odepth = {};",
           is_clamped ? ("fast::saturate(" + value_expr + ")") : value_expr);
    }
    return;
  }
  if (written_mask) {
    std::string lhs = (written_mask == 0b1111u)
                          ? dest
                          : (dest + "." + Mask(written_mask));
    std::string v =
        is_clamped ? ("fast::saturate(" + value_expr + ")") : value_expr;
    if (lhs != v) {
      Line("{} = {};", lhs, v);
    }
  }
  StoreConstantComponents(dest, constant_mask, constant_1_mask);
  if (result.storage_target ==
          InstructionStorageTarget::kPointSizeEdgeFlagKillVertex &&
      (used_write_mask & 1)) {
    Line("xe_pse.x = as_type<float>(min(max(as_type<int>({}), "
         "as_type<int>(xe_pse.x)), as_type<int>({})));",
         SysU(offsetof(SystemConstants, point_vertex_diameter_min)),
         SysU(offsetof(SystemConstants, point_vertex_diameter_max)));
  }
}

// ---------------------------------------------------------------------------
// ALU
// ---------------------------------------------------------------------------

void MslShaderTranslator::KillPixel(const std::string& condition) {
  Line("if ({}) {{ discard_fragment(); }}", condition);
}

void MslShaderTranslator::EmitVectorOp(const ParsedAluInstruction& instr,
                                       std::string& result,
                                       bool& result_is_scalar,
                                       bool& stored_directly,
                                       bool can_direct_store,
                                       bool& predicate_written) {
  predicate_written = false;
  result.clear();
  result_is_scalar = false;
  stored_directly = false;
  const InstructionResult& vr = instr.vector_and_constant_result;
  uint32_t used = vr.GetUsedResultComponents();
  if (!used && !GetAluVectorOpcodeInfo(instr.vector_opcode).changed_state) {
    return;
  }
  uint32_t operand_count = instr.vector_opcode == AluVectorOpcode::kCube
                               ? 1
                               : instr.vector_operand_count;
  Operand op[3];
  for (uint32_t i = 0; i < operand_count; ++i) {
    op[i] = LoadOperand(instr.vector_operands[i]);
  }
  auto identical = [&]() {
    return instr.vector_operands[0].GetIdenticalComponents(
        instr.vector_operands[1]);
  };
  auto emit_scalar_value = [&](const std::string& expr) {
    if (!used) {
      return;
    }
    if (can_direct_store) {
      StoreScalarResult(vr, expr);
      stored_directly = true;
    } else {
      std::string v = NewTemp("v");
      Line("float {} = {};", v, expr);
      result = v;
      result_is_scalar = true;
    }
  };
  // Check whether the result swizzle consumes the active result components in
  // exact ascending order with no duplication (e.g. .zw <- .xy or .w <- .z),
  // so the exact-width expression can be assigned directly without a temp.
  uint32_t direct_written_mask = 0;
  bool direct_vec = false;
  if (can_direct_store && used) {
    uint32_t wm = vr.GetUsedWriteMask();
    std::string sw;
    for (uint32_t i = 0; i < 4; ++i) {
      if (!(wm & (1u << i))) {
        continue;
      }
      SwizzleSource c = vr.components[i];
      if (c >= SwizzleSource::kX && c <= SwizzleSource::kW) {
        sw += kComp[uint32_t(c)];
        direct_written_mask |= 1u << i;
      }
    }
    direct_vec = (sw == Mask(used));
  }
  auto emit_componentwise = [&](const std::string& expr) {
    if (direct_vec) {
      StoreMaskedResult(vr, direct_written_mask, expr);
      stored_directly = true;
    } else {
      std::string v = NewTemp("v");
      if (used == 0b1111u) {
        Line("float4 {} = {};", v, expr);
      } else {
        Line("float4 {} = float4(0.0f);", v);
        Line("{}.{} = {};", v, Mask(used), expr);
      }
      result = v;
    }
  };
  // Xenos multiplication: +-0 or denormal * anything = +0, on the components
  // in `different` (the DXBC translator's min(|a|, |b|) == 0 select).
  auto mul_expr = [&](uint32_t mask, uint32_t different) -> std::string {
    std::string a = op[0].Masked(mask), b = op[1].Masked(mask);
    if (different & mask) {
      uses_helper_mul_ = true;
      return fmt::format("xe_mul({}, {})", a, b);
    }
    return fmt::format("({} * {})", a, b);
  };
  switch (instr.vector_opcode) {
    case AluVectorOpcode::kAdd:
      emit_componentwise(
          fmt::format("{} + {}", op[0].Masked(used), op[1].Masked(used)));
      break;
    case AluVectorOpcode::kMul:
    case AluVectorOpcode::kMad: {
      uint32_t different = used & ~identical();
      if (used) {
        if ((different & used) == 0u || (different & used) == used) {
          std::string prod = mul_expr(used, different);
          if (instr.vector_opcode == AluVectorOpcode::kMad) {
            emit_componentwise(
                fmt::format("{} + {}", prod, op[2].Masked(used)));
          } else {
            emit_componentwise(prod);
          }
        } else {
          // Mixed identical and differing lanes: split by lane group.
          std::string v = NewTemp("v");
          Line("float4 {} = float4(0.0f);", v);
          uint32_t same = used & ~different;
          Line("{}.{} = {} * {};", v, Mask(same), op[0].Masked(same),
               op[1].Masked(same));
          uses_helper_mul_ = true;
          Line("{}.{} = xe_mul({}, {});", v, Mask(different),
               op[0].Masked(different), op[1].Masked(different));
          if (instr.vector_opcode == AluVectorOpcode::kMad) {
            if (used == 0b1111u) {
              Line("{} = {} + {};", v, v, op[2].Vec());
            } else {
              std::string m = Mask(used);
              Line("{}.{} = {}.{} + {};", v, m, v, m, op[2].Masked(used));
            }
          }
          result = v;
        }
      }
    } break;
    case AluVectorOpcode::kMax:
    case AluVectorOpcode::kMin: {
      uint32_t same = identical() & used;
      uint32_t different = used & ~same;
      const char* cmp =
          instr.vector_opcode == AluVectorOpcode::kMin ? "<" : ">=";
      if (same == used) {
        emit_componentwise(op[0].Masked(used));
      } else if (different == used) {
        std::string a = op[0].Masked(used), b = op[1].Masked(used);
        if (rex::bit_count(used) == 1) {
          emit_componentwise(fmt::format("({} {} {}) ? {} : {}", a, cmp, b, a, b));
        } else {
          emit_componentwise(
              fmt::format("select({}, {}, {} {} {})", b, a, a, cmp, b));
        }
      } else {
        std::string v = NewTemp("v");
        Line("float4 {} = float4(0.0f);", v);
        std::string a = op[0].Masked(different), b = op[1].Masked(different);
        if (rex::bit_count(different) == 1) {
          Line("{}.{} = ({} {} {}) ? {} : {};", v, Mask(different), a, cmp, b,
               a, b);
        } else {
          Line("{}.{} = select({}, {}, {} {} {});", v, Mask(different), b, a, a,
               cmp, b);
        }
        Line("{}.{} = {};", v, Mask(same), op[0].Masked(same));
        result = v;
      }
    } break;
    case AluVectorOpcode::kSeq:
    case AluVectorOpcode::kSgt:
    case AluVectorOpcode::kSge:
    case AluVectorOpcode::kSne: {
      const char* cmp = "==";
      std::string a = op[0].Masked(used), b = op[1].Masked(used);
      if (instr.vector_opcode == AluVectorOpcode::kSgt) {
        cmp = "<";
        std::swap(a, b);
      } else if (instr.vector_opcode == AluVectorOpcode::kSge) {
        cmp = ">=";
      } else if (instr.vector_opcode == AluVectorOpcode::kSne) {
        cmp = "!=";
      }
      if (used) {
        uint32_t n = rex::bit_count(used);
        if (n == 1) {
          emit_componentwise(fmt::format("({} {} {}) ? 1.0f : 0.0f", a, cmp, b));
        } else {
          const char* ty = FloatVecType(n);
          emit_componentwise(fmt::format("select({}(0.0f), {}(1.0f), {} {} {})",
                                         ty, ty, a, cmp, b));
        }
      }
    } break;
    case AluVectorOpcode::kFrc:
      uses_helper_frc_ = true;
      emit_componentwise(fmt::format("xe_frc({})", op[0].Masked(used)));
      break;
    case AluVectorOpcode::kTrunc:
      emit_componentwise(fmt::format("fast::trunc({})", op[0].Masked(used)));
      break;
    case AluVectorOpcode::kFloor:
      emit_componentwise(fmt::format("fast::floor({})", op[0].Masked(used)));
      break;
    case AluVectorOpcode::kCndEq:
    case AluVectorOpcode::kCndGe:
    case AluVectorOpcode::kCndGt: {
      std::string c0 = op[0].Masked(used);
      std::string cond;
      if (instr.vector_opcode == AluVectorOpcode::kCndEq) {
        cond = c0 + " == 0.0f";
      } else if (instr.vector_opcode == AluVectorOpcode::kCndGe) {
        cond = c0 + " >= 0.0f";
      } else {
        cond = "0.0f < " + c0;
      }
      if (rex::bit_count(used) == 1) {
        emit_componentwise(fmt::format("({}) ? {} : {}", cond,
                                       op[1].Masked(used), op[2].Masked(used)));
      } else {
        emit_componentwise(fmt::format("select({}, {}, {})", op[2].Masked(used),
                                       op[1].Masked(used), cond));
      }
    } break;
    case AluVectorOpcode::kDp4:
    case AluVectorOpcode::kDp3:
    case AluVectorOpcode::kDp2Add: {
      uint32_t count = instr.vector_opcode == AluVectorOpcode::kDp2Add ? 2
                       : instr.vector_opcode == AluVectorOpcode::kDp3  ? 3
                                                                       : 4;
      uint32_t mask = (1u << count) - 1;
      bool all_same = (identical() & mask) == mask;
      // Bits 0/1 dp4, 2/3 dp3, 4/5 dp2add (odd: the _sq variant).
      uses_helper_dp_ |= 1u << ((count == 4 ? 0 : count == 3 ? 2 : 4) + all_same);
      if (!all_same) {
        uses_helper_mul_ = true;
      }
      std::string expr;
      if (count == 4) {
        expr = all_same
                   ? fmt::format("xe_dp4_sq({})", op[0].Vec())
                   : fmt::format("xe_dp4({}, {})", op[0].Vec(), op[1].Vec());
      } else if (count == 3) {
        expr = all_same
                   ? fmt::format("xe_dp3_sq({})", op[0].Masked(0b0111u))
                   : fmt::format("xe_dp3({}, {})", op[0].Masked(0b0111u),
                                 op[1].Masked(0b0111u));
      } else {
        expr = all_same
                   ? fmt::format("xe_dp2add_sq({}, {})", op[0].Masked(0b0011u),
                                 op[2].Comp(0))
                   : fmt::format("xe_dp2add({}, {}, {})", op[0].Masked(0b0011u),
                                 op[1].Masked(0b0011u), op[2].Comp(0));
      }
      emit_scalar_value(expr);
    } break;
    case AluVectorOpcode::kCube: {
      // op[0] is .z_xy: Z in 0, X in 2, Y in 3.
      std::string v = NewTemp("v");
      Line("float4 {} = float4(0.0f);", v);
      result = v;
      std::string cx = op[0].Comp(2), cy = op[0].Comp(3), cz = op[0].Comp(0);
      std::string n = NewTemp("cn");
      Line("bool {};", n);
      Open(fmt::format("if (abs({}) >= abs({}) && abs({}) >= abs({}))", cz, cx,
                       cz, cy));
      Line("{} = {} < 0.0f;", n, cz);
      Line("{}.x = -{};", v, cy);
      Line("{}.y = {} ? -{} : {};", v, n, cx, cx);
      Line("{}.z = {} * {};", v, F(2.0f), cz);
      Line("{}.w = {} ? {} : {};", v, n, F(5.0f), F(4.0f));
      Close();
      Open("else");
      Open(fmt::format("if (abs({}) >= abs({}))", cy, cx));
      Line("{} = {} < 0.0f;", n, cy);
      Line("{}.x = {} ? -{} : {};", v, n, cz, cz);
      Line("{}.y = {};", v, cx);
      Line("{}.z = {} * {};", v, F(2.0f), cy);
      Line("{}.w = {} ? {} : {};", v, n, F(3.0f), F(2.0f));
      Close();
      Open("else");
      Line("{} = {} < 0.0f;", n, cx);
      Line("{}.x = -{};", v, cy);
      Line("{}.y = {} ? {} : -{};", v, n, cz, cz);
      Line("{}.z = {} * {};", v, F(2.0f), cx);
      Line("{}.w = {} ? {} : {};", v, n, F(1.0f), F(0.0f));
      Close();
      Close();
    } break;
    case AluVectorOpcode::kMax4: {
      // SM4 max over the distinct source components, in index order.
      uint32_t remaining = 0;
      for (uint32_t i = 0; i < 4; ++i) {
        remaining |= 1u << (uint32_t(op[0].swizzle[i] == 'x'   ? 0
                                     : op[0].swizzle[i] == 'y' ? 1
                                     : op[0].swizzle[i] == 'z' ? 2
                                                               : 3));
      }
      Operand raw = op[0];
      std::vector<std::string> comps;
      for (uint32_t i = 0; i < 4; ++i) {
        if (remaining & (1u << i)) {
          std::string s = raw.base + "." + kComp[i];
          if (raw.abs) s = "abs(" + s + ")";
          if (raw.neg) s = "(-" + s + ")";
          comps.push_back(s);
        }
      }
      std::string expr = comps[0];
      for (size_t i = 1; i < comps.size(); ++i) {
        expr = fmt::format("fast::max({}, {})", expr, comps[i]);
      }
      emit_scalar_value(expr);
    } break;
    case AluVectorOpcode::kSetpEqPush:
    case AluVectorOpcode::kSetpNePush:
    case AluVectorOpcode::kSetpGtPush:
    case AluVectorOpcode::kSetpGePush: {
      predicate_written = true;
      uses_local_p0_ = true;
      std::string a0x = op[0].Comp(0), a0w = op[0].Comp(3);
      std::string b1x = op[1].Comp(0), b1w = op[1].Comp(3);
      auto cmp = [&](const std::string& s) {
        switch (instr.vector_opcode) {
          case AluVectorOpcode::kSetpEqPush:
            return s + " == 0.0f";
          case AluVectorOpcode::kSetpNePush:
            return s + " != 0.0f";
          case AluVectorOpcode::kSetpGtPush:
            return "0.0f < " + s;
          default:
            return s + " >= 0.0f";
        }
      };
      Line("p0 = ({} == 0.0f) && ({});", a0w, cmp(b1w));
      if (used) {
        std::string v = NewTemp("v");
        Line("float {} = ((({} == 0.0f) && ({})) ? {} : {}) + {};", v, a0x,
             cmp(b1x), F(-1.0f), a0x, F(1.0f));
        result = v;
        result_is_scalar = true;
      }
    } break;
    case AluVectorOpcode::kKillEq:
    case AluVectorOpcode::kKillGt:
    case AluVectorOpcode::kKillGe:
    case AluVectorOpcode::kKillNe: {
      std::string cond;
      switch (instr.vector_opcode) {
        case AluVectorOpcode::kKillEq:
          cond = fmt::format("any({} == {})", op[0].Vec(), op[1].Vec());
          break;
        case AluVectorOpcode::kKillGt:
          cond = fmt::format("any({} < {})", op[1].Vec(), op[0].Vec());
          break;
        case AluVectorOpcode::kKillGe:
          cond = fmt::format("any({} >= {})", op[0].Vec(), op[1].Vec());
          break;
        default:
          cond = fmt::format("any({} != {})", op[0].Vec(), op[1].Vec());
          break;
      }
      std::string k = NewTemp("k");
      Line("bool {} = {};", k, cond);
      KillPixel(k);
      if (used) {
        std::string v = NewTemp("v");
        Line("float {} = {} ? 1.0f : 0.0f;", v, k);
        result = v;
        result_is_scalar = true;
      }
    } break;
    case AluVectorOpcode::kDst: {
      std::string v = NewTemp("v");
      Line("float4 {} = float4(0.0f);", v);
      result = v;
      if (used & 0b0001) {
        Line("{}.x = 1.0f;", v);
      }
      if (used & 0b0010) {
        if (identical() & 0b0010) {
          Line("{}.y = {} * {};", v, op[0].Comp(1), op[1].Comp(1));
        } else {
          uses_helper_mul_ = true;
          Line("{}.y = xe_mul({}, {});", v, op[0].Comp(1), op[1].Comp(1));
        }
      }
      if (used & 0b0100) {
        Line("{}.z = {};", v, op[0].Comp(2));
      }
      if (used & 0b1000) {
        Line("{}.w = {};", v, op[1].Comp(2));
      }
    } break;
    case AluVectorOpcode::kMaxA: {
      uses_local_a0_ = true;
      Line("a0 = int(fast::min(fast::max(fast::floor({} + 0.5f), -256.0f), "
           "255.0f));",
           op[0].Comp(3));
      uint32_t same = identical() & used;
      uint32_t different = used & ~same;
      if (used) {
        std::string v = NewTemp("v");
        Line("float4 {} = float4(0.0f);", v);
        if (different) {
          std::string a = op[0].Masked(different), b = op[1].Masked(different);
          if (rex::bit_count(different) == 1) {
            Line("{}.{} = ({} >= {}) ? {} : {};", v, Mask(different), a, b, a,
                 b);
          } else {
            Line("{}.{} = select({}, {}, {} >= {});", v, Mask(different), b, a,
                 a, b);
          }
        }
        if (same) {
          Line("{}.{} = {};", v, Mask(same), op[0].Masked(same));
        }
        result = v;
      }
    } break;
    default:
      Fail("unknown vector op");
  }
}

void MslShaderTranslator::EmitScalarOp(const ParsedAluInstruction& instr,
                                       bool& predicate_written) {
  predicate_written = false;
  if (instr.scalar_opcode == AluScalarOpcode::kRetainPrev) {
    return;
  }
  uses_local_ps_ = true;
  Operand ops[2];
  for (uint32_t i = 0; i < instr.scalar_operand_count; ++i) {
    ops[i] = LoadOperand(instr.scalar_operands[i]);
  }
  std::string a = ops[0].Comp(0), b = ops[0].Comp(1), c = ops[1].Comp(0);
  switch (instr.scalar_opcode) {
    case AluScalarOpcode::kAdds:
      Line("ps = {} + {};", a, b);
      break;
    case AluScalarOpcode::kAddsPrev:
      Line("ps = {} + ps;", a);
      break;
    case AluScalarOpcode::kMuls:
      if (instr.scalar_operands[0].components[0] !=
          instr.scalar_operands[0].components[1]) {
        uses_helper_mul_ = true;
        Line("ps = xe_mul({}, {});", a, b);
      } else {
        Line("ps = {} * {};", a, b);
      }
      break;
    case AluScalarOpcode::kMulsPrev:
    case AluScalarOpcode::kMulsPrev2: {
      uses_helper_mul_ = true;
      if (instr.scalar_opcode == AluScalarOpcode::kMulsPrev2) {
        Open(fmt::format(
            "if (ps != {} && -abs(ps) >= {} && -abs({}) >= {} && 0.0f < {})",
            F(-FLT_MAX), F(-FLT_MAX), b, F(-FLT_MAX), b));
      }
      Line("ps = xe_mul({}, ps);", a);
      if (instr.scalar_opcode == AluScalarOpcode::kMulsPrev2) {
        Close();
        Open("else");
        Line("ps = {};", F(-FLT_MAX));
        Close();
      }
    } break;
    case AluScalarOpcode::kMaxs:
    case AluScalarOpcode::kMins:
      if (instr.scalar_operands[0].components[0] ==
          instr.scalar_operands[0].components[1]) {
        Line("ps = {};", a);
      } else {
        Line("ps = ({} {} {}) ? {} : {};", a,
             instr.scalar_opcode == AluScalarOpcode::kMins ? "<" : ">=", b, a,
             b);
      }
      break;
    case AluScalarOpcode::kSeqs:
      Line("ps = ({} == 0.0f) ? 1.0f : 0.0f;", a);
      break;
    case AluScalarOpcode::kSgts:
      Line("ps = (0.0f < {}) ? 1.0f : 0.0f;", a);
      break;
    case AluScalarOpcode::kSges:
      Line("ps = ({} >= 0.0f) ? 1.0f : 0.0f;", a);
      break;
    case AluScalarOpcode::kSnes:
      Line("ps = ({} != 0.0f) ? 1.0f : 0.0f;", a);
      break;
    case AluScalarOpcode::kFrcs:
      uses_helper_frc_ = true;
      Line("ps = xe_frc({});", a);
      break;
    case AluScalarOpcode::kTruncs:
      Line("ps = fast::trunc({});", a);
      break;
    case AluScalarOpcode::kFloors:
      Line("ps = fast::floor({});", a);
      break;
    case AluScalarOpcode::kExp:
      Line("ps = fast::exp2({});", a);
      break;
    case AluScalarOpcode::kLogc:
      Line("ps = fast::log2({});", a);
      Line("ps = (ps == {}) ? {} : ps;", F(-INFINITY), F(-FLT_MAX));
      break;
    case AluScalarOpcode::kLog:
      Line("ps = fast::log2({});", a);
      break;
    case AluScalarOpcode::kRcpc:
    case AluScalarOpcode::kRsqc:
      if (instr.scalar_opcode == AluScalarOpcode::kRsqc) {
        Line("ps = fast::rsqrt({});", a);
      } else {
        Line("ps = 1.0f / {};", a);
      }
      // +-Infinity -> +-FLT_MAX by adding -1 to the bits.
      Line("ps = as_type<float>(as_type<uint>(ps) + ((abs(ps) == {}) ? "
           "0xFFFFFFFFu : 0u));",
           F(INFINITY));
      break;
    case AluScalarOpcode::kRcpf:
    case AluScalarOpcode::kRsqf:
      if (instr.scalar_opcode == AluScalarOpcode::kRsqf) {
        Line("ps = fast::rsqrt({});", a);
      } else {
        Line("ps = 1.0f / {};", a);
      }
      Line("ps = as_type<float>(as_type<uint>(ps) & (((abs(ps) != {}) ? "
           "0xFFFFFFFFu : 0u) | 0x80000000u));",
           F(INFINITY));
      break;
    case AluScalarOpcode::kRcp:
      Line("ps = 1.0f / {};", a);
      break;
    case AluScalarOpcode::kRsq:
      Line("ps = fast::rsqrt({});", a);
      break;
    case AluScalarOpcode::kMaxAs:
    case AluScalarOpcode::kMaxAsf:
      uses_local_a0_ = true;
      if (instr.scalar_opcode == AluScalarOpcode::kMaxAsf) {
        Line("a0 = int(fast::min(fast::max(fast::floor({}), -256.0f), 255.0f));",
             a);
      } else {
        Line("a0 = int(fast::min(fast::max(fast::floor({} + 0.5f), -256.0f), "
             "255.0f));",
             a);
      }
      if (instr.scalar_operands[0].components[0] ==
          instr.scalar_operands[0].components[1]) {
        Line("ps = {};", a);
      } else {
        Line("ps = ({} >= {}) ? {} : {};", a, b, a, b);
      }
      break;
    case AluScalarOpcode::kSubs:
      Line("ps = {} + (-{});", a, b);
      break;
    case AluScalarOpcode::kSubsPrev:
      Line("ps = {} + (-ps);", a);
      break;
    case AluScalarOpcode::kSetpEq:
      predicate_written = true;
      uses_local_p0_ = true;
      Line("p0 = {} == 0.0f;", a);
      Line("ps = p0 ? 0.0f : 1.0f;");
      break;
    case AluScalarOpcode::kSetpNe:
      predicate_written = true;
      uses_local_p0_ = true;
      Line("p0 = {} != 0.0f;", a);
      Line("ps = p0 ? 0.0f : 1.0f;");
      break;
    case AluScalarOpcode::kSetpGt:
      predicate_written = true;
      uses_local_p0_ = true;
      Line("p0 = 0.0f < {};", a);
      Line("ps = p0 ? 0.0f : 1.0f;");
      break;
    case AluScalarOpcode::kSetpGe:
      predicate_written = true;
      uses_local_p0_ = true;
      Line("p0 = {} >= 0.0f;", a);
      Line("ps = p0 ? 0.0f : 1.0f;");
      break;
    case AluScalarOpcode::kSetpInv:
      predicate_written = true;
      uses_local_p0_ = true;
      Line("ps = ({} == 0.0f) ? 1.0f : {};", a, a);
      Line("p0 = {} == 1.0f;", a);
      Line("ps = p0 ? 0.0f : ps;");
      break;
    case AluScalarOpcode::kSetpPop:
      predicate_written = true;
      uses_local_p0_ = true;
      Line("ps = {} + (-1.0f);", a);
      Line("p0 = 0.0f >= ps;");
      Line("ps = p0 ? 0.0f : ps;");
      break;
    case AluScalarOpcode::kSetpClr:
      predicate_written = true;
      uses_local_p0_ = true;
      Line("ps = {};", F(FLT_MAX));
      Line("p0 = false;");
      break;
    case AluScalarOpcode::kSetpRstr:
      predicate_written = true;
      uses_local_p0_ = true;
      Line("p0 = {} == 0.0f;", a);
      Line("ps = p0 ? 0.0f : {};", a);
      break;
    case AluScalarOpcode::kKillsEq:
    case AluScalarOpcode::kKillsGt:
    case AluScalarOpcode::kKillsGe:
    case AluScalarOpcode::kKillsNe:
    case AluScalarOpcode::kKillsOne: {
      std::string cond;
      switch (instr.scalar_opcode) {
        case AluScalarOpcode::kKillsEq:
          cond = a + " == 0.0f";
          break;
        case AluScalarOpcode::kKillsGt:
          cond = "0.0f < " + a;
          break;
        case AluScalarOpcode::kKillsGe:
          cond = a + " >= 0.0f";
          break;
        case AluScalarOpcode::kKillsNe:
          cond = a + " != 0.0f";
          break;
        default:
          cond = a + " == 1.0f";
          break;
      }
      std::string k = NewTemp("k");
      Line("bool {} = {};", k, cond);
      KillPixel(k);
      Line("ps = {} ? 1.0f : 0.0f;", k);
    } break;
    case AluScalarOpcode::kSqrt:
      Line("ps = fast::sqrt({});", a);
      break;
    case AluScalarOpcode::kMulsc0:
    case AluScalarOpcode::kMulsc1:
      if (!(instr.scalar_operands[0].GetIdenticalComponents(
                instr.scalar_operands[1]) &
            0b0001)) {
        uses_helper_mul_ = true;
        Line("ps = xe_mul({}, {});", a, c);
      } else {
        Line("ps = {} * {};", a, c);
      }
      break;
    case AluScalarOpcode::kAddsc0:
    case AluScalarOpcode::kAddsc1:
      Line("ps = {} + {};", a, c);
      break;
    case AluScalarOpcode::kSubsc0:
    case AluScalarOpcode::kSubsc1:
      Line("ps = {} + (-{});", a, c);
      break;
    case AluScalarOpcode::kSin:
      Line("ps = fast::sin({});", a);
      break;
    case AluScalarOpcode::kCos:
      Line("ps = fast::cos({});", a);
      break;
    default:
      Fail("unknown scalar op");
  }
}

void MslShaderTranslator::ProcessAluInstruction(
    const ParsedAluInstruction& instr, uint8_t) {
  if (instr.IsNop()) {
    return;
  }
  UpdateInstructionPredication(instr.is_predicated, instr.predicate_condition);
  // Determine whether the vector op can write straight to its destination
  // without a temporary (safe when the co-issued scalar op does not read the
  // vector destination register).
  bool can_direct_store = true;
  if (instr.scalar_opcode != AluScalarOpcode::kRetainPrev &&
      instr.vector_and_constant_result.storage_target ==
          InstructionStorageTarget::kRegister) {
    uint32_t dst_reg = instr.vector_and_constant_result.storage_index;
    for (uint32_t i = 0; i < instr.scalar_operand_count; ++i) {
      const InstructionOperand& sop = instr.scalar_operands[i];
      if (sop.storage_source == InstructionStorageSource::kRegister &&
          sop.storage_index == dst_reg) {
        can_direct_store = false;
        break;
      }
    }
  }
  std::string vector_result;
  bool vector_is_scalar = false;
  bool stored_directly = false;
  bool pw_vector = false, pw_scalar = false;
  EmitVectorOp(instr, vector_result, vector_is_scalar, stored_directly,
               can_direct_store, pw_vector);
  EmitScalarOp(instr, pw_scalar);
  if (!stored_directly) {
    if (!vector_result.empty()) {
      if (vector_is_scalar) {
        StoreScalarResult(instr.vector_and_constant_result, vector_result);
      } else {
        StoreResult(instr.vector_and_constant_result, vector_result);
      }
    } else {
      // Constant-only writes.
      StoreScalarResult(instr.vector_and_constant_result, "0.0f");
    }
  }
  if (instr.scalar_result.GetUsedWriteMask()) {
    if (instr.scalar_result.GetUsedResultComponents()) {
      uses_local_ps_ = true;
    }
    StoreScalarResult(instr.scalar_result, "ps");
  }
  if (pw_vector || pw_scalar) {
    cf_exec_predicate_written_ = true;
    CloseInstructionPredication();
  }
}

// ---------------------------------------------------------------------------
// Texture fetch
// ---------------------------------------------------------------------------

uint32_t MslShaderTranslator::FindTextureBinding(
    uint32_t fetch_constant, xenos::FetchOpDimension dimension,
    bool is_signed) {
  if (dimension == xenos::FetchOpDimension::k1D) {
    dimension = xenos::FetchOpDimension::k2D;
  }
  const auto& bindings = dxbc_shader_->GetTextureBindingsAfterTranslation();
  for (const auto& b : bindings) {
    if (b.fetch_constant == fetch_constant && b.dimension == dimension &&
        b.is_signed == is_signed) {
      return b.bindless_descriptor_index;
    }
  }
  Fail("texture binding not in the DXBC translation");
  return 0;
}

uint32_t MslShaderTranslator::FindSamplerBinding(
    uint32_t fetch_constant, xenos::TextureFilter mag_filter,
    xenos::TextureFilter min_filter, xenos::TextureFilter mip_filter,
    xenos::AnisoFilter aniso_filter) {
  if (aniso_filter != xenos::AnisoFilter::kDisabled &&
      aniso_filter != xenos::AnisoFilter::kUseFetchConst) {
    mag_filter = xenos::TextureFilter::kLinear;
    min_filter = xenos::TextureFilter::kLinear;
    mip_filter = xenos::TextureFilter::kLinear;
    aniso_filter = std::min(aniso_filter, xenos::AnisoFilter::kMax161);
  }
  const auto& bindings = dxbc_shader_->GetSamplerBindingsAfterTranslation();
  for (const auto& b : bindings) {
    if (b.fetch_constant == fetch_constant && b.mag_filter == mag_filter &&
        b.min_filter == min_filter && b.mip_filter == mip_filter &&
        b.aniso_filter == aniso_filter) {
      return b.bindless_descriptor_index;
    }
  }
  Fail("sampler binding not in the DXBC translation");
  return 0;
}

void MslShaderTranslator::ProcessTextureFetchInstruction(
    const ParsedTextureFetchInstruction& instr) {
  UpdateInstructionPredication(instr.is_predicated, instr.predicate_condition);

  switch (instr.opcode) {
    case FetchOpcode::kSetTextureLOD:
      uses_local_grad_h_lod_ = true;
      Line("xe_grad_h_lod.w = {};", LoadOperand(instr.operands[0]).Comp(0));
      return;
    case FetchOpcode::kSetTextureGradientsHorz:
      uses_local_grad_h_lod_ = true;
      Line("xe_grad_h_lod.xyz = {};",
           LoadOperand(instr.operands[0]).Masked(0b0111u));
      return;
    case FetchOpcode::kSetTextureGradientsVert:
      uses_local_grad_v_ = true;
      Line("xe_grad_v.xyz = {};",
           LoadOperand(instr.operands[0]).Masked(0b0111u));
      return;
    default:
      break;
  }

  uint32_t used_result_components = instr.result.GetUsedResultComponents();
  uint32_t nonzero = instr.GetNonZeroResultComponents();
  if (instr.opcode == FetchOpcode::kGetTextureWeights) {
    nonzero &= ~uint32_t(0b1000);
  }
  if (!nonzero) {
    StoreResult(instr.result, "float4(0.0f)");
    return;
  }
  std::string res = NewTemp("t");
  Line("float4 {} = float4(0.0f);", res);

  if (instr.opcode == FetchOpcode::kGetTextureGradients) {
    Operand g = LoadOperand(instr.operands[0]);
    if (nonzero & 0b0101) {
      // .xxyy derivative X of operand x (into x) and y (into z).
      std::string m = Mask(nonzero & 0b0101);
      Line("{}.{} = dfdx({}.xxyy).{};", res, m, g.Vec(), m);
    }
    if (nonzero & 0b1010) {
      std::string m = Mask(nonzero & 0b1010);
      Line("{}.{} = dfdy({}.xxxy).{};", res, m, g.Vec(), m);
    }
    StoreResult(instr.result, res);
    return;
  }
  if (instr.opcode == FetchOpcode::kGetTextureComputedLOD) {
    // getCompTexLOD: the mip level the texture unit would pick for this
    // coordinate, in x (the DXBC translator forces linear mip filtering for it
    // and uses the `lod` instruction). Needs pixel-shader derivatives; 2D only
    // here (1D / 3D / stacked / cube fetches yield 0 until a shader needs them).
    if (is_pixel_shader() && instr.dimension == xenos::FetchOpDimension::k2D &&
        (nonzero & 1)) {
      uint32_t ctf = instr.operands[1].storage_index;
      Operand ccoord = LoadOperand(instr.operands[0]);
      std::string cxy = NewTemp("clc");
      Line("float2 {} = {}.xy;", cxy, ccoord.Vec());
      if (instr.attributes.unnormalized_coordinates) {
        Line("{} = {} / float2(uint2(extract_bits({}, 0, 13), "
             "extract_bits({}, 13, 13)) + 1u);",
             cxy, cxy, FetchWord(ctf, 2), FetchWord(ctf, 2));
      }
      uint32_t csmp = FindSamplerBinding(
          ctf, instr.attributes.mag_filter, instr.attributes.min_filter,
          xenos::TextureFilter::kLinear, xenos::AnisoFilter::kDisabled);
      std::string csv = NewTemp("smp");
#if defined(TARGET_OS_SIMULATOR) && TARGET_OS_SIMULATOR
      Line("sampler {} = xe_smp[xe_desc[{}]].s;", csv, csmp);
      uint32_t ctex = FindTextureBinding(ctf, instr.dimension, false);
      Line("{}.x = xe_t2d[xe_desc[{}]].t.calculate_unclamped_lod({}, {});",
           res, ctex, csv, cxy);
#else
      Line("sampler {} = xe_tl.smp[xe_desc[{}]].s;", csv, csmp);
      uint32_t ctex = FindTextureBinding(ctf, instr.dimension, false);
      Line("{}.x = xe_tl.t2d[xe_desc[{}]].t.calculate_unclamped_lod({}, {});",
           res, ctex, csv, cxy);
#endif
    }
    StoreResult(instr.result, res);
    return;
  }
  if (instr.opcode != FetchOpcode::kTextureFetch &&
      instr.opcode != FetchOpcode::kGetTextureWeights) {
    Fail(fmt::format("unsupported fetch opcode {}", uint32_t(instr.opcode)));
    return;
  }
  // tfetch3D serves both 3D textures and stacked 2D textures (2D arrays): the
  // fetch constant's dimension picks one at run time, as in the DXBC
  // translator (3D view and stacked 2D-array view are separate bindings).
  const bool dim_3d = instr.dimension == xenos::FetchOpDimension::k3DOrStacked;
  const bool dim_2d = instr.dimension == xenos::FetchOpDimension::k2D;

  uint32_t tf = instr.operands[1].storage_index;
  bool use_computed_lod =
      instr.attributes.use_computed_lod &&
      (is_pixel_shader() || instr.attributes.use_register_gradients);
  const bool cube_implicit_lod =
      use_computed_lod && !instr.attributes.use_register_gradients &&
      instr.dimension == xenos::FetchOpDimension::kCube;

  // Offsets (with the rounding epsilon), as in the DXBC translator.
  float offsets[3] = {};
  constexpr float rounding_offset = 1.5f / 1024.0f;
  bool weights = instr.opcode == FetchOpcode::kGetTextureWeights;
  switch (instr.dimension) {
    case xenos::FetchOpDimension::k1D:
      offsets[0] = instr.attributes.offset_x + rounding_offset;
      if (weights) offsets[0] -= 0.5f;
      break;
    case xenos::FetchOpDimension::k2D:
      offsets[0] = instr.attributes.offset_x + rounding_offset;
      offsets[1] = instr.attributes.offset_y + rounding_offset;
      if (weights) {
        offsets[0] -= 0.5f;
        offsets[1] -= 0.5f;
      }
      break;
    case xenos::FetchOpDimension::k3DOrStacked:
      offsets[0] = instr.attributes.offset_x + rounding_offset;
      offsets[1] = instr.attributes.offset_y + rounding_offset;
      offsets[2] = instr.attributes.offset_z + rounding_offset;
      if (weights) {
        offsets[0] -= 0.5f;
        offsets[1] -= 0.5f;
        offsets[2] -= 0.5f;
      }
      break;
    case xenos::FetchOpDimension::kCube:
      offsets[0] = instr.attributes.offset_x + rounding_offset;
      offsets[1] = instr.attributes.offset_y + rounding_offset;
      if (weights) {
        offsets[0] -= 0.5f;
        offsets[1] -= 0.5f;
      } else {
        offsets[2] = instr.attributes.offset_z;
      }
      break;
    default:
      break;
  }
  uint32_t offsets_not_zero = 0;
  for (uint32_t i = 0; i < 3; ++i) {
    if (offsets[i]) offsets_not_zero |= 1u << i;
  }
  std::string offsets_src = fmt::format("float4({}, {}, {}, 0.0f)",
                                        F(offsets[0]), F(offsets[1]),
                                        F(offsets[2]));

  // Size.
  uint32_t size_needed = 0;
  if (weights) {
    if (!instr.attributes.unnormalized_coordinates) {
      switch (instr.dimension) {
        case xenos::FetchOpDimension::k1D:
          size_needed |= 0b0001;
          break;
        case xenos::FetchOpDimension::k3DOrStacked:
          size_needed |= nonzero & 0b0111;
          break;
        default:
          size_needed |= nonzero & 0b0011;
          break;
      }
    }
  } else {
    size_needed |= offsets_not_zero;
    switch (instr.dimension) {
      case xenos::FetchOpDimension::k1D:
        size_needed |= 0b0001;
        break;
      case xenos::FetchOpDimension::k2D:
        if (instr.attributes.unnormalized_coordinates) size_needed |= 0b0011;
        break;
      case xenos::FetchOpDimension::k3DOrStacked:
        // Stacked and 3D are sampled from different views: whether the
        // texture is 3D is always needed. Unnormalized: normalize all (if
        // 3D); normalized: denormalize Z (if stacked).
        size_needed |= 0b1000;
        size_needed |= instr.attributes.unnormalized_coordinates ? 0b0111
                                                                 : 0b0100;
        break;
      case xenos::FetchOpDimension::kCube:
        if (instr.attributes.unnormalized_coordinates) size_needed |= 0b0011;
        size_needed &= 0b0011;
        break;
      default:
        break;
    }
  }
  if (dim_3d && size_needed) {
    // 3D and stacked textures pack the size differently.
    size_needed |= 0b1000;
  }
  std::string size = NewTemp("sz");
  std::string w1d = NewTemp("w1d");
  // Whether the texture bound to a 3D / stacked fetch is 3D (size .w in the
  // DXBC translator).
  std::string is_3d;
  const bool compact_2d = dim_2d && !weights;
  if (size_needed) {
    if (compact_2d) {
      size = Hoist("float2", "sz",
                   fmt::format("float2(uint2(extract_bits({0}, 0, 13), "
                               "extract_bits({0}, 13, 13)) + 1u)",
                               FetchWord(tf, 2)));
    } else {
      Line("float4 {} = float4(0.0f);", size);
      if (dim_3d) {
        is_3d = NewTemp("is3d");
        Line("bool {} = extract_bits({}, 9, 2) == {}u;", is_3d, FetchWord(tf, 5),
             uint32_t(xenos::DataDimension::k3D));
        if (size_needed & 0b0111) {
          std::string m = Mask(size_needed & 0b0111);
          std::string w2 = FetchWord(tf, 2);
          Line("{}.{} = float4(({} ? uint4(extract_bits({}, 0, 11), "
               "extract_bits({}, 11, 11), extract_bits({}, 22, 10), 0u) : "
               "uint4(extract_bits({}, 0, 13), extract_bits({}, 13, 13), "
               "extract_bits({}, 26, 6), 0u)) + 1u).{};",
               size, m, is_3d, w2, w2, w2, w2, w2, w2, m);
        }
      } else if (instr.dimension == xenos::FetchOpDimension::k1D) {
        Line("uint {} = extract_bits({}, 0, 24);", w1d, FetchWord(tf, 2));
        Line("{}.x = float({} + 1u);", size, w1d);
      } else {
        std::string m = Mask(size_needed);
        Line("{}.{} = float4(uint4(extract_bits({}, 0, 13), extract_bits({}, "
             "13, 13), 0u, 0u) + 1u).{};",
             size, m, FetchWord(tf, 2), FetchWord(tf, 2), m);
      }
    }
  }
  uint32_t revert_scale_axes =
      config_.draw_resolution_scaled_texture_offsets
          ? uint32_t(config_.draw_resolution_scale_x > 1) |
                (uint32_t(config_.draw_resolution_scale_y > 1) << 1)
          : 0;

  if (weights) {
    uses_helper_weights_frc_ = true;
    Operand coord = LoadOperand(instr.operands[0]);
    std::string m = Mask(nonzero);
    uint32_t offsets_needed = offsets_not_zero & nonzero;
    std::string c = NewTemp("wc");
    Line("float4 {} = {};", c, coord.Vec());
    if (instr.attributes.unnormalized_coordinates) {
      if (offsets_needed) {
        Line("{}.{} = ({} + {}).{};", c, m, coord.Vec(), offsets_src, m);
      }
    } else {
      if (offsets_needed) {
        Line("{}.{} = fma({}, {}, {}).{};", c, m, coord.Vec(), size,
             offsets_src, m);
      } else {
        Line("{}.{} = ({} * {}).{};", c, m, coord.Vec(), size, m);
      }
    }
    // getWeights runs in the texture unit on fixed-point texel coordinates,
    // so its lerp factors are always in [0, 1), never NaN. xe_frc (the ALU
    // frc) gives NaN for an infinite coordinate, which shadow-map PCF
    // shaders produce when they project with rcp(w) and w is 0.
    Line("{}.{} = xe_weights_frc({}).{};", res, m, c, m);
  } else {
    // Signs: unpack all 4 channels in one vector shift-and-mask (unused
    // channels masked to 0u so branch guards only reflect active channels).
    std::string signs;
    size_t signs_offset = offsetof(SystemConstants, texture_swizzled_signs) +
                          sizeof(uint32_t) * (tf >> 2);
    uint32_t signs_shift = (tf & 3) * 8;
    if (nonzero == 0b1111u) {
      signs = Hoist("uint4", "sg",
                    fmt::format("(uint4({}) >> uint4({}u, {}u, {}u, {}u)) & 3u",
                                SysU(signs_offset), signs_shift, signs_shift + 2,
                                signs_shift + 4, signs_shift + 6));
    } else {
      signs = Hoist("uint4", "sg",
                    fmt::format("(uint4({}) >> uint4({}u, {}u, {}u, {}u)) & "
                                "uint4({}u, {}u, {}u, {}u)",
                                SysU(signs_offset), signs_shift, signs_shift + 2,
                                signs_shift + 4, signs_shift + 6,
                                (nonzero & 1u) ? 3u : 0u, (nonzero & 2u) ? 3u : 0u,
                                (nonzero & 4u) ? 3u : 0u, (nonzero & 8u) ? 3u : 0u));
    }
    // Coordinates.
    std::string coord = NewTemp("tc");
    Operand co = LoadOperand(instr.operands[0]);
    uint32_t normalized = instr.dimension == xenos::FetchOpDimension::k1D
                              ? 0b0001
                              : (dim_3d ? 0b0111 : 0b0011);
    uint32_t with_offsets = normalized & offsets_not_zero;
    uint32_t with_scaled = with_offsets & revert_scale_axes;
    uint32_t with_unscaled = with_offsets & ~with_scaled;
    uint32_t without_offsets = normalized & ~with_offsets;
    std::string scaled_cond = fmt::format(
        "(({} & {}) != 0u)",
        SysU(offsetof(SystemConstants, textures_resolution_scaled)),
        U(uint32_t(1) << tf));
    if (compact_2d) {
      std::string off2 = fmt::format("float2({}, {})", F(offsets[0]), F(offsets[1]));
      if (instr.attributes.unnormalized_coordinates) {
        if (!with_offsets) {
          Line("float2 {} = {} / {};", coord, co.Masked(0b0011u), size);
        } else if (with_offsets == 0b0011u && !with_scaled) {
          Line("float2 {} = ({} + {}) / {};", coord, co.Masked(0b0011u), off2,
               size);
        } else {
          Line("float2 {} = float2(0.0f);", coord);
          if (with_scaled) {
            std::string m = Mask(with_scaled);
            Open(fmt::format("if {}", scaled_cond));
            Line("{}.{} = ({} + float2({}, {}).{}).{};", coord, m,
                 co.Masked(with_scaled),
                 F(offsets[0] / config_.draw_resolution_scale_x),
                 F(offsets[1] / config_.draw_resolution_scale_y), m,
                 (with_scaled == 0b0011u ? "xy" : "x"));
            Close();
            Open("else");
            Line("{}.{} = {} + {}.{};", coord, m, co.Masked(with_scaled), off2,
                 m);
            Close();
          }
          if (with_unscaled) {
            std::string m = Mask(with_unscaled);
            Line("{}.{} = {} + {}.{};", coord, m, co.Masked(with_unscaled),
                 off2, m);
          }
          if (without_offsets) {
            std::string m = Mask(without_offsets);
            Line("{}.{} = {};", coord, m, co.Masked(without_offsets));
          }
          Line("{} = {} / {};", coord, coord, size);
        }
      } else {
        if (!with_offsets) {
          Line("float2 {} = {};", coord, co.Masked(0b0011u));
        } else if (with_offsets == 0b0011u && !with_scaled) {
          Line("float2 {} = {} + {};", coord, co.Masked(0b0011u),
               Hoist("float2", "to", fmt::format("{} / {}", off2, size)));
        } else {
          Line("float2 {} = float2(0.0f);", coord);
          if (with_offsets == 0b0011u) {
            Line("{} = {} / {};", coord, off2, size);
          } else {
            std::string m = Mask(with_offsets);
            Line("{}.{} = ({} / {}).{};", coord, m, off2, size, m);
          }
          if (with_scaled) {
            if (with_scaled == 0b0011u) {
              Open(fmt::format("if {}", scaled_cond));
              Line("{} = fma({}, float2({}, {}), {});", coord, coord,
                   F(1.0f / config_.draw_resolution_scale_x),
                   F(1.0f / config_.draw_resolution_scale_y),
                   co.Masked(0b0011u));
              Close();
              Open("else");
              Line("{} = {} + {};", coord, co.Masked(0b0011u), coord);
              Close();
            } else {
              std::string ms = Mask(with_scaled);
              Open(fmt::format("if {}", scaled_cond));
              Line("{}.{} = fma({}.{}, float2({}, {}).{}, {});", coord, ms,
                   coord, ms, F(1.0f / config_.draw_resolution_scale_x),
                   F(1.0f / config_.draw_resolution_scale_y), ms,
                   co.Masked(with_scaled));
              Close();
              Open("else");
              Line("{}.{} = {} + {}.{};", coord, ms, co.Masked(with_scaled),
                   coord, ms);
              Close();
            }
          }
          if (with_unscaled) {
            std::string mu = Mask(with_unscaled);
            Line("{}.{} = {} + {}.{};", coord, mu, co.Masked(with_unscaled),
                 coord, mu);
          }
          if (without_offsets) {
            std::string mw = Mask(without_offsets);
            Line("{}.{} = {};", coord, mw, co.Masked(without_offsets));
          }
        }
      }
    } else {
      Line("float4 {} = float4(0.0f);", coord);
      if (instr.attributes.unnormalized_coordinates) {
        if (with_offsets) {
          if (with_scaled) {
            std::string m = Mask(with_scaled);
            Open(fmt::format("if {}", scaled_cond));
            Line("{}.{} = ({} + float4({}, {}, 0.0f, 0.0f)).{};", coord, m,
                 co.Vec(), F(offsets[0] / config_.draw_resolution_scale_x),
                 F(offsets[1] / config_.draw_resolution_scale_y), m);
            Close();
            Open("else");
            Line("{}.{} = ({} + {}).{};", coord, m, co.Vec(), offsets_src, m);
            Close();
          }
          if (with_unscaled) {
            std::string m = Mask(with_unscaled);
            Line("{}.{} = ({} + {}).{};", coord, m, co.Vec(), offsets_src, m);
          }
          if (without_offsets) {
            std::string m = Mask(without_offsets);
            Line("{}.{} = {};", coord, m, co.Masked(without_offsets));
          }
          std::string m = Mask(normalized & 0b011);
          Line("{}.{} = ({} / {}).{};", coord, m, coord, size, m);
          if (dim_3d) {
            // Normalize Z if 3D.
            Open(fmt::format("if ({})", is_3d));
            Line("{}.z = {}.z / {}.z;", coord, coord, size);
            Close();
          }
        } else {
          std::string m = Mask(normalized);
          Line("{}.{} = ({} / {}).{};", coord, m, co.Vec(), size, m);
          if (dim_3d) {
            // Keep Z unnormalized if stacked.
            Line("{}.z = {} ? {}.z : {};", coord, is_3d, coord, co.Comp(2));
          }
        }
      } else {
        if (with_offsets) {
          std::string m = Mask(with_offsets);
          Line("{}.{} = ({} / {}).{};", coord, m, offsets_src, size, m);
          if (with_scaled) {
            std::string ms = Mask(with_scaled);
            Open(fmt::format("if {}", scaled_cond));
            Line("{}.{} = fma({}, float4({}, {}, 1.0f, 1.0f), {}).{};", coord,
                 ms, coord, F(1.0f / config_.draw_resolution_scale_x),
                 F(1.0f / config_.draw_resolution_scale_y), co.Vec(), ms);
            Close();
            Open("else");
            Line("{}.{} = ({} + {}).{};", coord, ms, co.Vec(), coord, ms);
            Close();
          }
          if (with_unscaled) {
            std::string mu = Mask(with_unscaled);
            Line("{}.{} = ({} + {}).{};", coord, mu, co.Vec(), coord, mu);
          }
        }
        if (without_offsets & 0b011) {
          std::string m = Mask(without_offsets & 0b011);
          Line("{}.{} = {};", coord, m, co.Masked(without_offsets & 0b011));
        }
        if (dim_3d) {
          if (with_offsets & 0b100) {
            // Denormalize and offset Z if stacked (re-applying the offset not
            // to lose precision to the division).
            Open(fmt::format("if (!{})", is_3d));
            Line("{}.z = fma({}, {}.z, {});", coord, co.Comp(2), size,
                 F(offsets[2]));
            Close();
          } else {
            // Denormalize Z if stacked, keep it normalized if 3D.
            Line("{}.z = {} * {}.z;", coord, co.Comp(2), size);
            Line("{}.z = {} ? {} : {}.z;", coord, is_3d, co.Comp(2), coord);
          }
        }
      }
      switch (instr.dimension) {
        case xenos::FetchOpDimension::k1D: {
          uses_helper_frc_ = true;
          Open(fmt::format("if (extract_bits({}, 9, 2) == {}u)",
                           FetchWord(tf, 5),
                           uint32_t(xenos::DataDimension::k1D)));
          Open(fmt::format("if ({} >= {}u)", w1d,
                           xenos::kTexture2DCubeMaxWidthHeight));
          Line("{}.w = float({} + 1u);", coord, w1d);
          Line("{}.y = {}.x * {}.w;", coord, coord, coord);
          Line("{}.z = {}.y / {};", coord, coord,
               F(float(xenos::kTexture2DCubeMaxWidthHeight)));
          Line("{}.w = fast::floor({}.z);", coord, coord);
          Line("{}.x = xe_frc({}.z);", coord, coord);
          Line("{}.z = float({} + 1u);", coord, w1d);
          Line("{}.z = {}.z / {};", coord, coord,
               F(float(xenos::kTexture2DCubeMaxWidthHeight)));
          Line("{}.z = fast::ceil({}.z);", coord, coord);
          Line("{}.y = {}.w / {}.z;", coord, coord, coord);
          Line("{}.z = 0.0f;", coord);
          Close();
          Open("else");
          Line("{}.yz = float2(0.0f);", coord);
          Close();
          Close();
          Open("else");
          Line("{}.yz = float2(0.0f);", coord);
          Close();
        } break;
        case xenos::FetchOpDimension::kCube: {
          Line("{}.xy = fma({}.xy, float2({}), float2({}));", coord, coord,
               F(2.0f), F(-3.0f));
          std::string face = NewTemp("face");
          if (offsets[2]) {
            Line("uint {} = uint({} + {});", face, co.Comp(2), F(offsets[2]));
          } else {
            Line("uint {} = uint({});", face, co.Comp(2));
          }
          Line("{} = min({}, 5u);", face, face);
          std::string axis = NewTemp("ax"), negf = NewTemp("ng");
          Line("uint {} = extract_bits({}, 1, 2);", axis, face);
          Line("bool {} = extract_bits({}, 0, 1) != 0u;", negf, face);
          Open(fmt::format("if ({} == 0u)", axis));
          Line("{}.y = -{}.y;", coord, coord);
          Line("{}.z = {} ? {}.x : -{}.x;", coord, negf, coord, coord);
          Line("{}.x = {} ? {} : {};", coord, negf, F(-1.0f), F(1.0f));
          Close();
          Open(fmt::format("else if ({} == 1u)", axis));
          Line("{}.z = {} ? -{}.y : {}.y;", coord, negf, coord, coord);
          Line("{}.y = {} ? {} : {};", coord, negf, F(-1.0f), F(1.0f));
          Close();
          Open("else");
          Line("{}.x = {} ? -{}.x : {}.x;", coord, negf, coord, coord);
          Line("{}.y = -{}.y;", coord, coord);
          Line("{}.z = {} ? {} : {};", coord, negf, F(-1.0f), F(1.0f));
          Close();
        } break;
        default:
          break;
      }
    }

    // LOD / gradients.
    std::string lod = NewTemp("lod");
    std::string gh = NewTemp("gh"), gv = NewTemp("gv");
    bool have_grad = false;
    bool have_lod = false;
    uint32_t grad_count = 0;
    if (instr.attributes.mip_filter != xenos::TextureFilter::kBaseMap) {
      have_lod = true;
      std::string raw_lod = fmt::format(
          "float(extract_bits(as_type<int>({}), 12, 10))", FetchWord(tf, 4));
      std::string lod_expr;
      if (instr.attributes.use_register_lod) {
        uses_local_grad_h_lod_ = true;
        lod_expr = fmt::format("fma({}, {}, xe_grad_h_lod.w)", raw_lod,
                               F(1.0f / 32.0f));
        if (instr.attributes.lod_bias) {
          lod_expr = fmt::format("({} + {})", lod_expr,
                                 F(instr.attributes.lod_bias));
        }
      } else if (instr.attributes.lod_bias) {
        lod_expr = fmt::format("fma({}, {}, {})", raw_lod, F(1.0f / 32.0f),
                               F(instr.attributes.lod_bias));
      } else {
        lod_expr = fmt::format("({} * {})", raw_lod, F(1.0f / 32.0f));
      }
      if (use_computed_lod && !cube_implicit_lod) {
        have_grad = true;
        grad_count =
            (instr.dimension == xenos::FetchOpDimension::kCube || dim_3d) ? 3
                                                                          : 2;
        if (instr.attributes.use_register_lod) {
          Line("float {} = fast::exp2({});", lod, lod_expr);
        } else {
          lod = Hoist("float", "lod", "fast::exp2(" + lod_expr + ")");
        }
        if (compact_2d) {
          if (instr.attributes.use_register_gradients) {
            uses_local_grad_h_lod_ = true;
            uses_local_grad_v_ = true;
            if (instr.attributes.unnormalized_coordinates) {
              Line("float2 {} = (xe_grad_h_lod.xy * {}) / {};", gh, lod, size);
              Line("float2 {} = (xe_grad_v.xy * {}) / {};", gv, lod, size);
            } else {
              Line("float2 {} = xe_grad_h_lod.xy * {};", gh, lod);
              Line("float2 {} = xe_grad_v.xy * {};", gv, lod);
            }
          } else {
            Line("float2 {} = dfdx({}) * {};", gh, coord, lod);
            Line("float2 {} = dfdy({}) * {};", gv, coord, lod);
          }
        } else {
          std::string gm = Mask((1u << grad_count) - 1);
          Line("float4 {} = float4(0.0f), {} = float4(0.0f);", gh, gv);
          if (instr.attributes.use_register_gradients &&
              instr.dimension != xenos::FetchOpDimension::k1D) {
            uses_local_grad_h_lod_ = true;
            uses_local_grad_v_ = true;
            Line("{}.{} = xe_grad_h_lod.{} * {};", gh, gm, gm, lod);
            Line("{}.{} = xe_grad_v.{} * {};", gv, gm, gm, lod);
            if (instr.attributes.unnormalized_coordinates &&
                instr.dimension != xenos::FetchOpDimension::kCube) {
              if (dim_3d) {
                Line("{}.xy = {}.xy / {}.xy;", gh, gh, size);
                Line("{}.xy = {}.xy / {}.xy;", gv, gv, size);
                // Normalize Z of the gradients for the 3D texture.
                Open(fmt::format("if ({})", is_3d));
                Line("{}.z = {}.z / {}.z;", gh, gh, size);
                Line("{}.z = {}.z / {}.z;", gv, gv, size);
                Close();
              } else {
                Line("{}.{} = {}.{} / {}.{};", gh, gm, gh, gm, size, gm);
                Line("{}.{} = {}.{} / {}.{};", gv, gm, gv, gm, size, gm);
              }
            }
          } else {
            Line("{}.{} = dfdx({}.{}) * {};", gh, gm, coord, gm, lod);
            Line("{}.{} = dfdy({}.{}) * {};", gv, gm, coord, gm, lod);
          }
        }
      } else if (instr.attributes.use_register_lod) {
        Line("float {} = {};", lod, lod_expr);
      } else {
        lod = Hoist("float", "lod", lod_expr);
      }
    }
    std::string lod_src = have_lod ? lod : "0.0f";

    uint32_t smp = FindSamplerBinding(
        tf, instr.attributes.mag_filter, instr.attributes.min_filter,
        instr.attributes.mip_filter,
        use_computed_lod ? instr.attributes.aniso_filter
                         : xenos::AnisoFilter::kDisabled);
#if defined(TARGET_OS_SIMULATOR) && TARGET_OS_SIMULATOR
    std::string smp_v =
        Hoist("sampler", "smp", fmt::format("xe_smp[xe_desc[{}]].s", smp));
#else
    std::string smp_v =
        Hoist("sampler", "smp", fmt::format("xe_tl.smp[xe_desc[{}]].s", smp));
#endif

    std::string is_signed =
        Hoist("bool4", "isg", fmt::format("{} == uint4({}u)", signs,
                                          uint32_t(xenos::TextureSign::kSigned)));
    uint32_t first;
    rex::bit_scan_forward(nonzero, &first);
    const bool single_channel = (nonzero == (1u << first));
    std::string all_signed = fmt::format("{}.{}", is_signed, kComp[first]);
    std::string any_signed = all_signed;
    if (!single_channel) {
      if (nonzero == 0b1111u) {
        all_signed = fmt::format("all({})", is_signed);
        any_signed = fmt::format("any({})", is_signed);
      } else {
        std::string comps = Mask(nonzero);
        all_signed = fmt::format("all({}.{})", is_signed, comps);
        any_signed = fmt::format("any({}.{})", is_signed, comps);
      }
    }
    uint32_t tex_u = FindTextureBinding(tf, instr.dimension, false);
    uint32_t tex_s = FindTextureBinding(tf, instr.dimension, true);
    std::string m = Mask(nonzero);
    auto sample_at = [&](uint32_t desc_index, const std::string& xy,
                         const std::string& smp_name) -> std::string {
      if (instr.dimension == xenos::FetchOpDimension::kCube) {
        std::string t =
#if defined(TARGET_OS_SIMULATOR) && TARGET_OS_SIMULATOR
            fmt::format("xe_tcube[xe_desc[{}]].t", desc_index);
#else
            fmt::format("xe_tl.tcube[xe_desc[{}]].t", desc_index);
#endif
        if (have_grad) {
          return fmt::format("{}.sample({}, {}.xyz, gradientcube({}.xyz, {}.xyz))",
                             t, smp_v, coord, gh, gv);
        }
        if (cube_implicit_lod) {
          return fmt::format("{}.sample({}, {}.xyz, bias({}))", t, smp_v, coord,
                             lod_src);
        }
        return fmt::format("{}.sample({}, {}.xyz, level({}))", t, smp_v, coord,
                           lod_src);
      }
#if defined(TARGET_OS_SIMULATOR) && TARGET_OS_SIMULATOR
      std::string t = fmt::format("xe_t2d[xe_desc[{}]].t", desc_index);
#else
      std::string t = fmt::format("xe_tl.t2d[xe_desc[{}]].t", desc_index);
#endif
      if (have_grad) {
        if (compact_2d) {
          return fmt::format("{}.sample({}, {}, 0u, gradient2d({}, {}))", t,
                             smp_name, xy, gh, gv);
        }
        return fmt::format(
            "{}.sample({}, {}, 0u, gradient2d({}.xy, {}.xy))", t, smp_name,
            xy, gh, gv);
      }
      return fmt::format("{}.sample({}, {}, 0u, level({}))", t, smp_name, xy,
                         lod_src);
    };
    uint32_t fp_axes = 0;
    if (config_.effects_footprint &&
        !config_.draw_resolution_scaled_texture_offsets && is_pixel_shader() &&
        instr.dimension == xenos::FetchOpDimension::k2D) {
      const uint32_t sx = config_.draw_resolution_scale_x;
      const uint32_t sy = config_.draw_resolution_scale_y;
      if (instr.attributes.offset_x != 0.0f && (sx == 2 || sx == 3)) {
        fp_axes |= 0b01;
      }
      if (instr.attributes.offset_y != 0.0f && (sy == 2 || sy == 3)) {
        fp_axes |= 0b10;
      }
      // The footprint step uses the guest size of the axis.
      fp_axes &= size_needed;
    }
    const uint32_t fp_scale[2] = {config_.draw_resolution_scale_x,
                                  config_.draw_resolution_scale_y};
    const float fp_offset[2] = {instr.attributes.offset_x,
                                instr.attributes.offset_y};
    std::vector<std::string> fp_xy;
    std::string fp_base, fp_smp, fp_any;
    if (fp_axes) {
      std::string fmt_v = NewTemp("fpf");
      Line("uint {} = extract_bits({}, 0, 6);", fmt_v, FetchWord(tf, 1));
      std::string on = NewTemp("fpon");
      Line("bool {} = {} && {} != {}u && {} != {}u && {} != {}u && {} != {}u "
           "&& {} != {}u;",
           on, scaled_cond, fmt_v, uint32_t(xenos::TextureFormat::k_24_8),
           fmt_v, uint32_t(xenos::TextureFormat::k_24_8_FLOAT), fmt_v,
           uint32_t(xenos::TextureFormat::k_16), fmt_v,
           uint32_t(xenos::TextureFormat::k_16_FLOAT), fmt_v,
           uint32_t(xenos::TextureFormat::k_32_FLOAT));
      auto filter = [&](xenos::TextureFilter f, uint32_t shift) {
        return f == xenos::TextureFilter::kUseFetchConst
                   ? fmt::format("extract_bits({}, {}, 2)", FetchWord(tf, 3),
                                 shift)
                   : fmt::format("{}u", uint32_t(f));
      };
      std::string lin = NewTemp("fplin");
      Line("bool {} = {} && {} == {}u && {} == {}u;", lin, on,
           filter(instr.attributes.mag_filter, 19),
           uint32_t(xenos::TextureFilter::kLinear),
           filter(instr.attributes.min_filter, 21),
           uint32_t(xenos::TextureFilter::kLinear));
      std::string cell = NewTemp("fpcell");
      Line("bool {} = {} && !{} && extract_bits({}, 10, 3) == {}u && "
           "extract_bits({}, 13, 3) == {}u;",
           cell, on, lin, FetchWord(tf, 0),
           uint32_t(xenos::ClampMode::kClampToEdge), FetchWord(tf, 0),
           uint32_t(xenos::ClampMode::kClampToEdge));
      std::string fph = NewTemp("fph");
      Line("float2 {} = float2({}, {});", fph,
           (fp_axes & 1) ? fmt::format("{}.x * {}", size, F(float(fp_scale[0])))
                         : std::string("1.0f"),
           (fp_axes & 2) ? fmt::format("{}.y * {}", size, F(float(fp_scale[1])))
                         : std::string("1.0f"));
      fp_base = NewTemp("fpb");
      Line("float2 {} = {} * {};", fp_base, coord, fph);
      Open(fmt::format("if ({})", lin));
      for (uint32_t a = 0; a < 2; ++a) {
        if (!(fp_axes & (1u << a)) || fp_scale[a] != 2) continue;
        const char* c = a ? "y" : "x";
        if (fp_offset[a] > 0.0f) {
          Line("{}.{} = fast::floor({}.{} + {});", fp_base, c, fp_base, c,
               F(1.0f / 64.0f));
        } else {
          Line("{}.{} = fast::ceil({}.{} - {});", fp_base, c, fp_base, c,
               F(1.0f / 64.0f));
        }
      }
      Close();
      Open(fmt::format("else if ({})", cell));
      for (uint32_t a = 0; a < 2; ++a) {
        if (!(fp_axes & (1u << a))) continue;
        const char* c = a ? "y" : "x";
        const float n = float(fp_scale[a]);
        Line("{}.{} = (fast::floor({}.{} * {}) + 0.5f) * {};", fp_base, c,
             fp_base, c, F(1.0f / n), F(n));
      }
      Close();
      Line("{} = ({} || {}) ? {} / {} : {};", fp_base, lin, cell, fp_base, fph,
           coord);
      std::string lin_smp = NewTemp("fpls");
      Line("constexpr sampler {}(coord::normalized, address::clamp_to_edge, "
           "filter::linear, mip_filter::nearest);",
           lin_smp);
      fp_smp = NewTemp("fps");
      Line("sampler {} = {} ? {} : {};", fp_smp, cell, lin_smp, smp_v);
      fp_any = fmt::format("({} || {})", lin, cell);
      std::vector<float> d[2];
      for (uint32_t a = 0; a < 2; ++a) {
        if ((fp_axes & (1u << a)) && fp_scale[a] == 3) {
          d[a] = {-2.0f / 3.0f, 2.0f / 3.0f};
        } else {
          d[a] = {0.0f};
        }
      }
      for (float dy : d[1]) {
        for (float dx : d[0]) {
          if (dx == 0.0f && dy == 0.0f) {
            fp_xy.push_back(fp_base);
          } else {
            fp_xy.push_back(fmt::format("({} + float2({}, {}) / {})", fp_base,
                                        F(dx), F(dy), fph));
          }
        }
      }
    }
    auto sample_avg = [&](uint32_t desc_index,
                          const std::vector<std::string>* xys,
                          const std::string& smp_name) -> std::string {
      if (!xys) {
        return sample_at(desc_index, compact_2d ? coord : (coord + ".xy"),
                         smp_name);
      }
      if (xys->size() == 1) {
        return sample_at(desc_index, xys->front(), smp_name);
      }
      std::string sum;
      for (const std::string& xy : *xys) {
        if (!sum.empty()) sum += " + ";
        sum += sample_at(desc_index, xy, smp_name);
      }
      return fmt::format("(({}) * {})", sum, F(1.0f / float(xys->size())));
    };
    auto emit_samples = [&](const std::vector<std::string>* xys,
                            const std::string& smp_name) {
      std::string su = sample_avg(tex_u, xys, smp_name);
      std::string ss = sample_avg(tex_s, xys, smp_name);
      if (single_channel) {
        Open(fmt::format("if (!{})", all_signed));
        Line("{}.{} = {}.{};", res, m, su, m);
        Close();
        Open("else");
        Line("{}.{} = {}.{};", res, m, ss, m);
        Close();
      } else {
        Open(fmt::format("if (!{})", all_signed));
        if (nonzero == 0b1111u) {
          Line("{} = {};", res, su);
        } else {
          Line("{}.{} = {}.{};", res, m, su, m);
        }
        Close();
        Open(fmt::format("if ({})", any_signed));
        if (nonzero == 0b1111u) {
          Line("{} = select({}, {}, {});", res, res, ss, is_signed);
        } else {
          Line("{}.{} = select({}, {}, {}).{};", res, m, res, ss, is_signed, m);
        }
        Close();
      }
    };
    if (dim_3d) {
      // Lerp factor between two stacked layers (DxbcShaderTranslator: linear
      // filtering between layers is done in the shader, the 2D-array view
      // can't filter across layers), or none if point-sampled.
      const auto& a = instr.attributes;
      bool vol_mag_fc = a.vol_mag_filter == xenos::TextureFilter::kUseFetchConst;
      bool vol_min_fc = a.vol_min_filter == xenos::TextureFilter::kUseFetchConst;
      bool vol_mag_lin = a.vol_mag_filter == xenos::TextureFilter::kLinear;
      bool vol_min_lin = a.vol_min_filter == xenos::TextureFilter::kLinear;
      std::string layer_lerp;
      auto begin_layer_lerp = [&]() {
        layer_lerp = NewTemp("ll");
        // Point sampling unless the linear branch below is taken.
        Line("float {} = 0.0f;", layer_lerp);
        Open(fmt::format("if (!{})", is_3d));
      };
      auto layer_lerp_linear = [&]() {
        uses_helper_frc_ = true;
        // Subtract 0.5 for linear filtering and keep the lerp factor; the
        // layer is floored when sampling.
        Line("{}.z = {}.z + {};", coord, coord, F(-0.5f));
        Line("{} = xe_frc({}.z);", layer_lerp, coord);
      };
      if (have_grad && (vol_mag_fc || vol_min_fc || vol_mag_lin != vol_min_lin)) {
        begin_layer_lerp();
        std::string mf = NewTemp("lmf");
        Line("float {} = max({}.z, {}.z);", mf, gh, gv);
        if (!a.unnormalized_coordinates) {
          Line("{} = {} * {}.z;", mf, mf, size);
        }
        std::string minif = NewTemp("lmin");
        Line("bool {} = {} < {};", minif, F(1.0f), mf);
        if (vol_mag_fc || vol_min_fc) {
          std::string lin = NewTemp("llin");
          std::string mag = vol_mag_fc
                                ? fmt::format("({} & 1u)", FetchWord(tf, 4))
                                : U(uint32_t(vol_mag_lin));
          std::string min = vol_min_fc
                                ? fmt::format("extract_bits({}, 1, 1)",
                                              FetchWord(tf, 4))
                                : U(uint32_t(vol_min_lin));
          Line("uint {} = {} ? {} : {};", lin, minif, min, mag);
          Open(fmt::format("if ({} != 0u)", lin));
        } else if (vol_mag_lin) {
          Open(fmt::format("if (!{})", minif));
        } else {
          Open(fmt::format("if ({})", minif));
        }
        layer_lerp_linear();
        Close();
        Close();
      } else if (vol_mag_fc || vol_mag_lin) {
        begin_layer_lerp();
        if (vol_mag_fc) {
          Open(fmt::format("if (({} & 1u) != 0u)", FetchWord(tf, 4)));
        }
        layer_lerp_linear();
        if (vol_mag_fc) {
          Close();
        }
        Close();
      }

      auto emit_view = [&](const std::string& dst, uint32_t desc_u,
                           uint32_t desc_s,
                           auto&& sample) {
        std::string su = sample(desc_u);
        std::string ss = sample(desc_s);
        if (single_channel) {
          Open(fmt::format("if (!{})", all_signed));
          Line("{}.{} = {}.{};", dst, m, su, m);
          Close();
          Open("else");
          Line("{}.{} = {}.{};", dst, m, ss, m);
          Close();
        } else {
          Open(fmt::format("if (!{})", all_signed));
          if (nonzero == 0b1111u) {
            Line("{} = {};", dst, su);
          } else {
            Line("{}.{} = {}.{};", dst, m, su, m);
          }
          Close();
          Open(fmt::format("if ({})", any_signed));
          if (nonzero == 0b1111u) {
            Line("{} = select({}, {}, {});", dst, dst, ss, is_signed);
          } else {
            Line("{}.{} = select({}, {}, {}).{};", dst, m, dst, ss, is_signed,
                 m);
          }
          Close();
        }
      };

      // 3D texture.
      Open(fmt::format("if ({})", is_3d));
      emit_view(res, tex_u, tex_s, [&](uint32_t desc) {
#if defined(TARGET_OS_SIMULATOR) && TARGET_OS_SIMULATOR
        std::string t = fmt::format("xe_t3d[xe_desc[{}]].t", desc);
#else
        std::string t = fmt::format("xe_tl.t3d[xe_desc[{}]].t", desc);
#endif
        if (have_grad) {
          return fmt::format("{}.sample({}, {}.xyz, gradient3d({}.xyz, {}.xyz))",
                             t, smp_v, coord, gh, gv);
        }
        return fmt::format("{}.sample({}, {}.xyz, level({}))", t, smp_v, coord,
                           lod_src);
      });
      Close();

      // Stacked 2D texture: the 2D-array view.
      Open("else");
      uint32_t stk_u = FindTextureBinding(tf, xenos::FetchOpDimension::k2D, false);
      uint32_t stk_s = FindTextureBinding(tf, xenos::FetchOpDimension::k2D, true);
      Line("{}.z = fast::floor({}.z);", coord, coord);
      auto stacked_sample = [&](uint32_t desc) {
#if defined(TARGET_OS_SIMULATOR) && TARGET_OS_SIMULATOR
        std::string t = fmt::format("xe_t2d[xe_desc[{}]].t", desc);
#else
        std::string t = fmt::format("xe_tl.t2d[xe_desc[{}]].t", desc);
#endif
        std::string layer = fmt::format(
            "uint(clamp({}.z, 0.0f, float({}.get_array_size() - 1u)))", coord,
            t);
        if (have_grad) {
          return fmt::format("{}.sample({}, {}.xy, {}, gradient2d({}.xy, {}.xy))",
                             t, smp_v, coord, layer, gh, gv);
        }
        return fmt::format("{}.sample({}, {}.xy, {}, level({}))", t, smp_v,
                           coord, layer, lod_src);
      };
      emit_view(res, stk_u, stk_s, stacked_sample);
      if (!layer_lerp.empty()) {
        Open(fmt::format("if ({} != 0.0f)", layer_lerp));
        Line("{}.z = {}.z + {};", coord, coord, F(1.0f));
        std::string lv = NewTemp("lv");
        Line("float4 {} = float4(0.0f);", lv);
        emit_view(lv, stk_u, stk_s, stacked_sample);
        if (nonzero == 0b1111u) {
          Line("{} = fma({} - {}, float4({}), {});", res, lv, res, layer_lerp,
               res);
        } else {
          Line("{}.{} = fma({}.{} - {}.{}, {}({}), {}.{});", res, m, lv, m, res,
               m, FloatVecType(uint32_t(m.size())), layer_lerp, res, m);
        }
        Close();
      }
      Close();
    } else if (!fp_axes) {
      emit_samples(nullptr, smp_v);
    } else if (fp_xy.size() == 1) {
      emit_samples(&fp_xy, fp_smp);
    } else {
      Open(fmt::format("if ({})", fp_any));
      emit_samples(&fp_xy, fp_smp);
      Close();
      Open("else");
      emit_samples(nullptr, smp_v);
      Close();
    }

    // Bias, PWL gamma-to-linear, integer-format scaling, 16-bit fixed-format
    // quantization, and exponent adjustment.
    uses_helper_pwl_to_linear_ = true;
    uses_helper_tex_post_ = true;
    Line("{} = xe_tex_post({}, {}, {}, {});", res, res, signs,
         FetchWord(tf, 1), FetchWord(tf, 3));
  }
  StoreResult(instr.result, res);
  (void)used_result_components;
}

// ---------------------------------------------------------------------------
// Epilogue
// ---------------------------------------------------------------------------

bool MslShaderTranslator::IsForceEarlyDepthStencil() const {
  return modification().pixel.depth_stencil_mode ==
             Modification::DepthStencilMode::kEarlyHint &&
         current_shader().implicit_early_z_write_allowed();
}

bool MslShaderTranslator::DsvWritingFloat24() const {
  auto mode = modification().pixel.depth_stencil_mode;
  using M = Modification::DepthStencilMode;
  return mode == M::kFloat24Truncating ||
         mode == M::kFloat24TruncatingPolygonOffset ||
         mode == M::kFloat24Rounding ||
         mode == M::kFloat24RoundingPolygonOffset;
}

bool MslShaderTranslator::DsvApplyingPolygonOffset() const {
  auto mode = modification().pixel.depth_stencil_mode;
  using M = Modification::DepthStencilMode;
  return mode == M::kPolygonOffset ||
         mode == M::kFloat24TruncatingPolygonOffset ||
         mode == M::kFloat24RoundingPolygonOffset;
}

void MslShaderTranslator::EmitAlphaToMaskSample(bool initialize,
                                                uint32_t sample_index,
                                                float threshold_base,
                                                const std::string& offset,
                                                float offset_scale,
                                                const std::string& coverage) {
  // (all-ones mask & bit) folded into one select of the bit.
  Line("{} {} (xe_oc0.w >= fma({}, {}, {})) ? {} : 0u;", coverage,
       initialize ? "=" : "|=", offset, F(-offset_scale), F(threshold_base),
       U(uint32_t(1) << sample_index));
}

void MslShaderTranslator::CompletePixelShader() {
  const Shader& shader = current_shader();
  Modification m = modification();
  const size_t flags_dword = offsetof(SystemConstants, flags) / 4;
  if (shader.writes_color_target(0) && !IsForceEarlyDepthStencil()) {
    // Alpha test.
    Line("uint xe_at_mask = extract_bits(xe_sys[{}], {}, 3);", flags_dword,
         uint32_t(DxbcShaderTranslator::kSysFlag_AlphaPassIfLess_Shift));
    Open(fmt::format("if (xe_at_mask != {}u)",
                     uint32_t(xenos::CompareFunction::kAlways)));
    std::string ref = SysF(offsetof(SystemConstants, alpha_test_reference));
    Open(fmt::format("if (xe_at_mask == {}u)",
                     uint32_t(xenos::CompareFunction::kNotEqual)));
    if (config_.use_fuzzy_alpha_epsilon) {
      Line("xe_at_mask = (abs(xe_oc0.w + (-{})) < {}) ? 0u : 0xFFFFFFFFu;", ref,
           F(1e-3f));
    } else {
      Line("xe_at_mask = (xe_oc0.w != {}) ? 0xFFFFFFFFu : 0u;", ref);
    }
    Close();
    Open("else");
    if (config_.use_fuzzy_alpha_epsilon) {
      Line("xe_at_mask &= ((xe_oc0.w + (-{})) < {}) ? 0xFFFFFFFFu : ~1u;",
           F(1e-3f), ref);
      Line("xe_at_mask &= (abs(xe_oc0.w + (-{})) < {}) ? 0xFFFFFFFFu : ~2u;",
           ref, F(1e-3f));
      Line("xe_at_mask &= ({} < (xe_oc0.w + {})) ? 0xFFFFFFFFu : ~4u;", ref,
           F(1e-3f));
    } else {
      Line("xe_at_mask &= (xe_oc0.w < {}) ? 0xFFFFFFFFu : ~1u;", ref);
      Line("xe_at_mask &= (xe_oc0.w == {}) ? 0xFFFFFFFFu : ~2u;", ref);
      Line("xe_at_mask &= ({} < xe_oc0.w) ? 0xFFFFFFFFu : ~4u;", ref);
    }
    Close();
    Line("if (xe_at_mask == 0u) {{ discard_fragment(); }}");
    Close();

    // Alpha to coverage (non-ROV).
    uses_sample_mask_out_ = true;
    Line("xe_out.mask = 0xFFFFFFFFu;");
    std::string a2m_const = SysU(offsetof(SystemConstants, alpha_to_mask));
    Open(fmt::format("if ({} != 0u)", a2m_const));
    uses_position_ = true;
    Line("uint2 xe_a2m_p = uint2(xe_in.pos.xy);");
    Line("uint xe_a2m_i = insert_bits(xe_a2m_p.y & 1u, xe_a2m_p.x, 1u, 1u) << 1;");
    Line("float xe_a2m_o = float(extract_bits({}, xe_a2m_i, 2));", a2m_const);
    Line("uint xe_a2m_cov = 0u;");
    size_t sc = offsetof(SystemConstants, sample_count_log2);
    Open(fmt::format("if ({} != 0u)", SysU(sc + 4)));
    Open(fmt::format("if ({} != 0u)", SysU(sc)));
    EmitAlphaToMaskSample(true, 0, 0.75f, "xe_a2m_o", 1.0f / 16.0f,
                          "xe_a2m_cov");
    EmitAlphaToMaskSample(false, 1, 0.25f, "xe_a2m_o", 1.0f / 16.0f,
                          "xe_a2m_cov");
    EmitAlphaToMaskSample(false, 2, 0.5f, "xe_a2m_o", 1.0f / 16.0f,
                          "xe_a2m_cov");
    EmitAlphaToMaskSample(false, 3, 1.0f, "xe_a2m_o", 1.0f / 16.0f,
                          "xe_a2m_cov");
    Close();
    Open("else");
    EmitAlphaToMaskSample(true, config_.msaa_2x_supported ? 1 : 0, 0.5f,
                          "xe_a2m_o", 1.0f / 8.0f, "xe_a2m_cov");
    EmitAlphaToMaskSample(false, config_.msaa_2x_supported ? 0 : 3, 1.0f,
                          "xe_a2m_o", 1.0f / 8.0f, "xe_a2m_cov");
    Close();
    Close();
    Open("else");
    EmitAlphaToMaskSample(true, 0, 1.0f, "xe_a2m_o", 1.0f / 4.0f,
                          "xe_a2m_cov");
    Close();
    Line("if (xe_a2m_cov == 0u) {{ discard_fragment(); }}");
    Line("xe_out.mask = xe_a2m_cov;");
    Close();
  }

  // Color outputs.
  uint32_t writes_color = shader.writes_color_targets();
  for (uint32_t i = 0; i < 4; ++i) {
    if (!(writes_color & (1u << i))) continue;
    std::string c = fmt::format("xe_oc{}", i);
    Line("{} = {} * {};", c, c,
         SysF(offsetof(SystemConstants, color_exp_bias) + sizeof(float) * i));
    if (config_.gamma_render_target_as_unorm8) {
      uses_helper_linear_to_pwl_ = true;
      Open(fmt::format(
          "if ((xe_sys[{}] & {}) != 0u)", flags_dword,
          U(uint32_t(DxbcShaderTranslator::kSysFlag_ConvertColor0ToGamma)
            << i)));
      Line("{}.xyz = xe_linear_to_pwl3(fast::saturate({}.xyz));", c, c);
      Close();
    }
    if (i == 0) {
      xenos::BlendFactor rgb = m.pixel.rt0_blend_rgb_factor_for_premult;
      xenos::BlendFactor alpha = m.pixel.rt0_blend_a_factor_for_premult;
      std::string bc = SysF(offsetof(SystemConstants, edram_blend_constant));
      std::string bc4 = fmt::format(
          "float4({}, {}, {}, {})", bc,
          SysF(offsetof(SystemConstants, edram_blend_constant) + 4),
          SysF(offsetof(SystemConstants, edram_blend_constant) + 8),
          SysF(offsetof(SystemConstants, edram_blend_constant) + 12));
      std::string bca =
          SysF(offsetof(SystemConstants, edram_blend_constant) + 12);
      if (rgb != xenos::BlendFactor::kOne) {
        switch (rgb) {
          case xenos::BlendFactor::kZero:
            Line("{}.xyz = float3(0.0f);", c);
            break;
          case xenos::BlendFactor::kSrcColor:
            Line("{}.xyz = {}.xyz * {}.xyz;", c, c, c);
            break;
          case xenos::BlendFactor::kOneMinusSrcColor:
            Line("{}.xyz = {}.xyz * (1.0f + (-{}.xyz));", c, c, c);
            break;
          case xenos::BlendFactor::kSrcAlpha:
            Line("{}.xyz = {}.xyz * {}.w;", c, c, c);
            break;
          case xenos::BlendFactor::kOneMinusSrcAlpha:
            Line("{}.xyz = {}.xyz * (1.0f + (-{}.w));", c, c, c);
            break;
          case xenos::BlendFactor::kConstantColor:
            Line("{}.xyz = {}.xyz * {}.xyz;", c, c, bc4);
            break;
          case xenos::BlendFactor::kOneMinusConstantColor:
            Line("{}.xyz = {}.xyz * (1.0f + (-{}.xyz));", c, c, bc4);
            break;
          case xenos::BlendFactor::kConstantAlpha:
            Line("{}.xyz = {}.xyz * {};", c, c, bca);
            break;
          case xenos::BlendFactor::kOneMinusConstantAlpha:
            Line("{}.xyz = {}.xyz * (1.0f + (-{}));", c, c, bca);
            break;
          default:
            break;
        }
      }
      if (alpha != xenos::BlendFactor::kOne) {
        switch (alpha) {
          case xenos::BlendFactor::kZero:
            Line("{}.w = 0.0f;", c);
            break;
          case xenos::BlendFactor::kSrcColor:
          case xenos::BlendFactor::kSrcAlpha:
            Line("{}.w = {}.w * {}.w;", c, c, c);
            break;
          case xenos::BlendFactor::kOneMinusSrcColor:
          case xenos::BlendFactor::kOneMinusSrcAlpha:
            Line("{}.w = {}.w * (1.0f + (-{}.w));", c, c, c);
            break;
          case xenos::BlendFactor::kConstantColor:
          case xenos::BlendFactor::kConstantAlpha:
            Line("{}.w = {}.w * {};", c, c, bca);
            break;
          case xenos::BlendFactor::kOneMinusConstantColor:
          case xenos::BlendFactor::kOneMinusConstantAlpha:
            Line("{}.w = {}.w * (1.0f + (-{}));", c, c, bca);
            break;
          default:
            break;
        }
      }
    }
    Line("xe_out.c{} = {};", i, c);
  }

  if (DsvWritingFloat24()) {
    // CompletePixelShader_DSV_DepthTo24Bit (non-ROV), operation for operation.
    using M = Modification::DepthStencilMode;
    const bool truncating =
        modification().pixel.depth_stencil_mode == M::kFloat24Truncating;
    writes_depth_out_ = true;
    // SV_DepthLessEqual for truncation without a shader depth write.
    depth_out_less_equal_ = truncating && !shader.writes_depth();
    if (shader.writes_depth()) {
      // Already saturated by the oDepth store.
      Line("float xe_d24 = xe_odepth;");
    } else {
      // Host 0...0.5 back to guest 0...1, saturated (mul_sat).
      Line("float xe_d24 = fast::saturate(xe_in.pos.z * 2.0f);");
    }
    if (truncating) {
      // Drop the low mantissa bits (3 for normal 20e4, up to 23 for the
      // smallest denormal); below 2^-34, zero.
      Line("uint xe_d24b = as_type<uint>(xe_d24);");
      Open("if (xe_d24b >= 0x2E800000u)");
      Line("int xe_d24s = max(116 - int(extract_bits(xe_d24b, 23u, 8u)), 3);");
      Line("xe_d24b = insert_bits(xe_d24b, 0u, 0u, uint(xe_d24s) & 31u);");
      Line("xe_out.depth = as_type<float>(xe_d24b) * 0.5f;");
      Close();
      Open("else");
      Line("xe_out.depth = 0.0f;");
      Close();
    } else {
      // PreClampedDepthTo20e4 (round to nearest even, no remap), then
      // Depth20e4To32 (remap to 0...0.5).
      Line("uint xe_f32 = as_type<uint>(xe_d24);");
      Line("uint xe_f24;");
      Open("if (xe_f32 < 0x38800000u)");
      Line("uint xe_sh = min(uint(113 - int(xe_f32 >> 23u)), 24u);");
      Line("xe_f24 = ((xe_f32 & 0x7FFFFFu) | 0x800000u) >> xe_sh;");
      Close();
      Open("else");
      Line("xe_f24 = xe_f32 + 0xC8000000u;");
      Close();
      Line("xe_f24 = xe_f24 + 3u + extract_bits(xe_f24, 3u, 1u);");
      Line("xe_f24 = extract_bits(xe_f24, 3u, 24u);");
      Line("int xe_e24 = int(extract_bits(xe_f24, 20u, 4u));");
      Line("uint xe_m24 = extract_bits(xe_f24, 0u, 20u);");
      Open("if (xe_e24 == 0)");
      Open("if (xe_m24 != 0u)");
      Line("xe_e24 = int(clz(xe_m24)) + (20 - 31);");
      Line("xe_m24 = xe_m24 << (uint(xe_e24) & 31u);");
      Line("xe_e24 = 1 - xe_e24;");
      Close();
      Open("else");
      Line("xe_e24 = -111;");
      Close();
      Close();
      Line("uint xe_d24r = uint(xe_e24) * 0x800000u + (111u << 23u);");
      Line("xe_out.depth = as_type<float>(insert_bits(xe_d24r, xe_m24, 3u, 20u));");
    }
  } else if (shader.writes_depth()) {
    // Not converting to float24.
    writes_depth_out_ = true;
    Open(fmt::format("if ((xe_sys[{}] & {}) != 0u)", flags_dword,
                     U(DxbcShaderTranslator::kSysFlag_DepthFloat24)));
    Line("xe_odepth = xe_odepth * 0.5f;");
    Close();
    Line("xe_out.depth = xe_odepth;");
  }
}

std::vector<uint8_t> MslShaderTranslator::CompleteTranslation() {
  // Close the guest program.
  CloseExecConditionals();
  if (jump_flags_mode_) {
    CloseFlagGuard();
  }
  while (!jump_skip_targets_.empty()) {
    Close();
    jump_skip_targets_.pop_back();
  }
  if (!loops_.empty()) {
    Fail("unterminated loop");
  }
  --indent_;
  --open_blocks_;
  Line("}} while (false);");
  if (open_blocks_) {
    Fail("internal: unclosed blocks");
  }
  if (is_vertex_shader()) {
    if (uint8_t eM =
            current_shader().memexport_eM_potentially_written_before_end()) {
      ExportToMemory(eM);
    }
    CompleteVertexShader();
  } else {
    if (uint8_t eM =
            current_shader().memexport_eM_potentially_written_before_end()) {
      ExportToMemory(eM);
    }
    CompletePixelShader();
  }
  if (failed()) {
    return {};
  }

  const Shader& shader = current_shader();
  Modification m = modification();
  const bool is_domain_vs =
      is_vertex_shader() &&
      IsNativeDomainType(m.vertex.host_vertex_shader_type);
  if (is_domain_vs) {
    uses_helper_bswap_ = true;
  }
  std::string s;
  s += "// Fable II native Xenos->MSL translation (metal_msl_translator.cc)\n";
  s += "#pragma METAL fp math_mode(safe)\n";
  s += "#pragma METAL fp contract(off)\n";
  s += "#include <metal_stdlib>\nusing namespace metal;\n";
  if (uses_helper_frc_) {
    // DXBC frc as the converter's code computes it: x - floor(x) (NaN for
    // +-Infinity). MSL fract() compiled from source returns 0 there.
    s += "template <typename T> static inline T xe_frc(T x) { return x - "
         "fast::floor(x); }\n";
  }
  if (uses_helper_weights_frc_) {
    // getWeights lerp factors: non-finite coordinates give 0 (a saturated
    // fixed-point coordinate has no fraction); finite ones are unchanged.
    // Bit tests, not isnan, so fast math cannot drop the guard.
    s += "static inline float4 xe_weights_frc(float4 x) { "
         "x = select(x, float4(0.0f), (as_type<uint4>(x) & 0x7FFFFFFFu) >= 0x7F800000u); "
         "return x - floor(x); }\n";
  }
  if (uses_helper_mul_ || (uses_helper_dp_ & 0b010101u)) {
    // Xenos Shader Model 3 multiplication: +-0 or denormal * anything = +0.
    s += "template <typename T> static inline T xe_mul(T a, T b) { "
         "return select(a * b, T(0.0f), fast::min(abs(a), abs(b)) == 0.0f); }\n";
  }
  static const char* const kDpHelpers[] = {
      "static inline float xe_dp4(float4 a, float4 b) { float4 p = xe_mul(a, b); return ((p.x + p.y) + p.z) + p.w; }\n",
      "static inline float xe_dp4_sq(float4 a) { float4 p = a * a; return ((p.x + p.y) + p.z) + p.w; }\n",
      "static inline float xe_dp3(float3 a, float3 b) { float3 p = xe_mul(a, b); return (p.x + p.y) + p.z; }\n",
      "static inline float xe_dp3_sq(float3 a) { float3 p = a * a; return (p.x + p.y) + p.z; }\n",
      "static inline float xe_dp2add(float2 a, float2 b, float c) { float2 p = xe_mul(a, b); return (p.x + p.y) + c; }\n",
      "static inline float xe_dp2add_sq(float2 a, float c) { float2 p = a * a; return (p.x + p.y) + c; }\n",
  };
  for (uint32_t i = 0; i < 6; ++i) {
    if (uses_helper_dp_ & (1u << i)) {
      s += kDpHelpers[i];
    }
  }
  if (uses_helper_bswap_) {
    s += "template <typename T> static inline T xe_bswap(T v, uint e) { "
         "if (e == 1u || e == 2u) { v = ((v & 0x00FF00FFu) * 256u) + ((v >> 8u) & 0x00FF00FFu); } "
         "if (e == 2u || e == 3u) { v = (v >> 16u) | (v << 16u); } return v; }\n";
  }
  if (uses_helper_pwl_to_linear_) {
    s += fmt::format(
        "static inline float4 xe_pwl_to_linear4(float4 v) {{\n"
        "  bool4 hi = v >= {0};\n"
        "  bool4 gt = v >= select(float4({1}), float4({2}), hi);\n"
        "  float4 s = select(select(float4({3}), float4({4}), gt), select(float4({5}), float4({6}), gt), hi);\n"
        "  float4 o = select(select(float4(0.0f), float4({7}), gt), select(float4({8}), float4({9}), gt), hi);\n"
        "  v = fast::saturate(v) * {10};\n"
        "  v = fma(v, s, o);\n"
        "  v = v + fast::trunc(v * s);\n"
        "  return v * {11};\n"
        "}}\n",
        F(96.0f / 255.0f), F(64.0f / 255.0f), F(192.0f / 255.0f),
        F(1.0f / 1024.0f), F(2.0f / 1024.0f), F(4.0f / 1024.0f),
        F(8.0f / 1024.0f), F(-64.0f), F(-256.0f), F(-1024.0f),
        F(255.0f * 1024.0f), F(1.0f / 1023.0f));
  }
  if (uses_helper_tex_post_) {
    s += "static inline float4 xe_tex_post(float4 v, uint4 sg, uint f1, uint f3) {\n"
         "  if (any(sg >= 2u)) {\n"
         "    v = select(v, fma(v, 2.0f, -1.0f), sg == 2u);\n"
         "    if (any(sg == 3u)) { v = select(v, xe_pwl_to_linear4(v), sg == 3u); }\n"
         "  }\n"
         "  uint fmt = f1 & 63u;\n"
         "  if ((f3 & 1u) != 0u) {\n"
         "    uint m = fmt & 31u;\n"
         "    float sc = (fmt < 32u) ? (((0x07000000u >> m) & 1u) ? 65535.0f : (((0x4744u >> m) & 1u) ? 255.0f : 1.0f)) : 1.0f;\n"
         "    v = select(v, v * sc, sg == 0u);\n"
         "  } else if ((((fmt < 32u) ? 0x0723E7FCu : 0x5DC60000u) >> (fmt & 31u)) & 1u) {\n"
         "    float4 q = rint(v * 65536.0f) * (1.0f / 65536.0f);\n"
         "    v = select(v, q, sg == 0u);\n"
         "  }\n"
         "  float ea = as_type<float>((uint(extract_bits(as_type<int>(f3), 13, 6)) << 23u) + 0x3F800000u);\n"
         "  return v * ea;\n"
         "}\n";
  }
  if (uses_helper_linear_to_pwl_) {
    s += fmt::format(
        "static inline float3 xe_linear_to_pwl3(float3 v) {{\n"
        "  bool3 hi = v >= {0};\n"
        "  bool3 gt = v >= select(float3({1}), float3({2}), hi);\n"
        "  float3 s = select(select(float3({3}), float3({4}), gt), select(float3({5}), float3({6}), gt), hi);\n"
        "  float3 o = select(select(float3(0.0f), float3({7}), gt), select(float3({8}), float3({9}), gt), hi);\n"
        "  return fma(fast::trunc(v * s), {10}, o);\n"
        "}}\n",
        F(128.0f / 1023.0f), F(64.0f / 1023.0f), F(512.0f / 1023.0f),
        F(1023.0f), F(1023.0f / 2.0f), F(1023.0f / 4.0f), F(1023.0f / 8.0f),
        F(32.0f / 255.0f), F(64.0f / 255.0f), F(128.0f / 255.0f),
        F(1.0f / 255.0f));
  }
  // The argument buffer declaration, filled in by finish() with only what the code uses.
  const size_t top_at = s.size();
  // The constant-buffer aliases at the top of the entry function (alias_at),
  // likewise only those the code reads.
  size_t alias_at = std::string::npos;
  auto finish = [&](const char* stage) {
    const std::string code = s.substr(alias_at);
    std::string aliases;
    auto alias = [&](const char* type, const char* name, const std::string& member) {
      if (UsesIdent(code, name)) {
        aliases += fmt::format("  constant {}* {} = xe_tl.{};\n", type, name, member);
      }
    };
    alias("uint", "xe_sys", "sys");
    alias("uint", "xe_bool_loop", "bool_loop");
    alias("float4", "xe_float", std::string(stage) + "_float");
    alias("uint", "xe_fetch", std::string(stage) + "_fetch");
    alias("uint", "xe_desc", std::string(stage) + "_desc");
    s.insert(alias_at, aliases);
    s.insert(top_at, TopDeclaration(s.substr(top_at)));
    return std::vector<uint8_t>(s.begin(), s.end());
  };
  if (uses_helper_shared_load_) {
    // Bounds-checked dword load from the shared memory (out of range reads 0,
    // like the converter's code).
    s += "static inline uint xe_shared_load(constant XeBuf* b, uint byte_address) "
         "{ uint i = byte_address >> 2u; return (i < (uint(b[0].size) >> 2u)) ? "
         "b[0].va[i] : 0u; }\n";
    s += "static inline uint xe_vload(constant XeBuf* b, uint addr, uint end) "
         "{ return (addr < end) ? xe_shared_load(b, addr) : 0u; }\n";
  }
  if (uses_helper_f32_to_f16_) {
    // DXBC f32tof16 as the converter's code computes it: round toward zero
    // (MSL's half() conversion rounds to nearest even).
    s += "static inline uint4 xe_f32_to_f16(float4 x) { uint4 f = as_type<uint4>(x); "
         "uint4 sg = (f >> 16u) & 0x8000u; uint4 a = f & 0x7FFFFFFFu; uint4 e = a >> 23u; "
         "uint4 m = (a & 0x7FFFFFu) | 0x800000u; "
         "uint4 nrm = ((e - 112u) << 10u) | ((a >> 13u) & 0x3FFu); "
         "uint4 den = m >> min(126u - e, 31u); "
         "uint4 r = select(select(nrm, den, e < 113u), 0u, e < 103u); "
         "r = select(r, uint4(0x7BFFu), e >= 143u && a < 0x7F800000u); "
         "r = select(r, uint4(0x7C00u), a == 0x7F800000u); "
         "r = select(r, 0x7C00u | 0x200u | ((a >> 13u) & 0x3FFu), a > 0x7F800000u); "
         "return sg | r; }\n";
  }
  if (uses_helper_shared_memexport_) {
    // Memory export (bounds-checked like the loads; out of range is dropped).
    s += "static inline void xe_shared_store(constant XeBuf* b, uint byte_address, "
         "uint v) { uint i = byte_address >> 2u; if (i < (uint(b[0].size) >> 2u)) "
         "b[0].va[i] = v; }\n";
    s += "static inline void xe_shared_and(constant XeBuf* b, uint byte_address, uint "
         "v) { uint i = byte_address >> 2u; if (i < (uint(b[0].size) >> 2u)) "
         "atomic_fetch_and_explicit((device atomic_uint*)(b[0].va + i), v, "
         "memory_order_relaxed); }\n";
    s += "static inline void xe_shared_or(constant XeBuf* b, uint byte_address, uint "
         "v) { uint i = byte_address >> 2u; if (i < (uint(b[0].size) >> 2u)) "
         "atomic_fetch_or_explicit((device atomic_uint*)(b[0].va + i), v, "
         "memory_order_relaxed); }\n";
  }
#if defined(TARGET_OS_SIMULATOR) && TARGET_OS_SIMULATOR
  // iOS Simulator does not support nested argument buffer pointers; bind the 6 descriptor tables directly.
  constexpr const char* kSimHeapEntryParams =
      ", constant XeTex2DA* xe_t2d [[buffer(0)]], constant XeSmp* xe_smp [[buffer(1)]], "
      "constant XeTex3D* xe_t3d [[buffer(10)]], constant XeTexCube* xe_tcube [[buffer(11)]], "
      "constant XeBuf* xe_srv0 [[buffer(12)]], constant XeBuf* xe_uav0 [[buffer(13)]]";
  constexpr const char* kSimHeapHelperParams =
      ", constant XeTex2DA* xe_t2d, constant XeSmp* xe_smp, "
      "constant XeTex3D* xe_t3d, constant XeTexCube* xe_tcube, "
      "constant XeBuf* xe_srv0, constant XeBuf* xe_uav0";
  constexpr const char* kSimHeapHelperArgs =
      ", xe_t2d, xe_smp, xe_t3d, xe_tcube, xe_srv0, xe_uav0";
#else
  constexpr const char* kSimHeapEntryParams = "";
  constexpr const char* kSimHeapHelperParams = "";
  constexpr const char* kSimHeapHelperArgs = "";
#endif
  if (is_vertex_shader()) {
    uint32_t count = rex::bit_count(m.vertex.interpolator_mask);
    s += "struct XeVOut {\n";
    for (uint32_t i = 0; i < count; ++i) {
      s += fmt::format("  float4 o{} [[user(texcoord{})]];\n", i, i);
    }
    s += "  float4 pos [[position, invariant]];\n";
    if ((config_.expand_points || config_.expand_rects) &&
        config_.point_coordinates) {
      s += "  float2 point_coord [[user(xespritetexcoord0)]];\n";
    }
    uint32_t clips = m.vertex.user_clip_plane_count;
    if (clips) {
      s += fmt::format("  float clip [[clip_distance]] [{}];\n", clips);
    }
    s += "};\n";
    const bool domain =
        IsNativeDomainType(m.vertex.host_vertex_shader_type);
    // Triangles: barycentric xe_bary (float3) instead of xe_uv (float2).
    const bool domain_tri =
        m.vertex.host_vertex_shader_type ==
        Shader::HostVertexShaderType::kTriangleDomainPatchIndexed;
    const char* domain_patch = domain_tri ? "triangle" : "quad";
    const char* domain_vec = domain_tri ? "float3" : "float2";
    const char* domain_var = domain_tri ? "xe_bary" : "xe_uv";
    if (domain) {
      // Post-tessellation vertex function (REX_METAL_NATIVE_TESS). The patch
      // index is the adaptive hull shader's control-point phase:
      // (primitive + vertex_index_offset) & 0xFFFFFF, clamped to the index
      // min/max, as a float.
      // XeTessDraw at buffer(3): continuous/discrete draws (indexed = 1)
      // take the patch index from the guest index buffer (or the patch when
      // auto-indexed) through tessellation_indexed_vs: endian swap, offset,
      // clamp. Adaptive draws (indexed = 0) use the primitive, as
      // adaptive_quad_hs's control-point phase does.
      s += "struct XeTessDraw { device const uchar* index; uint format; uint "
           "indexed; };\n";
      if (config_.domain_cpu_pattern) {
        // Vertex id = (patch << 20) | domain point in the uv arena at
        // buffer(4); the patch adds to the instance (runs of patches drawn
        // instanced use patch 0 and the instance).
        s += fmt::format(
             "vertex XeVOut xe_native_ds_cpu(uint xe_vid [[vertex_id]], uint "
             "xe_inst [[instance_id]], constant XeTop& xe_tl [[buffer(2)]], "
             "constant XeTessDraw& xe_td [[buffer(3)]], device const float2* "
             "xe_tv [[buffer(4)]]{}) {{\n",
             kSimHeapEntryParams);
        s += "  float2 xe_uv = xe_tv[xe_vid & 0xFFFFFu];\n";
        s += "  uint xe_patch_id = xe_inst + (xe_vid >> 20u);\n";
      } else {
        const char* hw = config_.snap_domain_uv ? "_hw" : "";
        s += fmt::format(
            "[[patch({})]] vertex XeVOut xe_native_ds(uint xe_patch_id "
            "[[patch_id]], {} {}{} [[position_in_patch]], constant XeTop& "
            "xe_tl [[buffer(2)]], constant XeTessDraw& xe_td [[buffer(3)]]{}) "
            "{{\n",
            domain_patch, domain_vec, domain_var, hw, kSimHeapEntryParams);
        if (config_.snap_domain_uv) {
          s += fmt::format(
              "  {0} {1} = rint({1}_hw * 65536.0f) * 0.0000152587890625f;\n",
              domain_vec, domain_var);
        }
      }
      s += "  uint xe_pi = xe_patch_id;\n";
      s += "  if (xe_td.format == 1u) { xe_pi = uint(((device const "
           "ushort*)xe_td.index)[xe_patch_id]); }\n";
      s += "  else if (xe_td.format == 2u) { xe_pi = ((device const "
           "uint*)xe_td.index)[xe_patch_id]; }\n";
      {
        std::string endian = fmt::format(
            "xe_tl.sys[{}]", offsetof(SystemConstants, vertex_index_endian) / 4);
        s += fmt::format(
            "  if (xe_td.indexed != 0u) {{ xe_pi = xe_bswap(xe_pi, {}); }}\n",
            endian);
      }
      s += fmt::format(
          "  xe_pi = (xe_pi + xe_tl.sys[{}]) & 0x00FFFFFFu;\n",
          offsetof(SystemConstants, vertex_index_offset) / 4);
      s += fmt::format(
          "  xe_pi = min(max(xe_pi, xe_tl.sys[{}]), xe_tl.sys[{}]);\n",
          offsetof(SystemConstants, vertex_index_min) / 4,
          offsetof(SystemConstants, vertex_index_max) / 4);
      s += "  float xe_patch_index = float(xe_pi);\n";
    } else if (config_.expand_points) {
      s += "struct XePointDraw { device const uchar* index; uint format; uint "
           "pad; };\n";
      s += fmt::format(
           "vertex XeVOut xe_native_vs_points(uint xe_corner [[vertex_id]], "
           "uint xe_point [[instance_id]], constant XeTop& xe_tl [[buffer(2)]], "
           "constant XePointDraw& xe_pd [[buffer(3)]]{}) {{\n",
           kSimHeapEntryParams);
      // The guest vertex index: the point, or the index buffer's entry for it
      // (the prologue swaps and offsets it as for any draw).
      s += "  uint xe_vertex_id = xe_point;\n  uint xe_base_vertex = 0u;\n";
      s += "  if (xe_pd.format == 1u) { xe_vertex_id = uint(((device const "
           "ushort*)xe_pd.index)[xe_point]); }\n";
      s += "  else if (xe_pd.format == 2u) { xe_vertex_id = ((device const "
           "uint*)xe_pd.index)[xe_point]; }\n";
    } else if (config_.expand_rects) {
      s += fmt::format(
           "static XeVOut xe_vs_body(uint xe_vertex_id, uint xe_base_vertex, "
           "constant XeTop& xe_tl{}) {{\n",
           kSimHeapHelperParams);
    } else if (config_.points_mesh) {
      s += fmt::format(
           "static XeVOut xe_vs_body(uint xe_vertex_id, uint xe_base_vertex, "
           "constant XeTop& xe_tl, thread float2& xe_pm_rad, thread bool& "
           "xe_pm_kill{}) {{\n",
           kSimHeapHelperParams);
    } else {
      s += fmt::format(
           "vertex XeVOut xe_native_vs(uint xe_vertex_id [[vertex_id]], uint "
           "xe_base_vertex [[base_vertex]], constant XeTop& xe_tl [[buffer(2)]]{}) {{\n",
           kSimHeapEntryParams);
    }
    alias_at = s.size();
    for (uint32_t t : declared_flag_targets_) {
      s += fmt::format("  bool xe_j{} = false;\n", t);
    }
    if (uses_local_smem_) {
#if defined(TARGET_OS_SIMULATOR) && TARGET_OS_SIMULATOR
      s += fmt::format(
          "  constant XeBuf* xe_smem = ((xe_sys[{}] & {}) == 0u) ? xe_srv0 : xe_uav0;\n",
          offsetof(SystemConstants, flags) / 4,
          U(DxbcShaderTranslator::kSysFlag_SharedMemoryIsUAV));
#else
      s += fmt::format(
          "  constant XeBuf* xe_smem = ((xe_sys[{}] & {}) == 0u) ? xe_tl.srv0 : xe_tl.uav0;\n",
          offsetof(SystemConstants, flags) / 4,
          U(DxbcShaderTranslator::kSysFlag_SharedMemoryIsUAV));
#endif
    }
    if (uses_local_vfetch_) {
      s += "  int xe_vfetch_address = 0;\n";
    }
    if (vertex_pse_written_ ||
        (shader.writes_point_size_edge_flag_kill_vertex() & 0b100) ||
        ((config_.points_mesh || config_.expand_points) &&
         m.vertex.output_point_size)) {
      s += "  float4 xe_pse = float4(-1.0f, 0.0f, 0.0f, 0.0f);\n";
    }
    if (uses_local_ps_) s += "  float ps = 0.0f;\n";
    if (uses_local_p0_) s += "  bool p0 = false;\n";
    if (uses_local_a0_) s += "  int a0 = 0;\n";
    if (uses_local_aL_) s += "  int xe_aL = 0;\n";
    if (uses_local_grad_h_lod_) s += "  float4 xe_grad_h_lod = float4(0.0f);\n";
    if (uses_local_grad_v_) s += "  float4 xe_grad_v = float4(0.0f);\n";
    s += "  XeVOut xe_out;\n";
    s += hoisted_;
    s += body_;
    s += "  return xe_out;\n}\n";
    if (config_.points_mesh && !domain) {
      // A mesh function alone (no object stage): 64 points per threadgroup,
      // each thread runs the guest VS once for its point and emits the
      // sprite's corners TL, TR, BL, BR (the geometry shader's strip) as
      // triangles (0, 1, 2), (2, 1, 3).
      s += "struct XePointDraw { device const uchar* index; uint format; uint "
           "count; };\n";
      s += "struct XePmVert {\n";
      for (uint32_t i = 0; i < count; ++i) {
        s += fmt::format("  float4 o{} [[user(texcoord{})]];\n", i, i);
      }
      s += "  float4 pos [[position, invariant]];\n";
      if (config_.point_coordinates) {
        s += "  float2 point_coord [[user(xespritetexcoord0)]];\n";
      }
      s += "};\n";
      s += "using XePmMesh = metal::mesh<XePmVert, void, 256, 128, "
           "metal::topology::triangle>;\n";
      s += fmt::format(
           "[[mesh]] void xe_native_ms_points(XePmMesh xe_m, uint xe_t "
           "[[thread_index_in_threadgroup]], uint xe_g "
           "[[threadgroup_position_in_grid]], constant XeTop& xe_tl "
           "[[buffer(2)]], constant XePointDraw& xe_pd [[buffer(3)]]{}) {{\n",
           kSimHeapEntryParams);
      s += "  if (xe_t == 0u) { xe_m.set_primitive_count(128u); }\n";
      s += "  uint xe_point = xe_g * 64u + xe_t;\n";
      s += "  XeVOut xe_v;\n  float2 xe_rad = float2(0.0f);\n  bool xe_kill = "
           "true;\n";
      s += "  if (xe_point < xe_pd.count) {\n";
      s += "    uint xe_id = xe_point;\n";
      s += "    if (xe_pd.format == 1u) { xe_id = uint(((device const "
           "ushort*)xe_pd.index)[xe_point]); }\n";
      s += "    else if (xe_pd.format == 2u) { xe_id = ((device const "
           "uint*)xe_pd.index)[xe_point]; }\n";
      s += fmt::format("    xe_v = xe_vs_body(xe_id, 0u, xe_tl, xe_rad, xe_kill{});\n  }}\n",
                       kSimHeapHelperArgs);
      s += "  for (uint c = 0u; c < 4u; ++c) {\n";
      s += "    XePmVert xe_o;\n";
      for (uint32_t i = 0; i < count; ++i) {
        s += fmt::format("    xe_o.o{} = xe_v.o{};\n", i, i);
      }
      s += "    float4 xe_pp = xe_v.pos;\n";
      s += "    xe_o.pos = xe_pp;\n";
      s += "    xe_o.pos.x = xe_pp.x + (((c & 1u) != 0u) ? xe_rad.x : -xe_rad.x);\n";
      s += "    xe_o.pos.y = xe_pp.y + (((c >> 1u) != 0u) ? -xe_rad.y : "
           "xe_rad.y);\n";
      if (config_.point_coordinates) {
        s += "    xe_o.point_coord = float2(float(c & 1u), float(c >> 1u));\n";
      }
      s += "    if (xe_kill) { xe_o.pos = float4(0.0f); }\n";
      s += "    xe_m.set_vertex(xe_t * 4u + c, xe_o);\n  }\n";
      s += "  uint b = xe_t * 4u, i0 = xe_t * 6u;\n";
      s += "  xe_m.set_index(i0 + 0u, b + 0u); xe_m.set_index(i0 + 1u, b + 1u); "
           "xe_m.set_index(i0 + 2u, b + 2u);\n";
      s += "  xe_m.set_index(i0 + 3u, b + 2u); xe_m.set_index(i0 + 4u, b + 1u); "
           "xe_m.set_index(i0 + 5u, b + 3u);\n}\n";
    }
    if (config_.expand_rects && !domain) {
      // dxbc_geometry_shader.cc, kRectangleList, in the same operation order.
      s += "struct XePointDraw { device const uchar* index; uint format; uint "
           "pad; };\n";
      s += fmt::format(
           "vertex XeVOut xe_native_vs_rects(uint xe_corner [[vertex_id]], uint "
           "xe_rect [[instance_id]], constant XeTop& xe_tl [[buffer(2)]], "
           "constant XePointDraw& xe_pd [[buffer(3)]]{}) {{\n",
           kSimHeapEntryParams);
      s += "  XeVOut xe_v[3];\n";
      s += "  for (uint k = 0u; k < 3u; ++k) {\n";
      s += "    uint xe_i = xe_rect * 3u + k;\n    uint xe_id = xe_i;\n";
      s += "    if (xe_pd.format == 1u) { xe_id = uint(((device const "
           "ushort*)xe_pd.index)[xe_i]); }\n";
      s += "    else if (xe_pd.format == 2u) { xe_id = ((device const "
           "uint*)xe_pd.index)[xe_i]; }\n";
      s += fmt::format("    xe_v[k] = xe_vs_body(xe_id, 0u, xe_tl{});\n  }}\n",
                       kSimHeapHelperArgs);
      s += "  bool xe_kill = any(xe_v[0].pos != xe_v[0].pos) || any(xe_v[1].pos "
           "!= xe_v[1].pos) || any(xe_v[2].pos != xe_v[2].pos);\n";
      // Squared edge lengths (dp2) of 12, 20, 01.
      s += "  float2 xe_e12 = xe_v[2].pos.xy + (-xe_v[1].pos.xy);\n";
      s += "  float xe_l12 = xe_e12.x * xe_e12.x + xe_e12.y * xe_e12.y;\n";
      s += "  float2 xe_e20 = xe_v[0].pos.xy + (-xe_v[2].pos.xy);\n";
      s += "  float xe_l20 = xe_e20.x * xe_e20.x + xe_e20.y * xe_e20.y;\n";
      s += "  float2 xe_e01 = xe_v[1].pos.xy + (-xe_v[0].pos.xy);\n";
      s += "  float xe_l01 = xe_e01.x * xe_e01.x + xe_e01.y * xe_e01.y;\n";
      s += "  uint3 xe_o;\n";
      s += "  if ((xe_l20 < xe_l12) && (xe_l01 < xe_l12)) { xe_o = uint3(0u, 1u, "
           "2u); }\n";
      s += "  else { xe_o = (xe_l01 < xe_l20) ? uint3(1u, 2u, 0u) : uint3(2u, 0u, "
           "1u); }\n";
      s += "  XeVOut xe_r;\n";
      s += "  if (xe_corner < 3u) { xe_r = xe_v[xe_o[xe_corner]]; }\n";
      s += "  else {\n";
      s += "    XeVOut xa = xe_v[xe_o.x], xb = xe_v[xe_o.y], xc = xe_v[xe_o.z];\n";
      for (uint32_t i = 0; i < count; ++i) {
        s += fmt::format("    xe_r.o{} = (-xa.o{} + xb.o{}) + xc.o{};\n", i, i,
                         i, i);
      }
      s += "    xe_r.pos = (-xa.pos + xb.pos) + xc.pos;\n";
      for (uint32_t i = 0; i < clips; ++i) {
        s += fmt::format(
            "    xe_r.clip[{}] = (-xa.clip[{}] + xb.clip[{}]) + xc.clip[{}];\n",
            i, i, i, i);
      }
      s += "  }\n";
      if (config_.point_coordinates) {
        s += "  xe_r.point_coord = float2(0.0f);\n";
      }
      s += "  if (xe_kill) { xe_r.pos = float4(0.0f); }\n";
      s += "  return xe_r;\n}\n";
    }
    return finish("vs");
  }
  // Inputs: packed interpolators (TEXCOORDn), position, front face.
  s += "struct XeIn {\n";
  uint32_t interpolator_mask = m.pixel.interpolator_mask;
  uint32_t packed = 0;
  for (uint32_t i = 0; i < xenos::kMaxInterpolators; ++i) {
    if (!(interpolator_mask & (1u << i))) continue;
    bool centroid = (m.pixel.interpolators_centroid >> i) & 1;
    s += fmt::format("  float4 v{} [[user(texcoord{}){}]];\n", packed, packed,
                     centroid ? ", centroid_perspective" : "");
    ++packed;
  }
  if (uses_point_coord_) {
    s += "  float2 point_coord [[user(xespritetexcoord0)]];\n";
  }
  if (uses_position_) {
    s += "  float4 pos [[position]];\n";
  }
  s += "};\n";
  s += "struct XeOut {\n";
  bool any_out = false;
  for (uint32_t i = 0; i < 4; ++i) {
    if (shader.writes_color_target(i)) {
      s += fmt::format("  float4 c{} [[color({})]];\n", i, i);
      any_out = true;
    }
  }
  if (writes_depth_out_) {
    s += depth_out_less_equal_ ? "  float depth [[depth(less)]];\n"
                               : "  float depth [[depth(any)]];\n";
    any_out = true;
  }
  if (uses_sample_mask_out_) {
    s += "  uint mask [[sample_mask]];\n";
    any_out = true;
  }
  s += "};\n";
  if (IsForceEarlyDepthStencil()) {
    s += "[[early_fragment_tests]] ";
  }
  s += fmt::format("fragment {} xe_native_ps(XeIn xe_in [[stage_in]]",
                   any_out ? "XeOut" : "void");
  if (uses_front_face_) {
    s += ", bool xe_front_face [[front_facing]]";
  }
  s += fmt::format(", constant XeTop& xe_tl [[buffer(2)]]{}) {{\n",
                   kSimHeapEntryParams);
  alias_at = s.size();
  for (uint32_t t : declared_flag_targets_) {
    s += fmt::format("  bool xe_j{} = false;\n", t);
  }
  if (uses_local_ps_) s += "  float ps = 0.0f;\n";
  if (uses_local_p0_) s += "  bool p0 = false;\n";
  if (uses_local_a0_) s += "  int a0 = 0;\n";
  if (uses_local_aL_) s += "  int xe_aL = 0;\n";
  if (uses_local_grad_h_lod_) s += "  float4 xe_grad_h_lod = float4(0.0f);\n";
  if (uses_local_grad_v_) s += "  float4 xe_grad_v = float4(0.0f);\n";
  if (any_out) {
    s += "  XeOut xe_out;\n";
  }
  // front_face is referenced as xe_in.front_face in the body.
  std::string body = body_;
  for (size_t pos = 0;
       (pos = body.find("xe_in.front_face", pos)) != std::string::npos;) {
    body.replace(pos, 16, "xe_front_face");
  }
  s += hoisted_;
  s += body;
  if (any_out) {
    s += "  return xe_out;\n";
  }
  s += "}\n";
  (void)shader;
  return finish("ps");
}

}  // namespace metal
}  // namespace gpu
}  // namespace rex
