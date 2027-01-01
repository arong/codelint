#pragma once

#include <string>
#include <vector>

namespace codelint {
namespace review {

// Shared include/exclude rules for scan, hash fallback, and later watch.
// Globs are `*`, `**`, and `?`, matched against paths relative to the project
// root. Evaluation is conjunctive: a non-empty include list requires at least
// one include hit, then any exclude hit drops the path.
class PathPolicy {
public:
  PathPolicy() = default;

  // UserIncludes / UserExcludes are the CLI or stored globs. Default excludes
  // for .git, the snapshot and its SQLite sidecars, the socket, and test
  // directories are always added.
  static PathPolicy create(const std::string& Root, const std::string& SnapshotPath,
                           const std::vector<std::string>& UserIncludes,
                           const std::vector<std::string>& UserExcludes,
                           const std::string& SocketPath = {});

  const std::string& root() const {
    return Root;
  }
  const std::vector<std::string>& userIncludes() const {
    return UserIncludes;
  }
  const std::vector<std::string>& userExcludes() const {
    return UserExcludes;
  }
  const std::vector<std::string>& excludes() const {
    return Excludes;
  }

  // Full conjunctive include/exclude match. Used when a path is judged on its
  // own, such as a translation-unit source.
  bool accepts(const std::string& Path) const;

  // --include limits indexed translation-unit sources only.
  bool acceptsTranslationUnit(const std::string& Path) const;

  // Hash fallback and dirty checks follow exclude, not include, so the include
  // closure of an accepted TU still participates.
  bool acceptsHash(const std::string& Path) const;

  // compile_commands.json is always tracked, regardless of include/exclude.
  bool acceptsWatch(const std::string& Path) const;

  bool excluded(const std::string& Path) const;
  bool sameFilters(const PathPolicy& Other) const;

  std::string relative(const std::string& Path) const;

private:
  std::string Root;
  std::string CompileDbFile;
  std::vector<std::string> UserIncludes;
  std::vector<std::string> UserExcludes;
  std::vector<std::string> Includes;
  std::vector<std::string> Excludes;
  std::vector<std::string> ExactExcludes;
};

std::string defaultSocketPath(const std::string& SnapshotPath);

std::string encodePathList(const std::vector<std::string>& Paths);
bool decodePathList(const std::string& Text, std::vector<std::string>& Paths);

} // namespace review
} // namespace codelint
