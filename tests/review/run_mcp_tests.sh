#!/usr/bin/env bash
# MCP checks for the cpp-review-context stdio server.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
TOOL="${ROOT}/build/bin/cpp-review-context"
SERVER="${ROOT}/tools/cpp-review-mcp/server.py"
if [[ ! -x "$TOOL" ]]; then
  echo "cpp-review-context is not built: $TOOL" >&2
  exit 1
fi
if [[ ! -f "$SERVER" ]]; then
  echo "MCP server is missing: $SERVER" >&2
  exit 1
fi

if [[ -z "${CXX:-}" ]]; then
  if [[ -x /opt/homebrew/opt/llvm@21/bin/clang++ ]]; then
    CXX=/opt/homebrew/opt/llvm@21/bin/clang++
  elif command -v clang++ >/dev/null; then
    CXX=clang++
  else
    CXX=c++
  fi
fi

SDK_FLAG=""
if [[ "$(uname -s)" == "Darwin" ]]; then
  SDK_FLAG="-isysroot $(xcrun --show-sdk-path)"
fi

WORKDIR="$(mktemp -d)"
trap 'rm -rf "$WORKDIR"' EXIT

PROJ="$WORKDIR/proj"
mkdir -p "$PROJ/include" "$PROJ/src" "$PROJ/build"
cat > "$PROJ/include/vehicle.h" << 'EOF'
#pragma once
#include <cstdint>
struct Vehicle {
  int32_t getSpeed();
};
EOF
cat > "$PROJ/src/vehicle.cpp" << 'EOF'
#include "vehicle.h"
int32_t Vehicle::getSpeed() { return -1; }
EOF
cat > "$PROJ/src/controller.cpp" << 'EOF'
#include "vehicle.h"
void update(Vehicle& vehicle) {
  if (vehicle.getSpeed() < 0) {
    vehicle.getSpeed();
  }
}
EOF

python3 - "$PROJ" "$CXX" "$SDK_FLAG" << 'PY'
import json, os, sys
root, compiler, sdk = sys.argv[1], sys.argv[2], sys.argv[3]
cmds = []
for rel in ("src/vehicle.cpp", "src/controller.cpp"):
    src = os.path.join(root, rel)
    cmd = f"{compiler} -std=c++17 {sdk} -I{root}/include -c {src}".strip()
    cmds.append({"directory": root, "file": src, "command": " ".join(cmd.split())})
with open(os.path.join(root, "build", "compile_commands.json"), "w") as out:
    json.dump(cmds, out)
PY

python3 - "$SERVER" "$TOOL" "$PROJ" << 'PY'
import json
import os
import subprocess
import sys

server, tool, proj = sys.argv[1], sys.argv[2], sys.argv[3]
proc = subprocess.Popen(
    [sys.executable, server, "--root", proj, "--tool", tool],
    stdin=subprocess.PIPE,
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
    text=True,
)

next_id = 1

def rpc(method, params=None, notify=False):
    global next_id
    message = {"jsonrpc": "2.0", "method": method}
    if params is not None:
        message["params"] = params
    if not notify:
        message["id"] = next_id
        next_id += 1
    proc.stdin.write(json.dumps(message) + "\n")
    proc.stdin.flush()
    if notify:
        return None
    line = proc.stdout.readline()
    if not line:
        err = proc.stderr.read()
        raise SystemExit(f"MCP server closed stdout\n{err}")
    reply = json.loads(line)
    if "error" in reply:
        raise SystemExit(f"MCP error for {method}: {reply['error']}")
    return reply["result"]

def call(name, arguments=None):
    result = rpc("tools/call", {"name": name, "arguments": arguments or {}})
    text = result["content"][0]["text"]
    if result.get("isError"):
        raise SystemExit(f"{name} failed: {text}")
    return json.loads(text)

init = rpc("initialize", {
    "protocolVersion": "2025-03-26",
    "capabilities": {},
    "clientInfo": {"name": "mcp-test", "version": "0"},
})
assert init["serverInfo"]["name"] == "cpp-review-context", init
assert "tools" in init["capabilities"], init
rpc("notifications/initialized", notify=True)

listed = rpc("tools/list")
names = {tool["name"] for tool in listed["tools"]}
expected = {
    "cpp_review_scan",
    "cpp_review_lookup",
    "cpp_review_inspect",
    "cpp_review_callers",
    "cpp_review_callees",
    "cpp_review_usages",
    "cpp_review_diff",
}
assert names == expected, names

scan = call("cpp_review_scan")
assert scan["translation_units_failed"] == 0, scan
assert scan["symbols"] >= 2, scan

lookup = call("cpp_review_lookup", {
    "file": "src/controller.cpp",
    "start_line": 3,
    "end_line": 5,
})
assert lookup.get("complete") is True, lookup
sigs = [item.get("signature", "") for item in lookup.get("targets") or []]
assert any("getSpeed" in sig or "update" in sig for sig in sigs), lookup

callers = call("cpp_review_callers", {"symbol": "Vehicle::getSpeed", "limit": 8})
assert callers.get("found", callers.get("callers_found", 0)) >= 1 or callers.get("callers"), callers
caller_files = [item.get("file") for item in callers.get("callers") or []]
assert any(path and path.endswith("controller.cpp") for path in caller_files), callers

inspect = call("cpp_review_inspect", {"symbol": "Vehicle::getSpeed()"})
symbol = inspect.get("symbol") or {}
assert "getSpeed" in (symbol.get("qualified_name") or symbol.get("id") or ""), inspect

# A ping must still complete while a tool call is running.
proc.stdin.write(json.dumps({
    "jsonrpc": "2.0",
    "id": 1000,
    "method": "tools/call",
    "params": {"name": "cpp_review_lookup", "arguments": {"symbol": "Vehicle::getSpeed"}},
}) + "\n")
proc.stdin.write(json.dumps({"jsonrpc": "2.0", "id": 1001, "method": "ping"}) + "\n")
proc.stdin.flush()
seen = {}
while 1000 not in seen or 1001 not in seen:
    line = proc.stdout.readline()
    if not line:
        raise SystemExit("MCP server closed stdout during ping overlap")
    reply = json.loads(line)
    seen[reply.get("id")] = reply
assert "result" in seen[1001], seen[1001]
assert "result" in seen[1000], seen[1000]

proc.stdin.close()
proc.wait(timeout=5)
print("mcp tests passed")

# New compile commands must invalidate an existing snapshot.
extra = os.path.join(proj, "src", "monitor.cpp")
with open(extra, "w") as out:
    out.write('#include "vehicle.h"\nint monitor(Vehicle& vehicle) { return vehicle.getSpeed(); }\n')
db_path = os.path.join(proj, "build", "compile_commands.json")
with open(db_path) as inp:
    cmds = json.load(inp)
cmds.append({
    "directory": proj,
    "file": extra,
    "command": cmds[0]["command"].replace("vehicle.cpp", "monitor.cpp"),
})
with open(db_path, "w") as out:
    json.dump(cmds, out)

proc = subprocess.Popen(
    [sys.executable, server, "--root", proj, "--tool", tool],
    stdin=subprocess.PIPE,
    stdout=subprocess.PIPE,
    stderr=subprocess.PIPE,
    text=True,
)
next_id = 1
rpc("initialize", {
    "protocolVersion": "2025-03-26",
    "capabilities": {},
    "clientInfo": {"name": "mcp-test", "version": "0"},
})
rpc("notifications/initialized", notify=True)
lookup = call("cpp_review_lookup", {"file": "src/monitor.cpp", "start_line": 1, "end_line": 2})
names = [item.get("qualified_name") or "" for item in lookup.get("targets") or []]
assert any("monitor" in name for name in names), lookup
proc.stdin.close()
proc.wait(timeout=5)
print("mcp stale snapshot tests passed")
PY
