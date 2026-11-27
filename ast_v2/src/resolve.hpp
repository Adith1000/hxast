#pragma once
// Precise links: which definition a name in a function body refers to, following the imports and scoping
// rules of each language instead of matching the name alone.
//   Python   modules map to files (shop.pricing -> shop/pricing.py, relative imports, from-imports, aliases);
//            self.x -> a member of the same class
//   JS / TS  "./util" -> util.ts / util.js / util/index.ts ...; named, default and namespace imports
//   Java     package + class names; same-package files are visible; wildcard imports
//   Go       import paths -> package folders (using go.mod's module path); same-folder files are visible
//   C / C++  #include "x.h" -> the header, plus the source file with the same name next to it
// When the code does not say (a method called on a local variable: model.forward()), the answer is
// "unknown" and callers fall back to matching by name.
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "repo_service.hpp"

namespace hx {

class Resolver {
 public:
  // `paths`: every indexed file of the commit; `go_module`: the module path in go.mod ("" if none).
  Resolver(std::shared_ptr<const CommitIndex> ci, const std::vector<std::string>& paths, const std::string& go_module);

  struct Result {
    std::vector<size_t> defs;   // entries of CommitIndex::syms
    bool known = false;         // the code says what the name is (defs may still be empty: something outside the repo)
  };
  // A plain name used in the body of definition `from` ("bulk_discount").
  Result resolve(size_t from, const std::string& name) const;
  // A member use "obj.member" in the body of `from` ("pricing.bulk_discount", "self.items", "fmt.Println").
  Result resolve_member(size_t from, const std::string& obj, const std::string& member) const;

  enum class Link { Yes, No, Unknown };
  // Does function `user` refer to definition `def` (by a plain name or a member use)?
  Link refers_to(size_t user, size_t def) const;

  // The file an import of `from_path` points to ("" if it is outside the repository or unknown).
  std::string import_target(const std::string& from_path, const ImportEntry& im) const;

 private:
  std::vector<size_t> named_in(const std::string& path, const std::string& name, bool top_only) const;
  std::vector<size_t> members_of(const std::string& path, const std::string& class_q, const std::string& name) const;
  std::string container_of(size_t sym) const;   // "Cart" for Cart.subtotal
  std::vector<std::string> visible_files(const std::string& path) const;   // besides the file itself
  // Members named `member` of the classes named `type` (preferring classes visible from `from_path`).
  // `found_type` tells whether such a class exists in the repository at all.
  std::vector<size_t> members_of_type(const std::string& from_path, const std::string& type, const std::string& member,
                                      bool& found_type) const;

  std::shared_ptr<const CommitIndex> ci_holder_;
  const CommitIndex& ci_;
  std::string sep_for(const std::string& lang) const { return lang == "cpp" ? "::" : "."; }
  std::unordered_map<std::string, std::string> py_modules_;     // "shop.pricing" -> "shop/pricing.py"
  std::unordered_map<std::string, std::string> java_classes_;   // "com.shop.Main" -> "app/Main.java"
  std::unordered_map<std::string, std::vector<std::string>> java_packages_;   // "com.shop" -> files
  std::unordered_map<std::string, std::vector<std::string>> dirs_;            // folder -> files in it
  std::unordered_map<std::string, std::vector<std::string>> by_basename_;     // "ledger.hpp" -> paths
  std::unordered_map<std::string, bool> exists_;
  std::unordered_map<std::string, std::vector<size_t>> types_by_name_;   // "Ledger" -> classes/structs named so
  std::string go_module_;
};

}  // namespace hx
