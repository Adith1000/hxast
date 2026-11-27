#include "symbols.hpp"

#include <algorithm>
#include <vector>

namespace hx {
namespace {

using nlohmann::json;

const json* child_by_field(const json& n, const char* field) {
  auto it = n.find("c");
  if (it == n.end()) return nullptr;
  for (const json& c : *it) {
    auto f = c.find("f");
    if (f != c.end() && *f == field) return &c;
  }
  return nullptr;
}

std::string type_of(const json& n) { return n.value("t", ""); }

// The source text of a node. Leaves carry their text; names built from several nodes are joined.
std::string text_of(const json& n) {
  auto x = n.find("x");
  if (x != n.end()) return x->get<std::string>();
  auto c = n.find("c");
  if (c == n.end()) return {};
  std::string sep = type_of(n) == "dotted_name" ? "." : "";
  std::string out;
  for (const json& ch : *c) {
    if (!out.empty()) out += sep;
    out += text_of(ch);
  }
  return out;
}

// C/C++ declarators nest: pointer_declarator -> function_declarator -> identifier.
// Returns the innermost node; `is_function` tells whether a function_declarator was passed on the way.
const json* innermost_declarator(const json& n, bool& is_function) {
  const json* cur = &n;
  for (int guard = 0; guard < 64; ++guard) {
    std::string t = type_of(*cur);
    if (t == "function_declarator") is_function = true;
    bool wrapper = t == "function_declarator" || t == "pointer_declarator" || t == "reference_declarator" ||
                   t == "array_declarator" || t == "parenthesized_declarator" || t == "init_declarator" ||
                   t == "attributed_declarator";
    if (!wrapper) break;
    const json* next = child_by_field(*cur, "declarator");
    if (!next) {
      auto c = cur->find("c");
      if (c == cur->end() || c->empty()) break;
      next = &(*c)[0];
    }
    cur = next;
  }
  return cur;
}

std::string cpp_name(const json& n) {
  std::string t = type_of(n);
  if (n.contains("x")) return n["x"].get<std::string>();
  if (t == "qualified_identifier") {
    const json* scope = child_by_field(n, "scope");
    const json* name = child_by_field(n, "name");
    std::string s = scope ? text_of(*scope) : "";
    return (name ? s + "::" + cpp_name(*name) : s);
  }
  if (t == "destructor_name") {
    auto c = n.find("c");
    return c != n.end() && !c->empty() ? "~" + text_of((*c)[0]) : "~";
  }
  if (const json* name = child_by_field(n, "name")) return cpp_name(*name);
  return text_of(n);
}

struct Walker {
  std::string_view src;
  std::string lang;
  std::vector<size_t> line_starts{0};
  json symbols = json::array();
  json imports = json::array();

  int line_of(size_t byte) const {
    return static_cast<int>(std::upper_bound(line_starts.begin(), line_starts.end(), byte) - line_starts.begin());
  }

  void add_symbol(const std::string& name, const char* kind, const json& node) {
    if (name.empty()) return;
    size_t s = node.value("s", 0), e = node.value("e", 0);
    symbols.push_back({{"n", name}, {"k", kind}, {"s", s}, {"e", e}, {"l", line_of(s)}, {"el", line_of(e > s ? e - 1 : e)}});
  }

  void add_import(const std::string& module, const json& node) {
    if (module.empty()) return;
    imports.push_back({{"m", module}, {"l", line_of(node.value("s", 0))}});
  }

  void python(const json& n, const std::string& t, bool in_class, bool& child_in_class) {
    if (t == "function_definition") {
      if (const json* nm = child_by_field(n, "name")) add_symbol(text_of(*nm), in_class ? "method" : "function", n);
      child_in_class = false;
    } else if (t == "class_definition") {
      if (const json* nm = child_by_field(n, "name")) add_symbol(text_of(*nm), "class", n);
      child_in_class = true;
    } else if (t == "import_statement") {
      auto kids = n.find("c");
      if (kids == n.end()) return;
      for (const json& c : *kids) {
        std::string ct = type_of(c);
        if (ct == "dotted_name") add_import(text_of(c), n);
        else if (ct == "aliased_import") {
          if (const json* nm = child_by_field(c, "name")) add_import(text_of(*nm), n);
        }
      }
    } else if (t == "import_from_statement") {
      const json* m = child_by_field(n, "module_name");
      if (!m) return;
      std::string module = text_of(*m);
      add_import(module, n);
      // "from pkg import util" also imports pkg.util, which is what people search for.
      auto kids = n.find("c");
      if (kids == n.end()) return;
      for (const json& c : *kids) {
        auto f = c.find("f");
        if (f == c.end() || *f != "name") continue;
        std::string ct = type_of(c);
        std::string name = ct == "aliased_import" ? (child_by_field(c, "name") ? text_of(*child_by_field(c, "name")) : "")
                                                  : text_of(c);
        if (!name.empty()) add_import(module + (module.back() == '.' ? "" : ".") + name, n);
      }
    }
  }

  void cpp(const json& n, const std::string& t, bool in_class, bool& child_in_class) {
    if (t == "function_definition") {
      if (const json* d = child_by_field(n, "declarator")) {
        bool fn = false;
        std::string name = cpp_name(*innermost_declarator(*d, fn));
        bool method = in_class || name.find("::") != std::string::npos;
        add_symbol(name, method ? "method" : "function", n);
      }
      child_in_class = false;
    } else if (t == "class_specifier" || t == "struct_specifier" || t == "union_specifier") {
      if (child_by_field(n, "body")) {
        if (const json* nm = child_by_field(n, "name")) {
          add_symbol(cpp_name(*nm), t == "class_specifier" ? "class" : t == "struct_specifier" ? "struct" : "union", n);
        }
        child_in_class = true;
      }
    } else if (t == "enum_specifier") {
      if (child_by_field(n, "body")) {
        if (const json* nm = child_by_field(n, "name")) add_symbol(cpp_name(*nm), "enum", n);
      }
    } else if (t == "namespace_definition") {
      if (const json* nm = child_by_field(n, "name")) add_symbol(text_of(*nm), "namespace", n);
    } else if (t == "declaration" || t == "field_declaration") {
      if (const json* d = child_by_field(n, "declarator")) {
        bool fn = false;
        const json* inner = innermost_declarator(*d, fn);
        if (fn) add_symbol(cpp_name(*inner), t == "declaration" ? "prototype" : "method_decl", n);
      }
    } else if (t == "preproc_def" || t == "preproc_function_def") {
      if (const json* nm = child_by_field(n, "name")) add_symbol(text_of(*nm), "macro", n);
    } else if (t == "type_definition") {
      if (const json* d = child_by_field(n, "declarator")) {
        bool fn = false;
        add_symbol(cpp_name(*innermost_declarator(*d, fn)), "typedef", n);
      }
    } else if (t == "alias_declaration") {
      if (const json* nm = child_by_field(n, "name")) add_symbol(text_of(*nm), "typedef", n);
    } else if (t == "preproc_include") {
      if (const json* p = child_by_field(n, "path")) {
        std::string m = text_of(*p);
        if (m.size() >= 2 && (m.front() == '<' || m.front() == '"')) m = m.substr(1, m.size() - 2);
        add_import(m, n);
      }
    }
  }

  void walk(const json& n, bool in_class) {
    std::string t = type_of(n);
    bool child_in_class = in_class;
    if (lang == "python") python(n, t, in_class, child_in_class);
    else cpp(n, t, in_class, child_in_class);
    auto c = n.find("c");
    if (c == n.end()) return;
    for (const json& ch : *c) walk(ch, child_in_class);
  }
};

}  // namespace

std::string empty_symbols_json() { return "{\"v\":1,\"symbols\":[],\"imports\":[]}"; }

std::string extract_symbols(const json& root, std::string_view source, std::string_view lang) {
  Walker w;
  w.src = source;
  w.lang = std::string(lang);
  for (size_t i = 0; i < source.size(); ++i) {
    if (source[i] == '\n') w.line_starts.push_back(i + 1);
  }
  // Python: module-level assignments (NAME = ...) are worth listing as variables.
  if (w.lang == "python") {
    auto top = root.find("c");
    if (top != root.end()) {
      for (const json& c : *top) {
        if (type_of(c) != "expression_statement") continue;
        auto cc = c.find("c");
        if (cc == c.end() || cc->empty() || type_of((*cc)[0]) != "assignment") continue;
        const json* left = child_by_field((*cc)[0], "left");
        if (left && type_of(*left) == "identifier") w.add_symbol(text_of(*left), "variable", c);
      }
    }
  }
  w.walk(root, false);
  std::stable_sort(w.symbols.begin(), w.symbols.end(),
                   [](const json& a, const json& b) { return a["s"].get<size_t>() < b["s"].get<size_t>(); });
  json out = {{"v", 1}, {"symbols", std::move(w.symbols)}, {"imports", std::move(w.imports)}};
  return out.dump(-1, ' ', false, json::error_handler_t::replace);
}

}  // namespace hx
