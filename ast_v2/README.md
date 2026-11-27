# hxast v2

An AST index of a git repository that updates itself on every commit and parses only what changed, with a
web UI to explore the syntax trees, a bot (Gemini free tier or Claude) that answers questions about the
repository, and an MCP server so Claude Code and other MCP clients can use the same index.

**New in v2:**
- **Change awareness.** For every commit, hxast lists which functions, classes and fields were added, removed,
  modified, renamed or moved, with the changed lines (`hxast changes`). It can follow one definition back
  through history (`hxast history`). The bot gets this as context when a question asks "when", "why" or
  "which commit".
- **Precise links.** Callers and callees follow each language's imports and scoping rules. That covers
  Python modules and aliases, JS/TS relative paths, Java packages, Go module paths, C/C++ includes,
  `self`/`this`, and stated variable types. Two functions with the same name are told apart. Each link
  says whether it is `exact` or only `by name`.
- **Five more languages:** JavaScript, TypeScript/TSX, Java and Go, besides Python and C/C++.
- **Indexing runs on the Helios engine.** Parse batches, then a publish step, run as a Helios DAG with the
  Helios scheduler and thread pool. The file list comes from `git diff-tree` against the last indexed commit,
  so the work follows the size of the change. `hxast plan-helios` writes the same job for an unmodified
  Helios master and its workers.
- **Smaller index:** ASTs are stored zlib-compressed (5–7× smaller on the repositories measured). Snapshots are stored as changes to
  the previous one, with a full snapshot at least every 32 commits.
- **`hxast mcp`** (MCP server), **`hxast bench`** (real numbers for a repository) and **`serve --bind`** (for
  containers). There is also a Dockerfile and a GitHub Actions workflow.
- **Less noise in the context.** Everyday words in a question ("the cart *total*", "the *items*", "the
  *model*") no longer pull in unrelated code of the same name.

`ast_v0/` and `ast_v1/` are the previous versions, left unchanged.

```bash
cmake -S ast_v2 -B ast_v2/build        # downloads tree-sitter + 7 grammars (pinned, shallow)
cmake --build ast_v2/build -j
ctest --test-dir ast_v2/build --output-on-failure
```

The tests are `e2e`, `links`, `server` and `mcp`. A fifth, `cluster`, runs when ZeroMQ is installed
(`brew install zeromq cppzmq`, or `apt install libzmq3-dev cppzmq-dev`). It builds the Helios master and
worker and indexes a repository on a real cluster: one master and two workers on this machine.

## The web UI

```bash
ast_v2/build/hxast serve --open
```

With no key in the environment, `serve` asks for one. Paste a Gemini key (free at
https://aistudio.google.com/apikey) or a Claude key; nothing is shown while you paste. It then checks the
key with Gemini before starting. If the key is rejected, the bot is off and the page says why; everything else
still works. `serve` prints a link like `http://127.0.0.1:8787/?t=...` and opens it. Enter a folder on this
computer or an `https://` git URL and the repository is indexed straight away.

* **Files / Symbols / History** on the left. Symbols searches every definition in the repository.
  History lists commits (indexed or not) and, for each one, which **functions and classes** it added, removed,
  modified, renamed or moved, with the changed lines.
* **Syntax tree and source side by side.** Click a node and its source range lights up. Click in
  the source and the smallest node covering that spot is selected. Syntax errors are marked. **History of
  X** shows the commits that changed the definition under the cursor.
* **Auto-index on commit** installs git hooks; the page notices new commits and shows what was
  parsed versus reused ("parsed 1, reused 119, 28 ms").
* **The bot** is specific to the open repository and commit.
  * Each question goes out with a **context pack**. The chat shows it as "Context sent: 5 items · 274 of
    6,000 tokens"; open it to see what was sent.
  * **Ask the bot about this** on a selected node makes that code the focus of the next question.
  * The model can also call 13 read-only tools:
    - `list_files`, `file_overview`, `get_ast`, `find_symbol`;
    - `find_users` (exact or by name), `find_importers`;
    - `read_file`, `search_text`;
    - `recent_commits`, `changed_files`, `commit_changes`, `symbol_history`, `files_with_errors`.
  * Answers cite `path:line`, and the citations are links into the code.
  * A question gets at most 2 model calls by default (`HXAST_MAX_CALLS`). The first gets the code picked from
    the AST and may ask for one round of lookups. The second has tools switched off, so it always answers.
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
| `HXAST_MAX_CALLS` | Model calls per question, 1–12 (default 2). The last one may not use tools, so it must answer |
| `GEMINI_BASE_URL`, `ANTHROPIC_BASE_URL`, `HXAST_HOME` | Test endpoints; clone cache (default `~/.hxast`) |

The key is read by the server, sent only to the provider's API host, and never reaches the browser.

**Gemini free tier, three things to know.**
1. Google says free-tier content is used to improve its products. The prompts the bot sends, which include
   snippets of the repository, are therefore not private. The UI shows a note when Gemini is in use.
2. Free keys have per-minute and per-day request limits (see https://aistudio.google.com/rate-limit). hxast
   waits out short limits and says so, and reports a used-up quota plainly.
3. Model names change. If Gemini answers "unknown model", set `HXAST_MODEL`.
4. Models get overloaded ("This model is currently experiencing high demand"). hxast retries for about
   14 seconds and says so in the chat. If the model is still busy, or out of free quota, it answers with the
   next best Flash model your key can use, and says which. A model you set with `HXAST_MODEL` is never
   switched.

**Safety of the local server.**
- By default it listens on 127.0.0.1 only and checks the `Host` header.
- Every API call needs a random per-run token.
- It only reads. The one write is the index inside the repository's `.git` folder, plus hooks when you
  click the button.
- Git is run with the config settings that could execute programs switched off.
- With `--bind 0.0.0.0` (a container), the token alone guards the API. Anyone with the URL can open folders
  the server can read and use its key, so share it accordingly.

For how it is built inside (every file, data format, API route and technology), see [DESIGN.md](DESIGN.md).

## Use it from Claude Code (MCP)

```bash
claude mcp add hxast -- "$PWD/ast_v2/build/hxast" -C /path/to/repo mcp
```

The client gets `get_context`: the code a question is about, picked from the syntax trees within a token
budget. It also gets the bot's 13 tools, all read-only. Each call works on the repository's latest commit
and indexes it first if needed, which is cheap because only changed files are parsed. Uncommitted edits are
not in the index. No model key is needed: the MCP client brings its own model.

## Quick start

```bash
bash ast_v2/tests/sample_repo.sh ~/hxast-sample   # a small repository with known contents (5 commits)
ast_v2/build/hxast doctor ~/hxast-sample          # checks git, the key, the network and the model, and indexes it
ast_v2/build/hxast serve --open                   # then type ~/hxast-sample in the Open box
```

In the page, ask "Who calls bulk_discount?" or "Which commit fixed the bulk discount threshold?". Open
"Context sent" to see the code and history the AST picked. Any public repository works the same way: type
its `https://github.com/...` URL in the Open box. For example, try `https://github.com/karpathy/nanoGPT` and
ask "How does CausalSelfAttention work?".

## Docker

```bash
docker build -f ast_v2/Dockerfile -t hxast .        # from the repository root; runs every test inside
docker run --rm -p 8787:8787 -v "$PWD:/repos/helios" -e GEMINI_API_KEY hxast
docker run --rm -i -v "$PWD:/repos/helios" hxast -C /repos/helios mcp
```

For the first `docker run`, open the printed URL and give `/repos/helios` as the folder. The image also
contains the Helios `master_node` and `worker_node`.

## The command line

```bash
hxast install-hook      # index after every commit, merge and amend
hxast update            # index HEAD now (first run parses everything)
hxast show src/app.py   # AST outline
hxast changes           # functions and classes the last commit added / removed / modified / renamed / moved
hxast history shop/pricing.py bulk_discount   # the commits that changed one definition
hxast errors            # files with syntax errors
hxast context "Who calls bulk_discount?"      # the code the bot would get for a question (no model needed)
hxast status
hxast verify            # re-parse from scratch and compare with the index
hxast bench             # measure this repository (on a scratch index; the real one is untouched)
hxast doctor [folder]   # pre-flight check: git, key, network, model (one tiny question), and the folders
hxast mcp               # MCP server on stdin/stdout
```

After a commit the hook prints something like:

```
hxast: 3a7f9c1  files=412  parsed=1  reused=411  changed=1  removed=0  9 ms
```

### On a Helios cluster

```bash
hxast plan-helios /shared/job          # tasks.json + one script per task, for the commit at HEAD
SCRIPTS_DIR=/shared/job/scripts master_node /shared/job/tasks.json
MASTER_IP=<master address> worker_node # on each worker
```

The plan has N parse tasks, then `publish`, which depends on all of them. Workers need the repository and
hxast at the same paths, for example on a shared disk. Helios lets the dependents of a failed task run
anyway, so `publish` checks that every AST it needs is stored. If one is missing, it refuses, and the commit
stays unindexed.

## Measuring

```bash
hxast -C ~/some-repo bench                                                    # speed, storage, memory
bash ast_v2/tests/sample_repo.sh /tmp/hx-sample
bash ast_v2/tests/eval/coverage.sh ast_v2/build/hxast /tmp/hx-sample          # no key needed: 30/30 today
GEMINI_API_KEY=... bash ast_v2/tests/eval/run_eval.sh ast_v2/build/hxast /tmp/hx-sample
```

- `coverage.sh` checks whether the context pack itself holds the facts each answer needs. Today 30 of 30
  sample questions pass, at about 280 tokens per pack, and 12 of 12 nanoGPT questions
  (`HXAST_EVAL_QUESTIONS=ast_v2/tests/eval/nanogpt_questions.json`).
- `run_eval.sh` asks the same questions to the real model in each context mode. It reports correct answers,
  tokens, model calls and time.

## How it works

1. **Plan.** The file list comes from `git diff-tree` against the last indexed commit, so its cost follows the
   change. With nothing indexed, `git ls-tree` lists the whole commit. Any content id (git's blob id) without
   a stored AST is new work. Everything else is reused, including renamed files and reverted changes,
   because the AST is stored under the content id.
2. **Parse on Helios.** The new contents are split into batches. The batches, then a publish task that
   depends on all of them, run as a Helios DAG: cycle check, priority order, thread pool. Each worker thread
   has its own `git cat-file --batch` reader and tree-sitter parser. Each file gets a compressed AST and a
   symbol list: definitions with qualified names, fingerprints, signatures, doc comments, the names and
   `obj.member` uses in each body, stated variable types, and imports.
3. **Publish.** The snapshot (path to content id for this commit, stored as changes when they are small) is
   written last. A crash never leaves a snapshot that points at a missing AST.
4. **Changes.** `git diff-tree` per commit gives the changed files. Their definitions are compared by
   fingerprint: same name with a different hash is "modified"; a gone name whose hash appears elsewhere is
   "renamed" or "moved".
5. **Context for a question.** The context builder finds what the question is about: the UI selection, files
   and folders named in it, definition names, and words inside names. It falls back to a text search. Then it
   adds what that code uses and what uses it, following imports and scopes, plus git history when the
   question asks about changes. It fills the token budget from the best match down.

The index is plain files in `<git dir>/hxast/`. Changing the tree-sitter or grammar versions, or the index
schema (the string in `CMakeLists.txt`), makes the next run drop the old index.

## Limits (on purpose)

- Seven languages. `.c` files use the C++ grammar. Heavy macro or template code can produce ERROR nodes
  (the UI marks them); `nlohmann/json.hpp` is an example.
- Files over 1 MiB and binary files are recorded as skipped, not parsed.
- No parse timeout. Two `update` runs in one process take turns. Two processes at once are safe for the
  stored files, which are content-addressed and written atomically, but both do the work.
- Links follow what the code states. A method called on a value whose type the code does not state (a
  function's return value, say) is linked by name and marked so. Dynamic imports, reflection and macros are
  not followed.
- The index covers commits. Uncommitted edits are not in it, including over MCP.
- On a cluster, workers need a shared disk, because the index lives in the repository's `.git` folder.
- The bot's answers are only as good as its context and tools, and the smaller free-tier models are
  weaker at multi-step lookups than Claude. Calls are not streamed, so a long answer arrives all at once.
