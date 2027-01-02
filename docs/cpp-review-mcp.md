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

### From a release package

The trunk `cpp-review-context-Ubuntu22.04-LLVM15.tar.gz` ships this server as `cpp-review-mcp` beside the `cpp-review-context` binary. Keep both files in the same directory and install Python 3.10 or newer. Add this to `.cursor/mcp.json` in the project you want to review:

```json
{
  "mcpServers": {
    "cpp-review-context": {
      "type": "stdio",
      "command": "/opt/cpp-review-context-Ubuntu22.04-LLVM15/cpp-review-mcp",
      "args": ["--root", "${workspaceFolder}"]
    }
  }
}
```

Other MCP clients can use the same command with an absolute project path for `--root`.

### Defaults

The server looks for:

| Item | Default |
|------|---------|
| Binary | `cpp-review-context` beside the server script, then `build/bin/cpp-review-context`, then `PATH` |
| Compilation database | `build/compile_commands.json`, then `./compile_commands.json` |
| Snapshot | `<compile-db-dir>/review.db` |

Override with `--tool`, `--compile-db`, `--snapshot`, and `--root`, or with `CPP_REVIEW_CONTEXT`, `CPP_REVIEW_COMPILE_DB`, `CPP_REVIEW_SNAPSHOT`, or `CPP_REVIEW_ROOT`.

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

Lookup tools create the snapshot when it is missing. Before reuse, the server checks the snapshot root, compile database, schema, and `compile_commands.json`. Queries do not pre-hash the whole source tree; the CLI reports `stale` for the files in that result. If the snapshot is missing, those cheap checks fail, or a result is `stale`, the server rescans once and retries. Concurrent queries that find a missing or stale snapshot wait on one scan. Multiple processes share `review.db.scan.lock` beside the snapshot, so a second server waits for that scan instead of starting another. `cpp_review_scan` with `refresh: true` rebuilds the snapshot after source or compile-command changes, and joins a scan that is already running. `cpp_review_diff` defaults to `origin/main`, then `main`, so a committed feature branch still shows the review range.

The first scan of this repository indexes the review CLI itself and can take a few minutes. Run it once before an agent session if you want the first lookup to return immediately:

```bash
./build/bin/cpp-review-context scan -p build --snapshot build/review.db
```

## Tests

```bash
bash tests/review/run_mcp_tests.sh
```

The script starts the stdio server, lists tools, scans a generated C++ fixture, and checks lookup, callers, callees, usages, inspect, diff, Content-Length frames, and snapshot refresh. With a current snapshot it also checks that consecutive lookups do not rescan, a source edit scans at most once, two server processes can query a missing or stale snapshot without a database lock error, `compile_commands.json` still invalidates the snapshot, ping returns during a tool call, parallel lookups are not serialized, and a packaged server prefers the binary beside it.
