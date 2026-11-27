#pragma once
// Definitions and imports of one file, read off its AST.
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace hx {

// `root` is the "root" node of an AST document (see ast.hpp); `source` is the file text (line numbers,
// signatures, doc lines and fingerprints come from it). Result (format 3):
//   {"v":3,
//    "symbols":[{"n":"subtotal","k":"method","q":"Cart.subtotal","s":289,"e":520,"l":16,"el":21,
//                "h":"9f2c...","sig":"def subtotal(self):","doc":"...",
//                "u":["bulk_discount","pricing",...], "ua":["pricing.bulk_discount","self.items",...]}, ...],
//    "imports":[{"m":"shop","a":"pricing","i":"pricing","l":1}, ...],
//    "errs":[3],          // lines with syntax errors (at most 5; omitted if none)
//    "pkg":"engine"}      // Java/Go package (omitted otherwise)
// n   = name as written ("Ledger::record" for a C++ method defined outside its class); q = with enclosing
//       classes, namespaces and functions ("." between them, "::" in C/C++; Go methods: "Ledger.Record").
// h   = fingerprint (FNV-1a) of the definition's source text: a changed h means the definition changed.
// sig = the source up to the body (whole declaration if there is no body), on one line, at most 300 bytes.
// doc = first line of a Python docstring, else of the comment (or run of line comments) right above.
// u   = functions and methods: the distinct names used in the body, without parameters, at most 200.
// ua  = functions and methods: "object.member" uses where the object is a plain name ("pricing.bulk_discount",
//       "self.items", "fmt.Println", C++ "std::move"); they say where a name comes from.
// vt  = functions and methods: variable types the code states ({"b":"B"} from "const B& b", "c: Cart",
//       "Ledger l = new Ledger()", "x = Cart()", "l := &Ledger{}"), so "b.total()" can be followed to class B.
// imports: m = module / file / package / header as written; a = the local name it binds ("" for C/C++ includes,
//       "*" for wildcards); i = the member imported from m ("default" for a JS default import).
// Kinds: function, method, class, struct, union, enum, interface, namespace, typedef, macro, variable (file
//        level), field (class attribute / field), prototype and method_decl (declarations without a body).
// Languages: python, cpp, javascript, typescript, tsx, java, go.
std::string extract_symbols(const nlohmann::json& root, std::string_view source, std::string_view lang);

std::string empty_symbols_json();

}  // namespace hx
