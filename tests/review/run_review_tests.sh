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

# CMake-style database: compile directory is the build dir, each TU has its own
# -o/-MF paths, and include paths stay relative to that directory.
write_cmake_db() {
  local dir="$1"
  local spec="$2"
  python3 - "$dir" "$spec" << 'PY'
import json, os, sys
root = sys.argv[1]
spec = json.load(open(sys.argv[2]))
compiler = spec["compiler"]
sdk = os.environ.get("SDK_FLAG", "")
cmds = []
for item in spec["commands"]:
    src = os.path.join(root, item["file"])
    out = item["output"]
    flags = item.get("flags", "")
    cmd = (
        f"{compiler} {item.get('std', '')} {sdk} {flags} -I../include "
        f"-MD -MT {out} -MF {out}.d -o {out} -c {src}"
    )
    cmds.append({
        "directory": os.path.join(root, "build"),
        "file": src,
        "command": " ".join(cmd.split()),
    })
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
"$TOOL" scan -p "$PROJ/build" --snapshot "$PROJ/build/review.db" --root "$PROJ" > "$PROJ/scan.json"

python3 - "$PROJ" "$TOOL" << 'PY'
import json, sqlite3, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
snap = proj + "/build/review.db"
scan = json.load(open(proj + "/scan.json"))
assert scan["translation_units_failed"] == 0, scan
assert scan["symbols"] >= 4, scan
assert scan["gaps"] == [], scan
meta = dict(sqlite3.connect(snap).execute("select key, value from meta"))
assert meta.get("repo") == "", meta
assert meta.get("branch") == "", meta
assert meta.get("tag") == "", meta
assert meta.get("commit") == "", meta

def run(*args):
    out = subprocess.check_output([tool, *args], text=True)
    return json.loads(out)

query = run("lookup", "--snapshot", snap, "--file", "src/controller.cpp", "--lines", "2:5")
assert query["stale"] is False
assert query["complete"] is True
names = {item["qualified_name"] for item in query["targets"]}
assert "update" in names, names
sigs = {item["signature"] for item in query["callees"]}
assert "int32_t Vehicle::getSpeed()" in sigs, sigs
assert "int32_t Vehicle::getSpeed(int)" in sigs, sigs

header = run("lookup", "--snapshot", snap, "--file", "include/vehicle.h", "--lines", "4:4")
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
    [tool, "lookup", "--snapshot", snap, "--batch", "-"],
    input='{"id":"a","file":"src/controller.cpp","lines":[2,5]}\n{"id":"b","symbol":"%s"}\n' % speed["id"],
    text=True,
)
lines = [json.loads(line) for line in batch.splitlines() if line.strip()]
assert [item["request_id"] for item in lines] == ["a", "b"], lines
print("full-scan assertions passed")
PY

note "lookup accepts short names, omitted prefixes, globs, and candidate lists"
if "$TOOL" query --snapshot "$PROJ/build/review.db" --file src/controller.cpp --lines 2:5 >/dev/null 2>"$WORKDIR/query.err"; then
  echo "FAIL query command should be gone" >&2
  fail=1
else
  grep -q "unknown command query" "$WORKDIR/query.err"
fi
python3 - "$PROJ" "$TOOL" << 'PY'
import json, sqlite3, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
snap = proj + "/build/review.db"

def run(*args):
    return json.loads(subprocess.check_output([tool, *args], text=True))

indexes = {row[1] for row in sqlite3.connect(snap).execute("PRAGMA index_list(symbols)")}
assert "symbols_name" in indexes, indexes
assert "symbols_qualified_name" in indexes, indexes

overloads = run("lookup", "--snapshot", snap, "--symbol", "Vehicle::getSpeed", "--limit", "20")
assert overloads.get("ambiguous") is True, overloads
assert "callers" not in overloads and "callees" not in overloads, overloads
ids = {item["id"] for item in overloads["candidates"]}
assert ids == {"urn:codelint:cxx:Vehicle::getSpeed()", "urn:codelint:cxx:Vehicle::getSpeed(int)"}, overloads
assert all(item.get("qualified_name") and item.get("signature") and item.get("file") and item.get("line") for item in overloads["candidates"]), overloads

short = run("inspect", "getSpeed", "--snapshot", snap, "--limit", "20")
assert short.get("ambiguous") is True, short
assert "source" not in short, short
assert {item["id"] for item in short["candidates"]} == ids, short

callers = run("callers", "getSpeed", "--snapshot", snap, "--limit", "20")
assert callers.get("ambiguous") is True, callers
assert "callers" not in callers, callers

one = run("lookup", "--snapshot", snap, "--symbol", "getSpeed(int)", "--limit", "20")
assert one.get("ambiguous") is not True, one
assert [item["id"] for item in one["targets"]] == ["urn:codelint:cxx:Vehicle::getSpeed(int)"], one
assert "callers" in one and "callees" in one, one

prefixed = run("inspect", "cxx:Vehicle::getSpeed()", "--snapshot", snap)
assert prefixed["symbol"]["id"] == "urn:codelint:cxx:Vehicle::getSpeed()", prefixed
assert prefixed.get("source"), prefixed
plain = run("inspect", "Vehicle::getSpeed()", "--snapshot", snap)
assert plain["symbol"]["id"] == prefixed["symbol"]["id"], plain
full = run("inspect", "urn:codelint:cxx:Vehicle::getSpeed()", "--snapshot", snap)
assert full["symbol"]["id"] == prefixed["symbol"]["id"], full

globbed = run("inspect", "Vehicle::*Speed*", "--snapshot", snap, "--limit", "20")
assert globbed.get("ambiguous") is True, globbed
assert {item["id"] for item in globbed["candidates"]} == ids, globbed

unique = run("lookup", "--snapshot", snap, "--symbol", "update", "--limit", "20")
assert unique.get("ambiguous") is not True, unique
assert any(item["qualified_name"] == "update" for item in unique["targets"]), unique

batch = subprocess.check_output(
    [tool, "lookup", "--snapshot", snap, "--batch", "-", "--limit", "20"],
    input='{"id":"many","symbol":"getSpeed"}\n{"id":"one","symbol":"getSpeed(int)"}\n',
    text=True,
)
rows = [json.loads(line) for line in batch.splitlines() if line.strip()]
assert rows[0]["request_id"] == "many" and rows[0].get("ambiguous") is True, rows
assert rows[1]["request_id"] == "one" and rows[1]["targets"][0]["id"].endswith("getSpeed(int)"), rows
print("lookup name assertions passed")
PY

# stale snapshot
printf '\n// changed\n' >> "$PROJ/src/controller.cpp"
STALE="$("$TOOL" lookup --snapshot "$PROJ/build/review.db" --file src/controller.cpp --lines 2:5 --include-source)"
python3 -c 'import json,sys; data=json.loads(sys.argv[1]); assert data["stale"] is True; assert data["complete"] is False; assert all(item.get("source","") == "" for item in data["targets"]); assert all("// changed" not in item.get("snippet","") for item in data.get("callers",[])+data.get("callees",[]))' "$STALE"

# missing database
if "$TOOL" scan -p "$WORKDIR/missing" --snapshot "$WORKDIR/x.db" >/dev/null 2>"$WORKDIR/missing.err"; then
  echo "FAIL missing compile db should fail" >&2
  fail=1
else
  grep -q "compile_commands.json" "$WORKDIR/missing.err"
fi

# corrupt snapshot
echo 'not-a-database' > "$WORKDIR/bad.db"
if "$TOOL" lookup --snapshot "$WORKDIR/bad.db" --file src/a.cpp >/dev/null 2>"$WORKDIR/bad.err"; then
  echo "FAIL corrupt snapshot should fail" >&2
  fail=1
else
  grep -q "rescan" "$WORKDIR/bad.err"
fi

# parse failure
note "parse failure is reported"
BAD="$WORKDIR/badparse"
mkdir -p "$BAD/include" "$BAD/src"
echo 'int ok() { return 1; }' > "$BAD/src/ok.cpp"
echo 'int broken( { return 1; }' > "$BAD/src/broken.cpp"
write_db "$BAD" "$CXX" "-std=c++17" src/ok.cpp src/broken.cpp
"$TOOL" scan -p "$BAD/build" --snapshot "$BAD/build/review.db" --root "$BAD" > "$BAD/scan.json"
python3 -c 'import json,sys; data=json.load(open(sys.argv[1])); assert data["translation_units_failed"] >= 1; gaps=[g for g in data["gaps"] if g["kind"]=="parse_failed"]; assert gaps; assert any("expected" in g["message"] or "error" in g["message"] for g in gaps), gaps' "$BAD/scan.json"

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
"$TOOL" scan -p "$CPROJ/build" --snapshot "$CPROJ/build/review.db" --root "$CPROJ" > "$CPROJ/scan.json"
python3 - "$CPROJ" "$TOOL" << 'PY'
import json, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
snap = proj + "/build/review.db"
query = json.loads(subprocess.check_output(
    [tool, "lookup", "--snapshot", snap, "--file", "src/main.c", "--lines", "2:4"], text=True))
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
git -C "$GIT" remote add origin "https://example.com/review.git"
git -C "$GIT" tag v1.0
# Clean tree still scans.
"$TOOL" scan -p "$GIT/build" --snapshot "$GIT/build/review.db" --root "$GIT" > /dev/null
python3 - "$GIT" << 'PY'
import sqlite3, subprocess, sys
root = sys.argv[1]
con = sqlite3.connect(root + "/build/review.db")
meta = dict(con.execute("select key, value from meta"))
assert meta.get("snapshot_id"), meta
assert meta.get("repo") == "https://example.com/review.git", meta
branch = subprocess.check_output(["git", "-C", root, "rev-parse", "--abbrev-ref", "HEAD"], text=True).strip()
commit = subprocess.check_output(["git", "-C", root, "rev-parse", "HEAD"], text=True).strip()
assert meta.get("branch") == branch, meta
assert meta.get("commit") == commit, meta
assert meta.get("tag") == "v1.0", meta
print("git meta assertions passed")
PY

sed -i.bak 's/int32_t getSpeed();/uint32_t getSpeed();/' "$GIT/include/vehicle.h"
sed -i.bak 's/int32_t Vehicle::getSpeed()/uint32_t Vehicle::getSpeed()/' "$GIT/src/vehicle.cpp"
rm -f "$GIT/include/vehicle.h.bak" "$GIT/src/vehicle.cpp.bak"
"$TOOL" scan -p "$GIT/build" --snapshot "$GIT/build/review.db" --root "$GIT" > /dev/null
"$TOOL" diff --snapshot "$GIT/build/review.db" > "$GIT/diff.json"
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
"$TOOL" diff --snapshot "$GIT/build/review.db" > "$GIT/deleted.json"
python3 -c 'import json,sys; data=json.load(open(sys.argv[1])); assert any(item.get("deleted") or item.get("parsed") is False for item in data["changes"]), data' "$GIT/deleted.json"

# CMake-style commands, builtin headers, cross-file calls, and body slices.
note "cmake commands keep cross-file identity and body ranges"
CMAKE="$WORKDIR/cmakeproj"
mkdir -p "$CMAKE/include" "$CMAKE/src" "$CMAKE/sample"
cat > "$CMAKE/include/api.h" << 'EOF'
#pragma once
#include <stddef.h>
int api_add(int a, int b);
size_t api_size(void);
EOF
cat > "$CMAKE/src/api.c" << 'EOF'
#include "api.h"
int api_add(int a, int b) {
  int sum = a + b;
  return sum;
}
size_t api_size(void) {
  size_t n = 4;
  return n;
}
EOF
cat > "$CMAKE/src/caller.c" << 'EOF'
#include "api.h"
int use_api(void) {
  int value = api_add(2, 3);
  return value + (int)api_size();
}
EOF
cat > "$CMAKE/sample/alpha.c" << 'EOF'
int helper_a(void) { return 1; }
int main(void) {
  int x = helper_a();
  return x;
}
EOF
cat > "$CMAKE/sample/beta.c" << 'EOF'
int helper_b(void) { return 2; }
int main(void) {
  int y = 0;
  y += helper_b();
  return y;
}
EOF
cat > "$CMAKE/commands.json" << EOF
{
  "compiler": "$CC",
  "commands": [
    {"file": "src/api.c", "std": "-std=c11", "output": "CMakeFiles/lib.dir/src/api.c.o"},
    {"file": "src/caller.c", "std": "-std=c11", "output": "CMakeFiles/app.dir/src/caller.c.o"},
    {"file": "sample/alpha.c", "std": "-std=c11", "output": "CMakeFiles/alpha.dir/sample/alpha.c.o"},
    {"file": "sample/beta.c", "std": "-std=c11", "output": "CMakeFiles/beta.dir/sample/beta.c.o"}
  ]
}
EOF
write_cmake_db "$CMAKE" "$CMAKE/commands.json"
"$TOOL" scan -p "$CMAKE/build" --snapshot "$CMAKE/build/review.db" --root "$CMAKE" > "$CMAKE/scan.json"
python3 - "$CMAKE" "$TOOL" << 'PY'
import json, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
snap_path = proj + "/build/review.db"
scan = json.load(open(proj + "/scan.json"))
assert scan["translation_units_failed"] == 0, scan
assert scan["gaps"] == [], scan
import sqlite3
con = sqlite3.connect(snap_path)
con.row_factory = sqlite3.Row
adds = [dict(s) for s in con.execute("select urn as id, definition_line, definition_end_line from symbols where name='api_add'")]
assert len(adds) == 1, adds
assert adds[0]["definition_end_line"] > adds[0]["definition_line"], adds[0]
assert adds[0]["id"] == "urn:codelint:c:api_add(int,int)", adds[0]
mains = [dict(s) for s in con.execute("select urn as id, definition_file from symbols where name='main'")]
assert {s["definition_file"] for s in mains} == {"sample/alpha.c", "sample/beta.c"}, mains
assert {s["id"] for s in mains} == {"urn:codelint:c:sample/alpha.c:main()", "urn:codelint:c:sample/beta.c:main()"}, mains

def run(*args):
    return json.loads(subprocess.check_output([tool, *args], text=True))

body = run("lookup", "--snapshot", snap_path, "--file", "src/api.c", "--lines", "3:3", "--limit", "20")
assert any(item["qualified_name"] == "api_add" for item in body["targets"]), body
header = run("lookup", "--snapshot", snap_path, "--file", "include/api.h", "--lines", "3:3", "--limit", "20")
assert any(item["file"] == "src/caller.c" and item["line"] == 3 for item in header["callers"]), header
defined = run("callers", adds[0]["id"], "--snapshot", snap_path, "--limit", "20")
assert defined["found"] >= 1, defined
assert any(item["file"] == "src/caller.c" and item["line"] == 3 for item in defined["callers"]), defined

beta = run("lookup", "--snapshot", snap_path, "--file", "sample/beta.c", "--lines", "4:4", "--limit", "20")
assert any(item["qualified_name"] == "main" and item["definition_file"] == "sample/beta.c" for item in beta["targets"]), beta
assert any(item["qualified_name"] == "helper_b" for item in beta["callees"]), beta
assert all(item.get("qualified_name") != "helper_a" for item in beta["callees"]), beta

mains_found = run("inspect", "main", "--snapshot", snap_path, "--limit", "20")
assert mains_found.get("ambiguous") is True, mains_found
assert {item["id"] for item in mains_found["candidates"]} == {
    "urn:codelint:c:sample/alpha.c:main()",
    "urn:codelint:c:sample/beta.c:main()",
}, mains_found
local_main = run("inspect", "sample/beta.c:main()", "--snapshot", snap_path)
assert local_main["symbol"]["id"] == "urn:codelint:c:sample/beta.c:main()", local_main
short_main = run("inspect", "sample/beta.c:main", "--snapshot", snap_path)
assert short_main["symbol"]["id"] == "urn:codelint:c:sample/beta.c:main()", short_main
alpha_main = run("inspect", "sample/alpha.c:main", "--snapshot", snap_path)
assert alpha_main["symbol"]["targets"] == ["alpha"], alpha_main
assert short_main["symbol"]["targets"] == ["beta"], short_main
print("cmake assertions passed")
PY

note "C++ constructors and operators do not abort indexing"
OPS="$WORKDIR/ops"
mkdir -p "$OPS/include" "$OPS/src"
cat > "$OPS/include/counter.h" << 'EOF'
#pragma once
struct Counter {
  Counter();
  ~Counter();
  Counter& operator+=(int delta);
  int value;
};
EOF
cat > "$OPS/src/counter.cpp" << 'EOF'
#include "counter.h"
Counter::Counter() : value(0) {}
Counter::~Counter() {}
Counter& Counter::operator+=(int delta) {
  value += delta;
  return *this;
}
EOF
cat > "$OPS/src/use.cpp" << 'EOF'
#include "counter.h"
int bump(Counter& counter) {
  counter += 2;
  return counter.value;
}
EOF
write_db "$OPS" "$CXX" "-std=c++17" src/counter.cpp src/use.cpp
"$TOOL" scan -p "$OPS/build" --snapshot "$OPS/build/review.db" --root "$OPS" > "$OPS/scan.json"
python3 - "$OPS" "$TOOL" << 'PY'
import json, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
scan = json.load(open(proj + "/scan.json"))
assert scan["translation_units_failed"] == 0, scan
import sqlite3
con = sqlite3.connect(proj + "/build/review.db")
names = {row[0] for row in con.execute("select name from symbols")}
assert "Counter" in names, names
assert "operator+=" in names, names
query = json.loads(subprocess.check_output(
    [tool, "lookup", "--snapshot", proj + "/build/review.db", "--file", "src/use.cpp", "--lines", "3:3"],
    text=True))
assert any(item.get("qualified_name") == "Counter::operator+=" for item in query["callees"]), query
print("operator assertions passed")
PY

note "cmake C++ overloads and multi-line definitions"
CXXCMAKE="$WORKDIR/cxxcmake"
mkdir -p "$CXXCMAKE/include" "$CXXCMAKE/src"
cat > "$CXXCMAKE/include/scale.h" << 'EOF'
#pragma once
int scale(int x);
int scale(int x, int factor);
EOF
cat > "$CXXCMAKE/src/scale.cpp" << 'EOF'
#include "scale.h"
int scale(int x) {
  int value = x;
  return value;
}
int scale(int x, int factor) {
  int value = x * factor;
  return value;
}
EOF
cat > "$CXXCMAKE/src/use.cpp" << 'EOF'
#include "scale.h"
int use_scale(void) {
  int once = scale(3);
  int twice = scale(3, 2);
  return once + twice;
}
EOF
cat > "$CXXCMAKE/commands.json" << EOF
{
  "compiler": "$CXX",
  "commands": [
    {"file": "src/scale.cpp", "std": "-std=c++17", "output": "CMakeFiles/scale.dir/src/scale.cpp.o"},
    {"file": "src/use.cpp", "std": "-std=c++17", "output": "CMakeFiles/use.dir/src/use.cpp.o"}
  ]
}
EOF
write_cmake_db "$CXXCMAKE" "$CXXCMAKE/commands.json"
"$TOOL" scan -p "$CXXCMAKE/build" --snapshot "$CXXCMAKE/build/review.db" --root "$CXXCMAKE" > "$CXXCMAKE/scan.json"
python3 - "$CXXCMAKE" "$TOOL" << 'PY'
import json, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
snap_path = proj + "/build/review.db"
scan = json.load(open(proj + "/scan.json"))
assert scan["translation_units_failed"] == 0, scan
import sqlite3
urns = {row[0] for row in sqlite3.connect(snap_path).execute("select urn from symbols where name='scale'")}
assert urns == {"urn:codelint:cxx:scale(int)", "urn:codelint:cxx:scale(int,int)"}, urns

def run(*args):
    return json.loads(subprocess.check_output([tool, *args], text=True))

body = run("lookup", "--snapshot", snap_path, "--file", "src/scale.cpp", "--lines", "3:3", "--limit", "20")
sigs = {item["signature"] for item in body["targets"]}
assert "int scale(int)" in sigs, body
assert "int scale(int, int)" not in sigs, body
use = run("lookup", "--snapshot", snap_path, "--file", "src/use.cpp", "--lines", "3:4", "--limit", "20")
callee_sigs = {item["signature"] for item in use["callees"]}
assert "int scale(int)" in callee_sigs, use
assert "int scale(int, int)" in callee_sigs, use
overloads = run("callers", "scale", "--snapshot", snap_path, "--limit", "20")
assert overloads.get("ambiguous") is True, overloads
assert {item["id"] for item in overloads["candidates"]} == {
    "urn:codelint:cxx:scale(int)",
    "urn:codelint:cxx:scale(int,int)",
}, overloads
narrow = run("inspect", "scale(int,int)", "--snapshot", snap_path)
assert narrow["symbol"]["id"] == "urn:codelint:cxx:scale(int,int)", narrow
print("cxx cmake assertions passed")
PY

note "same source with two macro configurations"
CFG="$WORKDIR/cfgproj"
mkdir -p "$CFG/include" "$CFG/src"
cat > "$CFG/src/cfg.c" << 'EOF'
#ifdef USE_LEFT
int left_only(void) { return 11; }
int cfg_value(void) {
  int value = left_only();
  return value;
}
#else
int right_only(void) { return 22; }
int cfg_value(void) {
  int value = right_only();
  return value;
}
#endif
EOF
cat > "$CFG/commands.json" << EOF
{
  "compiler": "$CC",
  "commands": [
    {"file": "src/cfg.c", "std": "-std=c11", "flags": "-DUSE_LEFT", "output": "CMakeFiles/left.dir/src/cfg.c.o"},
    {"file": "src/cfg.c", "std": "-std=c11", "flags": "-DUSE_RIGHT", "output": "CMakeFiles/right.dir/src/cfg.c.o"}
  ]
}
EOF
write_cmake_db "$CFG" "$CFG/commands.json"
"$TOOL" scan -p "$CFG/build" --snapshot "$CFG/build/review.db" --root "$CFG" > "$CFG/scan.json"
python3 - "$CFG" "$TOOL" << 'PY'
import json, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
import sqlite3
con = sqlite3.connect(proj + "/build/review.db")
con.row_factory = sqlite3.Row
scan = json.load(open(proj + "/scan.json"))
assert scan["translation_units_failed"] == 0, scan
cfgs = [dict(s) for s in con.execute("select urn as id, config from symbols where name='cfg_value'")]
assert len(cfgs) == 2, cfgs
assert len({s["config"] for s in cfgs}) == 2, cfgs
assert len({s["id"] for s in cfgs}) == 1, cfgs

def run(*args):
    return json.loads(subprocess.check_output([tool, *args], text=True))

for sym in cfgs:
    callees = run("callees", sym["id"], "--config", sym["config"], "--snapshot", proj + "/build/review.db", "--limit", "20")
    names = {item["qualified_name"] for item in callees["callees"]}
    assert names in ({"left_only"}, {"right_only"}), (sym, names)
print("config assertions passed")
PY

note "explicit resource dir, missing header, and old snapshot"
RES="$WORKDIR/resource"
mkdir -p "$RES/include" "$RES/src"
echo '#include <stddef.h>' > "$RES/include/sz.h"
echo 'size_t n(void);' >> "$RES/include/sz.h"
cat > "$RES/src/sz.c" << 'EOF'
#include "sz.h"
size_t n(void) {
  size_t value = 1;
  return value;
}
EOF
RESOURCE="$("$CC" -print-resource-dir)"
cat > "$RES/commands.json" << EOF
{
  "compiler": "$CC",
  "commands": [
    {"file": "src/sz.c", "std": "-std=c11", "flags": "-resource-dir=$RESOURCE", "output": "CMakeFiles/sz.dir/src/sz.c.o"}
  ]
}
EOF
write_cmake_db "$RES" "$RES/commands.json"
"$TOOL" scan -p "$RES/build" --snapshot "$RES/build/review.db" --root "$RES" > "$RES/scan.json"
python3 -c 'import json,sys; data=json.load(open(sys.argv[1])); assert data["translation_units_failed"]==0, data' "$RES/scan.json"

# An explicit resource directory must be kept. The probe header exists only there.
PROBE="$WORKDIR/probe"
mkdir -p "$PROBE/include" "$PROBE/src" "$PROBE/fake-resource/include"
echo '#define CODELINT_PROBE 7' > "$PROBE/fake-resource/include/codelint_probe.h"
cat > "$PROBE/src/probe.c" << 'EOF'
#include <codelint_probe.h>
int probe(void) {
  int value = CODELINT_PROBE;
  return value;
}
EOF
cat > "$PROBE/commands.json" << EOF
{
  "compiler": "$CC",
  "commands": [
    {"file": "src/probe.c", "std": "-std=c11", "flags": "-resource-dir=$PROBE/fake-resource", "output": "CMakeFiles/probe.dir/src/probe.c.o"}
  ]
}
EOF
write_cmake_db "$PROBE" "$PROBE/commands.json"
"$TOOL" scan -p "$PROBE/build" --snapshot "$PROBE/build/review.db" --root "$PROBE" > "$PROBE/scan.json"
python3 -c 'import json,sys; data=json.load(open(sys.argv[1])); assert data["translation_units_failed"]==0, data' "$PROBE/scan.json"

MISS="$WORKDIR/missinghdr"
mkdir -p "$MISS/include" "$MISS/src"
echo 'int ok(void);' > "$MISS/include/ok.h"
cat > "$MISS/src/ok.c" << 'EOF'
#include "no_such_review_header.h"
int ok(void) { return 1; }
EOF
write_db "$MISS" "$CC" "-std=c11" src/ok.c
"$TOOL" scan -p "$MISS/build" --snapshot "$MISS/build/review.db" --root "$MISS" > "$MISS/scan.json"
python3 -c 'import json,sys; data=json.load(open(sys.argv[1])); assert any("no_such_review_header.h" in g["message"] for g in data["gaps"]), data' "$MISS/scan.json"

python3 - "$WORKDIR/old.json" << 'PY'
import json, sys
json.dump({"format": 1, "snapshot_id": "old", "root": "/tmp"}, open(sys.argv[1], "w"))
PY
if "$TOOL" lookup --snapshot "$WORKDIR/old.json" --file src/api.c --lines 3:3 >/dev/null 2>"$WORKDIR/old.err"; then
  echo "FAIL old snapshot format should require a rescan" >&2
  fail=1
else
  grep -q "rescan" "$WORKDIR/old.err"
fi

note "diff resolves a function body line"
BODY="$WORKDIR/bodydiff"
mkdir -p "$BODY/include" "$BODY/src"
cp "$CMAKE/include/api.h" "$BODY/include/api.h"
cp "$CMAKE/src/api.c" "$BODY/src/api.c"
cp "$CMAKE/src/caller.c" "$BODY/src/caller.c"
cat > "$BODY/commands.json" << EOF
{
  "compiler": "$CC",
  "commands": [
    {"file": "src/api.c", "std": "-std=c11", "output": "CMakeFiles/lib.dir/src/api.c.o"},
    {"file": "src/caller.c", "std": "-std=c11", "output": "CMakeFiles/app.dir/src/caller.c.o"}
  ]
}
EOF
write_cmake_db "$BODY" "$BODY/commands.json"
git -C "$BODY" init -q
git -C "$BODY" config user.email "review@example.com"
git -C "$BODY" config user.name "review"
git -C "$BODY" add include src
git -C "$BODY" commit -q -m "base"
sed -i.bak 's/int sum = a + b;/int sum = a + b + 0;/' "$BODY/src/api.c"
rm -f "$BODY/src/api.c.bak"
"$TOOL" scan -p "$BODY/build" --snapshot "$BODY/build/review.db" --root "$BODY" > /dev/null
"$TOOL" diff --snapshot "$BODY/build/review.db" > "$BODY/diff.json"
python3 - "$BODY/diff.json" << 'PY'
import json, sys
data = json.load(open(sys.argv[1]))
found = False
for change in data["changes"]:
    context = change.get("context") or {}
    for target in context.get("targets", []):
        if target.get("qualified_name") == "api_add" and target.get("definition_end_line", 0) > target.get("definition_line", 0):
            found = True
assert found, data
print("body diff assertions passed")
PY

note "batch matches single queries"
python3 - "$CMAKE" "$TOOL" << 'PY'
import json, subprocess, sys, time
proj, tool = sys.argv[1], sys.argv[2]
snap = proj + "/build/review.db"
single = json.loads(subprocess.check_output(
    [tool, "lookup", "--snapshot", snap, "--file", "src/api.c", "--lines", "3:3", "--limit", "20"],
    text=True))
req = [{"id": str(i), "file": "src/api.c", "lines": [3, 3]} for i in range(80)]
stdin = "".join(json.dumps(item) + "\n" for item in req)
start = time.monotonic()
out = subprocess.check_output(
    [tool, "lookup", "--snapshot", snap, "--batch", "-", "--limit", "20"],
    input=stdin, text=True)
elapsed = time.monotonic() - start
rows = [json.loads(line) for line in out.splitlines() if line.strip()]
assert len(rows) == 80, len(rows)
for row in rows:
    assert [t["qualified_name"] for t in row["targets"]] == [t["qualified_name"] for t in single["targets"]]
print("batch assertions passed", round(elapsed * 1000, 1), "ms")
PY

note "relative compile database paths from another cwd"
REL="$WORKDIR/relative"
mkdir -p "$REL/src" "$REL/build"
cat > "$REL/src/add.c" << 'EOF'
int add(int a, int b) { return a + b; }
EOF
python3 - "$REL" "$CC" << 'PY'
import json, os, sys
root, compiler = sys.argv[1], sys.argv[2]
sdk = os.environ.get("SDK_FLAG", "")
cmd = f"{compiler} {sdk} -c src/add.c -o src/add.o".strip()
with open(os.path.join(root, "build", "compile_commands.json"), "w") as out:
    json.dump([{"directory": root, "file": "src/add.c", "command": " ".join(cmd.split())}], out)
PY
(
  cd "$ROOT"
  "$TOOL" scan -p "$REL/build" --snapshot "$REL/build/review.db" --root "$REL" > "$REL/scan.json"
)
python3 - "$REL/scan.json" << 'PY'
import json, sys
scan = json.load(open(sys.argv[1]))
assert scan["translation_units"] == 1, scan
assert scan["translation_units_failed"] == 0, scan
assert scan["files_indexed"] >= 1, scan
assert scan["symbols"] >= 1, scan
print("relative compile database assertions passed")
PY

note "incremental scan reindexes dirty translation units only"
INC="$WORKDIR/inc"
mkdir -p "$INC/include" "$INC/src"
cat > "$INC/include/shared.h" << 'EOF'
#pragma once
int shared_value(void);
EOF
cat > "$INC/src/left.c" << 'EOF'
#include "shared.h"
int left(void) { return shared_value(); }
EOF
cat > "$INC/src/right.c" << 'EOF'
#include "shared.h"
int right(void) { return shared_value(); }
EOF
cat > "$INC/src/alone.c" << 'EOF'
int alone(void) { return 3; }
EOF
cat > "$INC/src/shared.c" << 'EOF'
#include "shared.h"
int shared_value(void) { return 7; }
EOF
write_db "$INC" "$CC" "-std=c11" src/left.c src/right.c src/alone.c src/shared.c
"$TOOL" scan -p "$INC/build" --snapshot "$INC/build/review.db" --root "$INC" > "$INC/scan1.json" 2> "$INC/scan1.err"
grep -q "reindexed 4 of 4" "$INC/scan1.err"
python3 - "$INC" << 'PY'
import sqlite3, sys
con = sqlite3.connect(sys.argv[1] + "/build/review.db")
urns = {row[0] for row in con.execute("select urn from symbols where name='shared_value'")}
assert urns == {"urn:codelint:c:shared_value()"}, urns
print("initial incremental urns", urns)
PY

note "unchanged incremental scan keeps snapshot_id"
python3 - "$INC" << 'PY'
import sqlite3, sys
con = sqlite3.connect(sys.argv[1] + "/build/review.db")
sid = con.execute("select value from meta where key='snapshot_id'").fetchone()[0]
assert sid, sid
open(sys.argv[1] + "/snapshot.id", "w").write(sid)
print("snapshot_id before unchanged scan", sid)
PY
"$TOOL" scan -p "$INC/build" --snapshot "$INC/build/review.db" --root "$INC" > "$INC/scan_noop.json" 2> "$INC/scan_noop.err"
grep -q "reindexed 0" "$INC/scan_noop.err"
python3 - "$INC" << 'PY'
import json, sqlite3, sys
proj = sys.argv[1]
before = open(proj + "/snapshot.id").read()
scan = json.load(open(proj + "/scan_noop.json"))
assert scan["snapshot_id"] == before, (scan.get("snapshot_id"), before)
con = sqlite3.connect(proj + "/build/review.db")
after = con.execute("select value from meta where key='snapshot_id'").fetchone()[0]
assert after == before, (after, before)
print("unchanged scan assertions passed")
PY
printf '\n// left change\n' >> "$INC/src/left.c"
"$TOOL" scan -p "$INC/build" --snapshot "$INC/build/review.db" --root "$INC" > "$INC/scan2.json" 2> "$INC/scan2.err"
grep -q "reindexed 1 of 4" "$INC/scan2.err"
python3 - "$INC" "$TOOL" << 'PY'
import json, sqlite3, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
con = sqlite3.connect(proj + "/build/review.db")
urn = con.execute("select urn from symbols where name='shared_value'").fetchone()[0]
assert urn == "urn:codelint:c:shared_value()", urn
callers = json.loads(subprocess.check_output(
    [tool, "callers", urn, "--snapshot", proj + "/build/review.db", "--limit", "20"], text=True))
files = {item["file"] for item in callers["callers"]}
assert files == {"src/left.c", "src/right.c"}, callers
print("cpp incremental assertions passed")
PY
printf '\n// header change\n' >> "$INC/include/shared.h"
"$TOOL" scan -p "$INC/build" --snapshot "$INC/build/review.db" --root "$INC" > "$INC/scan3.json" 2> "$INC/scan3.err"
grep -q "reindexed 3 of 4" "$INC/scan3.err"
"$TOOL" scan -p "$INC/build" --snapshot "$INC/build/review.db" --root "$INC" > "$INC/scan4.json" 2> "$INC/scan4.err"
grep -q "reindexed 0 of 4" "$INC/scan4.err"

note "timestamp-preserving rewrite still reindexes on incremental scan"
python3 - "$INC" << 'PY'
import os, sys
path = sys.argv[1] + "/src/alone.c"
before = os.stat(path)
text = open(path).read()
assert "return 3;" in text, text
open(path, "w").write(text.replace("return 3;", "return 9;"))
os.utime(path, ns=(before.st_atime_ns, before.st_mtime_ns))
after = os.stat(path)
assert after.st_size == before.st_size, (after.st_size, before.st_size)
assert after.st_mtime_ns == before.st_mtime_ns, (after.st_mtime_ns, before.st_mtime_ns)
print("rewrote alone.c with preserved size and mtime")
PY
"$TOOL" scan -p "$INC/build" --snapshot "$INC/build/review.db" --root "$INC" > "$INC/scan_mtime.json" 2> "$INC/scan_mtime.err"
grep -q "reindexed 1 of 4" "$INC/scan_mtime.err"
python3 - "$INC" "$TOOL" << 'PY'
import json, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
inspected = json.loads(subprocess.check_output(
    [tool, "inspect", "alone", "--snapshot", proj + "/build/review.db"], text=True))
assert "return 9;" in inspected.get("source", ""), inspected
print("timestamp-preserving incremental scan assertions passed")
PY

python3 - "$INC" << 'PY'
import sqlite3, sys
con = sqlite3.connect(sys.argv[1] + "/build/review.db")
sql = con.execute("select sql from sqlite_master where name='compile_units'").fetchone()[0]
assert "AUTOINCREMENT" in sql, sql
ids = {row[0]: row[1] for row in con.execute("select file, id from compile_units")}
assert set(ids) == {"src/left.c", "src/right.c", "src/alone.c", "src/shared.c"}, ids
print("autoincrement schema", ids)
PY

note "deleted translation unit leaves a hole and does not reuse the id"
python3 - "$INC" << 'PY'
import json, os, sqlite3, sys
root = sys.argv[1]
db = os.path.join(root, "build", "compile_commands.json")
cmds = json.load(open(db))
kept = [cmd for cmd in cmds if not cmd["file"].endswith("src/alone.c")]
json.dump(kept, open(db, "w"))
con = sqlite3.connect(os.path.join(root, "build", "review.db"))
before = {row[0]: row[1] for row in con.execute("select file, id from compile_units")}
open(os.path.join(root, "alone.id"), "w").write(str(before["src/alone.c"]))
open(os.path.join(root, "max.id"), "w").write(str(max(before.values())))
print("ids before delete", before)
PY
"$TOOL" scan -p "$INC/build" --snapshot "$INC/build/review.db" --root "$INC" > "$INC/scan5.json" 2> "$INC/scan5.err"
python3 - "$INC" << 'PY'
import os, sqlite3, sys
root = sys.argv[1]
con = sqlite3.connect(os.path.join(root, "build", "review.db"))
after = {row[0]: row[1] for row in con.execute("select file, id from compile_units")}
assert "src/alone.c" not in after, after
assert after["src/left.c"] and after["src/right.c"] and after["src/shared.c"]
files = {row[0] for row in con.execute("select path from files")}
assert "src/alone.c" not in files, files
gone = int(open(os.path.join(root, "alone.id")).read())
assert gone not in after.values(), (gone, after)
print("delete tu assertions passed", after)
PY
cat > "$INC/src/extra.c" << 'EOF'
int extra(void) { return 4; }
EOF
python3 - "$INC" "$CC" << 'PY'
import json, os, sys
root, compiler = sys.argv[1], sys.argv[2]
db = os.path.join(root, "build", "compile_commands.json")
cmds = json.load(open(db))
src = os.path.join(root, "src/extra.c")
cmds.append({"directory": root, "file": src, "command": f"{compiler} -std=c11 -I{root}/include -c {src}"})
json.dump(cmds, open(db, "w"))
PY
"$TOOL" scan -p "$INC/build" --snapshot "$INC/build/review.db" --root "$INC" > "$INC/scan6.json" 2> "$INC/scan6.err"
grep -q "reindexed 1 of 4" "$INC/scan6.err"
python3 - "$INC" << 'PY'
import os, sqlite3, sys
root = sys.argv[1]
con = sqlite3.connect(os.path.join(root, "build", "review.db"))
ids = {row[0]: row[1] for row in con.execute("select file, id from compile_units")}
old_max = int(open(os.path.join(root, "max.id")).read())
gone = int(open(os.path.join(root, "alone.id")).read())
assert ids["src/extra.c"] > old_max, (ids, old_max)
assert ids["src/extra.c"] != gone, ids
print("new tu id", ids["src/extra.c"])
PY

note "failed translation unit is retried after a missing header appears"
MISS="$WORKDIR/miss"
mkdir -p "$MISS/include" "$MISS/src"
cat > "$MISS/src/need.c" << 'EOF'
#include "later.h"
int need(void) { return later_value(); }
EOF
write_db "$MISS" "$CC" "-std=c11" src/need.c
"$TOOL" scan -p "$MISS/build" --snapshot "$MISS/build/review.db" --root "$MISS" > "$MISS/scan1.json" 2> "$MISS/scan1.err"
python3 - "$MISS" << 'PY'
import json, sys
scan = json.load(open(sys.argv[1] + "/scan1.json"))
assert scan["translation_units_failed"] >= 1, scan
print("missing header recorded")
PY
cat > "$MISS/include/later.h" << 'EOF'
#pragma once
int later_value(void);
EOF
"$TOOL" scan -p "$MISS/build" --snapshot "$MISS/build/review.db" --root "$MISS" > "$MISS/scan2.json" 2> "$MISS/scan2.err"
grep -q "reindexed 1 of 1" "$MISS/scan2.err"
python3 - "$MISS" << 'PY'
import json, sqlite3, sys
proj = sys.argv[1]
scan = json.load(open(proj + "/scan2.json"))
assert scan["translation_units_failed"] == 0, scan
con = sqlite3.connect(proj + "/build/review.db")
names = {row[0] for row in con.execute("select name from symbols")}
assert "need" in names, names
print("failed tu retry assertions passed")
PY

note "URN stability and file-local C symbols"
URN="$WORKDIR/urn"
mkdir -p "$URN/src"
cat > "$URN/src/local.c" << 'EOF'
static int hidden(void) { return 1; }
int visible(void) { return hidden(); }
EOF
write_db "$URN" "$CC" "-std=c11" src/local.c
"$TOOL" scan -p "$URN/build" --snapshot "$URN/build/review.db" --root "$URN" > /dev/null
python3 - "$URN" "$TOOL" << 'PY'
import json, sqlite3, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
con = sqlite3.connect(proj + "/build/review.db")
rows = {name: urn for urn, name in con.execute("select urn, name from symbols")}
assert rows["visible"] == "urn:codelint:c:visible()", rows
assert rows["hidden"] == "urn:codelint:c:src/local.c:hidden()", rows
hidden = json.loads(subprocess.check_output(
    [tool, "inspect", "src/local.c:hidden()", "--snapshot", proj + "/build/review.db"], text=True))
assert hidden["symbol"]["id"] == rows["hidden"], hidden
short_hidden = json.loads(subprocess.check_output(
    [tool, "inspect", "src/local.c:hidden", "--snapshot", proj + "/build/review.db"], text=True))
assert short_hidden["symbol"]["id"] == rows["hidden"], short_hidden
subprocess.check_call([tool, "scan", "-p", proj + "/build", "--snapshot", proj + "/build/review.db", "--root", proj], stdout=subprocess.DEVNULL)
con = sqlite3.connect(proj + "/build/review.db")
again = {name: urn for urn, name in con.execute("select urn, name from symbols")}
assert again == rows, (rows, again)
print("urn assertions passed")
PY

note "anonymous C tags get stable URNs"
ANON="$WORKDIR/anon"
mkdir -p "$ANON/src"
cat > "$ANON/src/api.c" << 'EOF'
typedef enum { tag_one = 1 } tag_kind;
typedef struct { int value; } tag_box;
enum { tag_error = -1 };
int read_tag(void) { return tag_one; }
EOF
write_db "$ANON" "$CC" "-std=c11" src/api.c
"$TOOL" scan -p "$ANON/build" --snapshot "$ANON/build/review.db" --root "$ANON" > /dev/null
python3 - "$ANON" << 'PY'
import sqlite3, sys
proj = sys.argv[1]
con = sqlite3.connect(proj + "/build/review.db")
rows = list(con.execute("select urn, name, kind from symbols"))
types = {name: urn for urn, name, kind in rows if kind == "type"}
assert types["tag_kind"] == "urn:codelint:c:tag_kind", rows
assert types["tag_box"] == "urn:codelint:c:tag_box", rows
assert any(name == "tag_kind" and kind == "enum" and urn.startswith("urn:codelint:c:src/api.c:enum@") for urn, name, kind in rows), rows
assert any(name == "tag_box" and kind == "struct" and urn.startswith("urn:codelint:c:src/api.c:struct@") for urn, name, kind in rows), rows
assert any(urn == "urn:codelint:c:tag_box.value" for urn, name, kind in rows), rows
anon = [urn for urn, name, kind in rows if kind == "enum" and name == ""]
assert anon and all(urn.startswith("urn:codelint:c:src/api.c:enum@") for urn in anon), rows
print("anonymous tag assertions passed")
PY

note "same flags compiled into two CMake targets"
TGT="$WORKDIR/targets"
mkdir -p "$TGT/src"
cat > "$TGT/src/shared.c" << 'EOF'
int shared_value(void) { return 4; }
int use_shared(void) { return shared_value(); }
EOF
cat > "$TGT/commands.json" << EOF
{
  "compiler": "$CC",
  "commands": [
    {"file": "src/shared.c", "std": "-std=c11", "output": "CMakeFiles/alpha.dir/src/shared.c.o"},
    {"file": "src/shared.c", "std": "-std=c11", "output": "CMakeFiles/beta.dir/src/shared.c.o"}
  ]
}
EOF
write_cmake_db "$TGT" "$TGT/commands.json"
"$TOOL" scan -p "$TGT/build" --snapshot "$TGT/build/review.db" --root "$TGT" > "$TGT/scan.json"
python3 - "$TGT" "$TOOL" << 'PY'
import json, sqlite3, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
con = sqlite3.connect(proj + "/build/review.db")
units = list(con.execute("select file, config, target, output from compile_units order by target"))
assert [row[2] for row in units] == ["alpha", "beta"], units
assert len({row[1] for row in units}) == 1, units
assert units[0][3].endswith("CMakeFiles/alpha.dir/src/shared.c.o"), units
urn = con.execute("select urn from symbols where name='shared_value'").fetchone()[0]
inspected = json.loads(subprocess.check_output(
    [tool, "inspect", urn, "--snapshot", proj + "/build/review.db"], text=True))
assert inspected["symbol"]["targets"] == ["alpha", "beta"], inspected
callers = json.loads(subprocess.check_output(
    [tool, "callers", urn, "--target", "beta", "--snapshot", proj + "/build/review.db", "--limit", "20"],
    text=True))
assert callers["callers"] and all(item.get("target") == "beta" for item in callers["callers"]), callers
collapsed = json.loads(subprocess.check_output(
    [tool, "callers", "shared_value", "--snapshot", proj + "/build/review.db", "--limit", "20"],
    text=True))
assert collapsed["found"] == 1, collapsed
assert collapsed["callers"][0]["file"] == "src/shared.c", collapsed
assert set(collapsed["callers"][0].get("targets") or [collapsed["callers"][0].get("target")]) == {
    "alpha",
    "beta",
}, collapsed
print("target assertions passed")
PY

note "same C name with different signatures stays split"
SIG="$WORKDIR/sigs"
mkdir -p "$SIG/include" "$SIG/src"
cat > "$SIG/include/server.h" << 'EOF'
void bytesToHuman(unsigned long long n);
EOF
cat > "$SIG/include/cli.h" << 'EOF'
void bytesToHuman(char *buf, unsigned long a, long long b);
EOF
cat > "$SIG/src/server.c" << 'EOF'
#include "server.h"
void bytesToHuman(unsigned long long n) { (void)n; }
void use_server(void) { bytesToHuman(1); }
EOF
cat > "$SIG/src/cli.c" << 'EOF'
#include "cli.h"
void bytesToHuman(char *buf, unsigned long a, long long b) {
  (void)buf;
  (void)a;
  (void)b;
}
void use_cli(void) { bytesToHuman(0, 1, 2); }
EOF
cat > "$SIG/src/app.c" << 'EOF'
#include "server.h"
void use_app(void) { bytesToHuman(2); }
EOF
write_db "$SIG" "$CC" "-std=c11" src/server.c src/cli.c src/app.c
"$TOOL" scan -p "$SIG/build" --snapshot "$SIG/build/review.db" --root "$SIG" > "$SIG/scan.json"
python3 - "$SIG" "$TOOL" << 'PY'
import json, sqlite3, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
con = sqlite3.connect(proj + "/build/review.db")
con.row_factory = sqlite3.Row
rows = [dict(s) for s in con.execute(
    "select urn as id, signature, definition_file from symbols where name='bytesToHuman' order by definition_file")]
assert len(rows) == 2, rows
assert {s["definition_file"] for s in rows} == {"src/cli.c", "src/server.c"}, rows
assert len({s["id"] for s in rows}) == 2, rows
schema = con.execute("select value from meta where key='schema_version'").fetchone()[0]
assert schema == "4", schema

def run(*args):
    return json.loads(subprocess.check_output([tool, *args], text=True))

server = run("inspect", "src/server.c:bytesToHuman", "--snapshot", proj + "/build/review.db")
assert "unsigned long long" in server["symbol"]["signature"], server
cli = run("lookup", "--snapshot", proj + "/build/review.db",
          "--symbol", "bytesToHuman(char*,unsignedlong,longlong)", "--limit", "20")
assert any(item["definition_file"] == "src/cli.c" for item in cli["targets"]), cli
server_id = next(s["id"] for s in rows if s["definition_file"] == "src/server.c")
callers = run("callers", server_id, "--snapshot", proj + "/build/review.db", "--limit", "20")
files = {item["file"] for item in callers["callers"]}
assert "src/server.c" in files and "src/app.c" in files, callers
print("signature split assertions passed")
PY

note "identical definitions across configs do not need --config"
SAME="$WORKDIR/samecfg"
mkdir -p "$SAME/src"
cat > "$SAME/src/same.c" << 'EOF'
int shared_fn(void) { return FLAG; }
int use_shared_fn(void) { return shared_fn(); }
EOF
cat > "$SAME/commands.json" << EOF
{
  "compiler": "$CC",
  "commands": [
    {"file": "src/same.c", "std": "-std=c11", "flags": "-DFLAG=7", "output": "CMakeFiles/left.dir/src/same.c.o"},
    {"file": "src/same.c", "std": "-std=c11", "flags": "-DFLAG=7 -DEXTRA=1", "output": "CMakeFiles/right.dir/src/same.c.o"}
  ]
}
EOF
write_cmake_db "$SAME" "$SAME/commands.json"
"$TOOL" scan -p "$SAME/build" --snapshot "$SAME/build/review.db" --root "$SAME" > "$SAME/scan.json"
python3 - "$SAME" "$TOOL" << 'PY'
import json, sqlite3, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
con = sqlite3.connect(proj + "/build/review.db")
cfgs = {row[0] for row in con.execute("select config from symbols where name='shared_fn'")}
assert len(cfgs) == 2, cfgs
inspected = json.loads(subprocess.check_output(
    [tool, "inspect", "shared_fn", "--snapshot", proj + "/build/review.db"], text=True))
assert inspected["symbol"]["definition_file"] == "src/same.c", inspected
callers = json.loads(subprocess.check_output(
    [tool, "callers", "shared_fn", "--snapshot", proj + "/build/review.db", "--limit", "20"],
    text=True))
assert callers["found"] == 1, callers
print("identical config assertions passed")
PY

note "declaration line uses the function name"
DECL="$WORKDIR/declline"
mkdir -p "$DECL/src"
cat > "$DECL/src/export.c" << 'EOF'
#define API
API int exported(void) {
  return 1;
}
EOF
write_db "$DECL" "$CC" "-std=c11" src/export.c
"$TOOL" scan -p "$DECL/build" --snapshot "$DECL/build/review.db" --root "$DECL" > /dev/null
python3 - "$DECL" "$TOOL" << 'PY'
import json, sqlite3, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
con = sqlite3.connect(proj + "/build/review.db")
row = con.execute("select line, end_line, definition_line, definition_end_line from symbols where name='exported'").fetchone()
assert row[0] == 2, row
assert row[1] >= 3, row
assert row[3] > row[2], row
body = json.loads(subprocess.check_output(
    [tool, "lookup", "--snapshot", proj + "/build/review.db", "--file", "src/export.c", "--lines", "3:3"],
    text=True))
assert any(item["qualified_name"] == "exported" for item in body["targets"]), body
print("declaration line assertions passed")
PY

note "declaration-site type mentions stay out of merged refs"
OWN="$WORKDIR/ownerrefs"
mkdir -p "$OWN/include" "$OWN/src"
cat > "$OWN/include/item.h" << 'EOF'
#pragma once
typedef struct ItemRec {
  int value;
} Item;
int take(Item *item);
EOF
cat > "$OWN/src/use.c" << 'EOF'
#include "item.h"
int take(Item *item) {
  return item ? item->value : 0;
}
int use_item(void) {
  Item item;
  item.value = 1;
  return take(&item);
}
EOF
cat > "$OWN/src/other.c" << 'EOF'
#include "item.h"
int other(void) { return 0; }
EOF
write_db "$OWN" "$CC" "-std=c11" src/use.c src/other.c
"$TOOL" scan -p "$OWN/build" --snapshot "$OWN/build/review.db" --root "$OWN" > "$OWN/scan.json"
python3 - "$OWN" "$TOOL" << 'PY'
import json, sqlite3, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
con = sqlite3.connect(proj + "/build/review.db")
blank = con.execute("select count(*) from refs where from_urn is null or from_urn=''").fetchone()[0]
assert blank == 0, blank
sig_line = con.execute(
    "select line from symbols where name='take' and file='include/item.h'"
).fetchone()[0]
body_line = 6

def run(*args):
    return json.loads(subprocess.check_output([tool, *args], text=True))

take = run("inspect", "take", "--snapshot", proj + "/build/review.db")
assert "Item" in take["symbol"]["signature"], take
usages = run("usages", "Item", "--snapshot", proj + "/build/review.db", "--limit", "20")
assert any(item["file"] == "src/use.c" and item["line"] == body_line for item in usages["usages"]), usages
assert all(not (item["file"] == "include/item.h" and item["line"] == sig_line) for item in usages["usages"]), usages
body_hits = [item for item in usages["usages"] if item["file"] == "src/use.c" and item["line"] == body_line]
assert len(body_hits) == 1, usages
print("owner ref assertions passed")
PY

note "test directory is not scanned"
SKIP="$WORKDIR/skiptest"
mkdir -p "$SKIP/src" "$SKIP/test"
cat > "$SKIP/src/lib.c" << 'EOF'
int lib_value(void) { return 1; }
EOF
cat > "$SKIP/test/lib_test.c" << 'EOF'
int lib_value(void);
int main(void) { return lib_value() == 1 ? 0 : 1; }
EOF
write_db "$SKIP" "$CC" "-std=c11" src/lib.c test/lib_test.c
"$TOOL" scan -p "$SKIP/build" --snapshot "$SKIP/build/review.db" --root "$SKIP" > "$SKIP/scan.json"
python3 - "$SKIP" << 'PY'
import json, sqlite3, sys
proj = sys.argv[1]
scan = json.load(open(proj + "/scan.json"))
assert scan["translation_units"] == 1, scan
con = sqlite3.connect(proj + "/build/review.db")
files = [row[0] for row in con.execute("select file from compile_units")]
assert files == ["src/lib.c"], files
names = {row[0] for row in con.execute("select name from symbols")}
assert "lib_value" in names, names
assert "main" not in names, names
print("test directory skip assertions passed")
PY

note "scan include/exclude limits translation units and persists policy"
POLICY="$WORKDIR/policy"
mkdir -p "$POLICY/include" "$POLICY/src" "$POLICY/src/generated" "$POLICY/tests"
cat > "$POLICY/include/shared.h" << 'EOF'
#pragma once
int shared_value(void);
EOF
cat > "$POLICY/src/keep.c" << 'EOF'
#include "shared.h"
int keep(void) { return shared_value(); }
EOF
cat > "$POLICY/src/drop.c" << 'EOF'
int drop(void) { return 2; }
EOF
cat > "$POLICY/src/generated/gen.c" << 'EOF'
int generated_value(void) { return 3; }
EOF
cat > "$POLICY/src/shared.c" << 'EOF'
#include "shared.h"
int shared_value(void) { return 7; }
EOF
cat > "$POLICY/tests/keep_test.c" << 'EOF'
int keep(void);
int main(void) { return keep() == 7 ? 0 : 1; }
EOF
write_db "$POLICY" "$CC" "-std=c11" src/keep.c src/drop.c src/generated/gen.c src/shared.c tests/keep_test.c
"$TOOL" scan -p "$POLICY/build" --snapshot "$POLICY/build/review.db" --root "$POLICY" \
  --include 'src/**' --exclude 'src/generated/**' > "$POLICY/scan1.json" 2> "$POLICY/scan1.err"
python3 - "$POLICY" << 'PY'
import json, sqlite3, sys
proj = sys.argv[1]
scan = json.load(open(proj + "/scan1.json"))
assert scan["translation_units"] == 3, scan
con = sqlite3.connect(proj + "/build/review.db")
files = {row[0] for row in con.execute("select file from compile_units")}
assert files == {"src/keep.c", "src/drop.c", "src/shared.c"}, files
names = {row[0] for row in con.execute("select name from symbols")}
assert "keep" in names and "drop" in names and "shared_value" in names, names
assert "generated_value" not in names and "main" not in names, names
hashed = {row[0] for row in con.execute("select path from files")}
assert "include/shared.h" in hashed, hashed
meta = dict(con.execute("select key, value from meta"))
assert json.loads(meta["path_includes"]) == ["src/**"], meta
assert json.loads(meta["path_excludes"]) == ["src/generated/**"], meta
print("include/exclude scan assertions passed")
PY

note "incremental scan reuses stored include/exclude"
"$TOOL" scan -p "$POLICY/build" --snapshot "$POLICY/build/review.db" --root "$POLICY" \
  > "$POLICY/scan2.json" 2> "$POLICY/scan2.err"
grep -q "reindexed 0 of 3" "$POLICY/scan2.err"
python3 - "$POLICY" << 'PY'
import sqlite3, sys
con = sqlite3.connect(sys.argv[1] + "/build/review.db")
files = {row[0] for row in con.execute("select file from compile_units")}
assert files == {"src/keep.c", "src/drop.c", "src/shared.c"}, files
print("stored policy reuse assertions passed")
PY

note "header outside include still dirties included translation units"
printf '\n// header change\n' >> "$POLICY/include/shared.h"
"$TOOL" scan -p "$POLICY/build" --snapshot "$POLICY/build/review.db" --root "$POLICY" \
  > "$POLICY/scan3.json" 2> "$POLICY/scan3.err"
grep -q "reindexed 2 of 3" "$POLICY/scan3.err"

note "explicit include/exclude override recomputes affected translation units"
"$TOOL" scan -p "$POLICY/build" --snapshot "$POLICY/build/review.db" --root "$POLICY" \
  --include 'src/keep.c' --include 'src/shared.c' > "$POLICY/scan4.json" 2> "$POLICY/scan4.err"
python3 - "$POLICY" << 'PY'
import json, sqlite3, sys
proj = sys.argv[1]
scan = json.load(open(proj + "/scan4.json"))
assert scan["translation_units"] == 2, scan
con = sqlite3.connect(proj + "/build/review.db")
files = {row[0] for row in con.execute("select file from compile_units")}
assert files == {"src/keep.c", "src/shared.c"}, files
names = {row[0] for row in con.execute("select name from symbols")}
assert "drop" not in names, names
meta = dict(con.execute("select key, value from meta"))
assert json.loads(meta["path_includes"]) == ["src/keep.c", "src/shared.c"], meta
assert json.loads(meta["path_excludes"]) == [], meta
print("policy override assertions passed")
PY

note "old snapshot without path policy uses default excludes"
python3 - "$POLICY" << 'PY'
import sqlite3, sys
con = sqlite3.connect(sys.argv[1] + "/build/review.db")
con.execute("delete from meta where key in ('path_policy', 'path_includes', 'path_excludes')")
con.commit()
print("stripped path policy metadata")
PY
"$TOOL" scan -p "$POLICY/build" --snapshot "$POLICY/build/review.db" --root "$POLICY" \
  > "$POLICY/scan5.json" 2> "$POLICY/scan5.err"
python3 - "$POLICY" << 'PY'
import json, sqlite3, sys
proj = sys.argv[1]
scan = json.load(open(proj + "/scan5.json"))
assert scan["translation_units"] == 4, scan
con = sqlite3.connect(proj + "/build/review.db")
files = {row[0] for row in con.execute("select file from compile_units")}
assert files == {"src/keep.c", "src/drop.c", "src/generated/gen.c", "src/shared.c"}, files
assert "tests/keep_test.c" not in files, files
meta = dict(con.execute("select key, value from meta"))
assert meta.get("path_policy") == "1", meta
assert json.loads(meta["path_includes"]) == [], meta
assert json.loads(meta["path_excludes"]) == [], meta
print("legacy snapshot default policy assertions passed")
PY

note "concurrent read-only queries"
python3 - "$INC" "$TOOL" << 'PY'
import json, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
snap = proj + "/build/review.db"
cmd = [tool, "lookup", "--snapshot", snap, "--file", "src/left.c", "--lines", "2:2", "--limit", "20"]
procs = [subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) for _ in range(2)]
rows = []
for proc in procs:
    out, err = proc.communicate(timeout=30)
    assert proc.returncode == 0, err
    rows.append(json.loads(out))
assert rows[0]["targets"] == rows[1]["targets"], rows
print("concurrent query assertions passed")
PY

note "local lookup and callers still work without --server"
SERVE="$WORKDIR/serve"
mkdir -p "$SERVE/include" "$SERVE/src"
cat > "$SERVE/include/vehicle.h" << 'EOF'
#pragma once
int get_speed(void);
EOF
cat > "$SERVE/src/vehicle.c" << 'EOF'
#include "vehicle.h"
int get_speed(void) { return -1; }
EOF
cat > "$SERVE/src/controller.c" << 'EOF'
#include "vehicle.h"
int update(void) {
  if (get_speed() < 0) {
    return 1;
  }
  return 0;
}
EOF
cat > "$SERVE/src/logger.c" << 'EOF'
#include "vehicle.h"
int log_speed(void) { return 0; }
EOF
write_db "$SERVE" "$CC" "-std=c11" src/vehicle.c src/controller.c src/logger.c
"$TOOL" scan -p "$SERVE/build" --snapshot "$SERVE/build/review.db" --root "$SERVE" > /dev/null
python3 - "$SERVE" "$TOOL" << 'PY'
import json, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
snap = proj + "/build/review.db"

def run(*args):
    return json.loads(subprocess.check_output([tool, *args], text=True))

lookup = run("lookup", "--snapshot", snap, "--file", "src/controller.c", "--lines", "2:5", "--limit", "20")
assert lookup.get("stale") is False, lookup
assert any(item["qualified_name"] == "update" for item in lookup["targets"]), lookup
callers = run("callers", "get_speed", "--snapshot", snap, "--limit", "20")
assert any(item["file"] == "src/controller.c" for item in callers["callers"]), callers
assert all(item["file"] != "src/logger.c" for item in callers["callers"]), callers
print("local lookup/callers without --server assertions passed")
PY

note "serve answers --server queries with the same JSON as the local CLI"
"$TOOL" serve -p "$SERVE/build" --snapshot "$SERVE/build/review.db" --root "$SERVE" \
  > "$WORKDIR/serve.out" 2> "$WORKDIR/serve.err" &
SERVE_PID=$!
cleanup_serve() {
  if kill -0 "$SERVE_PID" 2>/dev/null; then
    kill "$SERVE_PID" 2>/dev/null || true
    wait "$SERVE_PID" 2>/dev/null || true
  fi
}
trap 'cleanup_serve; rm -rf "$WORKDIR"' EXIT
python3 - "$SERVE" "$TOOL" << 'PY'
import json, os, subprocess, sys, time
proj, tool = sys.argv[1], sys.argv[2]
sock = proj + "/build/review.sock"
snap = proj + "/build/review.db"
deadline = time.time() + 30
while time.time() < deadline and not os.path.exists(sock):
    time.sleep(0.05)
assert os.path.exists(sock), open(os.path.dirname(proj) + "/serve.err").read()

def run(*args):
    return json.loads(subprocess.check_output([tool, *args], text=True))

local_lookup = run("lookup", "--snapshot", snap, "--file", "src/controller.c", "--lines", "2:5", "--limit", "20")
remote_lookup = run("lookup", "--server", sock, "--file", "src/controller.c", "--lines", "2:5", "--limit", "20")
assert remote_lookup == local_lookup, (remote_lookup, local_lookup)

local_inspect = run("inspect", "get_speed", "--snapshot", snap)
remote_inspect = run("inspect", "get_speed", "--server", sock)
assert remote_inspect == local_inspect, (remote_inspect, local_inspect)

local_callers = run("callers", "get_speed", "--snapshot", snap, "--limit", "20")
remote_callers = run("callers", "get_speed", "--server", sock, "--limit", "20")
assert remote_callers == local_callers, (remote_callers, local_callers)
assert any(item["file"] == "src/controller.c" for item in remote_callers["callers"]), remote_callers
print("serve vs local query assertions passed")
PY

note "server refresh sees a source edit without a manual scan"
python3 - "$SERVE" << 'PY'
import sys
path = sys.argv[1] + "/src/vehicle.c"
text = open(path).read().replace("return -1;", "return 7;")
open(path, "w").write(text)
print("rewrote vehicle.c")
PY
python3 - "$SERVE" "$TOOL" << 'PY'
import json, subprocess, sys, time
proj, tool = sys.argv[1], sys.argv[2]
sock = proj + "/build/review.sock"

def run(*args):
    return json.loads(subprocess.check_output([tool, *args], text=True))

deadline = time.time() + 15
inspected = None
while time.time() < deadline:
    inspected = run("inspect", "get_speed", "--server", sock)
    if "return 7;" in inspected.get("source", ""):
        break
    time.sleep(0.1)
assert inspected and "return 7;" in inspected.get("source", ""), inspected
print("server refresh assertions passed")
PY

note "server sees new callers after a source edit without a manual scan"
python3 - "$SERVE" << 'PY'
import sys
path = sys.argv[1] + "/src/logger.c"
open(path, "w").write('#include "vehicle.h"\nint log_speed(void) { return get_speed(); }\n')
print("rewrote logger.c to call get_speed")
PY
python3 - "$SERVE" "$TOOL" << 'PY'
import json, subprocess, sys, time
proj, tool = sys.argv[1], sys.argv[2]
sock = proj + "/build/review.sock"

def run(*args):
    return json.loads(subprocess.check_output([tool, *args], text=True))

deadline = time.time() + 15
callers = None
while time.time() < deadline:
    callers = run("callers", "get_speed", "--server", sock, "--limit", "20")
    files = {item["file"] for item in callers.get("callers", [])}
    if "src/logger.c" in files and "src/controller.c" in files:
        break
    time.sleep(0.1)
files = {item["file"] for item in callers.get("callers", [])}
assert files >= {"src/controller.c", "src/logger.c"}, callers
print("server source-edit caller assertions passed")
PY

note "server sees new callers after a header edit without a manual scan"
python3 - "$SERVE" << 'PY'
import sys
path = sys.argv[1] + "/include/vehicle.h"
open(path, "w").write(
    "#pragma once\n"
    "int get_speed(void);\n"
    "static inline int peek_speed(void) { return get_speed(); }\n"
)
print("rewrote vehicle.h with a new caller")
PY
python3 - "$SERVE" "$TOOL" << 'PY'
import json, subprocess, sys, time
proj, tool = sys.argv[1], sys.argv[2]
sock = proj + "/build/review.sock"

def run(*args):
    return json.loads(subprocess.check_output([tool, *args], text=True))

deadline = time.time() + 15
callers = None
while time.time() < deadline:
    callers = run("callers", "get_speed", "--server", sock, "--limit", "20")
    files = {item["file"] for item in callers.get("callers", [])}
    if "include/vehicle.h" in files:
        break
    time.sleep(0.1)
files = {item["file"] for item in callers.get("callers", [])}
assert "include/vehicle.h" in files, callers
print("server header-edit caller assertions passed")
PY

note "live server reindexes a timestamp-preserving rewrite"
python3 - "$SERVE" << 'PY'
import os, sys
path = sys.argv[1] + "/src/vehicle.c"
before = os.stat(path)
text = open(path).read()
assert "return 7;" in text, text
open(path, "w").write(text.replace("return 7;", "return 9;"))
os.utime(path, ns=(before.st_atime_ns, before.st_mtime_ns))
after = os.stat(path)
assert after.st_size == before.st_size, (after.st_size, before.st_size)
assert after.st_mtime_ns == before.st_mtime_ns, (after.st_mtime_ns, before.st_mtime_ns)
print("rewrote vehicle.c with preserved size and mtime")
PY
python3 - "$SERVE" "$TOOL" << 'PY'
import json, subprocess, sys, time
proj, tool = sys.argv[1], sys.argv[2]
sock = proj + "/build/review.sock"
deadline = time.time() + 15
inspected = None
while time.time() < deadline:
    inspected = json.loads(subprocess.check_output(
        [tool, "inspect", "get_speed", "--server", sock], text=True))
    if "return 9;" in inspected.get("source", ""):
        break
    time.sleep(0.1)
assert inspected and "return 9;" in inspected.get("source", ""), inspected
print("timestamp-preserving live server assertions passed")
PY

note "server hash fallback reindexes a timestamp-preserving rewrite"
# Stop the watcher-backed server so the next serve must hash indexed files.
cleanup_serve
python3 - "$SERVE" << 'PY'
import os, sys
path = sys.argv[1] + "/src/vehicle.c"
before = os.stat(path)
text = open(path).read()
assert "return 9;" in text, text
open(path, "w").write(text.replace("return 9;", "return 8;"))
os.utime(path, ns=(before.st_atime_ns, before.st_mtime_ns))
after = os.stat(path)
assert after.st_size == before.st_size, (after.st_size, before.st_size)
assert after.st_mtime_ns == before.st_mtime_ns, (after.st_mtime_ns, before.st_mtime_ns)
print("rewrote vehicle.c with preserved size and mtime")
PY
"$TOOL" serve -p "$SERVE/build" --snapshot "$SERVE/build/review.db" --root "$SERVE" \
  > "$WORKDIR/serve_mtime.out" 2> "$WORKDIR/serve_mtime.err" &
SERVE_PID=$!
python3 - "$SERVE" "$TOOL" << 'PY'
import json, os, subprocess, sys, time
proj, tool = sys.argv[1], sys.argv[2]
sock = proj + "/build/review.sock"
deadline = time.time() + 30
while time.time() < deadline and not os.path.exists(sock):
    time.sleep(0.05)
assert os.path.exists(sock), open(os.path.dirname(proj) + "/serve_mtime.err").read()
inspected = json.loads(subprocess.check_output(
    [tool, "inspect", "get_speed", "--server", sock], text=True))
assert "return 8;" in inspected.get("source", ""), inspected
print("timestamp-preserving server hash fallback assertions passed")
PY

note "two --server clients can query at once"
python3 - "$SERVE" "$TOOL" << 'PY'
import json, subprocess, sys
proj, tool = sys.argv[1], sys.argv[2]
sock = proj + "/build/review.sock"
cmd = [tool, "lookup", "--server", sock, "--file", "src/controller.c", "--lines", "2:5", "--limit", "20"]
procs = [subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) for _ in range(2)]
rows = []
for proc in procs:
    out, err = proc.communicate(timeout=30)
    assert proc.returncode == 0, err
    assert "locked" not in err.lower(), err
    assert "database is locked" not in (out + err).lower(), (out, err)
    rows.append(json.loads(out))
assert rows[0]["targets"] == rows[1]["targets"], rows
print("concurrent server query assertions passed")
PY

cleanup_serve
python3 - "$SERVE" << 'PY'
import os, sys
sock = sys.argv[1] + "/build/review.sock"
assert not os.path.exists(sock), sock
print("socket cleanup assertions passed")
PY

note "include/exclude constrain scan and serve"
PSERVE="$WORKDIR/pserve"
mkdir -p "$PSERVE/include" "$PSERVE/src" "$PSERVE/src/generated"
cat > "$PSERVE/include/shared.h" << 'EOF'
#pragma once
int shared_value(void);
EOF
cat > "$PSERVE/src/keep.c" << 'EOF'
#include "shared.h"
int keep(void) { return shared_value(); }
EOF
cat > "$PSERVE/src/generated/gen.c" << 'EOF'
int generated_value(void) { return 3; }
EOF
cat > "$PSERVE/src/shared.c" << 'EOF'
#include "shared.h"
int shared_value(void) { return 7; }
EOF
write_db "$PSERVE" "$CC" "-std=c11" src/keep.c src/generated/gen.c src/shared.c
"$TOOL" scan -p "$PSERVE/build" --snapshot "$PSERVE/build/review.db" --root "$PSERVE" \
  --include 'src/**' --exclude 'src/generated/**' > "$PSERVE/scan.json" 2> "$PSERVE/scan.err"
python3 - "$PSERVE" << 'PY'
import json, sqlite3, sys
proj = sys.argv[1]
scan = json.load(open(proj + "/scan.json"))
assert scan["translation_units"] == 2, scan
con = sqlite3.connect(proj + "/build/review.db")
files = {row[0] for row in con.execute("select file from compile_units")}
assert files == {"src/keep.c", "src/shared.c"}, files
names = {row[0] for row in con.execute("select name from symbols")}
assert "keep" in names and "shared_value" in names, names
assert "generated_value" not in names, names
print("include/exclude scan for serve assertions passed")
PY
"$TOOL" serve -p "$PSERVE/build" --snapshot "$PSERVE/build/review.db" --root "$PSERVE" \
  --include 'src/**' --exclude 'src/generated/**' \
  > "$WORKDIR/pserve.out" 2> "$WORKDIR/pserve.err" &
SERVE_PID=$!
python3 - "$PSERVE" "$TOOL" "$WORKDIR/pserve.err" << 'PY'
import json, os, sqlite3, subprocess, sys, time
proj, tool, err_path = sys.argv[1], sys.argv[2], sys.argv[3]
sock = proj + "/build/review.sock"
snap = proj + "/build/review.db"
deadline = time.time() + 30
while time.time() < deadline and not os.path.exists(sock):
    time.sleep(0.05)
assert os.path.exists(sock), open(err_path).read()

def run(*args):
    return subprocess.run([tool, *args], text=True, capture_output=True)

keep = run("inspect", "keep", "--server", sock)
assert keep.returncode == 0, keep.stderr
keep_json = json.loads(keep.stdout)
assert keep_json["symbol"]["id"] == "urn:codelint:c:keep()", keep_json

generated = run("inspect", "generated_value", "--server", sock)
assert generated.returncode != 0, generated.stdout
assert "unknown" in generated.stderr.lower() or "generated_value" in generated.stderr, generated.stderr

def snapshot_id():
    return sqlite3.connect(snap).execute(
        "select value from meta where key='snapshot_id'").fetchone()[0]

def reindex_lines():
    return [line for line in open(err_path) if "reindexed " in line]

before_id = snapshot_id()
before_reindex = reindex_lines()
path = proj + "/src/generated/gen.c"
open(path, "w").write("int generated_value(void) { return 4; }\n")
time.sleep(0.4)
keep_again = run("inspect", "keep", "--server", sock)
assert keep_again.returncode == 0, keep_again.stderr
generated_again = run("inspect", "generated_value", "--server", sock)
assert generated_again.returncode != 0, generated_again.stdout
after_id = snapshot_id()
after_reindex = reindex_lines()
assert after_id == before_id, (after_id, before_id)
assert after_reindex == before_reindex, (after_reindex, before_reindex)
con = sqlite3.connect(snap)
files = {row[0] for row in con.execute("select file from compile_units")}
assert files == {"src/keep.c", "src/shared.c"}, files
names = {row[0] for row in con.execute("select name from symbols")}
assert "generated_value" not in names, names
print("excluded path edit assertions passed")

open(proj + "/include/shared.h", "a").write("\n// header change\n")
deadline = time.time() + 15
header_reindex = before_reindex
while time.time() < deadline:
    shared = run("inspect", "shared_value", "--server", sock)
    assert shared.returncode == 0, shared.stderr
    header_reindex = reindex_lines()
    if header_reindex != before_reindex:
        break
    time.sleep(0.1)
assert header_reindex != before_reindex, open(err_path).read()
assert any("reindexed " in line and "reindexed 0 of" not in line for line in header_reindex[len(before_reindex):]), header_reindex
shared_json = json.loads(run("inspect", "shared_value", "--server", sock).stdout)
assert "return 7;" in shared_json.get("source", ""), shared_json
callers = json.loads(run("callers", "shared_value", "--server", sock, "--limit", "20").stdout)
assert any(item["file"] == "src/keep.c" for item in callers["callers"]), callers
print("in-scope header reindex assertions passed")
PY
cleanup_serve
python3 - "$PSERVE" << 'PY'
import os, sys
sock = sys.argv[1] + "/build/review.sock"
assert not os.path.exists(sock), sock
print("policy serve socket cleanup assertions passed")
PY
trap 'rm -rf "$WORKDIR"' EXIT

if [[ "$fail" -ne 0 ]]; then
  echo "review tests failed" >&2
  exit 1
fi
echo "all cpp-review-context tests passed"
