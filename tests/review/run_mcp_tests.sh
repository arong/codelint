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

git -C "$PROJ" init -q
git -C "$PROJ" config user.email "mcp-test@example.com"
git -C "$PROJ" config user.name "mcp-test"
git -C "$PROJ" add include src
git -C "$PROJ" commit -q -m "fixture"

python3 - "$SERVER" "$TOOL" "$PROJ" << 'PY'
import json
import os
import subprocess
import sys

server, tool, proj = sys.argv[1], sys.argv[2], sys.argv[3]


class Client:
    def __init__(self, framing="ndjson"):
        self.framing = framing
        self.proc = subprocess.Popen(
            [sys.executable, server, "--root", proj, "--tool", tool],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.next_id = 1

    def send(self, message):
        payload = json.dumps(message).encode("utf-8")
        if self.framing == "headers":
            header = f"Content-Length: {len(payload)}\r\n\r\n".encode("ascii")
            self.proc.stdin.write(header + payload)
        else:
            self.proc.stdin.write(payload + b"\n")
        self.proc.stdin.flush()

    def recv(self):
        if self.framing == "headers":
            headers = {}
            while True:
                line = self.proc.stdout.readline()
                if not line:
                    err = self.proc.stderr.read().decode("utf-8", "replace")
                    raise SystemExit(f"MCP server closed stdout\n{err}")
                if line in (b"\n", b"\r\n"):
                    break
                key, value = line.decode("ascii").split(":", 1)
                headers[key.strip().lower()] = value.strip()
            body = self.proc.stdout.read(int(headers["content-length"]))
            return json.loads(body.decode("utf-8"))
        line = self.proc.stdout.readline()
        if not line:
            err = self.proc.stderr.read().decode("utf-8", "replace")
            raise SystemExit(f"MCP server closed stdout\n{err}")
        return json.loads(line.decode("utf-8"))

    def rpc(self, method, params=None, notify=False):
        message = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            message["params"] = params
        if not notify:
            message["id"] = self.next_id
            self.next_id += 1
        self.send(message)
        if notify:
            return None
        reply = self.recv()
        if "error" in reply:
            raise SystemExit(f"MCP error for {method}: {reply['error']}")
        return reply["result"]

    def call(self, name, arguments=None):
        result = self.rpc("tools/call", {"name": name, "arguments": arguments or {}})
        text = result["content"][0]["text"]
        if result.get("isError"):
            raise SystemExit(f"{name} failed: {text}")
        return json.loads(text)

    def close(self):
        self.proc.stdin.close()
        self.proc.wait(timeout=10)


def handshake(client):
    init = client.rpc(
        "initialize",
        {
            "protocolVersion": "2025-03-26",
            "capabilities": {},
            "clientInfo": {"name": "mcp-test", "version": "0"},
        },
    )
    assert init["serverInfo"]["name"] == "cpp-review-context", init
    assert "tools" in init["capabilities"], init
    client.rpc("notifications/initialized", notify=True)


client = Client("ndjson")
handshake(client)

listed = client.rpc("tools/list")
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

scan = client.call("cpp_review_scan")
assert scan["translation_units_failed"] == 0, scan
assert scan["symbols"] >= 2, scan

lookup = client.call(
    "cpp_review_lookup",
    {
        "file": "src/controller.cpp",
        "start_line": 3,
        "end_line": 5,
    },
)
assert lookup.get("complete") is True, lookup
sigs = [item.get("signature", "") for item in lookup.get("targets") or []]
assert any("getSpeed" in sig or "update" in sig for sig in sigs), lookup

callers = client.call("cpp_review_callers", {"symbol": "Vehicle::getSpeed", "limit": 8})
assert callers.get("found", 0) >= 1 or callers.get("callers"), callers
caller_files = [item.get("file") for item in callers.get("callers") or []]
assert any(path and path.endswith("controller.cpp") for path in caller_files), callers

callees = client.call("cpp_review_callees", {"symbol": "update", "limit": 8})
assert callees.get("found", 0) >= 1 or callees.get("callees"), callees
callee_names = [
    item.get("qualified_name") or item.get("signature") or ""
    for item in callees.get("callees") or []
]
assert any("getSpeed" in name for name in callee_names), callees

usages = client.call("cpp_review_usages", {"symbol": "Vehicle::getSpeed", "limit": 8})
assert usages.get("found", 0) >= 1 or usages.get("usages"), usages
usage_files = [item.get("file") for item in usages.get("usages") or []]
assert any(path and path.endswith("controller.cpp") for path in usage_files), usages

inspect = client.call("cpp_review_inspect", {"symbol": "Vehicle::getSpeed()"})
symbol = inspect.get("symbol") or {}
assert "getSpeed" in (symbol.get("qualified_name") or symbol.get("id") or ""), inspect

controller = os.path.join(proj, "src", "controller.cpp")
with open(controller) as inp:
    original_controller = inp.read()
with open(controller, "a") as out:
    out.write("\nvoid reset(Vehicle& vehicle) { vehicle.getSpeed(); }\n")
diff = client.call("cpp_review_diff", {"base": "HEAD"})
changed = [item.get("file") or "" for item in diff.get("changes") or []]
assert any(path.endswith("controller.cpp") for path in changed), diff
with open(controller, "w") as out:
    out.write(original_controller)

# A ping must still complete while a tool call is running.
client.send(
    {
        "jsonrpc": "2.0",
        "id": 1000,
        "method": "tools/call",
        "params": {
            "name": "cpp_review_lookup",
            "arguments": {"symbol": "Vehicle::getSpeed"},
        },
    }
)
client.send({"jsonrpc": "2.0", "id": 1001, "method": "ping"})
seen = {}
while 1000 not in seen or 1001 not in seen:
    reply = client.recv()
    seen[reply.get("id")] = reply
assert "result" in seen[1001], seen[1001]
assert "result" in seen[1000], seen[1000]

client.close()
print("mcp tests passed")

# Cursor talks to MCP with Content-Length frames.
headers = Client("headers")
handshake(headers)
lookup = headers.call(
    "cpp_review_lookup",
    {"file": "src/controller.cpp", "start_line": 3, "end_line": 5},
)
assert lookup.get("complete") is True, lookup
headers.close()
print("mcp content-length tests passed")

# New compile commands must invalidate an existing snapshot.
extra = os.path.join(proj, "src", "monitor.cpp")
with open(extra, "w") as out:
    out.write('#include "vehicle.h"\nint monitor(Vehicle& vehicle) { return vehicle.getSpeed(); }\n')
db_path = os.path.join(proj, "build", "compile_commands.json")
with open(db_path) as inp:
    cmds = json.load(inp)
cmds.append(
    {
        "directory": proj,
        "file": extra,
        "command": cmds[0]["command"].replace("vehicle.cpp", "monitor.cpp"),
    }
)
with open(db_path, "w") as out:
    json.dump(cmds, out)

stale = Client("ndjson")
handshake(stale)
lookup = stale.call("cpp_review_lookup", {"file": "src/monitor.cpp", "start_line": 1, "end_line": 2})
found = [item.get("qualified_name") or "" for item in lookup.get("targets") or []]
assert any("monitor" in name for name in found), lookup
stale.close()
print("mcp stale snapshot tests passed")

# A source edit must also refresh the snapshot before lookup.
vehicle = os.path.join(proj, "src", "vehicle.cpp")
with open(vehicle, "w") as out:
    out.write('#include "vehicle.h"\nint32_t Vehicle::getSpeed() { return 7; }\n')
edited = Client("ndjson")
handshake(edited)
inspect = edited.call("cpp_review_inspect", {"symbol": "Vehicle::getSpeed()"})
source = (inspect.get("source") or "") + json.dumps(inspect)
assert "return 7" in source, inspect
edited.close()
print("mcp source refresh tests passed")
PY
