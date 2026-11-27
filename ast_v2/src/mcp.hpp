#pragma once
// hxast as an MCP server (Model Context Protocol, stdio transport): any MCP client — Claude Code, Claude
// Desktop, an IDE — gets the repository bot's read-only tools plus get_context, the AST-picked code for a
// question. One JSON-RPC 2.0 message per line on stdin and stdout; logs go to stderr.
//
//   claude mcp add hxast -- /path/to/hxast -C /path/to/repo mcp
//
// Every call works on the latest commit (HEAD, or --rev), indexing it first if needed; that is cheap because
// only changed files are parsed. Uncommitted edits are not in the index.
#include <iosfwd>
#include <string>

#include "git.hpp"

namespace hx {

int run_mcp(const Repo& repo, const std::string& rev, unsigned jobs, const std::string& pipeline_id, std::istream& in,
            std::ostream& out);

}  // namespace hx
