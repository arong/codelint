# cpp-review-context

Repository index: [readme.md](../readme.md).

`cpp-review-context` gives an AI code reviewer C/C++ context that a diff or a single file does not contain: signatures, definitions, and the call sites in other files. It does not call a model and it does not replace clangd. The existing reviewer still walks the repository; this tool answers "what else does this code touch?" Cursor agents can call the same commands through the [MCP server](cpp-review-mcp.md). MCP still invokes this CLI this round.

Full-repository review is the main path. Incremental review uses the same snapshot and only changes the starting lines.

## Build

```bash
SDKROOT=$(xcrun --show-sdk-path) cmake --preset default   # macOS
cmake --build build --target cpp-review-context
```

On Linux use the LLVM preset for that machine, then build the same target. The project needs a `compile_commands.json`. CMake records the resource directory of the Clang that matches the linked LLVM, so `scan` can find builtin headers such as `stddef.h`.

The trunk pre-release also publishes `cpp-review-context-Ubuntu22.04-LLVM15.tar.gz`, an x86_64 Ubuntu 22.04 binary built with LLVM 15. Install `clang-15` on that system so the recorded resource directory and LLVM runtime libraries are present, then run the extracted `cpp-review-context`. The same archive includes `cpp-review-mcp`; see [MCP setup from a release package](cpp-review-mcp.md#from-a-release-package).

## Commands

```bash
# Index the current sources. Git is not required.
cpp-review-context scan -p build --snapshot build/review.db
cpp-review-context scan -p build --snapshot build/review.db --root . \
  --include 'src/**' --exclude 'src/generated/**'

# Keep a watcher-backed server on the same snapshot.
cpp-review-context serve -p build --snapshot build/review.db --root . \
  --include 'src/**' --exclude 'src/generated/**'

# Context for a file slice the reviewer is already reading.
cpp-review-context lookup --snapshot build/review.db --file src/controller.cpp --lines 80:160

# Several slices, one snapshot open. One JSON object per input line.
cpp-review-context lookup --snapshot build/review.db --batch -

# Start from a symbol. Short names and omitted URN prefixes are accepted.
cpp-review-context lookup --snapshot build/review.db --symbol 'Vehicle::getSpeed'
cpp-review-context inspect 'getSpeed(int)' --snapshot build/review.db
cpp-review-context callers 'fmt::*vformat*' --snapshot build/review.db --limit 5
cpp-review-context callees 'Vehicle::getSpeed()' --snapshot build/review.db
cpp-review-context usages 'urn:codelint:cxx:Vehicle::getSpeed()' --snapshot build/review.db

# The same queries can go through a running server. --snapshot is optional here.
cpp-review-context lookup --server build/review.sock --symbol queryContext
cpp-review-context inspect 'getSpeed(int)' --server build/review.sock
cpp-review-context callers queryContext --server build/review.sock

# Changed lines, plus callers outside the diff.
cpp-review-context diff --snapshot build/review.db
cpp-review-context diff --snapshot build/review.db --base origin/main
```

`scan` writes a SQLite snapshot and prints counts and gaps. Lookup commands without `--server` open that snapshot directly and do not rerun Clang. `serve` keeps a process on a Unix socket, by default `<snapshot>.sock` such as `build/review.sock`. Query commands with `--server` send the same JSON request shape and print the same result fields. Local queries without `--server` still work while a server is running. `lookup` starts from a file slice or a symbol and returns those symbols plus their direct callers and callees. Function bodies stay out of the result unless `--include-source` is set. `inspect` takes one symbol and returns that symbol with its definition source; it does not walk callers or callees. `callers`, `callees`, and `usages` use the same single-symbol path and add the matching relations.

Stored ids and result fields `id` and `symbol_id` stay full URNs such as `urn:codelint:cxx:Vehicle::getSpeed()`. Lookup input may omit `urn:codelint:` and `c:` / `cxx:`. `Vehicle::getSpeed()`, `getSpeed`, `getSpeed(int)`, and `fmt::*vformat*` all resolve against the same index. When the language prefix is omitted, both C and C++ are searched. File-local symbols and macros still need a distinguishing part, such as `src/local.c:hidden`, `src/local.c:hidden()`, or `macro:include/fmt/base.h:FMT_BEGIN_NAMESPACE`. `--config` and `--target` narrow the match.

Resolution strips those optional prefixes, then tries an exact URN, then a file-local `path:name` with an optional signature, then `qualified_name`, `name`, and a signature fragment. Input that contains `*` or `?` is matched as a glob against the URN body, the qualified name, and the short name. If nothing matched yet, `name` and `qualified_name` are searched as substrings. One URN keeps the previous behavior: `lookup --symbol` still returns callers and callees, and the same URN in several compile configurations still lists every target. Default `callers`, `callees`, and `usages` collapse duplicate source locations when the same call is recorded by more than one compile command. A collapsed call keeps every CMake target that recorded that location. `inspect`, `callers`, `callees`, and `usages` still require `--config` when that one URN spans configurations and the definitions differ. When the definition file, definition line, and signature agree, those commands return the shared definition and combine the relations. Several different URNs return a candidate list with `ambiguous: true` and do not expand relations or attach source. `--limit` caps the candidate list. Zero matches remain an unknown-symbol error. A snapshot written before schema 4 needs a fresh `scan`.

Lookup results list the CMake targets that contain the symbol. Snapshot format 3 stores the include graph and per-TU facts used by incremental `scan`. The `meta` table records `repo`, `branch`, `tag`, and `commit` from the scan root when that root is a Git checkout. `repo` is the `origin` URL, or the first remote if `origin` is missing. Detached `HEAD` leaves `branch` empty. `tag` is set only when `HEAD` matches a tag exactly. A tree without Git leaves those four values empty. A later `scan` reindexes only translation units whose source, include closure, or compile command changed, retries translation units that previously failed to parse, and adds `symbols(name)` and `symbols(qualified_name)` indexes when they are missing. Internal row ids such as `compile_units.id` stay inside the snapshot; callers use URNs.

## Compile commands

`scan` reads the compilation database as generated. Each command is indexed on its own, including a second command for the same source file. Sources under a `test` or `tests` directory are skipped by the default exclude. The configuration fingerprint drops the source file, `-o`, and dependency-file arguments. Macros, language mode, include order, compiler target, sysroot, and the compile directory stay in the fingerprint, so a relative `-I../include` keeps its meaning. The `-o` path is stored on the compile unit. When that path contains `CMakeFiles/<target>.dir/`, `<target>` is stored as the CMake target, so the same flags compiled into two binaries stay distinguishable. Pass `--target` to `lookup`, `inspect`, `callers`, `callees`, or `usages` to keep one target.

If a command does not already pass `-resource-dir`, `scan` adds the resource directory of the linked Clang. An explicit `-resource-dir` is left unchanged. A parse failure is recorded in `gaps` with the first diagnostic, including a missing header.

A function declared in a header and defined in another file keeps both ranges. The public `line` is the function name, and `end_line` still covers the function body, so a lookup on a line inside the body resolves that function. Two definitions that share a USR, such as `main` in separate sample programs, stay separate symbols. The same C name with different signatures also stays separate, because merge uses config, USR, and URN together.

Public ids use `urn:codelint:<c|cxx>:...`. C++ names keep `::` qualification and parameter types, C names use the identifier plus parameter types, and internal-linkage or otherwise file-local symbols add the relative path. Macros use `urn:codelint:<lang>:macro:<file>:<name>`. Clang USR values stay inside the index as an internal key; the merged identity is config plus USR plus URN.

Merged `refs` keep a mention only when it belongs to a function or method. Parameter types, field types, `using` aliases, and other declaration-site names stay on the symbol signature and declaration line. `tu_refs` still stores the raw per-TU facts so incremental `scan` can remesh owners.

## Lookup result

A line-range lookup returns the symbols overlapping those lines, then direct callers and callees:

```json
{
  "snapshot_id": "52ef312e5cc9ddac",
  "stale": false,
  "complete": true,
  "targets": [
    {
      "id": "urn:codelint:cxx:Vehicle::getSpeed()",
      "qualified_name": "Vehicle::getSpeed",
      "signature": "uint32_t Vehicle::getSpeed()",
      "file": "include/vehicle.h",
      "line": 4
    }
  ],
  "callers_found": 1,
  "callers": [
    {
      "symbol_id": "urn:codelint:cxx:update(Vehicle&)",
      "qualified_name": "update",
      "file": "src/controller.cpp",
      "line": 3,
      "kind": "call",
      "snippet": "3 |   if (vehicle.getSpeed() < 0) {"
    }
  ]
}
```

`--include-source` adds the definition text. `--limit` and `--max-bytes` cap how much comes back. `truncated` means more callers, callees, or candidates exist than were shown. A batch lookup opens the snapshot once and reuses file fingerprints and source lines. `--limit` defaults to 8; raise it when counting every caller. Lookup freshness hashes only the files involved in that result. Several lookup processes can read the same WAL database at once.

## Include and exclude

`scan` and `serve` accept repeatable `--include` and `--exclude` globs. Globs use `*`, `**`, and `?` against paths relative to the project root. When `--include` is present, a translation-unit source must match at least one include. Any `--exclude` hit then drops the path. With no `--include`, every path is accepted and then reduced by exclude.

Default excludes cover `.git/**`, the snapshot and its `-wal` / `-shm` / `-journal` files, the server socket, `**/test/**`, and `**/tests/**`. `--include` limits indexed translation-unit sources. Headers in those units still enter hashing and dirty checks, so a change under `include/` still reindexes the units that include it. `compile_commands.json` is always watched. The effective include and exclude lists are stored in snapshot `meta`. A later incremental `scan` or `serve` without those flags reuses the stored lists. Passing the flags again overrides them. An older snapshot without these fields uses the default rules.

## Review server

`serve` needs `-p` and `--snapshot`. `--root` is optional. On start it scans when the snapshot is missing or a cheap check fails. It then watches the project root and `compile_commands.json`. Before answering a query it rescans when files are dirty, the compile database changed, or the watcher overflowed, then reopens the snapshot. A timestamp-preserving rewrite still reindexes because content hashes decide whether a file changed. Several clients can query at once. The server is the snapshot writer and takes `review.db.scan.lock`. The socket file is removed when the server exits.

Queries without `--server` still open `review.db` themselves. After a local `scan`, a later local lookup reports `stale` for files that changed. A `--server` query refreshes the index first, so callers and source text match the current tree.

## Checking retrieval on libevent

The offline tests in `tests/review/run_review_tests.sh` cover CMake-style commands, builtin headers, multiple configurations, same-named definitions, a line inside a function body, local queries, `--server` queries, include/exclude, file edits, and timestamp-preserving rewrites.

An optional replay uses an existing libevent checkout. It does not download the project, and regular CI does not run it:

```bash
LIBEVENT_SRC=/path/to/libevent \
LIBEVENT_BUILD=/path/to/libevent-build \
bash tests/review/run_libevent_replay.sh
```

Use `release-2.1.13-stable` (`79ddfb460847999b807cba76d04e73891f29c6ee`) and the original `compile_commands.json`. The script compares five APIs with direct calls recovered from LLVM IR, counting each API, file, and line once. A call written in an inline header stays on that header.

On one macOS ARM64 build with LLVM 21, static libraries, and OpenSSL off, the original database had 61 source files and 84 compile commands. The scan reported no parse failures and matched 490 of 490 cross-file direct calls with no extra locations. `bufferevent.c:454` resolved `bufferevent_write` and `evbuffer_add`. `sample/hello-world.c:77` resolved that file's `main`. These retrieval checks still apply after the snapshot moved from JSON to SQLite. Another platform should be compared with IR from its own build.

## Limits

- Analysis uses the compile commands you pass with `-p`. A header included with different macros is indexed once per distinct command set. The same source compiled into two CMake targets keeps a reference row for each target.
- `diff` resolves the current tree. Deleted lines stay in the old-side diff and are marked unresolved.
- A virtual or otherwise dynamic call is reported as `dynamic_call`. No recorded caller does not prove that nothing calls the function.
- If a source file changed after a local `scan`, lookup without `--server` sets `stale` and omits snippets and source text from the changed file. It does not mix the new file text into the old index. Rescan, or query a running server, before trusting references.
- A translation unit that fails to parse is listed in `gaps`. Those gaps mean the index is incomplete.
- The tool does not schedule review tasks, rank risk, or check AUTOSAR rules.
