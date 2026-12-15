// SPDX-License-Identifier: 0BSD
// The native MSL emitter as it was before the kVersion 3 rewrite (metal_msl_translator.h), kept
// verbatim so translations still match title prebuilds (prebuild_ios.py) made before then: their
// functions are named by the XXH3 of this emitter's source. Never edit; delete once no shipped
// .m360 carries a prebuild without "msl_wave" in its manifest.

#ifndef REX_GRAPHICS_METAL_METAL_MSL_TRANSLATOR_V2_H_
#define REX_GRAPHICS_METAL_METAL_MSL_TRANSLATOR_V2_H_

#include "rex/graphics/metal/metal_msl_translator.h"

namespace rex {
namespace gpu::v10 {
namespace metal {

class MslShaderTranslatorV2 : public ShaderTranslator {
 public:
  explicit MslShaderTranslatorV2(const MslTranslatorConfig& config);
  ~MslShaderTranslatorV2() override;

  // `shader` must be analyzed and must already have a successful DXBC
  // translation (the texture and sampler binding lists, and thus the
  // descriptor-index buffer layout, come from it). Pixel shaders only for now.
  MslTranslationResult Translate(DxbcShader& shader, uint64_t modification);
  // Same, with the given constant-buffer bits replaced by literals (the
  // Metal compiler then folds the decode that depends on them).
  MslTranslationResult Translate(DxbcShader& shader, uint64_t modification,
                                 const std::vector<MslBakedDword>& baked);

  // Version of the emitted code; part of any cache key.
  static constexpr uint32_t kVersion = 2;

 protected:
  void Reset() override;
  uint32_t GetModificationRegisterCount() const override;
  void StartTranslation() override;
  std::vector<uint8_t> CompleteTranslation() override;

  void ProcessLabel(uint32_t cf_index) override;
  void ProcessExecInstructionBegin(const ParsedExecInstruction& instr) override;
  void ProcessExecInstructionEnd(const ParsedExecInstruction& instr) override;
  void ProcessLoopStartInstruction(
      const ParsedLoopStartInstruction& instr) override;
  void ProcessLoopEndInstruction(const ParsedLoopEndInstruction& instr) override;
  void ProcessCallInstruction(const ParsedCallInstruction& instr) override;
  void ProcessReturnInstruction(const ParsedReturnInstruction& instr) override;
  void ProcessJumpInstruction(const ParsedJumpInstruction& instr) override;
  void ProcessAllocInstruction(const ParsedAllocInstruction& instr,
                               uint8_t export_eM) override;
  void ProcessVertexFetchInstruction(
      const ParsedVertexFetchInstruction& instr) override;
  void ProcessTextureFetchInstruction(
      const ParsedTextureFetchInstruction& instr) override;
  void ProcessAluInstruction(
      const ParsedAluInstruction& instr,
      uint8_t memexport_eM_potentially_written_before) override;

 private:
  using Modification = DxbcShaderTranslator::Modification;
  using SystemConstants = DxbcShaderTranslator::SystemConstants;

  // An operand as MSL text: base float4 expression, swizzle, modifiers.
  struct Operand {
    std::string base;
    char swizzle[4] = {'x', 'y', 'z', 'w'};
    bool abs = false;
    bool neg = false;
    std::string Vec() const;
    std::string Comp(uint32_t i) const;
  };

  void Fail(const std::string& reason);
  bool failed() const { return !fail_reason_.empty(); }
  Modification modification() const {
    return Modification(current_translation().modification());
  }

  // Code emission.
  template <typename... Args>
  void Line(const char* format, const Args&... args);
  void Open(const std::string& header);
  void Close();
  std::string NewTemp(const char* prefix);

  // System constant access by byte offset.
  std::string SysU(size_t offset) const;
  std::string SysF(size_t offset) const;
  std::string FetchWord(uint32_t fetch_constant, uint32_t word);
  std::string BoolConstant(uint32_t index) const;

  Operand LoadOperand(const InstructionOperand& operand);
  void StoreResult(const InstructionResult& result, const std::string& value4);

  // Control flow (mirrors DxbcShaderTranslator).
  void UpdateExecConditionals(ParsedExecInstruction::Type type,
                              uint32_t bool_constant_index, bool condition);
  void CloseExecConditionals();
  void UpdateInstructionPredication(bool predicated, bool condition);
  void CloseInstructionPredication();

  void EmitVectorOp(const ParsedAluInstruction& instr, std::string& result,
                    bool& predicate_written);
  void EmitScalarOp(const ParsedAluInstruction& instr, bool& predicate_written);
  void KillPixel(const std::string& condition);

  void PWLGammaToLinear(const std::string& value);
  void PreSaturatedLinearToPWLGamma(const std::string& value);

  void CompletePixelShader();
  void DeclareMemExport();
  void StartVertexShader();
  void ExportToMemory(uint8_t export_eM);
  void CompleteVertexShader();
  bool vertex_pse_written_ = false;
  void EmitAlphaToMaskSample(bool initialize, uint32_t sample_index,
                             float threshold_base, const std::string& offset,
                             float offset_scale, const std::string& coverage);
  bool IsForceEarlyDepthStencil() const;
  bool DsvWritingFloat24() const;
  bool DsvApplyingPolygonOffset() const;

  uint32_t FindTextureBinding(uint32_t fetch_constant,
                              xenos::FetchOpDimension dimension,
                              bool is_signed);
  uint32_t FindSamplerBinding(uint32_t fetch_constant,
                              xenos::TextureFilter mag_filter,
                              xenos::TextureFilter min_filter,
                              xenos::TextureFilter mip_filter,
                              xenos::AnisoFilter aniso_filter);

  MslTranslatorConfig config_;
  DxbcShader* dxbc_shader_ = nullptr;

  std::string fail_reason_;
  std::string body_;
  uint32_t indent_ = 1;
  uint32_t temp_counter_ = 0;

  // Inputs and outputs used.
  bool uses_position_ = false;
  bool uses_front_face_ = false;
  bool uses_point_coord_ = false;
  bool uses_sample_mask_out_ = false;
  bool writes_depth_out_ = false;
  bool depth_out_less_equal_ = false;

  // Exec / instruction predication state (as in the DXBC translator).
  static constexpr uint32_t kBoolNone = UINT32_MAX;
  uint32_t cf_exec_bool_constant_ = kBoolNone;
  bool cf_exec_bool_constant_condition_ = false;
  bool cf_exec_predicated_ = false;
  bool cf_exec_predicate_condition_ = false;
  bool cf_instruction_predicate_if_open_ = false;
  bool cf_instruction_predicate_condition_ = false;
  bool cf_exec_predicate_written_ = false;
  // Forward jumps: open `if (!taken)` blocks, by target label (innermost last).
  std::vector<uint32_t> jump_skip_targets_;
  // Crossing forward jumps (retry mode): one flag per jump target, and every
  // exec between a jump and its label runs under `if (!(flags))`.
  struct LoopFrame {
    uint32_t id;
    uint32_t constant;
    uint32_t skip_address;
    uint32_t body_address;
    uint32_t jump_depth;
    std::vector<uint32_t> outer_flags;
    bool outer_guard_open;
    // Backward-jump loop: `while (true)` opened at the label `skip_address`
    // is unused; body_address is the label, end_address the last backward
    // jump to it (the loop closes there).
    bool backward = false;
    uint32_t end_address = 0;
  };
  std::vector<LoopFrame> loops_;
  // Backward jump targets (labels) to the CF index of the last backward jump
  // to them; found before translation.
  std::map<uint32_t, uint32_t> backward_jump_ends_;
  void OpenBackwardLoop(uint32_t cf_index, uint32_t end_address);
  uint32_t loop_counter_ = 0;
  bool jump_flags_mode_ = false;
  std::vector<uint32_t> pending_flag_targets_;
  std::vector<uint32_t> declared_flag_targets_;
  bool flag_guard_open_ = false;
  uint32_t current_cf_index_ = 0;
  std::string FlagGuardExpr() const;
  void OpenFlagGuard();
  void CloseFlagGuard();
  void ProcessControlFlowInstructionBegin(uint32_t cf_index) override {
    current_cf_index_ = cf_index;
  }
  uint32_t open_blocks_ = 0;
};

}  // namespace metal
}  // namespace gpu
}  // namespace rex

#endif  // REX_GRAPHICS_METAL_METAL_MSL_TRANSLATOR_V2_H_
