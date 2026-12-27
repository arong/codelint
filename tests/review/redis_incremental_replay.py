#!/usr/bin/env python3
"""Replay consecutive Redis commits and compare incremental scan with a full scan."""

import json
import os
import sqlite3
import subprocess
import sys
from pathlib import Path


def run(cmd, cwd=None, check=True):
    return subprocess.run(cmd, cwd=cwd, check=check, text=True, capture_output=True)


def generate_compile_commands(src: Path, build: Path, compiler: str) -> int:
    build.mkdir(parents=True, exist_ok=True)
    proc = subprocess.run(
        ["make", "-n", "-B", "-C", str(src / "src"), "MALLOC=libc"],
        cwd=src,
        text=True,
        capture_output=True,
    )
    commands = []
    seen = set()
    for raw in (proc.stdout + "\n" + proc.stderr).splitlines():
        line = raw.strip()
        if ";" in line:
            line = line.split(";")[-1].strip()
        if " -c " not in line:
            continue
        parts = line.split()
        if not parts:
            continue
        compiler_name = os.path.basename(parts[0])
        if compiler_name not in (compiler, "cc", "gcc", "clang", "clang-15", "clang-16"):
            continue
        src_file = None
        for i, part in enumerate(parts):
            if part == "-c" and i + 1 < len(parts):
                src_file = parts[i + 1]
                break
            if part.endswith(".c") and not part.startswith("-"):
                src_file = part
        if not src_file:
            continue
        abs_src = Path(src_file)
        if not abs_src.is_absolute():
            abs_src = (src / "src" / src_file).resolve() if not (src / src_file).exists() else (src / src_file).resolve()
        if abs_src.suffix != ".c" or not abs_src.exists():
            continue
        rel = os.path.relpath(abs_src, src)
        if rel.startswith("deps/") or "/tests/" in rel.replace("\\", "/") or rel.startswith("tests/"):
            continue
        key = str(abs_src)
        if key in seen:
            continue
        seen.add(key)
        rewritten = []
        for part in parts:
            if part == src_file:
                rewritten.append(str(abs_src))
            else:
                rewritten.append(part)
        if rewritten[0] in ("cc", "gcc", "clang"):
            rewritten[0] = compiler
        commands.append(
            {
                "directory": str(src / "src"),
                "file": str(abs_src),
                "command": " ".join(rewritten),
            }
        )
    if not commands:
        sys.stderr.write(proc.stdout)
        sys.stderr.write(proc.stderr)
        raise SystemExit("no Redis compile commands generated")
    (build / "compile_commands.json").write_text(json.dumps(commands, indent=2))
    return len(commands)


def scan(tool: str, src: Path, build: Path, snapshot: Path):
    if snapshot.exists():
        snapshot.unlink()
    err = run(
        [tool, "scan", "-p", str(build), "--snapshot", str(snapshot), "--root", str(src)],
        check=False,
    )
    if err.returncode != 0:
        sys.stderr.write(err.stdout)
        sys.stderr.write(err.stderr)
        raise SystemExit(f"scan failed for {snapshot}")
    reindexed = ""
    for line in err.stderr.splitlines():
        if line.startswith("reindexed "):
            reindexed = line
    return json.loads(err.stdout), reindexed


def table_set(db: Path, sql: str):
    con = sqlite3.connect(db)
    rows = {tuple(row) for row in con.execute(sql)}
    con.close()
    return rows


def compare(full: Path, inc: Path):
    checks = {
        "compile_units": "select file, config, command_fingerprint, target from compile_units",
        "symbols": "select urn, usr, config, name, kind, file, line, definition_file, definition_line from symbols",
        "refs": "select from_urn, to_urn, kind, file, line, column, config from refs",
        "gaps": "select kind, file, message from gaps",
        "files": "select path, sha256 from files",
    }
    diffs = {}
    for name, sql in checks.items():
        left = table_set(full, sql)
        right = table_set(inc, sql)
        if left != right:
            diffs[name] = {
                "full_only": len(left - right),
                "inc_only": len(right - left),
                "full": len(left),
                "inc": len(right),
            }
    return diffs


def main():
    tool, redis, work = sys.argv[1], Path(sys.argv[2]), Path(sys.argv[3])
    compiler = os.environ.get("CC", "clang-15")
    work.mkdir(parents=True, exist_ok=True)
    log = run(["git", "-C", str(redis), "log", "--pretty=%H", "-5"]).stdout.split()
    if len(log) < 2:
        raise SystemExit("need at least two Redis commits")
    commits = list(reversed(log))
    inc_db = work / "incremental.db"
    report = []
    for index, commit in enumerate(commits):
        run(["git", "-C", str(redis), "checkout", "--force", commit])
        build = work / "build"
        count = generate_compile_commands(redis, build, compiler)
        full_db = work / f"full-{commit[:8]}.db"
        if inc_db.exists() and index > 0:
            err = run(
                [tool, "scan", "-p", str(build), "--snapshot", str(inc_db), "--root", str(redis)],
                check=False,
            )
            if err.returncode != 0:
                sys.stderr.write(err.stdout + err.stderr)
                raise SystemExit("incremental scan failed")
            inc_json = json.loads(err.stdout)
            inc_line = next((line for line in err.stderr.splitlines() if line.startswith("reindexed ")), "")
        else:
            inc_json, inc_line = scan(tool, redis, build, inc_db)
        full_json, full_line = scan(tool, redis, build, full_db)
        diffs = compare(full_db, inc_db)
        item = {
            "commit": commit,
            "compile_commands": count,
            "incremental": inc_line,
            "full": full_line,
            "incremental_symbols": inc_json.get("symbols"),
            "full_symbols": full_json.get("symbols"),
            "match": not diffs,
            "diffs": diffs,
        }
        report.append(item)
        print(json.dumps(item), flush=True)
        if diffs:
            raise SystemExit(f"incremental snapshot diverged at {commit}: {diffs}")
    (work / "report.json").write_text(json.dumps(report, indent=2))
    print("redis incremental replay matched full scans")


if __name__ == "__main__":
    main()
