# hxast v1

An AST index of a git repository that updates itself on every commit and parses only what changed,
with a web UI to explore the syntax trees and a bot (Gemini free tier or Claude) that answers questions
about the repository.

**New in v1:** before the bot asks the model anything, the AST index picks the code the question is about
and attaches it as source lines within a token budget:
- full source for the code the question is about;
- signatures for what it uses;
- the lines where it is used;
- names only for the rest.

The model starts with the right code instead of searching for it. `ast_v0/` is the previous version.

```bash
cmake -S ast_v1 -B ast_v1/build        # downloads tree-sitter + Python/C++ grammars (pinned, shallow)
cmake --build ast_v1/build -j
ctest --test-dir ast_v1/build --output-on-failure    # CLI test + web server test (mock Claude and Gemini APIs)
```

## The web UI

```bash
ast_v1/build/hxast serve --open
```

With no key in the environment, `serve` asks for one. Paste a Gemini key (free at
https://aistudio.google.com/apikey) or a Claude key; nothing is shown while you paste. It then checks the
key with Gemini before starting. If the key is rejected, the bot is off and the page says why; everything else
still works. `serve` prints a link like `http://127.0.0.1:8787/?t=...` and opens it. Enter a folder on this
computer or an `https://` git URL and the repository is indexed straight away.

* **Files / Symbols / History** on the left. Symbols searches every definition in the repository;
  History lists commits (indexed or not) and what each one changed.
* **Syntax tree and source side by side.** Click a node and its source range lights up. Click in
  the source and the smallest node covering that spot is selected. Syntax errors are marked.
* **Auto-index on commit** installs git hooks; the page notices new commits and shows what was
  parsed versus reused ("parsed 1, reused 119, 28 ms").
* **The bot** is specific to the open repository and commit.
  * Each question goes out with a **context pack**. The chat shows it as "Context sent: 5 items · 274 of
    6,000 tokens"; open it to see what was sent.
  * **Ask the bot about this** on a selected node makes that code the focus of the next question.
  * The model can also call read-only tools: `list_files`, `file_overview`, `get_ast`, `find_symbol`,
    `find_users`, `find_importers`, `read_file`, `search_text`, `recent_commits`, `changed_files`.
  * Answers cite `path:line`, and the citations are links into the code.
  * A question gets at most 2 model calls by default (`HXAST_MAX_CALLS`). The first gets the code picked from
    the AST and may ask for one round of lookups; the second has tools switched off, so it always answers. The server prints one line per question: context
    size, model calls, tools used.
  * If the default Gemini model isn't available to your key, `serve` switches to the best available Flash
    model and says so.
  * Without a key, everything else still works.

### Choosing the model provider

| Environment variable | Meaning |
|---|---|
| `GEMINI_API_KEY` (or `GOOGLE_API_KEY`) | Gemini API key. A free key works. Default model `gemini-3.8-flash` |
| `ANTHROPIC_API_KEY` | Claude API key (paid). Default model `claude-opus-5-5` |
| `HXAST_PROVIDER` | `gemini` or `anthropic`. If unset, Claude is used when both keys exist |
| `HXAST_MODEL` | Model for the provider in use, e.g. `gemini-3.5-flash-lite` for a lighter free-tier model |
| `HXAST_EFFORT`, `HXAST_FALLBACKS=0` | Claude only: reasoning effort; turn off server-side refusal fallbacks |
| `HXAST_CONTEXT` | `hybrid` (default: context pack + tools), `pack` (context pack only, one model call), `tools` (tools only, like v0) |
| `HXAST_CONTEXT_TOKENS` | Budget of one context pack (default 6000) |
| `HXAST_MAX_CALLS` | Model calls per question, 1–12 (default 2). The last one may not use tools, so it must answer. Raise it for questions that need longer searches |
| `GEMINI_BASE_URL`, `ANTHROPIC_BASE_URL`, `HXAST_HOME` | Test endpoints; clone cache (default `~/.hxast`) |

The key is read by the server, sent only to the provider's API host, and never reaches the browser.

**Gemini free tier, three things to know.**
1. Google says free-tier content is used to improve its products. The prompts the bot sends, which include
   snippets of the repository, are therefore not private. The UI shows a note when Gemini is in use.
2. Free keys have per-minute and per-day request limits (see https://aistudio.google.com/rate-limit). A
   question in `tools` mode can take several model calls; the context pack often saves some of them. hxast
   waits out short limits and says so, and reports a used-up quota plainly.
3. Model names change. If Gemini answers "unknown model", set `HXAST_MODEL`.

Safety of the local server: it listens on 127.0.0.1 only, checks the `Host` header, requires a
random per-run token on every API call, and only reads (the one write is the index inside the
repository's `.git` folder, plus hooks when you click the button). Git is run with config that
could execute programs switched off.

For how it is built inside (every file, data format, API route and technology), see [DESIGN.md](DESIGN.md).

## Quick start

```bash
bash ast_v1/tests/sample_repo.sh ~/hxast-sample   # a small repository with known contents (5 commits)
ast_v1/build/hxast doctor ~/hxast-sample          # checks git, the key, the network and the model, and indexes it
ast_v1/build/hxast serve --open                   # then type ~/hxast-sample in the Open box
```

In the page, ask "Who calls bulk_discount?" and open "Context sent" to see the code the AST picked. Any public
repository works the same way: type its `https://github.com/...` URL in the Open box. Try
`https://github.com/karpathy/nanoGPT` and ask "How does CausalSelfAttention work?". To see the incremental
part, make a commit in the sample repository with
`bash ast_v1/tests/sample_repo.sh --new-commit ~/hxast-sample` after clicking "Auto-index on commit". The page
shows that one file was parsed and the rest reused.

## Measuring the bot

```bash
bash ast_v1/tests/sample_repo.sh /tmp/hx-sample                                # the repo the questions are about
bash ast_v1/tests/eval/coverage.sh ast_v1/build/hxast /tmp/hx-sample           # no key needed
GEMINI_API_KEY=... bash ast_v1/tests/eval/run_eval.sh ast_v1/build/hxast /tmp/hx-sample
```

The two scripts measure different things:
- **`coverage.sh`** checks, for 30 questions with known answers, whether the context pack itself holds the
  facts the answer needs (28/30 today).
- **`run_eval.sh`** asks the same questions to the real model in `tools`, `pack` and `hybrid` mode. It prints
  correct answers, tokens, model calls and time per mode. On a free key it spaces the questions 6 seconds
  apart (`HXAST_EVAL_SLEEP`); all three modes take about 15–20 minutes.

## The command line

```bash
hxast install-hook      # index after every commit, merge and amend
hxast update            # index HEAD now (first run parses everything)
hxast show src/app.py   # AST outline
hxast context "Who calls bulk_discount?"   # the code the bot would get for a question (no model needed)
hxast status
hxast verify            # re-parse from scratch and compare with the index
hxast doctor [folder]   # pre-flight check: git, key, network, model (one tiny question), and the folders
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
   Each file also gets a symbol list read off its tree: definitions with their signatures and doc lines, the
   names each function body uses, and imports.
4. A snapshot (path to content id for this commit) is written last, so a crash never leaves a
   snapshot that points at a missing AST.
5. For a question, the context builder finds what it is about. It looks at the UI selection, files and
   folders named in the question, definition names, and words inside names, then falls back to a text
   search. It adds what that code uses and where it is used, and fills the token budget from the best match
   down.

The index is plain files in `<git dir>/hxast/`. Changing the tree-sitter or grammar version, or
the index schema (the string in `CMakeLists.txt`), makes the next run drop the old index.

## Limits (on purpose)

- Listing the commit is O(files) every time; only parsing is O(changed).
- Python and C/C++ only. `.c` files use the C++ grammar. Heavy macro or template code can produce
  ERROR nodes (the UI marks them); `nlohmann/json.hpp` is an example.
- Files over 1 MiB and binary files are recorded as skipped, not parsed.
- No parse timeout, no locking if two updates run at the same moment.
- The context builder links functions by name only (same-named functions are not told apart), matches
  question words literally, and has no commit history in its packs yet.
- The bot's answers are only as good as its context and tools, and the smaller free-tier models are
  weaker at multi-step lookups than Claude. Calls are not streamed, so a long answer arrives all at once.
- Single machine. Parsing as Helios tasks comes later.
