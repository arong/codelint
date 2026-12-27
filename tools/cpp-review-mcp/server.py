#!/usr/bin/env python3
"""MCP stdio server that exposes cpp-review-context to Cursor agents."""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import threading
from pathlib import Path
from typing import Any

SERVER_NAME = "cpp-review-context"
SERVER_VERSION = "0.1.0"
PROTOCOL_VERSION = "2025-03-26"
SUPPORTED_PROTOCOLS = {
    "2024-11-05",
    "2025-03-26",
    "2025-06-18",
    "2025-11-25",
}

SCAN_TIMEOUT_SEC = 600
QUERY_TIMEOUT_SEC = 60

INSTRUCTIONS = (
    "Use these tools for C/C++ definitions, callers, callees, and usages. "
    "Start from cpp_review_lookup on the file and lines you are reading, or "
    "from a symbol name. cpp_review_inspect returns one definition. "
    "cpp_review_callers, cpp_review_callees, and cpp_review_usages expand one "
    "symbol. cpp_review_diff maps the current git diff onto the snapshot. "
    "The server scans compile_commands.json when the snapshot is missing or stale."
)


def log(message: str) -> None:
    sys.stderr.write(message + "\n")
    sys.stderr.flush()


class Transport:
    def __init__(self) -> None:
        self.framing = "ndjson"

    def read(self) -> dict[str, Any] | None:
        stdin = sys.stdin.buffer
        first = stdin.readline()
        if not first:
            return None
        if first.lower().startswith(b"content-length:"):
            self.framing = "headers"
            headers = {b"content-length": first.split(b":", 1)[1].strip()}
            while True:
                line = stdin.readline()
                if not line:
                    return None
                if line in (b"\n", b"\r\n"):
                    break
                if b":" in line:
                    key, value = line.split(b":", 1)
                    headers[key.strip().lower()] = value.strip()
            length = int(headers[b"content-length"])
            body = stdin.read(length)
            if not body:
                return None
            return json.loads(body.decode("utf-8"))
        self.framing = "ndjson"
        text = first.decode("utf-8").strip()
        if not text:
            return self.read()
        return json.loads(text)

    def write(self, message: dict[str, Any]) -> None:
        payload = json.dumps(message, ensure_ascii=False, separators=(",", ":"))
        stdout = sys.stdout.buffer
        if self.framing == "headers":
            encoded = payload.encode("utf-8")
            stdout.write(f"Content-Length: {len(encoded)}\r\n\r\n".encode("ascii"))
            stdout.write(encoded)
        else:
            stdout.write(payload.encode("utf-8"))
            stdout.write(b"\n")
        stdout.flush()


class ReviewContext:
    def __init__(
        self,
        root: Path,
        tool: str | None = None,
        compile_db: str | None = None,
        snapshot: str | None = None,
    ) -> None:
        self.root = root.resolve()
        self.tool_override = tool
        self.compile_db_override = compile_db
        self.snapshot_override = snapshot
        self.lock = threading.Lock()

    def tool_path(self) -> Path:
        candidates: list[Path] = []
        if self.tool_override:
            candidates.append(Path(self.tool_override))
        env_tool = os.environ.get("CPP_REVIEW_CONTEXT")
        if env_tool:
            candidates.append(Path(env_tool))
        candidates.append(self.root / "build" / "bin" / "cpp-review-context")
        which = shutil.which("cpp-review-context")
        if which:
            candidates.append(Path(which))
        for candidate in candidates:
            if candidate.is_file() and os.access(candidate, os.X_OK):
                return candidate.resolve()
        raise FileNotFoundError(
            "cpp-review-context is not built. Run cmake --build build "
            "--target cpp-review-context, or set CPP_REVIEW_CONTEXT."
        )

    def compile_db_dir(self) -> Path:
        if self.compile_db_override:
            path = Path(self.compile_db_override)
        elif os.environ.get("CPP_REVIEW_COMPILE_DB"):
            path = Path(os.environ["CPP_REVIEW_COMPILE_DB"])
        elif (self.root / "build" / "compile_commands.json").is_file():
            path = self.root / "build"
        elif (self.root / "compile_commands.json").is_file():
            path = self.root
        else:
            raise FileNotFoundError(
                "compile_commands.json was not found in build/ or the project root. "
                "Configure CMake with CMAKE_EXPORT_COMPILE_COMMANDS=ON."
            )
        if path.is_file():
            path = path.parent
        db = path / "compile_commands.json"
        if not db.is_file():
            raise FileNotFoundError(f"compile_commands.json is missing under {path}")
        return path.resolve()

    def snapshot_path(self) -> Path:
        if self.snapshot_override:
            return Path(self.snapshot_override).resolve()
        env_snapshot = os.environ.get("CPP_REVIEW_SNAPSHOT")
        if env_snapshot:
            return Path(env_snapshot).resolve()
        return (self.compile_db_dir() / "review.db").resolve()

    def run(self, args: list[str], timeout: int) -> dict[str, Any]:
        tool = self.tool_path()
        completed = subprocess.run(
            [str(tool), *args],
            cwd=str(self.root),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            timeout=timeout,
            check=False,
        )
        stdout = completed.stdout.strip()
        stderr = completed.stderr.strip()
        if completed.returncode != 0:
            detail = stderr or stdout or f"exit {completed.returncode}"
            raise RuntimeError(detail)
        if not stdout:
            raise RuntimeError(stderr or "cpp-review-context returned no JSON")
        try:
            parsed = json.loads(stdout)
        except json.JSONDecodeError as exc:
            raise RuntimeError(f"cpp-review-context returned invalid JSON: {exc}") from exc
        if not isinstance(parsed, dict):
            raise RuntimeError("cpp-review-context returned a non-object JSON value")
        return parsed

    def scan(self) -> dict[str, Any]:
        snapshot = self.snapshot_path()
        snapshot.parent.mkdir(parents=True, exist_ok=True)
        result = self.run(
            [
                "scan",
                "-p",
                str(self.compile_db_dir()),
                "--snapshot",
                str(snapshot),
                "--root",
                str(self.root),
            ],
            SCAN_TIMEOUT_SEC,
        )
        result["root"] = str(self.root)
        result["compile_commands"] = str(self.compile_db_dir() / "compile_commands.json")
        return result

    def ensure_snapshot(self, refresh: bool = False) -> dict[str, Any] | None:
        snapshot = self.snapshot_path()
        if refresh or not snapshot.is_file():
            return self.scan()
        return None

    def query(self, args: list[str], refresh_if_stale: bool = True) -> dict[str, Any]:
        with self.lock:
            scanned = self.ensure_snapshot()
            snapshot = str(self.snapshot_path())
            result = self.run([*args, "--snapshot", snapshot], QUERY_TIMEOUT_SEC)
            if refresh_if_stale and result.get("stale"):
                scanned = self.scan()
                result = self.run([*args, "--snapshot", snapshot], QUERY_TIMEOUT_SEC)
            if scanned is not None:
                result["scan"] = {
                    "snapshot_id": scanned.get("snapshot_id"),
                    "files_indexed": scanned.get("files_indexed"),
                    "symbols": scanned.get("symbols"),
                    "translation_units_failed": scanned.get("translation_units_failed"),
                    "gaps": scanned.get("gaps"),
                }
            return result

    def scan_tool(self, refresh: bool = True) -> dict[str, Any]:
        with self.lock:
            snapshot = self.snapshot_path()
            if refresh or not snapshot.is_file():
                return self.scan()
            return {
                "snapshot": str(snapshot),
                "skipped": True,
                "reason": "snapshot already exists; pass refresh=true to rescan",
            }


def json_schema(properties: dict[str, Any], required: list[str] | None = None) -> dict[str, Any]:
    schema: dict[str, Any] = {"type": "object", "properties": properties}
    if required:
        schema["required"] = required
    return schema


COMMON_FILTERS = {
    "config": {
        "type": "string",
        "description": "Keep one compile configuration fingerprint.",
    },
    "target": {
        "type": "string",
        "description": "Keep one CMake target name.",
    },
    "limit": {
        "type": "integer",
        "minimum": 1,
        "description": "Maximum callers, callees, usages, or candidates to return.",
    },
}

TOOLS: list[dict[str, Any]] = [
    {
        "name": "cpp_review_scan",
        "description": (
            "Index the current C/C++ tree into the review snapshot. "
            "Call this after a rebuild or when lookup reports that the snapshot is stale."
        ),
        "inputSchema": json_schema(
            {
                "refresh": {
                    "type": "boolean",
                    "description": "Rescan even when a snapshot already exists. Default true.",
                }
            }
        ),
        "annotations": {"readOnlyHint": False, "idempotentHint": True, "openWorldHint": False},
    },
    {
        "name": "cpp_review_lookup",
        "description": (
            "Return C/C++ symbols for a file slice or a symbol name, plus direct callers "
            "and callees. Use this when reading a function, header, or diff hunk."
        ),
        "inputSchema": json_schema(
            {
                "file": {
                    "type": "string",
                    "description": "Source path relative to the project root, or an absolute path.",
                },
                "start_line": {
                    "type": "integer",
                    "minimum": 1,
                    "description": "First 1-based line of the slice.",
                },
                "end_line": {
                    "type": "integer",
                    "minimum": 1,
                    "description": "Last 1-based line of the slice.",
                },
                "symbol": {
                    "type": "string",
                    "description": "Symbol name, signature fragment, or URN.",
                },
                "include_source": {
                    "type": "boolean",
                    "description": "Include definition source text.",
                },
                **COMMON_FILTERS,
            }
        ),
        "annotations": {"readOnlyHint": True, "idempotentHint": True, "openWorldHint": False},
    },
    {
        "name": "cpp_review_inspect",
        "description": "Return one C/C++ symbol and its definition source.",
        "inputSchema": json_schema(
            {
                "symbol": {
                    "type": "string",
                    "description": "Symbol name, signature fragment, or URN.",
                },
                **COMMON_FILTERS,
            },
            ["symbol"],
        ),
        "annotations": {"readOnlyHint": True, "idempotentHint": True, "openWorldHint": False},
    },
    {
        "name": "cpp_review_callers",
        "description": "Return direct callers of one C/C++ function or method, with call-site snippets.",
        "inputSchema": json_schema(
            {
                "symbol": {
                    "type": "string",
                    "description": "Symbol name, signature fragment, or URN.",
                },
                **COMMON_FILTERS,
            },
            ["symbol"],
        ),
        "annotations": {"readOnlyHint": True, "idempotentHint": True, "openWorldHint": False},
    },
    {
        "name": "cpp_review_callees",
        "description": "Return direct callees of one C/C++ function or method.",
        "inputSchema": json_schema(
            {
                "symbol": {
                    "type": "string",
                    "description": "Symbol name, signature fragment, or URN.",
                },
                **COMMON_FILTERS,
            },
            ["symbol"],
        ),
        "annotations": {"readOnlyHint": True, "idempotentHint": True, "openWorldHint": False},
    },
    {
        "name": "cpp_review_usages",
        "description": "Return recorded usages of one C/C++ symbol, including non-call references.",
        "inputSchema": json_schema(
            {
                "symbol": {
                    "type": "string",
                    "description": "Symbol name, signature fragment, or URN.",
                },
                **COMMON_FILTERS,
            },
            ["symbol"],
        ),
        "annotations": {"readOnlyHint": True, "idempotentHint": True, "openWorldHint": False},
    },
    {
        "name": "cpp_review_diff",
        "description": (
            "Map the current git diff onto the snapshot and return changed symbols plus "
            "callers outside the diff."
        ),
        "inputSchema": json_schema(
            {
                "base": {
                    "type": "string",
                    "description": "Git revision to diff against, for example origin/main.",
                },
                **COMMON_FILTERS,
            }
        ),
        "annotations": {"readOnlyHint": True, "idempotentHint": True, "openWorldHint": False},
    },
]


def as_int(value: Any, name: str) -> int | None:
    if value is None:
        return None
    if isinstance(value, bool) or not isinstance(value, int):
        raise ValueError(f"{name} must be an integer")
    return value


def as_str(value: Any, name: str) -> str | None:
    if value is None:
        return None
    if not isinstance(value, str):
        raise ValueError(f"{name} must be a string")
    text = value.strip()
    return text or None


def as_bool(value: Any, name: str) -> bool | None:
    if value is None:
        return None
    if not isinstance(value, bool):
        raise ValueError(f"{name} must be a boolean")
    return value


def add_filters(args: list[str], arguments: dict[str, Any]) -> None:
    config = as_str(arguments.get("config"), "config")
    target = as_str(arguments.get("target"), "target")
    limit = as_int(arguments.get("limit"), "limit")
    if config:
        args.extend(["--config", config])
    if target:
        args.extend(["--target", target])
    if limit is not None:
        if limit < 1:
            raise ValueError("limit must be >= 1")
        args.extend(["--limit", str(limit)])


def tool_error(message: str) -> dict[str, Any]:
    return {"content": [{"type": "text", "text": message}], "isError": True}


def tool_ok(payload: dict[str, Any]) -> dict[str, Any]:
    return {
        "content": [{"type": "text", "text": json.dumps(payload, ensure_ascii=False, indent=2)}],
        "isError": False,
    }


class Server:
    def __init__(self, context: ReviewContext) -> None:
        self.context = context
        self.transport = Transport()
        self.initialized = False

    def reply(self, request_id: Any, result: dict[str, Any]) -> None:
        self.transport.write({"jsonrpc": "2.0", "id": request_id, "result": result})

    def reply_error(self, request_id: Any, code: int, message: str) -> None:
        self.transport.write(
            {
                "jsonrpc": "2.0",
                "id": request_id,
                "error": {"code": code, "message": message},
            }
        )

    def handle_initialize(self, request_id: Any, params: dict[str, Any]) -> None:
        requested = params.get("protocolVersion")
        version = requested if requested in SUPPORTED_PROTOCOLS else PROTOCOL_VERSION
        self.reply(
            request_id,
            {
                "protocolVersion": version,
                "capabilities": {"tools": {}},
                "serverInfo": {"name": SERVER_NAME, "version": SERVER_VERSION},
                "instructions": INSTRUCTIONS,
            },
        )
        threading.Thread(target=self.warmup, daemon=True).start()

    def warmup(self) -> None:
        try:
            with self.context.lock:
                scanned = self.context.ensure_snapshot()
            if scanned is not None:
                log(
                    "warmup scan "
                    f"symbols={scanned.get('symbols')} "
                    f"failed={scanned.get('translation_units_failed')}"
                )
        except (FileNotFoundError, RuntimeError, subprocess.TimeoutExpired) as exc:
            log(f"warmup scan skipped: {exc}")

    def handle_tools_call(self, request_id: Any, params: dict[str, Any]) -> None:
        name = params.get("name")
        arguments = params.get("arguments") or {}
        if not isinstance(arguments, dict):
            self.reply(request_id, tool_error("tool arguments must be an object"))
            return
        try:
            payload = self.dispatch_tool(str(name), arguments)
        except (FileNotFoundError, RuntimeError, ValueError, subprocess.TimeoutExpired) as exc:
            self.reply(request_id, tool_error(str(exc)))
            return
        self.reply(request_id, tool_ok(payload))

    def dispatch_tool(self, name: str, arguments: dict[str, Any]) -> dict[str, Any]:
        if name == "cpp_review_scan":
            refresh = as_bool(arguments.get("refresh"), "refresh")
            return self.context.scan_tool(True if refresh is None else refresh)

        if name == "cpp_review_lookup":
            file_name = as_str(arguments.get("file"), "file")
            symbol = as_str(arguments.get("symbol"), "symbol")
            start_line = as_int(arguments.get("start_line"), "start_line")
            end_line = as_int(arguments.get("end_line"), "end_line")
            include_source = as_bool(arguments.get("include_source"), "include_source")
            if not file_name and not symbol:
                raise ValueError("cpp_review_lookup needs file or symbol")
            if (start_line is None) != (end_line is None):
                raise ValueError("start_line and end_line must be provided together")
            args = ["lookup"]
            if file_name:
                args.extend(["--file", file_name])
            if symbol:
                args.extend(["--symbol", symbol])
            if start_line is not None and end_line is not None:
                if start_line < 1 or end_line < start_line:
                    raise ValueError("lines must satisfy 1 <= start_line <= end_line")
                args.extend(["--lines", f"{start_line}:{end_line}"])
            if include_source:
                args.append("--include-source")
            add_filters(args, arguments)
            return self.context.query(args)

        if name in {
            "cpp_review_inspect",
            "cpp_review_callers",
            "cpp_review_callees",
            "cpp_review_usages",
        }:
            symbol = as_str(arguments.get("symbol"), "symbol")
            if not symbol:
                raise ValueError(f"{name} needs symbol")
            command = name.removeprefix("cpp_review_")
            args = [command, symbol]
            add_filters(args, arguments)
            return self.context.query(args)

        if name == "cpp_review_diff":
            args = ["diff"]
            base = as_str(arguments.get("base"), "base")
            if base:
                args.extend(["--base", base])
            add_filters(args, arguments)
            return self.context.query(args)

        raise ValueError(f"unknown tool: {name}")

    def handle(self, message: dict[str, Any]) -> None:
        method = message.get("method")
        request_id = message.get("id")
        params = message.get("params") or {}
        if not isinstance(params, dict):
            params = {}

        if method == "initialize":
            self.handle_initialize(request_id, params)
            return
        if method == "notifications/initialized":
            self.initialized = True
            return
        if method == "notifications/cancelled":
            return
        if request_id is None:
            return
        if method == "ping":
            self.reply(request_id, {})
            return
        if method == "tools/list":
            self.reply(request_id, {"tools": TOOLS})
            return
        if method == "tools/call":
            self.handle_tools_call(request_id, params)
            return
        self.reply_error(request_id, -32601, f"method not found: {method}")

    def serve(self) -> None:
        while True:
            try:
                message = self.transport.read()
            except json.JSONDecodeError as exc:
                self.transport.write(
                    {
                        "jsonrpc": "2.0",
                        "id": None,
                        "error": {"code": -32700, "message": f"parse error: {exc}"},
                    }
                )
                continue
            if message is None:
                return
            if isinstance(message, list):
                for item in message:
                    if isinstance(item, dict):
                        self.handle(item)
                continue
            if isinstance(message, dict):
                self.handle(message)


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="MCP server for cpp-review-context")
    parser.add_argument("--root", help="Project root. Defaults to CPP_REVIEW_ROOT or cwd.")
    parser.add_argument("--tool", help="Path to the cpp-review-context binary.")
    parser.add_argument("--compile-db", help="Directory or file for compile_commands.json.")
    parser.add_argument("--snapshot", help="Snapshot path. Defaults to <compile-db>/review.db.")
    return parser.parse_args(argv)


def resolve_root(explicit: str | None) -> Path:
    if explicit:
        return Path(explicit)
    env_root = os.environ.get("CPP_REVIEW_ROOT")
    if env_root:
        return Path(env_root)
    return Path.cwd()


def main(argv: list[str] | None = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)
    context = ReviewContext(
        resolve_root(args.root),
        tool=args.tool,
        compile_db=args.compile_db,
        snapshot=args.snapshot,
    )
    log(f"{SERVER_NAME} MCP root={context.root}")
    Server(context).serve()
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        raise SystemExit(0)
