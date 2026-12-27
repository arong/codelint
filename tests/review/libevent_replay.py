#!/usr/bin/env python3
"""Replay cpp-review-context against an existing libevent build.

The compile database is used as generated. Call locations come from LLVM IR
debug info, deduplicated by API, file, and line. Inline header calls stay
attributed to the header.
"""

import collections
import json
import os
import pathlib
import re
import shlex
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

PINNED = "79ddfb460847999b807cba76d04e73891f29c6ee"
FUNCS = {
    "evbuffer_add": ("buffer.c", 1735),
    "evbuffer_get_length": ("buffer.c", 607),
    "event_base_dispatch": ("event.c", 1829),
    "event_base_new": ("event.c", 520),
    "bufferevent_write": ("bufferevent.c", 452),
}


def run_tool(tool, args, stdin=None):
    return subprocess.run(
        [tool, *args],
        text=True,
        input=stdin,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        check=True,
    ).stdout


def compiler_and_flags(command):
    args = shlex.split(command["command"]) if "command" in command else list(command["arguments"])
    if "-o" in args:
        index = args.index("-o")
        args = args[:index] + args[index + 2 :]
    return args


def ir_calls(command, root):
    args = compiler_and_flags(command)
    emitted = subprocess.run(
        args + ["-S", "-emit-llvm", "-O0", "-gline-tables-only", "-o", "-"],
        cwd=command["directory"],
        text=True,
        capture_output=True,
        check=True,
    ).stdout
    meta = dict(re.findall(r"^!(\d+) = (.*)$", emitted, re.M))
    found = set()
    for name, dbg in re.findall(r"^ +.*?\bcall\b[^\n]*?@(\w+)\([^\n]*?!dbg !(\d+)", emitted, re.M):
        if name not in FUNCS:
            continue
        node = meta[dbg]
        line = int(re.search(r"line: (\d+)", node).group(1))
        while "!DIFile(" not in node:
            nxt = re.search(r"file: !(\d+)", node) or re.search(r"scope: !(\d+)", node)
            node = meta[nxt.group(1)]
        filename, directory = re.search(r'filename: "(.*?)", directory: "(.*?)"', node).groups()
        path = (pathlib.Path(command["directory"]) / directory / filename).resolve()
        try:
            rel = str(path.relative_to(root))
        except ValueError:
            rel = str(path)
        found.add((name, rel, line))
    return found


def reference_calls(commands, root):
    workers = min(4, os.cpu_count() or 1)
    with ThreadPoolExecutor(workers) as pool:
        return sorted(set().union(*pool.map(lambda command: ir_calls(command, root), commands)))


def main():
    if len(sys.argv) != 5:
        print("usage: libevent_replay.py <tool> <libevent-src> <compile-db-dir> <workdir>", file=sys.stderr)
        return 2
    tool, src, build, work = sys.argv[1:]
    root = pathlib.Path(src).resolve()
    db_dir = pathlib.Path(build).resolve()
    out_dir = pathlib.Path(work)
    out_dir.mkdir(parents=True, exist_ok=True)

    head = subprocess.run(
        ["git", "-C", str(root), "rev-parse", "HEAD"],
        text=True,
        capture_output=True,
    )
    if head.returncode == 0 and head.stdout.strip() != PINNED:
        print(f"libevent HEAD is {head.stdout.strip()}, expected {PINNED}", file=sys.stderr)
        return 1

    commands = json.loads((db_dir / "compile_commands.json").read_text())
    sources = {command["file"] for command in commands}
    snapshot = out_dir / "review.db"
    started = time.monotonic()
    scan = json.loads(
        run_tool(tool, ["scan", "-p", str(db_dir), "--snapshot", str(snapshot), "--root", str(root)])
    )
    scan_s = time.monotonic() - started
    if scan["translation_units_failed"] != 0 or scan["gaps"]:
        print(json.dumps(scan, indent=2))
        print("libevent scan reported parse failures", file=sys.stderr)
        return 1

    calls_path = out_dir / "calls.json"
    if calls_path.exists():
        truth = [tuple(item) for item in json.loads(calls_path.read_text())]
    else:
        truth = reference_calls(commands, root)
        calls_path.write_text(json.dumps(truth))

    requests = [{"id": name, "file": file, "lines": [line, line]} for name, (file, line) in FUNCS.items()]
    batch = run_tool(
        tool,
        ["lookup", "--snapshot", str(snapshot), "--batch", "-", "--limit", "1000", "--max-bytes", "0"],
        stdin="".join(json.dumps(item) + "\n" for item in requests),
    )
    rows = [json.loads(line) for line in batch.splitlines() if line.strip()]
    matched = reference = extra = 0
    for (name, (file, _line)), row in zip(FUNCS.items(), rows):
        expected = {(path, line) for api, path, line in truth if api == name and path != file}
        got = {(item["file"], item["line"]) for item in row["callers"] if item["file"] != file}
        matched += len(got & expected)
        reference += len(expected)
        extra += len(got - expected)
        print(
            f"{name}: matched {len(got & expected)}/{len(expected)} extra {len(got - expected)}"
        )
        if got != expected:
            print("  missed", sorted(expected - got)[:8])
            print("  extra", sorted(got - expected)[:8])
            return 1

    body = json.loads(
        run_tool(
            tool,
            [
                "lookup",
                "--snapshot",
                str(snapshot),
                "--file",
                "bufferevent.c",
                "--lines",
                "454:454",
                "--limit",
                "20",
            ],
        )
    )
    if not any(item["name"] == "bufferevent_write" for item in body["targets"]):
        print("bufferevent.c:454 did not resolve bufferevent_write", file=sys.stderr)
        return 1
    if not any(item.get("qualified_name") == "evbuffer_add" for item in body["callees"]):
        print("bufferevent.c:454 did not associate evbuffer_add", file=sys.stderr)
        return 1

    hello = json.loads(
        run_tool(
            tool,
            [
                "lookup",
                "--snapshot",
                str(snapshot),
                "--file",
                "sample/hello-world.c",
                "--lines",
                "77:77",
                "--limit",
                "20",
            ],
        )
    )
    mains = [
        item
        for item in hello["targets"]
        if item["name"] == "main" and item.get("definition_file") == "sample/hello-world.c"
    ]
    if not mains:
        print("sample/hello-world.c:77 did not resolve that file's main", file=sys.stderr)
        return 1

    import sqlite3
    symbols = sqlite3.connect(snapshot).execute("select count(*) from symbols").fetchone()[0]
    print(
        "libevent replay ok:",
        f"sources {len(sources)}",
        f"commands {len(commands)}",
        f"scan {scan_s:.2f}s",
        f"snapshot {snapshot.stat().st_size / 2**20:.2f} MiB",
        f"symbols {symbols}",
        f"callers {matched}/{reference}",
        f"extra {extra}",
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
