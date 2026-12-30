# cpp-review-context MCP

Repository index: [readme.md](../readme.md). CLI details: [cpp-review-context](cpp-review-context.md).

Cursor agents query C/C++ definitions, callers, callees, and usages through this MCP server. The server wraps the `cpp-review-context` CLI. clangd continues to serve editor completion, hover, and diagnostics.

## Setup

Build the CLI and keep a compilation database in `build/`:

```bash
# macOS
SDKROOT=$(xcrun --show-sdk-path) cmake --preset default
cmake --build build --target cpp-review-context

# Linux with LLVM 15
cmake --preset linux-llvm15
cmake --build build --target cpp-review-context
```

The project MCP config is [`.cursor/mcp.json`](../.cursor/mcp.json). Reload the Cursor window after the first checkout so the `cpp-review-context` server appears under MCP tools.

The server looks for:

| Item | Default |
|------|---------|
| Binary | `build/bin/cpp-review-context`, then `PATH` |
| Compilation database | `build/compile_commands.json`, then `./compile_commands.json` |
| Snapshot | `<compile-db-dir>/review.db` |

Override with `CPP_REVIEW_CONTEXT`, `CPP_REVIEW_COMPILE_DB`, `CPP_REVIEW_SNAPSHOT`, or `CPP_REVIEW_ROOT`.

## Tools

| Tool | CLI |
|------|-----|
| `cpp_review_scan` | `scan` |
| `cpp_review_lookup` | `lookup` |
| `cpp_review_inspect` | `inspect` |
| `cpp_review_callers` | `callers` |
| `cpp_review_callees` | `callees` |
| `cpp_review_usages` | `usages` |
| `cpp_review_diff` | `diff` |

Lookup tools create the snapshot when it is missing. Before reuse, the server checks the snapshot root, compile database, schema, project file hashes, and `compile_commands.json`. Indexed files outside the project root are hashed again only when their mtime is newer than the snapshot. If any of those no longer match, it rescans. If a result is `stale`, the server rescans once and retries. `cpp_review_scan` with `refresh: true` rebuilds the snapshot after source or compile-command changes. `cpp_review_diff` defaults to `origin/main`, then `main`, so a committed feature branch still shows the review range.

The first scan of this repository indexes the review CLI itself and can take a few minutes. Run it once before an agent session if you want the first lookup to return immediately:

```bash
./build/bin/cpp-review-context scan -p build --snapshot build/review.db
```

## Tests

```bash
bash tests/review/run_mcp_tests.sh
```

The script starts the stdio server, lists tools, scans a generated C++ fixture, and checks lookup, callers, callees, usages, inspect, diff, Content-Length frames, and snapshot refresh.
