#include "symbols.hpp"

#include <algorithm>
#include <set>
#include <vector>

namespace hx {
namespace {

using nlohmann::json;

constexpr size_t kMaxSig = 300;    // bytes of signature kept
constexpr size_t kMaxDoc = 200;    // bytes of the first doc line kept
constexpr size_t kMaxUses = 200;   // names kept per function body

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

// Source bytes [s, e) on one line: every run of whitespace becomes a single space, cut at `cap` bytes.
std::string squash(std::string_view src, size_t s, size_t e, size_t cap) {
  e = std::min(e, src.size());
  std::string out;
  bool space = false;
  for (size_t i = s; i < e && out.size() < cap; ++i) {
    char c = src[i];
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      space = !out.empty();
      continue;
    }
    if (space) out.push_back(' ');
    space = false;
    out.push_back(c);
  }
  return out;
}

std::string trim(std::string s) {
  size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return {};
  size_t e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

// First non-empty line of a comment or docstring, without comment markers.
std::string first_doc_line(std::string_view raw) {
  size_t i = 0;
  while (i <= raw.size()) {
    size_t nl = raw.find('\n', i);
    if (nl == std::string_view::npos) nl = raw.size();
    std::string line = trim(std::string(raw.substr(i, nl - i)));
    for (const char* p : {"///", "//!", "//", "/**", "/*!", "/*", "#"}) {
      if (line.rfind(p, 0) == 0) {
        line = line.substr(std::string(p).size());
        break;
      }
    }
    if (line.size() >= 2 && line.compare(line.size() - 2, 2, "*/") == 0) line.resize(line.size() - 2);
    if (!line.empty() && line[0] == '*') line = line.substr(1);
    line = trim(line);
    if (!line.empty()) return line.size() > kMaxDoc ? line.substr(0, kMaxDoc) : line;
    i = nl + 1;
  }
  return {};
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

// Every identifier inside a subtree: the names a function body refers to (calls, constants, types, fields).
void collect_names(const json& n, std::set<std::string>& out) {
  std::string t = type_of(n);
  if ((t == "identifier" || t == "field_identifier" || t == "type_identifier" || t == "namespace_identifier") &&
      n.contains("x")) {
    std::string x = n["x"].get<std::string>();
    if (x != "self" && x != "cls" && x != "this") out.insert(std::move(x));
  }
  auto c = n.find("c");
  if (c == n.end()) return;
  for (const json& ch : *c) {
    if (out.size() >= kMaxUses) return;
    collect_names(ch, out);
  }
}

// Plain identifiers only (not type names): the parameter names of a parameter list.
void collect_identifiers(const json& n, std::set<std::string>& out) {
  if (type_of(n) == "identifier" && n.contains("x")) out.insert(n["x"].get<std::string>());
  auto c = n.find("c");
  if (c == n.end()) return;
  for (const json& ch : *c) collect_identifiers(ch, out);
}

// The parameter list of a function: a field of the definition (Python) or of its declarator (C/C++).
const json* parameters_of(const json& fn) {
  if (const json* p = child_by_field(fn, "parameters")) return p;
  const json* d = child_by_field(fn, "declarator");
  for (int guard = 0; d && guard < 16; ++guard) {
    if (type_of(*d) == "function_declarator") return child_by_field(*d, "parameters");
    d = child_by_field(*d, "declarator");
  }
  return nullptr;
}

std::string last_part(const std::string& name) {
  size_t sep = name.rfind("::");
  return sep == std::string::npos ? name : name.substr(sep + 2);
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

  // Signature: the source up to where the body starts (or the whole declaration if it has no body).
  std::string signature(const json& node, size_t cap) const {
    size_t s = node.value("s", 0), e = node.value("e", 0);
    if (const json* body = child_by_field(node, "body")) e = body->value("s", e);
    std::string sig = squash(src, s, e, cap);
    while (!sig.empty() && (sig.back() == '{' || sig.back() == ' ')) sig.pop_back();
    return sig;
  }

  // Doc line: a Python docstring, else a comment that ends on the line just above the definition.
  std::string doc(const json& node, const json* prev) const {
    if (lang == "python") {
      if (const json* body = child_by_field(node, "body")) {
        auto kids = body->find("c");
        if (kids != body->end() && !kids->empty() && type_of((*kids)[0]) == "expression_statement") {
          auto inner = (*kids)[0].find("c");
          if (inner != (*kids)[0].end() && !inner->empty() && type_of((*inner)[0]) == "string") {
            const json& str = (*inner)[0];
            size_t s = str.value("s", 0), e = std::min<size_t>(str.value("e", 0), src.size());
            std::string text(src.substr(s, e > s ? e - s : 0));
            // Drop the quotes: """...""", '''...''', "...", r"..." and so on.
            size_t q = text.find_first_of("\"'");
            if (q != std::string::npos) {
              char quote = text[q];
              size_t n = (text.compare(q, 3, std::string(3, quote)) == 0) ? 3 : 1;
              text = text.substr(q + n);
              if (text.size() >= n) text.resize(text.size() - n);
            }
            std::string line = first_doc_line(text);
            if (!line.empty()) return line;
          }
        }
      }
    }
    if (prev && type_of(*prev) == "comment") {
      size_t ps = prev->value("s", 0), pe = std::min<size_t>(prev->value("e", 0), src.size());
      int prev_end = line_of(pe > ps ? pe - 1 : pe);
      if (prev_end + 1 >= line_of(node.value("s", 0))) return first_doc_line(src.substr(ps, pe > ps ? pe - ps : 0));
    }
    return {};
  }

  void add_symbol(const std::string& name, const char* kind, const json& node, const json* prev, bool with_uses) {
    if (name.empty()) return;
    size_t s = node.value("s", 0), e = node.value("e", 0);
    json sym = {{"n", name}, {"k", kind}, {"s", s}, {"e", e}, {"l", line_of(s)}, {"el", line_of(e > s ? e - 1 : e)}};
    std::string sig = signature(node, std::string(kind) == "variable" ? 200 : kMaxSig);
    if (!sig.empty()) sym["sig"] = sig;
    std::string d = doc(node, prev);
    if (!d.empty()) sym["doc"] = d;
    if (with_uses) {
      if (const json* body = child_by_field(node, "body")) {
        std::set<std::string> names;
        collect_names(*body, names);
        names.erase(last_part(name));
        // Parameters are local names, not links to other code.
        std::set<std::string> params;
        if (const json* p = parameters_of(node)) collect_identifiers(*p, params);
        for (const std::string& p : params) names.erase(p);
        if (!names.empty()) sym["u"] = json(std::vector<std::string>(names.begin(), names.end()));
      }
    }
    symbols.push_back(std::move(sym));
  }

  void add_import(const std::string& module, const json& node) {
    if (module.empty()) return;
    imports.push_back({{"m", module}, {"l", line_of(node.value("s", 0))}});
  }

  void python(const json& n, const std::string& t, bool in_class, bool& child_in_class, const json* prev) {
    if (t == "function_definition") {
      if (const json* nm = child_by_field(n, "name")) add_symbol(text_of(*nm), in_class ? "method" : "function", n, prev, true);
      child_in_class = false;
    } else if (t == "class_definition") {
      if (const json* nm = child_by_field(n, "name")) add_symbol(text_of(*nm), "class", n, prev, false);
      child_in_class = true;
    } else if (t == "expression_statement" && in_class) {
      // A class attribute or dataclass field: "block_size: int = 1024", "count = 0".
      auto c = n.find("c");
      if (c != n.end() && !c->empty() && type_of((*c)[0]) == "assignment") {
        const json* left = child_by_field((*c)[0], "left");
        if (left && type_of(*left) == "identifier") add_symbol(text_of(*left), "field", n, prev, false);
      }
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

  void cpp(const json& n, const std::string& t, bool in_class, bool& child_in_class, const json* prev) {
    if (t == "function_definition") {
      if (const json* d = child_by_field(n, "declarator")) {
        bool fn = false;
        std::string name = cpp_name(*innermost_declarator(*d, fn));
        bool method = in_class || name.find("::") != std::string::npos;
        add_symbol(name, method ? "method" : "function", n, prev, true);
      }
      child_in_class = false;
    } else if (t == "class_specifier" || t == "struct_specifier" || t == "union_specifier") {
      if (child_by_field(n, "body")) {
        if (const json* nm = child_by_field(n, "name")) {
          add_symbol(cpp_name(*nm), t == "class_specifier" ? "class" : t == "struct_specifier" ? "struct" : "union", n,
                     prev, false);
        }
        child_in_class = true;
      }
    } else if (t == "enum_specifier") {
      if (child_by_field(n, "body")) {
        if (const json* nm = child_by_field(n, "name")) add_symbol(cpp_name(*nm), "enum", n, prev, false);
      }
    } else if (t == "namespace_definition") {
      if (const json* nm = child_by_field(n, "name")) add_symbol(text_of(*nm), "namespace", n, prev, false);
    } else if (t == "declaration" || t == "field_declaration") {
      if (const json* d = child_by_field(n, "declarator")) {
        bool fn = false;
        const json* inner = innermost_declarator(*d, fn);
        if (fn) add_symbol(cpp_name(*inner), t == "declaration" ? "prototype" : "method_decl", n, prev, false);
      }
    } else if (t == "preproc_def" || t == "preproc_function_def") {
      if (const json* nm = child_by_field(n, "name")) add_symbol(text_of(*nm), "macro", n, prev, false);
    } else if (t == "type_definition") {
      if (const json* d = child_by_field(n, "declarator")) {
        bool fn = false;
        add_symbol(cpp_name(*innermost_declarator(*d, fn)), "typedef", n, prev, false);
      }
    } else if (t == "alias_declaration") {
      if (const json* nm = child_by_field(n, "name")) add_symbol(text_of(*nm), "typedef", n, prev, false);
    } else if (t == "preproc_include") {
      if (const json* p = child_by_field(n, "path")) {
        std::string m = text_of(*p);
        if (m.size() >= 2 && (m.front() == '<' || m.front() == '"')) m = m.substr(1, m.size() - 2);
        add_import(m, n);
      }
    }
  }

  // `prev` is the previous sibling (used to find a comment right above a definition).
  void walk(const json& n, bool in_class, const json* prev) {
    std::string t = type_of(n);
    bool child_in_class = in_class;
    if (lang == "python") python(n, t, in_class, child_in_class, prev);
    else cpp(n, t, in_class, child_in_class, prev);
    auto c = n.find("c");
    if (c == n.end()) return;
    const json* before = nullptr;
    for (const json& ch : *c) {
      walk(ch, child_in_class, before);
      before = &ch;
    }
  }
};

}  // namespace

std::string empty_symbols_json() { return "{\"v\":2,\"symbols\":[],\"imports\":[]}"; }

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
      const json* before = nullptr;
      for (const json& c : *top) {
        const json* prev = before;
        before = &c;
        if (type_of(c) != "expression_statement") continue;
        auto cc = c.find("c");
        if (cc == c.end() || cc->empty() || type_of((*cc)[0]) != "assignment") continue;
        const json* left = child_by_field((*cc)[0], "left");
        if (left && type_of(*left) == "identifier") w.add_symbol(text_of(*left), "variable", c, prev, false);
      }
    }
  }
  w.walk(root, false, nullptr);
  std::stable_sort(w.symbols.begin(), w.symbols.end(),
                   [](const json& a, const json& b) { return a["s"].get<size_t>() < b["s"].get<size_t>(); });
  json out = {{"v", 2}, {"symbols", std::move(w.symbols)}, {"imports", std::move(w.imports)}};
  return out.dump(-1, ' ', false, json::error_handler_t::replace);
}

}  // namespace hx
