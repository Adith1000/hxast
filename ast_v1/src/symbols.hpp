#pragma once
// Definitions and imports of one file, read off its AST.
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace hx {

// `root` is the "root" node of an AST document (see ast.hpp); `source` is the file text (line numbers,
// signatures and doc lines are read from it). Result:
//   {"v":2,
//    "symbols":[{"n":"add","k":"function","s":0,"e":31,"l":1,"el":2,
//                "sig":"def add(a, b):", "doc":"Adds two numbers.", "u":["a","b"]}, ...],   // sorted by position
//    "imports":[{"m":"os.path","l":3}, ...]}
// sig = the source up to the body (whole declaration if there is no body), on one line, at most 300 bytes.
// doc = first line of a Python docstring or of a comment right above the definition (omitted if none).
// u   = functions and methods only: the distinct names used in the body (calls, constants, types, fields),
//       at most 200. It links code by name only, so same-named things in different modules are not told apart.
// Symbol kinds: function, method, class, struct, union, enum, namespace, typedef, macro,
//               variable (Python module level), field (Python class attribute or dataclass field),
//               prototype and method_decl (C/C++ declarations).
std::string extract_symbols(const nlohmann::json& root, std::string_view source, std::string_view lang);

std::string empty_symbols_json();

}  // namespace hx
