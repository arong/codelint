# Codelint

This repository contains C/C++ review tools. Start with the page for the job you have. The sections below only point to those pages.

## Choose a path

| If you want to | Open |
|----------------|------|
| Check C++ initialization, conditions, returns, naming, or function size | [codelint-core](docs/codelint-core.md) |
| Load that plugin from clang-tidy, `.clang-tidy`, or CI | [clang-tidy integration](docs/clang-tidy-integration.md) |
| See one diagnostic in detail | [check docs](docs/check-docs/README.md) |
| Give a reviewer cross-file definitions, callers, and callees | [cpp-review-context](docs/cpp-review-context.md) |
| Let a Cursor agent query that index through MCP | [cpp-review-context MCP](docs/cpp-review-mcp.md) |
| Read the design notes behind that reviewer tool | [code review agent notes](docs/cpp-code-review-agent.md) |
| Show plugin findings in the VS Code Problems panel | [VS Code extension](extensions/vscode-codelint/README.md) |
| Run the bundled clang-tidy skill | [clang-tidy skill](skills/clang-tidy/README.md) |
| Run the GLM review skill | [glm-review skill](skills/glm-review/SKILL.md) |
| Build release archives | [packaging](packaging/README.md) |
| Run or extend tests | [tests](tests/README.md) |
| Change the repository | [contributing](.github/CONTRIBUTING.md) |

## What lives where

| Component | Role | Entry |
|-----------|------|-------|
| `codelint-core` | clang-tidy plugin. Build output is `build/lib/codelint-core.dylib` or `build/lib/codelint-core.so`. | [docs/codelint-core.md](docs/codelint-core.md) |
| `cpp-review-context` | Clang index and lookup CLI. Build output is `build/bin/cpp-review-context`. | [docs/cpp-review-context.md](docs/cpp-review-context.md) |
| cpp-review-context MCP | Stdio MCP server that exposes the review CLI to Cursor agents. | [docs/cpp-review-mcp.md](docs/cpp-review-mcp.md) |
| VS Code extension | Runs a local `clang-tidy --load` and reports findings. It does not bundle LLVM or the plugin. | [extensions/vscode-codelint](extensions/vscode-codelint/README.md) |
| Skills | Agent workflows for clang-tidy and GLM review. | [skills](skills/) |
| Packaging | Scripts that assemble plugin, review-context, and skill archives. | [packaging](packaging/README.md) |

`docs/` has its own [index](docs/README.md).

## Build both native tools

```bash
# macOS
SDKROOT=$(xcrun --show-sdk-path) cmake --preset default
# Linux
cmake --preset default
cmake --build build
```

Usage commands are on the component pages, not here.

The floating `trunk` pre-release publishes `codelint-core-Ubuntu22.04-LLVM15.tar.gz`, `cpp-review-context-Ubuntu22.04-LLVM15.tar.gz`, and a VS Code VSIX.

## Requirements

- LLVM/Clang 15+
- CMake 3.20+
- C++20 compiler

## License

MIT License
