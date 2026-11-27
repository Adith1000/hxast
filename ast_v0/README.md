# hxast v0

An AST index of a git repository that updates itself on every commit and parses only what changed,
with a web UI to explore the syntax trees and a bot (Gemini free tier or Claude) that answers questions
about the repository.

```bash
cmake -S ast_v0 -B ast_v0/build        # downloads tree-sitter + Python/C++ grammars (pinned, shallow)
cmake --build ast_v0/build -j
ctest --test-dir ast_v0/build --output-on-failure    # CLI test + web server test (mock Claude and Gemini APIs)
```

## The web UI

```bash
GEMINI_API_KEY=... ast_v0/build/hxast serve --open      # free tier: key from https://aistudio.google.com/apikey
ANTHROPIC_API_KEY=... ast_v0/build/hxast serve --open   # or Claude
```

`serve` prints a link like `http://127.0.0.1:8787/?t=...` and opens it. Enter a folder on this
computer or an `https://` git URL and the repository is indexed straight away.

* **Files / Symbols / History** on the left. Symbols searches every definition in the repository;
  History lists commits (indexed or not) and what each one changed.
* **Syntax tree and source side by side.** Click a node and its source range lights up. Click in
  the source and the smallest node covering that spot is selected. Syntax errors are marked.
* **Auto-index on commit** installs git hooks; the page notices new commits and shows what was
  parsed versus reused ("parsed 1, reused 119, 28 ms").
* **The bot** is specific to the open repository and commit. The model answers by calling read-only
  tools: `list_files`, `file_overview`, `get_ast`, `find_symbol`, `find_importers`, `read_file`,
  `search_text`, `recent_commits`, `changed_files`. Answers cite `path:line`, and the citations are
  links into the code. Without a key everything else still works.

### Choosing the model provider

| Environment variable | Meaning |
|---|---|
| `GEMINI_API_KEY` (or `GOOGLE_API_KEY`) | Gemini API key. A free key works. Default model `gemini-3.8-flash` |
| `ANTHROPIC_API_KEY` | Claude API key (paid). Default model `claude-opus-5-5` |
| `HXAST_PROVIDER` | `gemini` or `anthropic`. If unset, Claude is used when both keys exist |
| `HXAST_MODEL` | Model for the provider in use, e.g. `gemini-3.5-flash-lite` for a lighter free-tier model |
| `HXAST_EFFORT`, `HXAST_FALLBACKS=0` | Claude only: reasoning effort; turn off server-side refusal fallbacks |
| `GEMINI_BASE_URL`, `ANTHROPIC_BASE_URL`, `HXAST_HOME` | Test endpoints; clone cache (default `~/.hxast`) |

The key is read by the server, sent only to the provider's API host, and never reaches the browser.

**Gemini free tier, three things to know.** (1) Google says free-tier content is used to improve its
products, so the prompts the bot sends, which include snippets of the repository, are not private;
the UI shows a note when Gemini is in use. (2) Free keys have per-minute and per-day request limits
(see https://aistudio.google.com/rate-limit). One question can take several model calls, so a busy
minute may hit the limit; hxast waits out short limits and says so, and reports a used-up quota
plainly. (3) Model names change; if Gemini answers "unknown model", set `HXAST_MODEL`.

Safety of the local server: it listens on 127.0.0.1 only, checks the `Host` header, requires a
random per-run token on every API call, and only reads (the one write is the index inside the
repository's `.git` folder, plus hooks when you click the button). Git is run with config that
could execute programs switched off.

For how it is built inside (every file, data format, API route and technology), see [DESIGN.md](DESIGN.md).

## The command line

```bash
hxast install-hook      # index after every commit, merge and amend
hxast update            # index HEAD now (first run parses everything)
hxast show src/app.py   # AST outline
hxast status
hxast verify            # re-parse from scratch and compare with the index
```

After a commit the hook prints something like:

```
hxast: 3a7f9c1  files=412  parsed=1  reused=411  changed=1  removed=0  9 ms
```

## How it works

1. `git ls-tree` lists every file of the commit with the id of its content (git's blob id).
2. Any content id without a stored AST is new work. Everything else is reused, including
   renamed files and reverted changes, because the AST is stored under the content id.
3. New content is read with `git cat-file --batch` and parsed with tree-sitter on a few threads.
   Each file also gets a symbol list (definitions and imports) read off its tree.
4. A snapshot (path to content id for this commit) is written last, so a crash never leaves a
   snapshot that points at a missing AST.

The index is plain files in `<git dir>/hxast/`. Changing the tree-sitter or grammar version, or
the index schema (the string in `CMakeLists.txt`), makes the next run drop the old index.

## Limits of v0 (on purpose)

- Listing the commit is O(files) every time; only parsing is O(changed).
- Python and C/C++ only. `.c` files use the C++ grammar. Heavy macro or template code can produce
  ERROR nodes (the UI marks them); `nlohmann/json.hpp` is an example.
- Files over 1 MiB and binary files are recorded as skipped, not parsed.
- No parse timeout, no locking if two updates run at the same moment.
- The bot's answers are only as good as its tool results, and the smaller free-tier models are
  weaker at multi-step lookups than Claude. Calls are not streamed, so a long answer arrives all at once.
- Single machine. Parsing becomes a Helios task in v1.
