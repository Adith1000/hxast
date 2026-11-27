#include "symbols.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <functional>
#include <set>
#include <vector>

namespace hx {
namespace {

using nlohmann::json;

constexpr size_t kMaxSig = 300;    // bytes of signature kept
constexpr size_t kMaxDoc = 200;    // bytes of the first doc line kept
constexpr size_t kMaxUses = 200;   // names kept per function body
constexpr size_t kMaxErrs = 5;     // syntax-error lines kept per file

const json kEmpty = json::array();

const json& kids(const json& n) {
  auto it = n.find("c");
  return it == n.end() ? kEmpty : *it;
}

const json* child_by_field(const json& n, const char* field) {
  for (const json& c : kids(n)) {
    auto f = c.find("f");
    if (f != c.end() && *f == field) return &c;
  }
  return nullptr;
}

const json* child_of_type(const json& n, const char* type) {
  for (const json& c : kids(n)) {
    if (c.value("t", "") == type) return &c;
  }
  return nullptr;
}

std::string type_of(const json& n) { return n.value("t", ""); }

bool is_comment(const std::string& t) { return t == "comment" || t == "line_comment" || t == "block_comment"; }

// The source text of a node. Leaves carry their text; names built from several nodes are joined.
std::string text_of(const json& n) {
  auto x = n.find("x");
  if (x != n.end()) return x->get<std::string>();
  std::string t = type_of(n);
  std::string sep = (t == "dotted_name" || t == "scoped_identifier") ? "." : "";
  std::string out;
  for (const json& ch : kids(n)) {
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

// "\"./util\"" -> ./util, "'x'" -> x, "<vector>" -> vector
std::string unquote(std::string s) {
  s = trim(s);
  if (s.size() >= 2 && (s.front() == '"' || s.front() == '\'' || s.front() == '`' || s.front() == '<')) {
    s = s.substr(1, s.size() - 2);
  }
  return s;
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

std::string fnv_hex(std::string_view s) {
  unsigned long long h = 1469598103934665603ull;
  for (unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ull;
  }
  char buf[17];
  std::snprintf(buf, sizeof buf, "%016llx", h);
  return buf;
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
      if (kids(*cur).empty()) break;
      next = &kids(*cur)[0];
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
  if (t == "destructor_name") return kids(n).empty() ? "~" : "~" + text_of(kids(n)[0]);
  if (const json* name = child_by_field(n, "name")) return cpp_name(*name);
  return text_of(n);
}

std::string last_part(const std::string& name, const std::string& sep) {
  size_t p = name.rfind(sep);
  return p == std::string::npos ? name : name.substr(p + sep.size());
}

// Every identifier inside a subtree: the names a function body refers to (calls, constants, types, fields).
void collect_names(const json& n, std::set<std::string>& out) {
  static const std::set<std::string> kinds = {"identifier", "field_identifier", "type_identifier", "namespace_identifier",
                                              "property_identifier", "shorthand_property_identifier",
                                              "package_identifier", "private_property_identifier"};
  if (kinds.count(type_of(n)) && n.contains("x")) {
    std::string x = n["x"].get<std::string>();
    if (x != "self" && x != "cls" && x != "this") out.insert(std::move(x));
  }
  for (const json& ch : kids(n)) {
    if (out.size() >= kMaxUses) return;
    collect_names(ch, out);
  }
}

// Member accesses on a plain name: "pricing.bulk_discount", "self.items", "fmt.Println", "std::move".
// They tell which module or object a name comes from, which plain names cannot.
void collect_members(const json& n, std::set<std::string>& out) {
  if (out.size() >= kMaxUses) return;
  std::string t = type_of(n);
  const char* obj_f = nullptr;
  const char* mem_f = nullptr;
  if (t == "attribute") obj_f = "object", mem_f = "attribute";                 // Python
  else if (t == "member_expression") obj_f = "object", mem_f = "property";     // JavaScript / TypeScript
  else if (t == "field_expression") obj_f = "argument", mem_f = "field";       // C / C++
  else if (t == "selector_expression") obj_f = "operand", mem_f = "field";     // Go
  else if (t == "method_invocation") obj_f = "object", mem_f = "name";         // Java
  else if (t == "field_access") obj_f = "object", mem_f = "field";             // Java
  if (obj_f) {
    const json* o = child_by_field(n, obj_f);
    const json* m = child_by_field(n, mem_f);
    if (o && m && m->contains("x")) {
      std::string ot = type_of(*o);
      std::string obj = ot == "this" ? "this" : (o->contains("x") ? (*o)["x"].get<std::string>() : "");
      if (!obj.empty() && ot != "string" && ot != "number") out.insert(obj + "." + (*m)["x"].get<std::string>());
    }
  } else if (t == "qualified_identifier") {                                     // C++ ns::f
    std::string q = text_of(n);
    if (q.find("::") != std::string::npos) out.insert(q);
    return;
  }
  for (const json& ch : kids(n)) collect_members(ch, out);
}

// Plain identifiers only (not type names): the parameter names of a parameter list.
void collect_identifiers(const json& n, std::set<std::string>& out) {
  if (type_of(n) == "identifier" && n.contains("x")) out.insert(n["x"].get<std::string>());
  for (const json& ch : kids(n)) collect_identifiers(ch, out);
}

// The parameter list of a function: a field of the definition, or of its declarator (C/C++).
const json* parameters_of(const json& fn) {
  if (const json* p = child_by_field(fn, "parameters")) return p;
  if (const json* p = child_by_field(fn, "parameter")) return p;   // JavaScript arrow function with one parameter
  const json* d = child_by_field(fn, "declarator");
  for (int guard = 0; d && guard < 16; ++guard) {
    if (type_of(*d) == "function_declarator") return child_by_field(*d, "parameters");
    d = child_by_field(*d, "declarator");
  }
  return nullptr;
}

// The plain name of a type: "B" for const B&, *Ledger, std::vector<Entry> -> vector, pkg.Type -> Type.
std::string base_type(const json& n) {
  std::string t = type_of(n);
  if (t == "primitive_type" || t == "predefined_type" || t == "integral_type" || t == "floating_point_type" ||
      t == "boolean_type" || t == "void_type") {
    return "";
  }
  if (n.contains("x")) {
    std::string x = n["x"].get<std::string>();
    size_t b = x.find_first_not_of("*&");
    return b == std::string::npos ? "" : x.substr(b);
  }
  if (t == "qualified_identifier" || t == "scoped_type_identifier" || t == "nested_type_identifier" ||
      t == "qualified_type" || t == "member_type" || t == "attribute") {
    if (const json* nm = child_by_field(n, "name")) return base_type(*nm);
    if (const json* nm = child_by_field(n, "attribute")) return base_type(*nm);
    return kids(n).empty() ? "" : base_type(kids(n).back());
  }
  if (t == "generic_type" || t == "template_type") {
    if (const json* nm = child_by_field(n, "name")) return base_type(*nm);
  }
  return kids(n).empty() ? "" : base_type(kids(n)[0]);
}

bool builtin_type(const std::string& t) {
  static const std::set<std::string> b = {"int", "float", "double", "long", "short", "char", "bool", "boolean", "void",
                                          "string", "String", "str", "bytes", "auto", "var", "const", "number", "any",
                                          "unknown", "object", "Object", "size_t", "byte", "rune", "error", "list",
                                          "dict", "set", "tuple", "List", "Dict", "Optional", "Map", "Array"};
  return t.empty() || b.count(t) > 0;
}

// Variable types a function states: typed parameters and declarations with an explicit type or a constructor
// ("const B& b", "Ledger l = new Ledger()", "c: Cart", "x = Cart()", "l := &Ledger{}"). They let "b.total()"
// be followed to class B. First type seen per name wins.
void collect_var_types(const json& n, const std::string& lang, std::map<std::string, std::string>& out, int depth = 0) {
  if (depth > 60 || out.size() > 60) return;
  std::string t = type_of(n);
  auto put = [&](const std::string& var, const std::string& type) {
    if (!var.empty() && !builtin_type(type)) out.emplace(var, type);
  };
  auto name_text = [&](const json* x) -> std::string {
    if (!x) return "";
    if (lang == "cpp") {
      bool fn = false;
      const json* inner = innermost_declarator(*x, fn);
      return inner->contains("x") ? (*inner)["x"].get<std::string>() : "";
    }
    return x->contains("x") ? (*x)["x"].get<std::string>() : "";
  };
  if (lang == "python") {
    if (t == "typed_parameter") {
      const json* id = child_of_type(n, "identifier");
      if (const json* ty = child_by_field(n, "type")) put(name_text(id), base_type(*ty));
    } else if (t == "typed_default_parameter") {
      if (const json* ty = child_by_field(n, "type")) put(name_text(child_by_field(n, "name")), base_type(*ty));
    } else if (t == "assignment") {
      const json* left = child_by_field(n, "left");
      if (left && type_of(*left) == "identifier") {
        if (const json* ty = child_by_field(n, "type")) put(name_text(left), base_type(*ty));
        const json* right = child_by_field(n, "right");
        if (right && type_of(*right) == "call") {
          if (const json* fn = child_by_field(*right, "function")) {
            std::string c = base_type(*fn);
            if (!c.empty() && std::isupper(static_cast<unsigned char>(c[0]))) put(name_text(left), c);   // x = Cart()
          }
        }
      }
    }
  } else if (lang == "cpp") {
    if (t == "parameter_declaration" || t == "optional_parameter_declaration" || t == "declaration") {
      const json* ty = child_by_field(n, "type");
      if (ty) {
        for (const json& c : kids(n)) {
          auto f = c.find("f");
          if (f != c.end() && *f == "declarator") put(name_text(&c), base_type(*ty));
        }
      }
    }
  } else if (lang == "java") {
    if (t == "formal_parameter") {
      if (const json* ty = child_by_field(n, "type")) put(name_text(child_by_field(n, "name")), base_type(*ty));
    } else if (t == "local_variable_declaration") {
      const json* ty = child_by_field(n, "type");
      for (const json& c : kids(n)) {
        if (type_of(c) != "variable_declarator") continue;
        std::string type = ty ? base_type(*ty) : "";
        const json* v = child_by_field(c, "value");
        if ((type.empty() || type == "var") && v && type_of(*v) == "object_creation_expression") {
          if (const json* ct = child_by_field(*v, "type")) type = base_type(*ct);
        }
        put(name_text(child_by_field(c, "name")), type);
      }
    }
  } else if (lang == "go") {
    if (t == "parameter_declaration" || t == "var_spec") {
      const json* ty = child_by_field(n, "type");
      for (const json& c : kids(n)) {
        auto f = c.find("f");
        if (ty && f != c.end() && *f == "name") put(name_text(&c), base_type(*ty));
      }
    } else if (t == "short_var_declaration") {
      const json* l = child_by_field(n, "left");
      const json* r = child_by_field(n, "right");
      if (l && r && kids(*l).size() == kids(*r).size()) {
        for (size_t i = 0; i < kids(*l).size(); ++i) {
          const json* v = &kids(*r)[i];
          if (type_of(*v) == "unary_expression") v = child_by_field(*v, "operand");
          if (v && type_of(*v) == "composite_literal") {
            if (const json* ty = child_by_field(*v, "type")) put(name_text(&kids(*l)[i]), base_type(*ty));
          }
        }
      }
    }
  } else {   // JavaScript / TypeScript
    if (t == "required_parameter" || t == "optional_parameter") {
      if (const json* ty = child_by_field(n, "type")) put(name_text(child_by_field(n, "pattern")), base_type(*ty));
    } else if (t == "variable_declarator") {
      const json* nm = child_by_field(n, "name");
      if (const json* ty = child_by_field(n, "type")) put(name_text(nm), base_type(*ty));
      const json* v = child_by_field(n, "value");
      if (v && type_of(*v) == "new_expression") {
        if (const json* c = child_by_field(*v, "constructor")) put(name_text(nm), base_type(*c));
      }
    }
  }
  for (const json& c : kids(n)) collect_var_types(c, lang, out, depth + 1);
}

// Where a definition's doc comment can be: the node, its siblings, and its position among them.
struct DocCtx {
  const json* siblings = nullptr;
  size_t index = 0;
};

struct Walker {
  std::string_view src;
  std::string lang;
  std::string family;
  std::string sep = ".";            // between container names in qualified names ("::" for C/C++)
  std::vector<size_t> line_starts{0};
  std::vector<std::string> scope;   // enclosing classes, namespaces and functions
  json symbols = json::array();
  json imports = json::array();
  std::vector<int> errs;
  std::string pkg;                  // Java and Go: the file's package

  int line_of(size_t byte) const {
    return static_cast<int>(std::upper_bound(line_starts.begin(), line_starts.end(), byte) - line_starts.begin());
  }

  std::string qualify(const std::string& name) const {
    std::string q;
    for (const std::string& s : scope) q += s + sep;
    return q + name;
  }

  // Signature: the source from the definition's start to where its body begins (or the whole declaration).
  std::string signature(const json& range, const json* body, size_t cap) const {
    size_t s = range.value("s", 0), e = range.value("e", 0);
    if (body) e = std::min(e, static_cast<size_t>(body->value("s", e)));
    std::string sig = squash(src, s, e, cap);
    while (!sig.empty() && (sig.back() == '{' || sig.back() == ' ' || sig.back() == ':' || sig.back() == '=')) {
      if (sig.back() == ':' && lang == "python") break;   // keep "def f(x):" as written
      sig.pop_back();
    }
    return sig;
  }

  // Doc line: a Python docstring, else the comment (or run of line comments) right above the definition.
  std::string doc(const json* body, const DocCtx& ctx, const json& range) const {
    if (lang == "python" && body) {
      const json& b = kids(*body);
      if (!b.empty() && type_of(b[0]) == "expression_statement" && !kids(b[0]).empty() &&
          type_of(kids(b[0])[0]) == "string") {
        const json& str = kids(b[0])[0];
        size_t s = str.value("s", 0), e = std::min<size_t>(str.value("e", 0), src.size());
        std::string text(src.substr(s, e > s ? e - s : 0));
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
    if (!ctx.siblings || ctx.index == 0) return {};
    // Walk back over adjacent comments (a Go doc comment is several // lines); the first one holds the summary.
    int next_line = line_of(range.value("s", 0));
    const json* first = nullptr;
    for (size_t i = ctx.index; i-- > 0;) {
      const json& c = (*ctx.siblings)[i];
      if (!is_comment(type_of(c))) break;
      size_t ce = std::min<size_t>(c.value("e", 0), src.size()), cs = c.value("s", 0);
      int end_line = line_of(ce > cs ? ce - 1 : ce);
      if (end_line + 1 < next_line) break;
      first = &c;
      next_line = line_of(cs);
    }
    if (!first) return {};
    size_t s = first->value("s", 0), e = std::min<size_t>(first->value("e", 0), src.size());
    return first_doc_line(src.substr(s, e > s ? e - s : 0));
  }

  // `range` gives the position and signature; `body` (may be null) gives the names used and where the
  // signature stops; `q` overrides the qualified name.
  // `fn` (optional) is the function node that holds the parameters, when it is not `range` itself.
  void add_symbol(const std::string& name, const char* kind, const json& range, const DocCtx& ctx, const json* body,
                  bool with_uses, const std::string& q = "", const json* fn = nullptr) {
    if (name.empty()) return;
    size_t s = range.value("s", 0), e = range.value("e", 0);
    json sym = {{"n", name}, {"k", kind}, {"q", q.empty() ? qualify(name) : q}, {"s", s}, {"e", e},
                {"l", line_of(s)}, {"el", line_of(e > s ? e - 1 : e)},
                {"h", fnv_hex(src.substr(std::min(s, src.size()), std::min(e, src.size()) - std::min(s, src.size())))}};
    std::string sig = signature(range, body, std::string(kind) == "variable" ? 200 : kMaxSig);
    if (!sig.empty()) sym["sig"] = sig;
    std::string d = doc(body, ctx, range);
    if (!d.empty()) sym["doc"] = d;
    if (with_uses && body) {
      std::set<std::string> names, members;
      collect_names(*body, names);
      collect_members(*body, members);
      names.erase(last_part(name, sep == "::" ? "::" : "."));
      std::set<std::string> params;
      if (const json* p = parameters_of(fn ? *fn : range)) collect_identifiers(*p, params);
      for (const std::string& p : params) names.erase(p);
      if (!names.empty()) sym["u"] = json(std::vector<std::string>(names.begin(), names.end()));
      if (!members.empty()) sym["ua"] = json(std::vector<std::string>(members.begin(), members.end()));
      std::map<std::string, std::string> types;
      if (const json* p = parameters_of(fn ? *fn : range)) collect_var_types(*p, lang == "tsx" || lang == "typescript" || lang == "javascript" ? "js" : lang, types);
      collect_var_types(*body, lang == "tsx" || lang == "typescript" || lang == "javascript" ? "js" : lang, types);
      if (!types.empty()) sym["vt"] = types;
    }
    symbols.push_back(std::move(sym));
  }

  // m = the module, package, file or header; a = the local name it is bound to; i = the imported member.
  void add_import(const std::string& m, const std::string& a, const std::string& i, const json& node) {
    if (m.empty()) return;
    json im = {{"m", m}, {"l", line_of(node.value("s", 0))}};
    if (!a.empty()) im["a"] = a;
    if (!i.empty()) im["i"] = i;
    imports.push_back(std::move(im));
  }

  // ------------------------------------------------------------------ Python

  // Returns true if the node opens a scope (then `push` is the scope name).
  void python(const json& n, const std::string& t, const DocCtx& ctx, bool in_class, bool top, bool& child_in_class,
              std::string& push) {
    if (t == "function_definition") {
      if (const json* nm = child_by_field(n, "name")) {
        add_symbol(text_of(*nm), in_class ? "method" : "function", n, ctx, child_by_field(n, "body"), true);
        push = text_of(*nm);
      }
      child_in_class = false;
    } else if (t == "class_definition") {
      if (const json* nm = child_by_field(n, "name")) {
        add_symbol(text_of(*nm), "class", n, ctx, child_by_field(n, "body"), false);
        push = text_of(*nm);
      }
      child_in_class = true;
    } else if (t == "expression_statement" && (in_class || top)) {
      // A class attribute or dataclass field ("block_size: int = 1024"), or a module-level variable.
      const json& c = kids(n);
      if (!c.empty() && type_of(c[0]) == "assignment") {
        const json* left = child_by_field(c[0], "left");
        if (left && type_of(*left) == "identifier") add_symbol(text_of(*left), in_class ? "field" : "variable", n, ctx, nullptr, false);
      }
    } else if (t == "import_statement") {
      for (const json& c : kids(n)) {
        std::string ct = type_of(c);
        if (ct == "dotted_name") {
          std::string m = text_of(c);
          add_import(m, m.substr(0, m.find('.')), "", n);   // "import a.b" binds the name "a"
        } else if (ct == "aliased_import") {
          const json* nm = child_by_field(c, "name");
          const json* al = child_by_field(c, "alias");
          if (nm) add_import(text_of(*nm), al ? text_of(*al) : "", "", n);
        }
      }
    } else if (t == "import_from_statement") {
      const json* m = child_by_field(n, "module_name");
      if (!m) return;
      std::string module = text_of(*m);   // "shop.pricing", or relative: ".", ".models", "..pkg.sub"
      bool any = false;
      for (const json& c : kids(n)) {
        auto f = c.find("f");
        if (type_of(c) == "wildcard_import") {
          add_import(module, "*", "", n);
          any = true;
        }
        if (f == c.end() || *f != "name") continue;
        std::string ct = type_of(c);
        const json* nm = ct == "aliased_import" ? child_by_field(c, "name") : &c;
        const json* al = ct == "aliased_import" ? child_by_field(c, "alias") : nullptr;
        if (!nm) continue;
        std::string member = text_of(*nm);
        add_import(module, al ? text_of(*al) : member, member, n);
        any = true;
      }
      if (!any) add_import(module, "", "", n);
    }
  }

  // ------------------------------------------------------------------ C / C++

  void cpp(const json& n, const std::string& t, const DocCtx& ctx, bool in_class, bool& child_in_class, std::string& push) {
    if (t == "function_definition") {
      if (const json* d = child_by_field(n, "declarator")) {
        bool fn = false;
        std::string name = cpp_name(*innermost_declarator(*d, fn));
        bool method = in_class || name.find("::") != std::string::npos;
        add_symbol(name, method ? "method" : "function", n, ctx, child_by_field(n, "body"), true);
      }
      child_in_class = false;
    } else if (t == "class_specifier" || t == "struct_specifier" || t == "union_specifier") {
      const json* body = child_by_field(n, "body");
      if (body) {
        if (const json* nm = child_by_field(n, "name")) {
          std::string name = cpp_name(*nm);
          add_symbol(name, t == "class_specifier" ? "class" : t == "struct_specifier" ? "struct" : "union", n, ctx, body, false);
          push = name;
        }
        child_in_class = true;
      }
    } else if (t == "enum_specifier") {
      const json* body = child_by_field(n, "body");
      if (body) {
        if (const json* nm = child_by_field(n, "name")) add_symbol(cpp_name(*nm), "enum", n, ctx, body, false);
      }
    } else if (t == "namespace_definition") {
      if (const json* nm = child_by_field(n, "name")) {
        add_symbol(text_of(*nm), "namespace", n, ctx, child_by_field(n, "body"), false);
        push = text_of(*nm);
      }
    } else if (t == "declaration" || t == "field_declaration") {
      if (const json* d = child_by_field(n, "declarator")) {
        bool fn = false;
        const json* inner = innermost_declarator(*d, fn);
        if (fn) add_symbol(cpp_name(*inner), t == "declaration" ? "prototype" : "method_decl", n, ctx, nullptr, false);
      }
    } else if (t == "preproc_def" || t == "preproc_function_def") {
      if (const json* nm = child_by_field(n, "name")) add_symbol(text_of(*nm), "macro", n, ctx, nullptr, false);
    } else if (t == "type_definition") {
      if (const json* d = child_by_field(n, "declarator")) {
        bool fn = false;
        add_symbol(cpp_name(*innermost_declarator(*d, fn)), "typedef", n, ctx, nullptr, false);
      }
    } else if (t == "alias_declaration") {
      if (const json* nm = child_by_field(n, "name")) add_symbol(text_of(*nm), "typedef", n, ctx, nullptr, false);
    } else if (t == "preproc_include") {
      if (const json* p = child_by_field(n, "path")) add_import(unquote(text_of(*p)), "", "", n);
    }
  }

  // ------------------------------------------------------------------ JavaScript, TypeScript, TSX

  void js(const json& n, const std::string& t, const DocCtx& ctx, bool in_class, bool top, bool& child_in_class,
          std::string& push) {
    auto name_of = [&](const char* field) -> std::string {
      const json* nm = child_by_field(n, field);
      return nm ? text_of(*nm) : "";
    };
    if (t == "function_declaration" || t == "generator_function_declaration") {
      std::string name = name_of("name");
      add_symbol(name, "function", n, ctx, child_by_field(n, "body"), true);
      push = name;
      child_in_class = false;
    } else if (t == "function_signature") {
      add_symbol(name_of("name"), "prototype", n, ctx, nullptr, false);
    } else if (t == "class_declaration" || t == "abstract_class_declaration") {
      std::string name = name_of("name");
      add_symbol(name, "class", n, ctx, child_by_field(n, "body"), false);
      push = name;
      child_in_class = true;
    } else if (t == "interface_declaration") {
      std::string name = name_of("name");
      add_symbol(name, "interface", n, ctx, child_by_field(n, "body"), false);
      push = name;
      child_in_class = true;
    } else if (t == "method_definition") {
      std::string name = name_of("name");
      add_symbol(name, "method", n, ctx, child_by_field(n, "body"), true);
      push = name;
      child_in_class = false;
    } else if (t == "method_signature" || t == "abstract_method_signature") {
      add_symbol(name_of("name"), "method_decl", n, ctx, nullptr, false);
    } else if (in_class && (t == "field_definition" || t == "public_field_definition" || t == "property_signature")) {
      std::string name = t == "field_definition" ? name_of("property") : name_of("name");
      const json* value = child_by_field(n, "value");
      std::string vt = value ? type_of(*value) : "";
      if (vt == "arrow_function" || vt == "function_expression") {   // handler = () => { ... }
        add_symbol(name, "method", n, ctx, child_by_field(*value, "body"), true, "", value);
      } else {
        add_symbol(name, "field", n, ctx, nullptr, false);
      }
    } else if (t == "type_alias_declaration") {
      add_symbol(name_of("name"), "typedef", n, ctx, nullptr, false);
    } else if (t == "enum_declaration") {
      add_symbol(name_of("name"), "enum", n, ctx, child_by_field(n, "body"), false);
    } else if (t == "internal_module" || t == "module") {
      std::string name = name_of("name");
      if (!name.empty()) {
        add_symbol(unquote(name), "namespace", n, ctx, child_by_field(n, "body"), false);
        push = unquote(name);
      }
    } else if (top && (t == "lexical_declaration" || t == "variable_declaration")) {
      // const f = (x) => ..., const Cls = class {...}, const x = require("m"), const LIMIT = 10
      size_t declarators = 0;
      for (const json& c : kids(n)) declarators += type_of(c) == "variable_declarator";
      for (const json& c : kids(n)) {
        if (type_of(c) != "variable_declarator") continue;
        const json* nm = child_by_field(c, "name");
        if (!nm || type_of(*nm) != "identifier") continue;
        std::string name = text_of(*nm);
        const json* value = child_by_field(c, "value");
        std::string vt = value ? type_of(*value) : "";
        const json& range = declarators == 1 ? n : c;
        if (vt == "arrow_function" || vt == "function_expression" || vt == "generator_function") {
          add_symbol(name, "function", range, ctx, child_by_field(*value, "body"), true, "", value);
        } else if (vt == "class") {
          add_symbol(name, "class", range, ctx, child_by_field(*value, "body"), false);
        } else if (vt == "call_expression" && value) {
          const json* fn = child_by_field(*value, "function");
          const json* args = child_by_field(*value, "arguments");
          if (fn && text_of(*fn) == "require" && args && !kids(*args).empty() && type_of(kids(*args)[0]) == "string") {
            add_import(unquote(text_of(kids(*args)[0])), name, "", n);
          } else {
            add_symbol(name, "variable", range, ctx, nullptr, false);
          }
        } else {
          add_symbol(name, "variable", range, ctx, nullptr, false);
        }
      }
    } else if (t == "import_statement") {
      const json* src_n = child_by_field(n, "source");
      if (!src_n) return;
      std::string m = unquote(text_of(*src_n));
      bool any = false;
      if (const json* clause = child_of_type(n, "import_clause")) {
        for (const json& c : kids(*clause)) {
          std::string ct = type_of(c);
          if (ct == "identifier") add_import(m, text_of(c), "default", n), any = true;
          else if (ct == "namespace_import" && !kids(c).empty()) add_import(m, text_of(kids(c)[0]), "", n), any = true;
          else if (ct == "named_imports") {
            for (const json& s : kids(c)) {
              if (type_of(s) != "import_specifier") continue;
              const json* nm = child_by_field(s, "name");
              const json* al = child_by_field(s, "alias");
              if (!nm) continue;
              add_import(m, text_of(al ? *al : *nm), text_of(*nm), n);
              any = true;
            }
          }
        }
      }
      if (!any) add_import(m, "", "", n);
    }
  }

  // ------------------------------------------------------------------ Java

  void java(const json& n, const std::string& t, const DocCtx& ctx, bool in_class, bool& child_in_class, std::string& push) {
    auto name_of = [&]() -> std::string {
      const json* nm = child_by_field(n, "name");
      return nm ? text_of(*nm) : "";
    };
    if (t == "package_declaration") {
      for (const json& c : kids(n)) {
        std::string ct = type_of(c);
        if (ct == "scoped_identifier" || ct == "identifier") pkg = text_of(c);
      }
    } else if (t == "class_declaration" || t == "record_declaration" || t == "interface_declaration" ||
               t == "annotation_type_declaration" || t == "enum_declaration") {
      std::string name = name_of();
      const char* kind = t == "enum_declaration" ? "enum" : (t == "interface_declaration" || t == "annotation_type_declaration") ? "interface" : "class";
      add_symbol(name, kind, n, ctx, child_by_field(n, "body"), false);
      push = name;
      child_in_class = true;
    } else if (t == "method_declaration" || t == "constructor_declaration") {
      const json* body = child_by_field(n, "body");
      std::string name = name_of();
      add_symbol(name, body ? "method" : "method_decl", n, ctx, body, body != nullptr);
      push = name;
      child_in_class = false;
    } else if (t == "field_declaration" && in_class) {
      for (const json& c : kids(n)) {
        if (type_of(c) != "variable_declarator") continue;
        if (const json* nm = child_by_field(c, "name")) add_symbol(text_of(*nm), "field", n, ctx, nullptr, false);
      }
    } else if (t == "import_declaration") {
      std::string path;
      bool star = false;
      for (const json& c : kids(n)) {
        std::string ct = type_of(c);
        if (ct == "scoped_identifier" || ct == "identifier") path = text_of(c);
        else if (ct == "asterisk") star = true;
      }
      if (!path.empty()) add_import(path, star ? "*" : last_part(path, "."), star ? "" : last_part(path, "."), n);
    }
  }

  // ------------------------------------------------------------------ Go

  void go(const json& n, const std::string& t, const DocCtx& ctx, bool top, std::string& push) {
    if (t == "package_clause") {
      if (const json* p = child_of_type(n, "package_identifier")) pkg = text_of(*p);
    } else if (t == "function_declaration") {
      const json* nm = child_by_field(n, "name");
      if (nm) add_symbol(text_of(*nm), "function", n, ctx, child_by_field(n, "body"), true);
    } else if (t == "method_declaration") {
      const json* nm = child_by_field(n, "name");
      std::string recv;
      if (const json* r = child_by_field(n, "receiver")) {
        // (l *Ledger) -> Ledger
        std::set<std::string> types;
        std::function<void(const json&)> find = [&](const json& x) {
          if (type_of(x) == "type_identifier" && x.contains("x")) types.insert(x["x"].get<std::string>());
          for (const json& k : kids(x)) find(k);
        };
        find(*r);
        if (!types.empty()) recv = *types.begin();
      }
      if (nm) {
        std::string name = text_of(*nm);
        add_symbol(name, "method", n, ctx, child_by_field(n, "body"), true, recv.empty() ? "" : recv + "." + name);
      }
    } else if (t == "type_declaration") {
      // One or more type specs; a lone spec takes the declaration's doc comment and range ("type Ledger struct").
      size_t specs = 0;
      for (const json& c : kids(n)) specs += type_of(c) == "type_spec" || type_of(c) == "type_alias";
      for (const json& c : kids(n)) {
        std::string ct = type_of(c);
        if (ct != "type_spec" && ct != "type_alias") continue;
        const json* nm = child_by_field(c, "name");
        const json* ty = child_by_field(c, "type");
        if (!nm) continue;
        std::string tt = ty ? type_of(*ty) : "";
        const char* kind = ct == "type_alias" ? "typedef" : tt == "struct_type" ? "struct" : tt == "interface_type" ? "interface" : "typedef";
        const json* body = (ty && (tt == "struct_type" || tt == "interface_type") && !kids(*ty).empty()) ? &kids(*ty)[0] : nullptr;
        add_symbol(text_of(*nm), kind, specs == 1 ? n : c, ctx, body, false);
      }
    } else if (top && (t == "const_declaration" || t == "var_declaration")) {
      for (const json& c : kids(n)) {
        if (type_of(c) != "const_spec" && type_of(c) != "var_spec") continue;
        for (const json& k : kids(c)) {
          auto f = k.find("f");
          if (f != k.end() && *f == "name") add_symbol(text_of(k), "variable", c, ctx, nullptr, false);
        }
      }
    } else if (t == "import_declaration") {
      std::function<void(const json&)> spec = [&](const json& s) {
        if (type_of(s) == "import_spec_list") {
          for (const json& k : kids(s)) spec(k);
          return;
        }
        if (type_of(s) != "import_spec") return;
        const json* p = child_by_field(s, "path");
        const json* nm = child_by_field(s, "name");
        if (!p) return;
        std::string path = unquote(text_of(*p));
        std::string alias = nm ? text_of(*nm) : last_part(path, "/");
        add_import(path, alias, "", s);
      };
      for (const json& c : kids(n)) spec(c);
    }
    (void)push;
  }

  // ------------------------------------------------------------------ the walk

  // `ctx` locates the node among its siblings (for doc comments); `top` = a direct child of the file.
  void walk(const json& n, const DocCtx& ctx, bool in_class, bool top) {
    std::string t = type_of(n);
    if (n.value("err", false) && errs.size() < kMaxErrs) {
      int l = line_of(n.value("s", 0));
      if (errs.empty() || errs.back() != l) errs.push_back(l);
    }
    bool child_in_class = in_class;
    std::string push;
    if (lang == "python") python(n, t, ctx, in_class, top, child_in_class, push);
    else if (lang == "cpp") cpp(n, t, ctx, in_class, child_in_class, push);
    else if (family == "js") js(n, t, ctx, in_class, top, child_in_class, push);
    else if (lang == "java") java(n, t, ctx, in_class, child_in_class, push);
    else if (lang == "go") go(n, t, ctx, top, push);

    // Wrappers that keep the doc comment of what they wrap: decorators, export, templates.
    bool pass_through = t == "decorated_definition" || t == "export_statement" || t == "template_declaration";
    bool is_file = t == "module" || t == "translation_unit" || t == "program" || t == "source_file";
    if (!push.empty()) scope.push_back(push);
    const json& c = kids(n);
    for (size_t i = 0; i < c.size(); ++i) {
      DocCtx child_ctx = pass_through ? ctx : DocCtx{&c, i};
      bool child_top = is_file || (top && pass_through);
      walk(c[i], child_ctx, child_in_class, child_top);
    }
    if (!push.empty()) scope.pop_back();
  }
};

}  // namespace

std::string empty_symbols_json() { return "{\"v\":3,\"symbols\":[],\"imports\":[]}"; }

std::string extract_symbols(const json& root, std::string_view source, std::string_view lang) {
  Walker w;
  w.src = source;
  w.lang = std::string(lang);
  w.family = (lang == "javascript" || lang == "typescript" || lang == "tsx") ? "js" : w.lang;
  w.sep = lang == "cpp" ? "::" : ".";
  for (size_t i = 0; i < source.size(); ++i) {
    if (source[i] == '\n') w.line_starts.push_back(i + 1);
  }
  w.walk(root, DocCtx{}, false, false);
  std::stable_sort(w.symbols.begin(), w.symbols.end(),
                   [](const json& a, const json& b) { return a["s"].get<size_t>() < b["s"].get<size_t>(); });
  json out = {{"v", 3}, {"symbols", std::move(w.symbols)}, {"imports", std::move(w.imports)}};
  if (!w.errs.empty()) out["errs"] = w.errs;
  if (!w.pkg.empty()) out["pkg"] = w.pkg;
  return out.dump(-1, ' ', false, json::error_handler_t::replace);
}

}  // namespace hx
