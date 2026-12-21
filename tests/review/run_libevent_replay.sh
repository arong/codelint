#!/usr/bin/env bash
# Optional libevent replay. Regular CI does not download the third-party tree.
# Set LIBEVENT_SRC and LIBEVENT_BUILD to an existing release-2.1.13-stable checkout
# and its original CMake compile database.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
TOOL="${ROOT}/build/bin/cpp-review-context"

if [[ -z "${LIBEVENT_SRC:-}" || -z "${LIBEVENT_BUILD:-}" ]]; then
  echo "skip libevent replay: set LIBEVENT_SRC and LIBEVENT_BUILD"
  exit 0
fi
if [[ ! -x "$TOOL" ]]; then
  echo "cpp-review-context is not built: $TOOL" >&2
  exit 1
fi
if [[ ! -f "$LIBEVENT_BUILD/compile_commands.json" ]]; then
  echo "missing compile_commands.json in $LIBEVENT_BUILD" >&2
  exit 1
fi

WORKDIR="${LIBEVENT_REPLAY_DIR:-$(mktemp -d)}"
cleanup() {
  if [[ -z "${LIBEVENT_REPLAY_DIR:-}" ]]; then
    rm -rf "$WORKDIR"
  fi
}
trap cleanup EXIT

python3 "$ROOT/tests/review/libevent_replay.py" "$TOOL" "$LIBEVENT_SRC" "$LIBEVENT_BUILD" "$WORKDIR"
