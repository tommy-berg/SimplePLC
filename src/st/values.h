#pragma once
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "st/compiler.h"

namespace simpleplc::st {

// Program variables as text and JSON, and ST literals into their bytes: what monitoring reads and writes
// (REST and MCP get_variables / set_variables).

/// Text of a variable's current value as an ST literal (INT#5, TRUE, T#1s, 'abc', Color#Red).
std::string variableText(const vm::Image& image, const vm::VarEntry& v, const uint8_t* data);

/// The value as JSON: BOOL true/false, numbers as numbers, anything else as its ST literal text.
nlohmann::json variableJson(const vm::Image& image, const vm::VarEntry& v, const uint8_t* data);

/// The bytes a variable holds for an ST literal (TRUE, 42, -1.5, T#2s, 'text'); an error if it does not fit.
std::expected<std::vector<uint8_t>, std::string> literalBytes(const vm::Image& image, const vm::VarEntry& v,
                                                              const std::string& text);

/// A variable's bytes as they are, in hex (two lower-case digits per byte): for an entry without a literal
/// of its own, such as an array listed as one entry (kind Array, text "(array)"), whose definition is
/// `v.typeSig`. Keep the signature with the bytes.
std::string variableHex(const vm::VarEntry& v, const uint8_t* data);

/// The bytes for `v` from `hex` as variableHex wrote them, if `typeSig` (kept with them) is `v.typeSig`:
/// the same definition, so the same bytes mean the same values. An error when the signature differs,
/// the length is not `v.size` bytes or a digit is not hex.
std::expected<std::vector<uint8_t>, std::string> hexBytes(const vm::VarEntry& v, std::string_view typeSig,
                                                          std::string_view hex);

/// A retained entry stored as variableHex and its type signature, put into `data` (the image's data block)
/// whatever form the image lists the variable in now: vm::restoreBytes on the decoded bytes. Returns how
/// many leaves it wrote, or why none.
std::expected<uint64_t, std::string> restoreHex(const vm::Image& image, uint8_t* data, std::string_view path,
                                                std::string_view typeSig, std::string_view hex);

}  // namespace simpleplc::st
