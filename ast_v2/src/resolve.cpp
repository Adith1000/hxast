#include "resolve.hpp"

#include <algorithm>
#include <set>

#include "ast.hpp"

namespace hx {
namespace {

std::string dir_of(const std::string& p) {
  size_t s = p.rfind('/');
  return s == std::string::npos ? "" : p.substr(0, s);
}

std::string base_of(const std::string& p) {
  size_t s = p.rfind('/');
  return s == std::string::npos ? p : p.substr(s + 1);
}

std::string stem_of(const std::string& p) {
  std::string b = base_of(p);
  size_t d = b.rfind('.');
  return d == std::string::npos || d == 0 ? b : b.substr(0, d);
}

// "web/../lib/./x" -> "lib/x"; "" if it climbs above the repository root.
std::string normalize(const std::string& p) {
  std::vector<std::string> parts;
  size_t i = 0;
  while (i <= p.size()) {
    size_t j = p.find('/', i);
    if (j == std::string::npos) j = p.size();
    std::string s = p.substr(i, j - i);
    if (s == "..") {
      if (parts.empty()) return "";
      parts.pop_back();
    } else if (!s.empty() && s != ".") {
      parts.push_back(s);
    }
    i = j + 1;
  }
  std::string out;
  for (const std::string& s : parts) out += (out.empty() ? "" : "/") + s;
  return out;
}

std::string join_dir(const std::string& dir, const std::string& rel) { return normalize(dir.empty() ? rel : dir + "/" + rel); }

bool contains(const std::vector<size_t>& v, size_t x) { return std::find(v.begin(), v.end(), x) != v.end(); }

bool is_type_kind(const std::string& k) {
  return k == "class" || k == "struct" || k == "union" || k == "interface" || k == "enum";
}

}  // namespace

Resolver::Resolver(std::shared_ptr<const CommitIndex> ci, const std::vector<std::string>& paths, const std::string& go_module)
    : ci_holder_(std::move(ci)), ci_(*ci_holder_), go_module_(go_module) {
  for (const std::string& p : paths) {
    exists_[p] = true;
    dirs_[dir_of(p)].push_back(p);
    by_basename_[base_of(p)].push_back(p);
    if (auto it = ci_.by_path.find(p); it != ci_.by_path.end()) {
      for (size_t i : it->second) {
        if (is_type_kind(ci_.syms[i].kind)) types_by_name_[last_name_part(ci_.syms[i].qname.substr(ci_.syms[i].qname.rfind('.') == std::string::npos ? 0 : ci_.syms[i].qname.rfind('.') + 1))].push_back(i);
      }
    }
    const Language* l = language_for_path(p);
    if (!l) continue;
    std::string lang = l->name;
    if (lang == "python") {
      std::string m = p.substr(0, p.rfind('.'));
      std::replace(m.begin(), m.end(), '/', '.');
      if (m == "__init__") continue;
      if (m.size() > 9 && m.compare(m.size() - 9, 9, ".__init__") == 0) m.resize(m.size() - 9);
      py_modules_[m] = p;
      if (m.rfind("src.", 0) == 0) py_modules_.emplace(m.substr(4), p);   // src layout: src/pkg -> pkg
    } else if (lang == "java") {
      auto pk = ci_.package.find(p);
      std::string pkg = pk == ci_.package.end() ? "" : pk->second;
      java_packages_[pkg].push_back(p);
      if (auto it = ci_.by_path.find(p); it != ci_.by_path.end()) {
        for (size_t i : it->second) {
          const SymEntry& s = ci_.syms[i];
          if (is_type_kind(s.kind) && s.qname.find('.') == std::string::npos) java_classes_[pkg.empty() ? s.qname : pkg + "." + s.qname] = p;
        }
      }
    }
  }
}

std::string Resolver::container_of(size_t sym) const {
  const SymEntry& s = ci_.syms[sym];
  std::string sep = sep_for(s.lang);
  size_t p = s.qname.rfind(sep);
  return p == std::string::npos ? "" : s.qname.substr(0, p);
}

std::vector<size_t> Resolver::named_in(const std::string& path, const std::string& name, bool top_only) const {
  std::vector<size_t> out;
  auto it = ci_.by_path.find(path);
  if (it == ci_.by_path.end()) return out;
  for (size_t i : it->second) {
    const SymEntry& s = ci_.syms[i];
    if (last_name_part(s.name) != name) continue;
    if (top_only && (s.kind == "method" || s.kind == "method_decl" || s.kind == "field")) {
      if (!(s.lang == "cpp" && s.kind == "method" && s.name.find("::") != std::string::npos)) continue;
    }
    out.push_back(i);
  }
  return out;
}

std::vector<size_t> Resolver::members_of(const std::string& path, const std::string& class_q, const std::string& name) const {
  std::vector<size_t> out;
  auto it = ci_.by_path.find(path);
  if (it == ci_.by_path.end() || class_q.empty()) return out;
  for (size_t i : it->second) {
    const SymEntry& s = ci_.syms[i];
    std::string sep = sep_for(s.lang);
    // "Cart.total", or a C++ method defined outside its class ("engine::Ledger::record" for class engine::Ledger,
    // or Ledger::record for class Ledger written inside a namespace).
    if (s.qname == class_q + sep + name) out.push_back(i);
    else if (s.lang == "cpp" && last_name_part(s.name) == name && s.qname.size() > class_q.size() + 2 &&
             s.qname.compare(s.qname.size() - (class_q.size() + 2 + name.size()), class_q.size(), class_q) == 0) {
      out.push_back(i);
    }
  }
  return out;
}

std::vector<std::string> Resolver::visible_files(const std::string& path) const {
  std::vector<std::string> out;
  const Language* l = language_for_path(path);
  if (!l) return out;
  std::string lang = l->name;
  auto add = [&](const std::string& p) {
    if (p != path && std::find(out.begin(), out.end(), p) == out.end()) out.push_back(p);
  };
  auto imps = ci_.imports_by_path.find(path);
  if (lang == "java") {
    auto pk = ci_.package.find(path);
    if (auto it = java_packages_.find(pk == ci_.package.end() ? "" : pk->second); it != java_packages_.end()) {
      for (const std::string& p : it->second) add(p);
    }
    if (imps != ci_.imports_by_path.end()) {
      for (size_t k : imps->second) {
        const ImportEntry& im = ci_.imports[k];
        if (im.alias == "*") {
          if (auto it = java_packages_.find(im.module); it != java_packages_.end()) for (const std::string& p : it->second) add(p);
        } else if (auto it = java_classes_.find(im.module); it != java_classes_.end()) {
          add(it->second);
        }
      }
    }
  } else if (lang == "go") {
    if (auto it = dirs_.find(dir_of(path)); it != dirs_.end()) {
      for (const std::string& p : it->second) {
        if (const Language* pl = language_for_path(p); pl && std::string(pl->name) == "go") add(p);
      }
    }
  } else if (lang == "cpp") {
    // Included headers (two levels deep) and, for each, the source file with the same name beside it.
    std::vector<std::string> frontier = {path};
    for (int depth = 0; depth < 2 && !frontier.empty(); ++depth) {
      std::vector<std::string> next;
      for (const std::string& f : frontier) {
        auto fi = ci_.imports_by_path.find(f);
        if (fi == ci_.imports_by_path.end()) continue;
        for (size_t k : fi->second) {
          std::string t = import_target(f, ci_.imports[k]);
          if (t.empty() || t == path) continue;
          if (std::find(out.begin(), out.end(), t) == out.end()) {
            add(t);
            next.push_back(t);
          }
        }
      }
      frontier = next;
    }
    std::vector<std::string> pairs = out;
    pairs.push_back(path);
    for (const std::string& f : pairs) {
      if (auto it = dirs_.find(dir_of(f)); it != dirs_.end()) {
        for (const std::string& p : it->second) {
          if (stem_of(p) == stem_of(f) && language_for_path(p) && std::string(language_for_path(p)->name) == "cpp") add(p);
        }
      }
    }
  } else if (lang == "python" && imps != ci_.imports_by_path.end()) {
    for (size_t k : imps->second) {
      const ImportEntry& im = ci_.imports[k];
      if (im.alias == "*") {
        std::string t = import_target(path, im);
        if (!t.empty()) add(t);
      }
    }
  }
  return out;
}

std::string Resolver::import_target(const std::string& from, const ImportEntry& im) const {
  const Language* l = language_for_path(from);
  if (!l) return "";
  std::string lang = l->name;
  if (lang == "python") {
    std::string m = im.module;
    if (!m.empty() && m[0] == '.') {   // relative: one dot = this package, two = the parent ...
      size_t dots = m.find_first_not_of('.');
      if (dots == std::string::npos) dots = m.size();
      std::string base = dir_of(from);
      for (size_t k = 1; k < dots; ++k) base = dir_of(base);
      std::replace(base.begin(), base.end(), '/', '.');
      std::string rest = m.substr(dots);
      m = base.empty() ? rest : (rest.empty() ? base : base + "." + rest);
    }
    // "from shop import pricing": the member may itself be a module.
    if (!im.member.empty()) {
      if (auto it = py_modules_.find(m.empty() ? im.member : m + "." + im.member); it != py_modules_.end()) return it->second;
    }
    auto it = py_modules_.find(m);
    return it == py_modules_.end() ? "" : it->second;
  }
  if (lang == "javascript" || lang == "typescript" || lang == "tsx") {
    if (im.module.empty() || im.module[0] != '.') return "";   // a package from node_modules
    std::string p = join_dir(dir_of(from), im.module);
    if (p.empty()) return "";
    for (const char* ext : {"", ".ts", ".tsx", ".js", ".jsx", ".mjs", ".cjs", ".mts", "/index.ts", "/index.tsx", "/index.js", "/index.jsx"}) {
      if (exists_.count(p + ext)) return p + ext;
    }
    // "./util.js" written for a TypeScript file util.ts
    size_t dot = p.rfind('.');
    if (dot != std::string::npos && dot > p.rfind('/') + 1) {
      std::string stem = p.substr(0, dot);
      for (const char* ext : {".ts", ".tsx"}) if (exists_.count(stem + ext)) return stem + ext;
    }
    return "";
  }
  if (lang == "java") {
    auto it = java_classes_.find(im.module);
    return it == java_classes_.end() ? "" : it->second;
  }
  if (lang == "cpp") {
    if (im.module.empty()) return "";
    std::string local = join_dir(dir_of(from), im.module);
    if (!local.empty() && exists_.count(local)) return local;
    if (auto it = by_basename_.find(base_of(im.module)); it != by_basename_.end()) {
      for (const std::string& p : it->second) {
        if (p == im.module || (p.size() > im.module.size() && p.compare(p.size() - im.module.size(), im.module.size(), im.module) == 0 &&
                               p[p.size() - im.module.size() - 1] == '/')) {
          return p;
        }
      }
    }
    return "";
  }
  return "";   // Go imports name folders, see go_dir()
}

Resolver::Result Resolver::resolve(size_t from, const std::string& name) const {
  const SymEntry& u = ci_.syms[from];
  Result r;
  if (u.lang == "java" || u.lang == "cpp") {   // an implicit this: members of the enclosing class
    std::string cls = container_of(from);
    if (!cls.empty()) {
      r.defs = members_of(u.path, cls, name);
      if (r.defs.empty()) {
        for (const std::string& f : visible_files(u.path)) {
          std::vector<size_t> m = members_of(f, cls, name);
          r.defs.insert(r.defs.end(), m.begin(), m.end());
        }
      }
      if (!r.defs.empty()) return r.known = true, r;
    }
  }
  r.defs = named_in(u.path, name, true);
  if (!r.defs.empty()) return r.known = true, r;
  if (auto imps = ci_.imports_by_path.find(u.path); imps != ci_.imports_by_path.end()) {
    for (size_t k : imps->second) {
      const ImportEntry& im = ci_.imports[k];
      if (im.alias != name) continue;
      r.known = true;
      std::string file = import_target(u.path, im);
      if (file.empty()) return r;   // from outside the repository
      if (u.lang == "python") {
        // A module bound to the name (import a.b / from a import b where b is a module) is not a definition.
        if (im.member.empty() || stem_of(file) == im.member || (stem_of(file) == "__init__" && base_of(dir_of(file)) == im.member)) return r;
        r.defs = named_in(file, im.member, true);
      } else if (u.lang == "java") {
        r.defs = named_in(file, im.member.empty() ? name : im.member, true);
      } else if (im.member.empty() || im.member == "default") {
        r.defs = named_in(file, name, true);   // namespace or default import: the alias usually matches the export
      } else {
        r.defs = named_in(file, im.member, true);
      }
      return r;
    }
  }
  for (const std::string& f : visible_files(u.path)) {
    std::vector<size_t> d = named_in(f, name, true);
    r.defs.insert(r.defs.end(), d.begin(), d.end());
  }
  r.known = !r.defs.empty();
  return r;
}

Resolver::Result Resolver::resolve_member(size_t from, const std::string& obj, const std::string& member) const {
  const SymEntry& u = ci_.syms[from];
  Result r;
  if (obj == "self" || obj == "this" || obj == "cls") {
    // The nearest enclosing type.
    std::string sep = sep_for(u.lang);
    std::string cls = container_of(from);
    while (!cls.empty()) {
      std::vector<size_t> m = members_of(u.path, cls, member);
      if (m.empty()) {
        for (const std::string& f : visible_files(u.path)) {
          std::vector<size_t> mm = members_of(f, cls, member);
          m.insert(m.end(), mm.begin(), mm.end());
        }
      }
      if (!m.empty()) return r.known = true, r.defs = m, r;
      size_t p = cls.rfind(sep);
      cls = p == std::string::npos ? "" : cls.substr(0, p);
    }
    return r;   // inherited, or set at run time: unknown
  }
  if (auto imps = ci_.imports_by_path.find(u.path); imps != ci_.imports_by_path.end()) {
    for (size_t k : imps->second) {
      const ImportEntry& im = ci_.imports[k];
      if (im.alias != obj) continue;
      r.known = true;
      if (u.lang == "go") {   // pkg.Name: top-level definitions of the package folder
        std::string dir;
        if (!go_module_.empty() && im.module.rfind(go_module_ + "/", 0) == 0) dir = im.module.substr(go_module_.size() + 1);
        else if (!go_module_.empty() && im.module == go_module_) dir = "";
        else return r;   // standard library or another module
        if (auto it = dirs_.find(dir); it != dirs_.end()) {
          for (const std::string& f : it->second) {
            std::vector<size_t> d = named_in(f, member, true);
            r.defs.insert(r.defs.end(), d.begin(), d.end());
          }
        }
        return r;
      }
      std::string file = import_target(u.path, im);
      if (file.empty()) return r;   // outside the repository
      bool whole_module = im.member.empty() || (u.lang == "python" && (stem_of(file) == im.member ||
                                                 (stem_of(file) == "__init__" && base_of(dir_of(file)) == im.member)));
      if (whole_module) r.defs = named_in(file, member, true);                       // module.function
      else r.defs = members_of(file, im.member == "default" ? obj : im.member, member);   // Class.member
      return r;
    }
  }
  // A variable whose type the code states: b.total() with "const B& b".
  if (auto vt = u.var_types.find(obj); vt != u.var_types.end()) {
    bool found_type = false;
    r.defs = members_of_type(u.path, vt->second, member, found_type);
    r.known = !r.defs.empty() || !found_type;   // a type outside the repository (std::string) is known too
    if (r.known) return r;
    r.defs.clear();
  }
  // A class of this file or a visible one: Class.member (static access, enum values, nested types).
  std::vector<std::string> files = visible_files(u.path);
  files.insert(files.begin(), u.path);
  for (const std::string& f : files) {
    std::vector<size_t> d = members_of(f, obj, member);
    r.defs.insert(r.defs.end(), d.begin(), d.end());
  }
  r.known = !r.defs.empty();
  return r;   // otherwise a local variable or parameter: its type is unknown
}

std::vector<size_t> Resolver::members_of_type(const std::string& from_path, const std::string& type,
                                              const std::string& member, bool& found_type) const {
  std::vector<size_t> out;
  auto it = types_by_name_.find(type);
  found_type = it != types_by_name_.end();
  if (!found_type) return out;
  std::vector<std::string> visible = visible_files(from_path);
  visible.push_back(from_path);
  const std::string family = lang_family(language_for_path(from_path) ? language_for_path(from_path)->name : "");
  std::vector<size_t> classes;
  for (size_t c : it->second) {   // visible classes first; other files only if none is visible
    if (std::find(visible.begin(), visible.end(), ci_.syms[c].path) != visible.end()) classes.push_back(c);
  }
  if (classes.empty()) {
    for (size_t c : it->second) {
      if (lang_family(ci_.syms[c].lang) == family) classes.push_back(c);
    }
  }
  for (size_t c : classes) {
    const SymEntry& cls = ci_.syms[c];
    std::vector<std::string> files = visible_files(cls.path);   // C++: the .cpp next to the header
    files.insert(files.begin(), cls.path);
    for (const std::string& f : files) {
      for (size_t m : members_of(f, cls.qname, member)) {
        if (std::find(out.begin(), out.end(), m) == out.end()) out.push_back(m);
      }
    }
  }
  return out;
}

Resolver::Link Resolver::refers_to(size_t user, size_t def) const {
  const SymEntry& u = ci_.syms[user];
  const std::string name = last_name_part(ci_.syms[def].name);
  bool no = false, unknown = false, via_member = false;
  for (const std::string& m : u.members) {
    size_t p = m.rfind("::");
    size_t sep_len = 2;
    if (p == std::string::npos) p = m.rfind('.'), sep_len = 1;
    if (p == std::string::npos || m.substr(p + sep_len) != name) continue;
    via_member = true;
    Result r = resolve_member(user, m.substr(0, p), name);
    if (!r.known) unknown = true;
    else if (contains(r.defs, def)) return Link::Yes;
    else no = true;
  }
  if (!via_member && std::find(u.uses.begin(), u.uses.end(), name) != u.uses.end()) {
    Result r = resolve(user, name);
    if (!r.known) unknown = true;
    else if (contains(r.defs, def)) return Link::Yes;
    else no = true;
  }
  // Used through an import alias: "from .other import helper as other_helper; other_helper()".
  if (auto imps = ci_.imports_by_path.find(u.path); imps != ci_.imports_by_path.end()) {
    for (size_t k : imps->second) {
      const ImportEntry& im = ci_.imports[k];
      if (im.member != name || im.alias == name || im.alias.empty() || im.alias == "*") continue;
      if (std::find(u.uses.begin(), u.uses.end(), im.alias) == u.uses.end()) continue;
      Result r = resolve(user, im.alias);
      if (!r.known) unknown = true;
      else if (contains(r.defs, def)) return Link::Yes;
      else no = true;
    }
  }
  if (unknown) return Link::Unknown;
  return no ? Link::No : Link::Unknown;
}

}  // namespace hx
