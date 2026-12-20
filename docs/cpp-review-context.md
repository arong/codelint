# cpp-review-context

`cpp-review-context` gives an AI code reviewer C/C++ context that a diff or a single file does not contain: signatures, definitions, and the call sites in other files. It does not call a model and it does not replace clangd. The existing reviewer still walks the repository; this tool answers "what else does this code touch?"

Full-repository review is the main path. Incremental review uses the same snapshot and only changes the starting lines.

## Build

```bash
SDKROOT=$(xcrun --show-sdk-path) cmake --preset default   # macOS
cmake --build build --target cpp-review-context
```

On Linux use the LLVM preset for that machine, then build the same target. The project needs a `compile_commands.json`.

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

`scan` writes the snapshot and prints counts and gaps. Query commands read that snapshot and do not rerun Clang. Short ids such as `S12` are valid only for that snapshot.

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

`--include-source` adds the definition text. `--limit` and `--max-bytes` cap how much comes back. `truncated` means more callers or callees exist than were shown.

## Limits

- Analysis uses the compile commands you pass with `-p`. A header included with different macros is indexed once per distinct command set.
- `diff` resolves the current tree. Deleted lines stay in the old-side diff and are marked unresolved.
- A virtual or otherwise dynamic call is reported as `dynamic_call`. No recorded caller does not prove that nothing calls the function.
- If a source file changed after `scan`, query sets `stale` and does not mix the new file text into the old index. Rescan before trusting references.
- A translation unit that fails to parse is listed in `gaps`. Those gaps mean the index is incomplete.
- The tool does not schedule review tasks, rank risk, or check AUTOSAR rules.
