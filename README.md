# hxast

hxast keeps an index of a git repository's syntax trees. When you commit, it parses only the files that changed. You can browse the trees in a web page, ask a bot about the code, or let Claude Code query the index over MCP.

It handles Python, C/C++, JavaScript, TypeScript, Java and Go, and is written in C++20 with tree-sitter.

## Quick start

You need CMake, a C++20 compiler, OpenSSL and zlib. The first configure downloads tree-sitter and its grammars.

```bash
cmake -S ast_v2 -B ast_v2/build
cmake --build ast_v2/build -j
ast_v2/build/hxast serve --open
```

Type a folder or an `https://` git URL into the page to index it. The bot needs a Gemini or Claude API key; everything else works without one.

From the command line:

```bash
hxast update                                    # index the current commit
hxast changes                                   # functions and classes this commit touched
hxast history shop/pricing.py bulk_discount     # commits that changed one function
hxast context "who calls bulk_discount?"        # code the bot would be given, no model needed
```

## Why syntax trees

A bot that searches a repository as text spends many calls finding the right code. hxast already knows where each function is defined and what calls it, so it can send the relevant source with the question. On the 30 test questions for the sample repository, the code it picks contains every fact needed, using about 280 tokens per question. You can rerun that check without an API key; see [Measuring](ast_v2/README.md#measuring).

## What's in this repository

| Folder | Contents |
| :-- | :-- |
| [`ast_v2/`](ast_v2) | The current version. Its [README](ast_v2/README.md) covers every feature and setting, and [DESIGN.md](ast_v2/DESIGN.md) explains the internals |
| `ast_v1/`, `ast_v0/` | Earlier versions, kept for comparison |
| `src/`, `include/` | [Helios](https://github.com/Adith1000/Helios-DAG-Engine), the task engine that runs the indexing jobs |

## Tests

```bash
ctest --test-dir ast_v2/build --output-on-failure
```

GitHub Actions runs the same tests on Linux and macOS.

## Limits

- Only commits are indexed, not uncommitted edits.
- Calls through dynamic imports, reflection or macros aren't followed.
- When the code doesn't state a value's type, a method call is linked by name only, and marked that way.
