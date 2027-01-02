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

export CXX SDK_FLAG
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
import threading
import time

server, tool, proj = sys.argv[1], sys.argv[2], sys.argv[3]
workdir = os.path.dirname(proj)


class Client:
    def __init__(self, framing="ndjson", root=None, tool_path=None):
        self.framing = framing
        self.root = root or proj
        self.tool_path = tool_path or tool
        self.proc = subprocess.Popen(
            [sys.executable, server, "--root", self.root, "--tool", self.tool_path],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.next_id = 1
        self._stderr = []
        self._stderr_lock = threading.Lock()
        self._stderr_thread = threading.Thread(target=self._drain_stderr, daemon=True)
        self._stderr_thread.start()

    def _drain_stderr(self):
        try:
            for line in iter(self.proc.stderr.readline, b""):
                text = line.decode("utf-8", "replace")
                with self._stderr_lock:
                    self._stderr.append(text)
        except Exception:
            pass

    def stderr_text(self):
        with self._stderr_lock:
            return "".join(self._stderr)

    def rescan_count(self):
        return self.stderr_text().count("rescanning snapshot")

    def wait_stderr_idle(self, timeout=1.0):
        deadline = time.monotonic() + timeout
        last = None
        stable_since = time.monotonic()
        while time.monotonic() < deadline:
            text = self.stderr_text()
            now = time.monotonic()
            if text == last:
                if now - stable_since >= 0.05:
                    return
            else:
                last = text
                stable_since = now
            time.sleep(0.01)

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
                    self.wait_stderr_idle()
                    raise SystemExit(f"MCP server closed stdout\n{self.stderr_text()}")
                if line in (b"\n", b"\r\n"):
                    break
                key, value = line.decode("ascii").split(":", 1)
                headers[key.strip().lower()] = value.strip()
            body = self.proc.stdout.read(int(headers["content-length"]))
            return json.loads(body.decode("utf-8"))
        line = self.proc.stdout.readline()
        if not line:
            self.wait_stderr_idle()
            raise SystemExit(f"MCP server closed stdout\n{self.stderr_text()}")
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
        if self.proc.stdin:
            self.proc.stdin.close()
        self.proc.wait(timeout=30)
        self._stderr_thread.join(timeout=2)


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


def lookup_controller(client):
    return client.call(
        "cpp_review_lookup",
        {
            "file": "src/controller.cpp",
            "start_line": 3,
            "end_line": 5,
        },
    )


def assert_no_database_locked(text, label):
    lowered = text.lower()
    assert "database is locked" not in lowered, (label, text)
    assert "database locked" not in lowered, (label, text)


def write_compile_db(root, files):
    compiler = os.environ.get("CXX", "c++")
    sdk = os.environ.get("SDK_FLAG", "")
    cmds = []
    for rel in files:
        src = os.path.join(root, rel)
        cmd = f"{compiler} -std=c++17 {sdk} -I{root}/include -c {src}".strip()
        cmds.append({"directory": root, "file": src, "command": " ".join(cmd.split())})
    os.makedirs(os.path.join(root, "build"), exist_ok=True)
    with open(os.path.join(root, "build", "compile_commands.json"), "w") as out:
        json.dump(cmds, out)


def write_concurrent_project(root, extra=16):
    os.makedirs(os.path.join(root, "include"), exist_ok=True)
    os.makedirs(os.path.join(root, "src"), exist_ok=True)
    with open(os.path.join(root, "include", "vehicle.h"), "w") as out:
        out.write(
            "#pragma once\n#include <cstdint>\nstruct Vehicle {\n  int32_t getSpeed();\n};\n"
        )
    with open(os.path.join(root, "src", "vehicle.cpp"), "w") as out:
        out.write('#include "vehicle.h"\nint32_t Vehicle::getSpeed() { return -1; }\n')
    with open(os.path.join(root, "src", "controller.cpp"), "w") as out:
        out.write(
            '#include "vehicle.h"\nvoid update(Vehicle& vehicle) {\n'
            "  if (vehicle.getSpeed() < 0) {\n    vehicle.getSpeed();\n  }\n}\n"
        )
    files = ["src/vehicle.cpp", "src/controller.cpp"]
    for index in range(extra):
        rel = f"src/extra_{index}.cpp"
        with open(os.path.join(root, rel), "w") as out:
            out.write(
                f'#include "vehicle.h"\nint extra_{index}(Vehicle& vehicle) {{ return vehicle.getSpeed(); }}\n'
            )
        files.append(rel)
    write_compile_db(root, files)


def remove_snapshot(root):
    snap = os.path.join(root, "build", "review.db")
    for path in (snap, snap + "-wal", snap + "-shm", snap + ".scan.lock"):
        if os.path.exists(path):
            os.remove(path)


def concurrent_lookups(root, label):
    clients = [Client(root=root), Client(root=root)]
    results = [None, None]
    errors = [None, None]

    def worker(index):
        try:
            handshake(clients[index])
            results[index] = lookup_controller(clients[index])
        except BaseException as exc:
            errors[index] = exc

    threads = [threading.Thread(target=worker, args=(index,)) for index in range(2)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join(timeout=180)
        assert not thread.is_alive(), f"{label} lookup timed out"
    stderrs = []
    for index, client in enumerate(clients):
        client.close()
        stderrs.append(client.stderr_text())
        assert_no_database_locked(stderrs[-1], f"{label} process {index}")
        if errors[index] is not None:
            raise SystemExit(
                f"{label} process {index} failed: {errors[index]}\n{stderrs[-1]}"
            )
        lookup = results[index]
        assert lookup is not None, (label, index)
        sigs = [item.get("signature", "") for item in lookup.get("targets") or []]
        assert any("getSpeed" in sig or "update" in sig for sig in sigs), lookup
    print(f"{label} concurrent lookup tests passed")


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

lookup = lookup_controller(client)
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

# Refresh after restoring the fixture so later lookups see an unchanged tree.
client.call("cpp_review_scan")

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

# Snapshot present and sources unchanged: two lookups must not rescan again.
client.wait_stderr_idle()
rescans_before = client.rescan_count()
first = lookup_controller(client)
second = lookup_controller(client)
assert first.get("complete") is True, first
assert second.get("complete") is True, second
client.wait_stderr_idle()
rescans_after = client.rescan_count()
assert rescans_after == rescans_before, client.stderr_text()
print("mcp unchanged consecutive lookup tests passed")

# One source change: the first lookup scans at most once, later lookups do not scan.
vehicle = os.path.join(proj, "src", "vehicle.cpp")
with open(vehicle) as inp:
    original_vehicle = inp.read()
with open(vehicle, "w") as out:
    out.write('#include "vehicle.h"\nint32_t Vehicle::getSpeed() { return 7; }\n')
client.wait_stderr_idle()
rescans_before_edit = client.rescan_count()
edited = client.call("cpp_review_inspect", {"symbol": "Vehicle::getSpeed()"})
source = (edited.get("source") or "") + json.dumps(edited)
assert "return 7" in source, edited
client.wait_stderr_idle()
rescans_after_first = client.rescan_count()
assert rescans_after_first - rescans_before_edit <= 1, client.stderr_text()
assert rescans_after_first > rescans_before_edit, client.stderr_text()
later_a = lookup_controller(client)
later_b = lookup_controller(client)
assert later_a.get("stale") is not True, later_a
assert later_b.get("stale") is not True, later_b
client.wait_stderr_idle()
assert client.rescan_count() == rescans_after_first, client.stderr_text()
print("mcp source change scan-once tests passed")

with open(vehicle, "w") as out:
    out.write(original_vehicle)
client.call("cpp_review_scan")

client.close()
print("mcp tests passed")

# Cursor talks to MCP with Content-Length frames.
headers = Client("headers")
handshake(headers)
lookup = lookup_controller(headers)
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
with open(vehicle, "w") as out:
    out.write('#include "vehicle.h"\nint32_t Vehicle::getSpeed() { return 7; }\n')
edited_client = Client("ndjson")
handshake(edited_client)
inspect = edited_client.call("cpp_review_inspect", {"symbol": "Vehicle::getSpeed()"})
source = (inspect.get("source") or "") + json.dumps(inspect)
assert "return 7" in source, inspect
edited_client.close()
print("mcp source refresh tests passed")

# Two processes looking up a missing snapshot both succeed. One may wait.
missing = os.path.join(workdir, "missing")
write_concurrent_project(missing)
remove_snapshot(missing)
concurrent_lookups(missing, "missing snapshot")

# Two processes looking up a stale snapshot both succeed. One may wait.
stale_proj = os.path.join(workdir, "stale")
write_concurrent_project(stale_proj)
prime = Client(root=stale_proj)
handshake(prime)
prime.call("cpp_review_scan")
prime.close()
with open(os.path.join(stale_proj, "src", "vehicle.cpp"), "w") as out:
    out.write('#include "vehicle.h"\nint32_t Vehicle::getSpeed() { return 3; }\n')
concurrent_lookups(stale_proj, "stale snapshot")

# Parallel lookups are not serialized by a global lock.
sleep_sec = 1.0
wrapper = os.path.join(workdir, "slow-review-tool")
with open(wrapper, "w") as out:
    out.write("#!/usr/bin/env bash\n")
    out.write(
        'if [[ "$1" == "lookup" || "$1" == "inspect" || "$1" == "callers" '
        '|| "$1" == "callees" || "$1" == "usages" || "$1" == "diff" ]]; then\n'
    )
    out.write(f"  sleep {sleep_sec}\n")
    out.write("fi\n")
    out.write(f'exec "{tool}" "$@"\n')
os.chmod(wrapper, 0o755)

slow = Client(tool_path=wrapper)
handshake(slow)
lookup_controller(slow)
slow.send(
    {
        "jsonrpc": "2.0",
        "id": 2000,
        "method": "tools/call",
        "params": {
            "name": "cpp_review_lookup",
            "arguments": {
                "file": "src/controller.cpp",
                "start_line": 3,
                "end_line": 5,
            },
        },
    }
)
slow.send(
    {
        "jsonrpc": "2.0",
        "id": 2001,
        "method": "tools/call",
        "params": {
            "name": "cpp_review_lookup",
            "arguments": {"symbol": "Vehicle::getSpeed"},
        },
    }
)
slow.send({"jsonrpc": "2.0", "id": 2002, "method": "ping"})
start = time.monotonic()
parallel = {}
while 2000 not in parallel or 2001 not in parallel or 2002 not in parallel:
    reply = slow.recv()
    parallel[reply.get("id")] = reply
elapsed = time.monotonic() - start
assert "result" in parallel[2002], parallel[2002]
for request_id in (2000, 2001):
    result = parallel[request_id].get("result") or {}
    assert not result.get("isError"), parallel[request_id]
    payload = json.loads(result["content"][0]["text"])
    assert payload.get("targets") or payload.get("complete") is True, payload
assert elapsed < sleep_sec * 1.7, elapsed
slow.close()
print("mcp parallel lookup tests passed", round(elapsed, 3), "s")

# A packaged server prefers the binary beside it over the project's build/bin.
import shutil


def write_marker_tool(path, marker):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as out:
        out.write(f'#!/bin/sh\necho "{marker}" >&2\nexit 1\n')
    os.chmod(path, 0o755)


def resolved_marker(command, extra=()):
    env = {k: v for k, v in os.environ.items() if not k.startswith("CPP_REVIEW_")}
    request = {"jsonrpc": "2.0", "id": 1, "method": "tools/call",
               "params": {"name": "cpp_review_scan", "arguments": {}}}
    proc = subprocess.run(
        [*command, "--root", packaged_proj, *extra],
        input=json.dumps(request) + "\n",
        capture_output=True, text=True, timeout=30, env=env, check=True,
    )
    return proc.stdout


package = os.path.join(workdir, "package")
packaged_proj = os.path.join(workdir, "packaged-proj")
write_concurrent_project(packaged_proj, extra=0)
write_marker_tool(os.path.join(packaged_proj, "build", "bin", "cpp-review-context"), "project-tool")
write_marker_tool(os.path.join(package, "cpp-review-context"), "bundled-tool")
write_marker_tool(os.path.join(workdir, "override-tool"), "override-tool")
packaged_server = os.path.join(package, "cpp-review-mcp")
shutil.copy(server, packaged_server)
os.chmod(packaged_server, 0o755)
link = os.path.join(workdir, "linked-mcp")
os.symlink(packaged_server, link)

for command in ([packaged_server], [link]):
    output = resolved_marker(command)
    assert "bundled-tool" in output, output
output = resolved_marker([packaged_server], ["--tool", os.path.join(workdir, "override-tool")])
assert "override-tool" in output, output
output = resolved_marker([sys.executable, server])
assert "project-tool" in output, output
print("mcp bundled binary tests passed")
PY
