#pragma once
// Definitions and imports of one file, read off its AST.
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace hx {

// `root` is the "root" node of an AST document (see ast.hpp); `source` is the file text, used only
// to turn byte offsets into line numbers. Result:
//   {"v":1,
//    "symbols":[{"n":"add","k":"function","s":0,"e":31,"l":1,"el":2}, ...],   // sorted by position
//    "imports":[{"m":"os.path","l":3}, ...]}
// Symbol kinds: function, method, class, struct, union, enum, namespace, typedef, macro,
//               variable (Python module level), prototype and method_decl (C/C++ declarations).
std::string extract_symbols(const nlohmann::json& root, std::string_view source, std::string_view lang);

std::string empty_symbols_json();

}  // namespace hx
