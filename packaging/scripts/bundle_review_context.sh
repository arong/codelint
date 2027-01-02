#!/bin/bash
# bundle_review_context.sh - Package the cpp-review-context binary and MCP server
#
# Creates a tarball for the LLVM used to build the binary.
# Trunk publishes the Ubuntu 22.04 / LLVM 15 build.
#
# Usage: ./bundle_review_context.sh
#
# Output: cpp-review-context-<distro_id><distro_version>-LLVM<llvm_version>.tar.gz
#   e.g. cpp-review-context-Ubuntu22.04-LLVM15.tar.gz
#
# Environment variables:
#   LLVM_VERSION - LLVM major version (default: 15)
#   CODELINT_VERSION - explicit package version (e.g. 0.0.0-trunk.abc1234);
#                      when unset, falls back to v* tag / git describe / "dev"

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/../.." && pwd)"
BUILD_DIR="${PROJECT_ROOT}/build"
OUTPUT_DIR="${PROJECT_ROOT}/package-output"
LLVM_VERSION="${LLVM_VERSION:-15}"

get_version() {
    if [ -n "${CODELINT_VERSION:-}" ]; then
        echo "${CODELINT_VERSION}"
    elif [ -n "$GITHUB_REF" ] && [[ "$GITHUB_REF" == refs/tags/v* ]]; then
        echo "${GITHUB_REF#refs/tags/v}"
    elif git rev-parse --git-dir >/dev/null 2>&1; then
        git describe --tags --always 2>/dev/null || echo "dev"
    else
        echo "dev"
    fi
}

get_distro_id() {
    if [ -f /etc/os-release ]; then
        . /etc/os-release
        echo "${ID}" | sed 's/.*/\u&/'
    elif command -v lsb_release >/dev/null 2>&1; then
        lsb_release -si
    else
        echo "Linux"
    fi
}

get_distro_version() {
    if [ -f /etc/os-release ]; then
        . /etc/os-release
        echo "${VERSION_ID}"
    elif command -v lsb_release >/dev/null 2>&1; then
        lsb_release -rs
    else
        echo "unknown"
    fi
}

VERSION=$(get_version)
DISTRO_ID=$(get_distro_id)
DISTRO_VERSION=$(get_distro_version)
PLATFORM=$(uname -s)
ARCH=$(uname -m)

if [ "$PLATFORM" != "Linux" ]; then
    echo "ERROR: cpp-review-context trunk packages are built on Linux"
    exit 1
fi

PACKAGE_NAME="cpp-review-context-${DISTRO_ID}${DISTRO_VERSION}-LLVM${LLVM_VERSION}"
PACKAGE_DIR="${OUTPUT_DIR}/${PACKAGE_NAME}"
BINARY_PATH="${BUILD_DIR}/bin/cpp-review-context"
MCP_SERVER_PATH="${PROJECT_ROOT}/tools/cpp-review-mcp/server.py"

echo "========================================"
echo "Creating cpp-review-context package"
echo "========================================"
echo "Version: ${VERSION}"
echo "Distro: ${DISTRO_ID} ${DISTRO_VERSION}"
echo "Arch: ${ARCH}"
echo "LLVM: ${LLVM_VERSION}"
echo "Output: ${PACKAGE_DIR}"
echo ""

if [ ! -x "${BINARY_PATH}" ]; then
    echo "ERROR: cpp-review-context not found at ${BINARY_PATH}"
    echo "Please build the project first: cmake --build build --target cpp-review-context"
    exit 1
fi

if [ ! -f "${MCP_SERVER_PATH}" ]; then
    echo "ERROR: MCP server not found at ${MCP_SERVER_PATH}"
    exit 1
fi

file "${BINARY_PATH}"
if ldd "${BINARY_PATH}" | grep -q 'not found'; then
    echo "ERROR: cpp-review-context has unresolved shared libraries"
    ldd "${BINARY_PATH}"
    exit 1
fi

rm -rf "${PACKAGE_DIR}"
mkdir -p "${PACKAGE_DIR}"
cp "${BINARY_PATH}" "${PACKAGE_DIR}/cpp-review-context"
chmod +x "${PACKAGE_DIR}/cpp-review-context"
echo "Copied: cpp-review-context"

# The MCP server runs the binary in its own directory.
cp "${MCP_SERVER_PATH}" "${PACKAGE_DIR}/cpp-review-mcp"
chmod +x "${PACKAGE_DIR}/cpp-review-mcp"
echo "Copied: cpp-review-mcp"

RESOURCE_DIR=""
for candidate in \
    "clang-${LLVM_VERSION}" \
    "/usr/lib/llvm-${LLVM_VERSION}/bin/clang" \
    clang
do
    if command -v "$candidate" >/dev/null 2>&1; then
        RESOURCE_DIR="$("$candidate" -print-resource-dir 2>/dev/null || true)"
        if [ -n "${RESOURCE_DIR}" ] && [ -d "${RESOURCE_DIR}" ]; then
            break
        fi
        RESOURCE_DIR=""
    fi
done

cat > "${PACKAGE_DIR}/README.md" << EOF
# cpp-review-context

Version: ${VERSION}
Platform: ${DISTRO_ID} ${DISTRO_VERSION} ${ARCH}
LLVM: ${LLVM_VERSION}

## Contents

- \`cpp-review-context\` - C/C++ review context CLI built against LLVM ${LLVM_VERSION}
- \`cpp-review-mcp\` - stdio MCP server that exposes the CLI to AI agents

## Requirements

- ${DISTRO_ID} ${DISTRO_VERSION} (${ARCH})
- LLVM ${LLVM_VERSION} runtime libraries used by this binary
- Clang ${LLVM_VERSION} builtin headers
- SQLite 3 runtime library
- Python 3.10 or newer for \`cpp-review-mcp\`

Install LLVM ${LLVM_VERSION} on ${DISTRO_ID} ${DISTRO_VERSION}:
\`\`\`bash
apt-get install clang-${LLVM_VERSION} llvm-${LLVM_VERSION} libclang-cpp${LLVM_VERSION} libsqlite3-0 python3
\`\`\`

\`scan\` injects the Clang resource directory recorded at build time${RESOURCE_DIR:+ (\`${RESOURCE_DIR}\`)}. That directory must exist on the machine that runs the binary. Installing \`clang-${LLVM_VERSION}\` from the same Ubuntu release provides it.

## Usage

\`\`\`bash
tar -xzf ${PACKAGE_NAME}.tar.gz
cd ${PACKAGE_NAME}

./cpp-review-context scan -p build --snapshot build/review.db
./cpp-review-context lookup --snapshot build/review.db --file src/controller.cpp --lines 80:160
\`\`\`

The project needs a \`compile_commands.json\`. See the repository docs for lookup, callers, and diff.

## MCP

Keep \`cpp-review-mcp\` and \`cpp-review-context\` in the same directory. The server runs that binary and creates the snapshot on the first query.

Add this to \`.cursor/mcp.json\` in your project, using the absolute path of the extracted directory:

\`\`\`json
{
  "mcpServers": {
    "cpp-review-context": {
      "type": "stdio",
      "command": "/opt/${PACKAGE_NAME}/cpp-review-mcp",
      "args": ["--root", "\${workspaceFolder}"]
    }
  }
}
\`\`\`

Other MCP clients can use the same command with an absolute project path for \`--root\`. The server looks for \`build/compile_commands.json\`, then \`compile_commands.json\` in the project root. Pass \`--compile-db <dir>\` for another location.

## License

MIT License
EOF

echo ""
echo "Creating tarball..."
mkdir -p "${OUTPUT_DIR}"
cd "${OUTPUT_DIR}"
tar -czvf "${PACKAGE_NAME}.tar.gz" "${PACKAGE_NAME}"
TARBALL_SIZE=$(du -h "${PACKAGE_NAME}.tar.gz" | cut -f1)

echo ""
echo "========================================"
echo "Package created successfully!"
echo "========================================"
echo "Package: ${OUTPUT_DIR}/${PACKAGE_NAME}.tar.gz"
echo "Size: ${TARBALL_SIZE}"
echo ""
echo "Contents:"
tar -tzf "${PACKAGE_NAME}.tar.gz"
