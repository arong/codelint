#!/usr/bin/env python3
"""MCP stdio server that exposes cpp-review-context to Cursor agents."""

from __future__ import annotations

import argparse
import errno
import fcntl
import hashlib
import json
import os
import shutil
import sqlite3
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Any, Callable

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
SCAN_LOCK_POLL_SEC = 0.05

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
        self.write_lock = threading.Lock()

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
        with self.write_lock:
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
        self._tool_lock = threading.Lock()
        self._cache_lock = threading.Lock()
        self._scan_cv = threading.Condition()
        self._scan_in_progress = False
        self._last_scan_result: dict[str, Any] | None = None
        self._last_scan_error: BaseException | None = None
        self._resolved_tool: Path | None = None
        self._cheap_check_cache: tuple[tuple[Any, ...], str | None] | None = None

    def tool_path(self) -> Path:
        with self._tool_lock:
            cached = self._resolved_tool
            if cached is not None and cached.is_file() and os.access(cached, os.X_OK):
                return cached
            resolved = self._resolve_tool_path()
            self._resolved_tool = resolved
            return resolved

    def _preferred_tool_candidates(self) -> list[Path]:
        candidates: list[Path] = []
        if self.tool_override:
            candidates.append(Path(self.tool_override))
        env_tool = os.environ.get("CPP_REVIEW_CONTEXT")
        if env_tool:
            candidates.append(Path(env_tool))
        # Release packages ship the matching binary beside this script.
        candidates.append(Path(__file__).resolve().with_name("cpp-review-context"))
        candidates.append(self.root / "build" / "bin" / "cpp-review-context")
        return candidates

    def _resolve_tool_path(self) -> Path:
        preferred = self._preferred_tool_candidates()
        for candidate in preferred:
            if candidate.is_file() and os.access(candidate, os.X_OK):
                return candidate.resolve()
        # shutil.which() is expensive on some hosts. Use it only when the
        # explicit path, CPP_REVIEW_CONTEXT, bundled, and build/bin are all missing.
        if all(not candidate.exists() for candidate in preferred):
            which = shutil.which("cpp-review-context")
            if which:
                candidate = Path(which)
                if candidate.is_file() and os.access(candidate, os.X_OK):
                    return candidate.resolve()
        raise FileNotFoundError(
            "cpp-review-context was not found. Keep it beside this script, "
            "build it with cmake --build build --target cpp-review-context, "
            "or set CPP_REVIEW_CONTEXT."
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

    def scan_lock_path(self) -> Path:
        snapshot = self.snapshot_path()
        return snapshot.with_name(snapshot.name + ".scan.lock")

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

    def _file_stamp(self, path: Path) -> tuple[int, int] | None:
        try:
            info = path.stat()
        except OSError:
            return None
        return (info.st_mtime_ns, info.st_size)

    def _cheap_check_key(self) -> tuple[Any, ...]:
        snapshot = self.snapshot_path()
        compile_db = self.compile_db_dir() / "compile_commands.json"
        return (
            str(snapshot),
            self._file_stamp(snapshot),
            str(compile_db),
            self._file_stamp(compile_db),
        )

    def snapshot_cheap_stale_reason(self) -> str | None:
        with self._cache_lock:
            key = self._cheap_check_key()
            cached = self._cheap_check_cache
            if cached is not None and cached[0] == key:
                return cached[1]
            reason = self._snapshot_cheap_stale_reason()
            self._cheap_check_cache = (key, reason)
            return reason

    def _invalidate_cheap_check(self) -> None:
        with self._cache_lock:
            self._cheap_check_cache = None

    def _snapshot_cheap_stale_reason(self) -> str | None:
        snapshot = self.snapshot_path()
        if not snapshot.is_file():
            return "snapshot is missing"
        compile_db = self.compile_db_dir() / "compile_commands.json"
        try:
            con = sqlite3.connect(f"file:{snapshot}?mode=ro", uri=True)
        except sqlite3.Error:
            return "snapshot cannot be opened"
        try:
            meta = dict(con.execute("SELECT key, value FROM meta"))
            units = {
                row[0]
                for row in con.execute("SELECT file FROM compile_units")
            }
        except sqlite3.Error:
            return "snapshot metadata cannot be read"
        finally:
            con.close()

        if meta.get("format") != "3" or meta.get("schema_version") != "4":
            return "snapshot schema is outdated"

        stored_root = Path(meta.get("root") or "")
        if not stored_root:
            return "snapshot is missing root"
        try:
            if stored_root.resolve() != self.root:
                return "snapshot root does not match the current tree"
        except OSError:
            return "snapshot root cannot be resolved"

        stored_db = Path(meta.get("compile_db") or "")
        try:
            if stored_db:
                if not stored_db.is_absolute():
                    stored_db = self.root / stored_db
                if stored_db.resolve() != self.compile_db_dir():
                    return "snapshot compile database does not match the current build"
        except OSError:
            return "snapshot compile database cannot be resolved"

        snapshot_mtime = snapshot.stat().st_mtime
        if compile_db.is_file() and compile_db.stat().st_mtime > snapshot_mtime:
            return "compile_commands.json is newer than the snapshot"

        expected_units = compile_unit_files(compile_db, self.root)
        if expected_units != units:
            return "compile_commands.json no longer matches the snapshot"
        return None

    def snapshot_stale_reason(self) -> str | None:
        reason = self._snapshot_cheap_stale_reason()
        if reason:
            return reason
        snapshot = self.snapshot_path()
        snapshot_mtime = snapshot.stat().st_mtime
        try:
            con = sqlite3.connect(f"file:{snapshot}?mode=ro", uri=True)
        except sqlite3.Error:
            return "snapshot cannot be opened"
        try:
            files = list(con.execute("SELECT path, sha256 FROM files"))
        except sqlite3.Error:
            return "snapshot metadata cannot be read"
        finally:
            con.close()

        for stored, digest in files:
            path = Path(stored)
            if not path.is_absolute():
                path = self.root / stored
            if not path.is_file():
                return f"indexed file is missing: {stored}"
            # System headers rarely change during a review session. Recheck
            # their content only after the snapshot, and always hash project files.
            if not is_under_root(path, self.root):
                try:
                    if path.stat().st_mtime <= snapshot_mtime:
                        continue
                except OSError:
                    return f"indexed file is missing: {stored}"
            if file_sha256(path) != digest:
                return f"indexed file changed: {stored}"
        return None

    def _scan_wait_timeout(self) -> RuntimeError:
        return RuntimeError(
            f"timed out after {SCAN_TIMEOUT_SEC}s waiting for snapshot scan"
        )

    def _open_scan_lock(self) -> int:
        path = self.scan_lock_path()
        try:
            path.parent.mkdir(parents=True, exist_ok=True)
            return os.open(str(path), os.O_CREAT | os.O_RDWR, 0o644)
        except OSError as exc:
            raise RuntimeError(f"snapshot scan lock failed: {exc}") from exc

    def _try_flock_exclusive(self, fd: int) -> bool:
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            return True
        except BlockingIOError:
            return False
        except OSError as exc:
            if exc.errno in {errno.EAGAIN, errno.EACCES, errno.EWOULDBLOCK}:
                return False
            raise

    def _foreign_scan_running(self) -> bool:
        fd = self._open_scan_lock()
        try:
            if self._try_flock_exclusive(fd):
                fcntl.flock(fd, fcntl.LOCK_UN)
                return False
            return True
        finally:
            os.close(fd)

    def _wait_for_scan_lock_release(self, deadline: float) -> None:
        fd = self._open_scan_lock()
        try:
            while True:
                if self._try_flock_exclusive(fd):
                    fcntl.flock(fd, fcntl.LOCK_UN)
                    return
                if time.monotonic() >= deadline:
                    raise self._scan_wait_timeout()
                time.sleep(SCAN_LOCK_POLL_SEC)
        finally:
            os.close(fd)

    def _acquire_scan_lock(self, deadline: float) -> tuple[int, bool]:
        fd = self._open_scan_lock()
        waited = False
        try:
            while True:
                if self._try_flock_exclusive(fd):
                    return fd, waited
                waited = True
                if time.monotonic() >= deadline:
                    raise self._scan_wait_timeout()
                time.sleep(SCAN_LOCK_POLL_SEC)
        except BaseException:
            os.close(fd)
            raise

    def _release_scan_lock(self, fd: int) -> None:
        try:
            fcntl.flock(fd, fcntl.LOCK_UN)
        finally:
            os.close(fd)

    def _raise_last_scan_error(self) -> None:
        error = self._last_scan_error
        if error is None:
            return
        if isinstance(error, Exception):
            raise error
        raise RuntimeError(str(error)) from error

    def wait_until_scans_idle(self) -> tuple[bool, dict[str, Any] | None]:
        deadline = time.monotonic() + SCAN_TIMEOUT_SEC
        waited = False
        joined: dict[str, Any] | None = None
        while True:
            with self._scan_cv:
                while self._scan_in_progress:
                    waited = True
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        raise self._scan_wait_timeout()
                    self._scan_cv.wait(timeout=remaining)
                if waited:
                    self._raise_last_scan_error()
                    joined = self._last_scan_result
            if self._foreign_scan_running():
                waited = True
                self._wait_for_scan_lock_release(deadline)
                self._invalidate_cheap_check()
                continue
            return waited, joined

    def _finish_scan(
        self,
        result: dict[str, Any] | None,
        error: BaseException | None,
    ) -> None:
        with self._scan_cv:
            self._last_scan_result = result
            self._last_scan_error = error
            self._scan_in_progress = False
            self._scan_cv.notify_all()

    def run_or_join_scan(
        self,
        reason: str,
        *,
        refresh: bool = False,
        current_reason: Callable[[], str | None] | None = None,
        reuse_after_wait: bool = True,
    ) -> dict[str, Any] | None:
        deadline = time.monotonic() + SCAN_TIMEOUT_SEC
        with self._scan_cv:
            if self._scan_in_progress:
                while self._scan_in_progress:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        raise self._scan_wait_timeout()
                    self._scan_cv.wait(timeout=remaining)
                self._raise_last_scan_error()
                return self._last_scan_result
            self._scan_in_progress = True
            self._last_scan_result = None
            self._last_scan_error = None

        fd: int | None = None
        result: dict[str, Any] | None = None
        error: BaseException | None = None
        try:
            fd, waited_for_lock = self._acquire_scan_lock(deadline)
            self._invalidate_cheap_check()
            checker = current_reason or (
                self.snapshot_cheap_stale_reason
                if not refresh
                else self.snapshot_stale_reason
            )
            skip = False
            # Another process finished a scan while this one waited for the lock.
            if reuse_after_wait and waited_for_lock and checker() is None:
                log("joined snapshot scan from another process")
                skip = True
            elif not refresh and checker() is None:
                skip = True
            if not skip:
                log(f"rescanning snapshot: {reason}")
                result = self.scan()
                self._invalidate_cheap_check()
        except BaseException as exc:
            error = exc
            raise
        finally:
            if fd is not None:
                self._release_scan_lock(fd)
            self._finish_scan(result, error)
        return result

    def ensure_snapshot(self, refresh: bool = False) -> dict[str, Any] | None:
        waited, joined = self.wait_until_scans_idle()
        if waited and joined is not None and not refresh:
            return joined
        if refresh:
            if waited and self.snapshot_stale_reason() is None:
                return joined
            return self.run_or_join_scan(
                "refresh requested",
                refresh=True,
                current_reason=self.snapshot_stale_reason,
            )
        reason = self.snapshot_stale_reason()
        if reason:
            return self.run_or_join_scan(
                reason,
                refresh=False,
                current_reason=self.snapshot_stale_reason,
            )
        return joined if waited else None

    def query(self, args: list[str], refresh_if_stale: bool = True) -> dict[str, Any]:
        waited, joined = self.wait_until_scans_idle()
        scanned = joined if waited else None
        cheap_reason = self.snapshot_cheap_stale_reason()
        # Missing snapshot, schema, root, or compile-db changes still need a
        # scan before the CLI can answer. Source-file hashes stay off this path.
        if cheap_reason:
            scanned = self.run_or_join_scan(
                cheap_reason,
                refresh=False,
                current_reason=self.snapshot_cheap_stale_reason,
            )
        snapshot = str(self.snapshot_path())
        result = self.run([*args, "--snapshot", snapshot], QUERY_TIMEOUT_SEC)
        if refresh_if_stale and result.get("stale"):
            waited_for_stale, joined_stale = self.wait_until_scans_idle()
            if waited_for_stale:
                if joined_stale is not None:
                    scanned = joined_stale
                result = self.run([*args, "--snapshot", snapshot], QUERY_TIMEOUT_SEC)
            # Join a scan already in flight. If that snapshot is still stale, or
            # no scan was running, this process performs the one rescan.
            if (not waited_for_stale) or result.get("stale"):
                scanned = self.run_or_join_scan(
                    "query reported stale",
                    refresh=True,
                    current_reason=self.snapshot_cheap_stale_reason,
                )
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
        skipped = {
            "snapshot": str(self.snapshot_path()),
            "skipped": True,
            "reason": "snapshot is current; pass refresh=true to rescan",
        }
        if not refresh:
            scanned = self.ensure_snapshot(refresh=False)
            return scanned if scanned is not None else skipped
        waited, joined = self.wait_until_scans_idle()
        if waited:
            if joined is not None:
                return joined
            if self.snapshot_stale_reason() is None:
                return {
                    "snapshot": str(self.snapshot_path()),
                    "joined": True,
                    "reason": "joined an in-progress snapshot scan",
                }
        scanned = self.ensure_snapshot(refresh=True)
        return scanned if scanned is not None else skipped

    def default_diff_base(self) -> str | None:
        for candidate in ("origin/main", "main"):
            completed = subprocess.run(
                ["git", "-C", str(self.root), "rev-parse", "--verify", candidate],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                check=False,
            )
            if completed.returncode == 0:
                return candidate
        return None


def file_sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def is_under_root(path: Path, root: Path) -> bool:
    try:
        path.resolve().relative_to(root)
        return True
    except ValueError:
        return False


def in_test_directory(path: str) -> bool:
    parts = path.replace("\\", "/").split("/")
    return any(part in {"test", "tests"} for part in parts)


def compile_unit_files(compile_db: Path, root: Path) -> set[str]:
    commands = json.loads(compile_db.read_text())
    files: set[str] = set()
    for command in commands:
        source = Path(command.get("file") or "")
        if not source.is_absolute():
            source = Path(command.get("directory") or root) / source
        resolved = source.resolve()
        try:
            rel = str(resolved.relative_to(root))
        except ValueError:
            rel = str(resolved)
        rel = rel.replace("\\", "/")
        if not in_test_directory(rel):
            files.add(rel)
    return files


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
                    "description": (
                        "Git revision to diff against. Defaults to origin/main, then main, "
                        "then the working tree versus HEAD."
                    ),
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
        self.workers: list[threading.Thread] = []
        self.workers_lock = threading.Lock()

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
            if not base:
                base = self.context.default_diff_base()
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
            worker = threading.Thread(
                target=self.handle_tools_call,
                args=(request_id, params),
                daemon=True,
            )
            with self.workers_lock:
                self.workers.append(worker)
            worker.start()
            return
        self.reply_error(request_id, -32601, f"method not found: {method}")

    def join_workers(self) -> None:
        with self.workers_lock:
            workers = list(self.workers)
            self.workers.clear()
        for worker in workers:
            worker.join()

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
                self.join_workers()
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
