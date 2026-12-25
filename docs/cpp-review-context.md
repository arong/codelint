# cpp-review-context

Repository index: [readme.md](../readme.md).

`cpp-review-context` gives an AI code reviewer C/C++ context that a diff or a single file does not contain: signatures, definitions, and the call sites in other files. It does not call a model and it does not replace clangd. The existing reviewer still walks the repository; this tool answers "what else does this code touch?"

Full-repository review is the main path. Incremental review uses the same snapshot and only changes the starting lines.

## Build

```bash
SDKROOT=$(xcrun --show-sdk-path) cmake --preset default   # macOS
cmake --build build --target cpp-review-context
```

On Linux use the LLVM preset for that machine, then build the same target. The project needs a `compile_commands.json`. CMake records the resource directory of the Clang that matches the linked LLVM, so `scan` can find builtin headers such as `stddef.h`.

The trunk pre-release also publishes `cpp-review-context-Ubuntu22.04-LLVM15.tar.gz`, an x86_64 Ubuntu 22.04 binary built with LLVM 15. Install `clang-15` on that system so the recorded resource directory and LLVM runtime libraries are present, then run the extracted `cpp-review-context`.

## Commands

```bash
# Index the current sources. Git is not required.
cpp-review-context scan -p build --snapshot build/review.json

# Context for a file slice the reviewer is already reading.
cpp-review-context query --snapshot build/review.json --file src/controller.cpp --lines 80:160

# Several slices, one snapshot load. One JSON object per input line.
cpp-review-context query --snapshot build/review.json --batch -

cpp-review-context inspect S12 --snapshot build/review.json
cpp-review-context callers S12 --snapshot build/review.json --limit 5
cpp-review-context callees S12 --snapshot build/review.json
cpp-review-context usages S12 --snapshot build/review.json

# Changed lines, plus callers outside the diff.
cpp-review-context diff --snapshot build/review.json
cpp-review-context diff --snapshot build/review.json --base origin/main
```

`scan` writes the snapshot and prints counts and gaps. Query commands read that snapshot and do not rerun Clang. Short ids such as `S12` are valid only for that snapshot. Snapshot format 2 stores the effective compile configurations; an older snapshot must be rescanned.

## Compile commands

`scan` reads the compilation database as generated. Each command is indexed on its own, including a second command for the same source file. The configuration fingerprint drops the source file, `-o`, and dependency-file arguments. Macros, language mode, include order, target, sysroot, and the compile directory stay in the fingerprint, so a relative `-I../include` keeps its meaning.

If a command does not already pass `-resource-dir`, `scan` adds the resource directory of the linked Clang. An explicit `-resource-dir` is left unchanged. A parse failure is recorded in `gaps` with the first diagnostic, including a missing header.

A function declared in a header and defined in another file keeps both ranges. The definition range covers the function body, so a query on a line inside the body resolves that function. Two definitions that share a USR, such as `main` in separate sample programs, stay separate symbols.

## Query result

A line-range query returns the symbols overlapping those lines, then direct callers and callees:

```json
{
  "snapshot_id": "52ef312e5cc9ddac",
  "stale": false,
  "complete": true,
  "targets": [
    {
      "id": "S3",
      "qualified_name": "Vehicle::getSpeed",
      "signature": "uint32_t Vehicle::getSpeed()",
      "file": "include/vehicle.h",
      "line": 4
    }
  ],
  "callers_found": 1,
  "callers": [
    {
      "symbol_id": "S2",
      "qualified_name": "update",
      "file": "src/controller.cpp",
      "line": 3,
      "kind": "call",
      "snippet": "3 |   if (vehicle.getSpeed() < 0) {"
    }
  ]
}
```

`--include-source` adds the definition text. `--limit` and `--max-bytes` cap how much comes back. `truncated` means more callers or callees exist than were shown. A batch query loads the snapshot once and reuses file fingerprints and source lines. `--limit` defaults to 8; raise it when counting every caller.

## Checking retrieval on libevent

The offline tests in `tests/review/run_review_tests.sh` cover CMake-style commands, builtin headers, multiple configurations, same-named definitions, and a line inside a function body.

An optional replay uses an existing libevent checkout. It does not download the project, and regular CI does not run it:

```bash
LIBEVENT_SRC=/path/to/libevent \
LIBEVENT_BUILD=/path/to/libevent-build \
bash tests/review/run_libevent_replay.sh
```

Use `release-2.1.13-stable` (`79ddfb460847999b807cba76d04e73891f29c6ee`) and the original `compile_commands.json`. The script compares five APIs with direct calls recovered from LLVM IR, counting each API, file, and line once. A call written in an inline header stays on that header.

On one macOS ARM64 build with LLVM 21, static libraries, and OpenSSL off, the original database had 61 source files and 84 compile commands. The scan reported no parse failures, wrote a 5.11 MiB snapshot, and matched 490 of 490 cross-file direct calls with no extra locations. `bufferevent.c:454` resolved `bufferevent_write` and `evbuffer_add`. `sample/hello-world.c:77` resolved that file's `main`. Scan took about 13 s. A single query median was about 96 ms, mostly snapshot load and file checks. Eighty batched queries took about 336 ms, about 4 ms each. These numbers describe retrieval on that build. They are not a measure of model review accuracy. Another platform should be compared with IR from its own build.

## Limits

- Analysis uses the compile commands you pass with `-p`. A header included with different macros is indexed once per distinct command set.
- `diff` resolves the current tree. Deleted lines stay in the old-side diff and are marked unresolved.
- A virtual or otherwise dynamic call is reported as `dynamic_call`. No recorded caller does not prove that nothing calls the function.
- If a source file changed after `scan`, query sets `stale` and omits snippets and source text from the changed file. It does not mix the new file text into the old index. Rescan before trusting references.
- A translation unit that fails to parse is listed in `gaps`. Those gaps mean the index is incomplete.
- The tool does not schedule review tasks, rank risk, or check AUTOSAR rules.
