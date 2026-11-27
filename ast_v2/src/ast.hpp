#pragma once
// Turns source text into the stored AST (JSON, named nodes only) using tree-sitter.
#include <string>
#include <string_view>

struct TSLanguage;
struct TSParser;

namespace hx {

struct Language {
  const char* name;       // "python", "cpp", "javascript", "typescript", "tsx", "java", "go"
  const TSLanguage* ts;
};

// Picks a language from the file name; nullptr if the file type is not supported.
//   python: .py .pyi   cpp: .c .h .cc .cpp .cxx .hh .hpp .hxx   javascript: .js .mjs .cjs .jsx
//   typescript: .ts .mts .cts   tsx: .tsx   java: .java   go: .go
const Language* language_for_path(std::string_view path);
const Language* language_by_name(std::string_view name);
// Languages whose code can call each other by name: JavaScript, TypeScript and TSX are one family ("js").
std::string lang_family(std::string_view lang);

// JSON stored in place of an AST when a file is not parsed ("too_large", "binary").
std::string skipped_ast_json(std::string_view reason);
bool is_skipped_ast(std::string_view json);

// Owns one tree-sitter parser. Not thread-safe: use one per thread.
class AstBuilder {
 public:
  AstBuilder();
  ~AstBuilder();
  AstBuilder(const AstBuilder&) = delete;
  AstBuilder& operator=(const AstBuilder&) = delete;

  // Output depends only on the arguments, so identical input gives identical bytes.
  //   {"v":1,"lang":"python","bytes":31,"error":false,
  //    "root":{"t":"module","s":0,"e":31,"c":[{"t":"identifier","s":4,"e":7,"x":"add","f":"name"}, ...]}}
  // t = node type, s/e = byte range, f = field name in its parent, x = text of leaf nodes,
  // err = syntax error or missing token, trunc = children omitted beyond the depth limit.
  std::string build(const Language& lang, std::string_view source);

 private:
  struct TSParser* parser_;
};

}  // namespace hx
