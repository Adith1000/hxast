#include "ast.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <stdexcept>
#include <string>

#include <tree_sitter/api.h>

extern "C" {
const TSLanguage* tree_sitter_python(void);
const TSLanguage* tree_sitter_cpp(void);
const TSLanguage* tree_sitter_javascript(void);
const TSLanguage* tree_sitter_typescript(void);
const TSLanguage* tree_sitter_tsx(void);
const TSLanguage* tree_sitter_java(void);
const TSLanguage* tree_sitter_go(void);
}

namespace hx {
namespace {

constexpr int kMaxDepth = 400;        // deeper nodes are cut off, which keeps recursion bounded
constexpr size_t kMaxLeafText = 120;  // bytes of source text kept for each leaf node

// Length of the valid UTF-8 sequence starting at s[i], or 0 if it is not valid.
size_t utf8_len(std::string_view s, size_t i) {
  unsigned char c = static_cast<unsigned char>(s[i]);
  size_t len = 0;
  if (c >= 0xC2 && c <= 0xDF) len = 2;
  else if (c >= 0xE0 && c <= 0xEF) len = 3;
  else if (c >= 0xF0 && c <= 0xF4) len = 4;
  else return 0;
  if (i + len > s.size()) return 0;
  for (size_t k = 1; k < len; ++k) {
    if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return 0;
  }
  unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
  if (c == 0xE0 && c1 < 0xA0) return 0;  // overlong
  if (c == 0xED && c1 > 0x9F) return 0;  // surrogate
  if (c == 0xF0 && c1 < 0x90) return 0;  // overlong
  if (c == 0xF4 && c1 > 0x8F) return 0;  // beyond U+10FFFF
  return len;
}

// Appends s as a JSON string. Invalid UTF-8 becomes U+FFFD so the output is always valid JSON.
void json_str(std::string& out, std::string_view s) {
  out.push_back('"');
  for (size_t i = 0; i < s.size();) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
      switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
          if (c < 0x20) {
            char b[8];
            std::snprintf(b, sizeof b, "\\u%04x", c);
            out += b;
          } else {
            out.push_back(static_cast<char>(c));
          }
      }
      ++i;
      continue;
    }
    size_t len = utf8_len(s, i);
    if (len == 0) {
      out += "\\ufffd";
      ++i;
    } else {
      out.append(s.substr(i, len));
      i += len;
    }
  }
  out.push_back('"');
}

void emit(std::string& out, TSNode node, const char* field, std::string_view src, int depth) {
  uint32_t start = ts_node_start_byte(node);
  uint32_t end = ts_node_end_byte(node);
  out += "{\"t\":";
  json_str(out, ts_node_type(node));
  out += ",\"s\":" + std::to_string(start) + ",\"e\":" + std::to_string(end);
  if (field) {
    out += ",\"f\":";
    json_str(out, field);
  }
  // A missing or broken punctuation token (an unnamed child, which is not stored) marks its parent instead,
  // so every syntax error keeps a place in the stored tree.
  bool err = ts_node_is_error(node) || ts_node_is_missing(node);
  for (uint32_t i = 0, n = ts_node_child_count(node); !err && i < n; ++i) {
    TSNode ch = ts_node_child(node, i);
    if (!ts_node_is_named(ch) && (ts_node_is_missing(ch) || ts_node_is_error(ch))) err = true;
  }
  if (err) out += ",\"err\":true";

  bool has_named_child = false;
  if (depth >= kMaxDepth) {
    if (ts_node_named_child_count(node) > 0) {
      out += ",\"trunc\":true";
      has_named_child = true;  // not a leaf, so no text
    }
  } else {
    TSTreeCursor cur = ts_tree_cursor_new(node);
    if (ts_tree_cursor_goto_first_child(&cur)) {
      do {
        TSNode child = ts_tree_cursor_current_node(&cur);
        if (!ts_node_is_named(child)) continue;
        out += has_named_child ? "," : ",\"c\":[";
        has_named_child = true;
        emit(out, child, ts_tree_cursor_current_field_name(&cur), src, depth + 1);
      } while (ts_tree_cursor_goto_next_sibling(&cur));
      if (has_named_child) out += "]";
    }
    ts_tree_cursor_delete(&cur);
  }
  if (!has_named_child && end > start && end <= src.size()) {
    size_t len = std::min<size_t>(end - start, kMaxLeafText);
    out += ",\"x\":";
    json_str(out, src.substr(start, len));
  }
  out += "}";
}

std::string lower_ext(std::string_view path) {
  size_t slash = path.find_last_of('/');
  std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
  size_t dot = name.find_last_of('.');
  if (dot == std::string_view::npos) return {};
  std::string ext(name.substr(dot));
  std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
  return ext;
}

}  // namespace

const Language* language_by_name(std::string_view name) {
  static const Language table[] = {
      {"python", tree_sitter_python()},         {"cpp", tree_sitter_cpp()},
      {"javascript", tree_sitter_javascript()}, {"typescript", tree_sitter_typescript()},
      {"tsx", tree_sitter_tsx()},               {"java", tree_sitter_java()},
      {"go", tree_sitter_go()},
  };
  for (const auto& l : table) {
    if (name == l.name) return &l;
  }
  return nullptr;
}

const Language* language_for_path(std::string_view path) {
  std::string ext = lower_ext(path);
  if (ext == ".py" || ext == ".pyi") return language_by_name("python");
  // Plain C is parsed with the C++ grammar; it accepts nearly all C.
  static const char* cpp_ext[] = {".c", ".h", ".cc", ".cpp", ".cxx", ".hh", ".hpp", ".hxx"};
  for (const char* e : cpp_ext) {
    if (ext == e) return language_by_name("cpp");
  }
  if (ext == ".js" || ext == ".mjs" || ext == ".cjs" || ext == ".jsx") return language_by_name("javascript");
  if (ext == ".ts" || ext == ".mts" || ext == ".cts") return language_by_name("typescript");
  if (ext == ".tsx") return language_by_name("tsx");
  if (ext == ".java") return language_by_name("java");
  if (ext == ".go") return language_by_name("go");
  return nullptr;
}

std::string lang_family(std::string_view lang) {
  if (lang == "javascript" || lang == "typescript" || lang == "tsx") return "js";
  return std::string(lang);
}

std::string skipped_ast_json(std::string_view reason) {
  std::string out = "{\"v\":1,\"skipped\":";
  json_str(out, reason);
  out += "}";
  return out;
}

bool is_skipped_ast(std::string_view json) { return json.rfind("{\"v\":1,\"skipped\"", 0) == 0; }

AstBuilder::AstBuilder() : parser_(ts_parser_new()) {}

AstBuilder::~AstBuilder() { ts_parser_delete(parser_); }

std::string AstBuilder::build(const Language& lang, std::string_view source) {
  if (!ts_parser_set_language(parser_, lang.ts)) {
    throw std::runtime_error(std::string("grammar for ") + lang.name + " is incompatible with this tree-sitter");
  }
  TSTree* tree = ts_parser_parse_string(parser_, nullptr, source.data(), static_cast<uint32_t>(source.size()));
  if (!tree) throw std::runtime_error("tree-sitter returned no tree");
  TSNode root = ts_tree_root_node(tree);

  std::string out;
  out.reserve(source.size() * 6 + 128);
  out += "{\"v\":1,\"lang\":";
  json_str(out, lang.name);
  out += ",\"bytes\":" + std::to_string(source.size());
  out += ts_node_has_error(root) ? ",\"error\":true" : ",\"error\":false";
  out += ",\"root\":";
  emit(out, root, nullptr, source, 0);
  out += "}";
  ts_tree_delete(tree);
  return out;
}

}  // namespace hx
