#include "test_spec.h"

#include <charconv>
#include <cctype>
#include <cstdlib>
#include <format>
#include <optional>
#include <regex>

#include <rex/string/text.h>

namespace rexglue::cli {

namespace {

std::optional<std::vector<u8>> ParseHexBytes(const std::string& hex) {
  std::vector<u8> result;
  // Xenia memory annotations use explicit [HH, HH] byte pairs.
  if (hex.find('[') != std::string::npos || hex.find(',') != std::string::npos || hex.find(']') != std::string::npos) {
    static const std::regex kXeniaBytes(R"(^\s*\[(?:\s*[0-9a-fA-F]{2}\s*,)*\s*[0-9a-fA-F]{2}\s*\]\s*$)");
    if (!std::regex_match(hex, kXeniaBytes))
      return std::nullopt;
    for (size_t i = hex.find('[') + 1; i < hex.find(']');) {
      while (i < hex.size() && (std::isspace(static_cast<unsigned char>(hex[i])) || hex[i] == ',')) ++i;
      if (i >= hex.find(']')) break;
      u8 value = 0;
      auto parsed = std::from_chars(hex.data() + i, hex.data() + i + 2, value, 16);
      if (parsed.ec != std::errc{}) return std::nullopt;
      result.push_back(value);
      i += 2;
    }
    return result;
  }
  size_t i = 0;
  while (i < hex.size()) {
    while (i < hex.size() && (std::isspace(static_cast<unsigned char>(hex[i])) || hex[i] == ',' ||
                              hex[i] == '[' || hex[i] == ']'))
      ++i;
    if (i == hex.size())
      break;
    size_t end = i;
    while (end < hex.size() && std::isxdigit(static_cast<unsigned char>(hex[end])))
      ++end;
    if (end == i || (end - i) % 2 != 0)
      return std::nullopt;
    for (size_t byte = i; byte < end; byte += 2) {
      u8 val = 0;
      auto parsed = std::from_chars(hex.data() + byte, hex.data() + byte + 2, val, 16);
      if (parsed.ec != std::errc{})
        return std::nullopt;
      result.push_back(val);
    }
    i = end;
  }
  return result.empty() ? std::nullopt : std::optional<std::vector<u8>>(std::move(result));
}

std::string NormalizeHexAddress(std::string address) {
  if (address.starts_with("0x") || address.starts_with("0X"))
    address.erase(0, 2);
  return address;
}

/** The source lists the four words high to low, vec_values stores them low to high. */
RegValue ParseVectorRegister(const std::string& line, std::string reg, size_t after) {
  RegValue rv;
  rv.reg = std::move(reg);
  rv.is_vector = true;
  auto open = line.find('[', after + 1);
  auto c0 = line.find(',', open + 1);
  auto c1 = line.find(',', c0 + 1);
  auto c2 = line.find(',', c1 + 1);
  auto close = line.find(']', c2 + 1);
  rv.vec_values[3] = line.substr(open + 1, c0 - open - 1);
  rv.vec_values[2] = line.substr(c0 + 2, c1 - c0 - 2);
  rv.vec_values[1] = line.substr(c1 + 2, c2 - c1 - 2);
  rv.vec_values[0] = line.substr(c2 + 2, close - c2 - 2);
  return rv;
}

RegValue ParseRegisterDirective(const std::string& line, size_t directive_idx) {
  auto sp1 = line.find(' ', directive_idx);
  auto sp2 = line.find(' ', sp1 + 1);
  std::string reg = line.substr(sp1 + 1, sp2 - sp1 - 1);
  if (!reg.empty() && reg[0] == 'v')
    return ParseVectorRegister(line, std::move(reg), sp2);

  RegValue rv;
  rv.reg = std::move(reg);
  rv.value = line.substr(sp2 + 1);
  if (rv.reg == "xer")
    rv.value = NormalizeHexAddress(rv.value);
  rv.is_float = (line.find('.', sp2) != std::string::npos);
  return rv;
}

std::optional<MemValue> ParseMemoryDirective(const std::string& line, size_t directive_idx) {
  auto sp1 = line.find(' ', directive_idx);
  auto sp2 = line.find(' ', sp1 + 1);
  if (sp1 == std::string::npos || sp2 == std::string::npos)
    return std::nullopt;
  MemValue mv;
  mv.address = NormalizeHexAddress(line.substr(sp1 + 1, sp2 - sp1 - 1));
  auto data = ParseHexBytes(line.substr(sp2 + 1));
  if (!data)
    return std::nullopt;
  mv.data = std::move(*data);
  return mv;
}

bool ApplyDirective(const std::string& line, std::string_view reg_token, std::string_view mem_token,
                    std::vector<RegValue>& regs, std::vector<MemValue>& mems) {
  if (line.size() <= 1 || line[1] != '_')
    return true;
  if (auto idx = line.find(reg_token); idx != std::string::npos) {
    regs.push_back(ParseRegisterDirective(line, idx));
  } else if (auto idx2 = line.find(mem_token); idx2 != std::string::npos) {
    auto value = ParseMemoryDirective(line, idx2);
    if (!value)
      return false;
    mems.push_back(std::move(*value));
  }
  return true;
}

}  // namespace

std::string BuildHierarchicalName(const std::string& stem, const std::string& label) {
  if (stem.starts_with("instr_")) {
    std::string group = stem.substr(6);
    std::string prefix = "test_" + group + "_";
    if (label.starts_with(prefix))
      return group + ".test_" + label.substr(prefix.size());
    if (label == "test_" + group)
      return group + ".test";
    return group + "." + label;
  }
  if (stem.starts_with("seq_")) {
    if (label.starts_with("seq_"))
      return "seq.test_" + label.substr(4);
    return "seq." + label;
  }
  return stem + "." + label;
}

rex::Result<std::vector<TestSpec>> ParseTestSpecs(
    std::istream& in, const std::unordered_map<std::string, std::string>& symbols) {
  std::vector<TestSpec> specs;

  std::string line;
  bool in_block_comment = false;
  size_t line_number = 0;
  auto read_line = [&]() -> bool {
    while (std::getline(in, line)) {
      ++line_number;
      line = rex::string::TrimString(line);
      if (in_block_comment) {
        auto end = line.find("*/");
        if (end == std::string::npos)
          continue;
        in_block_comment = false;
        line = rex::string::TrimString(line.substr(end + 2));
        if (line.empty())
          continue;
      }
      if (auto start = line.find("/*"); start != std::string::npos) {
        if (auto end = line.find("*/", start + 2); end != std::string::npos) {
          line = line.substr(0, start) + line.substr(end + 2);
        } else {
          in_block_comment = true;
          line = line.substr(0, start);
        }
        line = rex::string::TrimString(line);
        if (line.empty())
          continue;
      }
      return true;
    }
    return false;
  };

  std::optional<TestSpec> spec;
  auto finish = [&] {
    if (spec && (!spec->inputs.empty() || !spec->outputs.empty() || !spec->mem_inputs.empty() ||
                 !spec->mem_outputs.empty())) {
      specs.push_back(std::move(*spec));
    }
    spec.reset();
  };

  while (read_line()) {
    if (line.empty())
      continue;
    if (line[0] == '#') {
      if (spec) {
        if (!ApplyDirective(line, "REGISTER_IN", "MEMORY_IN", spec->inputs, spec->mem_inputs) ||
            !ApplyDirective(line, "REGISTER_OUT", "MEMORY_OUT", spec->outputs, spec->mem_outputs)) {
          return rex::Err<std::vector<TestSpec>>(rex::ErrorCategory::kValidation,
              std::format("line {}: malformed memory expectation", line_number));
        }
      }
      continue;
    }
    auto colon_index = line.find(':');
    if (colon_index == std::string::npos)
      continue;
    auto name = line.substr(0, colon_index);
    auto symbol_it = symbols.find(name);
    if (symbol_it == symbols.end()) {
      if (name.starts_with("test_")) {
        return rex::Err<std::vector<TestSpec>>(
            rex::ErrorCategory::kValidation,
            std::format("test label '{}' has no emitted function", name));
      }
      continue;
    }

    finish();
    spec.emplace();
    spec->name = name;
    spec->symbol = symbol_it->second;
  }
  finish();
  return specs;
}

}  // namespace rexglue::cli
