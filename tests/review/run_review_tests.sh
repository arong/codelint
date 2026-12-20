#!/usr/bin/env bash
# End-to-end checks for cpp-review-context. Fixtures are generated in a temp dir.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
TOOL="${ROOT}/build/bin/cpp-review-context"
if [[ ! -x "$TOOL" ]]; then
  echo "cpp-review-context is not built: $TOOL" >&2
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
if [[ -z "${CC:-}" ]]; then
  if [[ -x /opt/homebrew/opt/llvm@21/bin/clang ]]; then
    CC=/opt/homebrew/opt/llvm@21/bin/clang
  elif command -v clang >/dev/null; then
    CC=clang
  else
    CC=cc
  fi
fi

SDK_FLAG=""
if [[ "$(uname -s)" == "Darwin" ]]; then
  SDK_FLAG="-isysroot $(xcrun --show-sdk-path)"
fi

WORKDIR="$(mktemp -d)"
trap 'rm -rf "$WORKDIR"' EXIT
fail=0

note() { printf '== %s\n' "$1"; }
check() {
  local name="$1"
  shift
  if "$@"; then
    printf 'ok  %s\n' "$name"
  else
    printf 'FAIL %s\n' "$name" >&2
    fail=1
  fi
}

write_db() {
  local dir="$1"
  local compiler="$2"
  local stdflag="$3"
  shift 3
  python3 - "$dir" "$compiler" "$stdflag" "$@" << 'PY'
import json, os, sys
root, compiler, stdflag = sys.argv[1], sys.argv[2], sys.argv[3]
files = sys.argv[4:]
sdk = os.environ.get("SDK_FLAG", "")
cmds = []
for rel in files:
    src = os.path.join(root, rel)
    cmd = f"{compiler} {stdflag} {sdk} -I{root}/include -c {src}".strip()
    cmds.append({"directory": root, "file": src, "command": " ".join(cmd.split())})
os.makedirs(os.path.join(root, "build"), exist_ok=True)
with open(os.path.join(root, "build", "compile_commands.json"), "w") as out:
    json.dump(cmds, out)
PY
}

# --- full repository, no git ---
note "full scan without git"
PROJ="$WORKDIR/nogit"
mkdir -p "$PROJ/include" "$PROJ/src"
cat > "$PROJ/include/vehicle.h" << 'EOF'
#pragma once
#include <cstdint>
struct Vehicle {
  int32_t getSpeed();
  int32_t getSpeed(int gear);
};
EOF
cat > "$PROJ/src/vehicle.cpp" << 'EOF'
#include "vehicle.h"
int32_t Vehicle::getSpeed() { return -1; }
int32_t Vehicle::getSpeed(int gear) { return gear; }
EOF
cat > "$PROJ/src/controller.cpp" << 'EOF'
#include "vehicle.h"
void update(Vehicle& vehicle) {
  if (vehicle.getSpeed() < 0) {
    vehicle.getSpeed(1);
  }
}
EOF
export SDK_FLAG
write_db "$PROJ" "$CXX" "-std=c++17" src/vehicle.cpp src/controller.cpp
"$TOOL" scan -p "$PROJ/build" --snapshot "$PROJ/build/review.json" --root "$PROJ" > "$PROJ/scan.json"

python3 - "$PROJ" "$TOOL" << 'PY'
import json, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
snap = proj + "/build/review.json"
scan = json.load(open(proj + "/scan.json"))
assert scan["translation_units_failed"] == 0, scan
assert scan["symbols"] >= 4, scan
assert scan["gaps"] == [], scan

def run(*args):
    out = subprocess.check_output([tool, *args], text=True)
    return json.loads(out)

query = run("query", "--snapshot", snap, "--file", "src/controller.cpp", "--lines", "2:5")
assert query["stale"] is False
assert query["complete"] is True
names = {item["qualified_name"] for item in query["targets"]}
assert "update" in names, names
sigs = {item["signature"] for item in query["callees"]}
assert "int32_t Vehicle::getSpeed()" in sigs, sigs
assert "int32_t Vehicle::getSpeed(int)" in sigs, sigs

header = run("query", "--snapshot", snap, "--file", "include/vehicle.h", "--lines", "4:4")
callers = header["callers"]
assert any(item["file"] == "src/controller.cpp" and item["line"] == 3 for item in callers), callers
assert all("getSpeed(int)" not in item.get("signature", "") or item["line"] != 3 for item in callers)

speed = next(item for item in header["targets"] if item["signature"] == "int32_t Vehicle::getSpeed()")
direct = run("callers", speed["id"], "--snapshot", snap)
assert direct["found"] == 1, direct
assert direct["callers"][0]["line"] == 3
assert "< 0" in direct["callers"][0]["snippet"]

limited = run("callers", speed["id"], "--snapshot", snap, "--limit", "1")
assert limited["shown"] == 1

batch = subprocess.check_output(
    [tool, "query", "--snapshot", snap, "--batch", "-"],
    input='{"id":"a","file":"src/controller.cpp","lines":[2,5]}\n{"id":"b","symbol":"%s"}\n' % speed["id"],
    text=True,
)
lines = [json.loads(line) for line in batch.splitlines() if line.strip()]
assert [item["request_id"] for item in lines] == ["a", "b"], lines
print("full-scan assertions passed")
PY

# stale snapshot
printf '\n// changed\n' >> "$PROJ/src/controller.cpp"
STALE="$("$TOOL" query --snapshot "$PROJ/build/review.json" --file src/controller.cpp --lines 2:5)"
python3 -c 'import json,sys; data=json.loads(sys.argv[1]); assert data["stale"] is True; assert data["complete"] is False' "$STALE"

# missing database
if "$TOOL" scan -p "$WORKDIR/missing" --snapshot "$WORKDIR/x.json" >/dev/null 2>"$WORKDIR/missing.err"; then
  echo "FAIL missing compile db should fail" >&2
  fail=1
else
  grep -q "compile_commands.json" "$WORKDIR/missing.err"
fi

# corrupt snapshot
echo 'not-json' > "$WORKDIR/bad.json"
if "$TOOL" query --snapshot "$WORKDIR/bad.json" --file src/a.cpp >/dev/null 2>"$WORKDIR/bad.err"; then
  echo "FAIL corrupt snapshot should fail" >&2
  fail=1
else
  grep -q "not valid JSON" "$WORKDIR/bad.err"
fi

# parse failure
note "parse failure is reported"
BAD="$WORKDIR/badparse"
mkdir -p "$BAD/include" "$BAD/src"
echo 'int ok() { return 1; }' > "$BAD/src/ok.cpp"
echo 'int broken( { return 1; }' > "$BAD/src/broken.cpp"
write_db "$BAD" "$CXX" "-std=c++17" src/ok.cpp src/broken.cpp
"$TOOL" scan -p "$BAD/build" --snapshot "$BAD/build/review.json" --root "$BAD" > "$BAD/scan.json"
python3 -c 'import json,sys; data=json.load(open(sys.argv[1])); assert data["translation_units_failed"] >= 1; assert any(g["kind"]=="parse_failed" for g in data["gaps"])' "$BAD/scan.json"

# pure C
note "pure C project"
CPROJ="$WORKDIR/cproj"
mkdir -p "$CPROJ/include" "$CPROJ/src"
cat > "$CPROJ/include/speed.h" << 'EOF'
int read_speed(void);
EOF
cat > "$CPROJ/src/speed.c" << 'EOF'
#include "speed.h"
int read_speed(void) { return -1; }
EOF
cat > "$CPROJ/src/main.c" << 'EOF'
#include "speed.h"
int main(void) {
  if (read_speed() < 0) return 1;
  return 0;
}
EOF
write_db "$CPROJ" "$CC" "-std=c11" src/speed.c src/main.c
"$TOOL" scan -p "$CPROJ/build" --snapshot "$CPROJ/build/review.json" --root "$CPROJ" > "$CPROJ/scan.json"
python3 - "$CPROJ" "$TOOL" << 'PY'
import json, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
snap = proj + "/build/review.json"
query = json.loads(subprocess.check_output(
    [tool, "query", "--snapshot", snap, "--file", "src/main.c", "--lines", "2:4"], text=True))
assert any(item["qualified_name"] == "read_speed" for item in query["callees"]), query
print("c assertions passed")
PY

# incremental diff on a clean git history
note "incremental diff"
GIT="$WORKDIR/gitproj"
mkdir -p "$GIT/include" "$GIT/src"
cp "$PROJ/include/vehicle.h" "$GIT/include/vehicle.h"
# The no-git project source was appended with a comment; copy the original bodies.
cat > "$GIT/src/vehicle.cpp" << 'EOF'
#include "vehicle.h"
int32_t Vehicle::getSpeed() { return -1; }
int32_t Vehicle::getSpeed(int gear) { return gear; }
EOF
cat > "$GIT/src/controller.cpp" << 'EOF'
#include "vehicle.h"
void update(Vehicle& vehicle) {
  if (vehicle.getSpeed() < 0) {
    vehicle.getSpeed(1);
  }
}
EOF
write_db "$GIT" "$CXX" "-std=c++17" src/vehicle.cpp src/controller.cpp
git -C "$GIT" init -q
git -C "$GIT" config user.email "review@example.com"
git -C "$GIT" config user.name "review"
git -C "$GIT" add include src
git -C "$GIT" commit -q -m "base"
# Clean tree still scans.
"$TOOL" scan -p "$GIT/build" --snapshot "$GIT/build/review.json" --root "$GIT" > /dev/null
python3 -c 'import json,sys; json.load(open(sys.argv[1]))' "$GIT/build/review.json"

sed -i.bak 's/int32_t getSpeed();/uint32_t getSpeed();/' "$GIT/include/vehicle.h"
sed -i.bak 's/int32_t Vehicle::getSpeed()/uint32_t Vehicle::getSpeed()/' "$GIT/src/vehicle.cpp"
rm -f "$GIT/include/vehicle.h.bak" "$GIT/src/vehicle.cpp.bak"
"$TOOL" scan -p "$GIT/build" --snapshot "$GIT/build/review.json" --root "$GIT" > /dev/null
"$TOOL" diff --snapshot "$GIT/build/review.json" > "$GIT/diff.json"
python3 - "$GIT/diff.json" << 'PY'
import json, sys
data = json.load(open(sys.argv[1]))
found = False
for change in data["changes"]:
    context = change.get("context") or {}
    for caller in context.get("callers", []):
        if caller.get("file") == "src/controller.cpp" and "< 0" in caller.get("snippet", ""):
            found = True
            assert "getSpeed(int)" not in caller.get("signature", "")
assert found, data
print("diff assertions passed")
PY

# deletion stays unresolved
git -C "$GIT" add include src
git -C "$GIT" commit -q -m "unsigned"
rm "$GIT/src/controller.cpp"
"$TOOL" diff --snapshot "$GIT/build/review.json" > "$GIT/deleted.json"
python3 -c 'import json,sys; data=json.load(open(sys.argv[1])); assert any(item.get("deleted") or item.get("parsed") is False for item in data["changes"]), data' "$GIT/deleted.json"

if [[ "$fail" -ne 0 ]]; then
  echo "review tests failed" >&2
  exit 1
fi
echo "all cpp-review-context tests passed"
