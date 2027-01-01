#include "PathPolicy.h"

#include "Snapshot.h"

#include "llvm/Support/JSON.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

namespace codelint {
namespace review {
namespace {

bool startsWith(llvm::StringRef Text, llvm::StringRef Prefix) {
  return Text.size() >= Prefix.size() && Text.substr(0, Prefix.size()) == Prefix;
}

bool endsWith(llvm::StringRef Text, llvm::StringRef Suffix) {
  return Text.size() >= Suffix.size() && Text.substr(Text.size() - Suffix.size()) == Suffix;
}

std::string slashPath(std::string Path) {
  for (char& C : Path) {
    if (C == '\\')
      C = '/';
  }
  while (Path.size() >= 2 && Path[0] == '.' && Path[1] == '/')
    Path.erase(0, 2);
  while (Path.size() > 1 && Path.back() == '/')
    Path.pop_back();
  return Path;
}

bool globMatch(llvm::StringRef Pattern, llvm::StringRef Path) {
  while (!Pattern.empty()) {
    if (startsWith(Pattern, "**")) {
      Pattern = Pattern.drop_front(2);
      if (startsWith(Pattern, "/"))
        Pattern = Pattern.drop_front();
      if (Pattern.empty())
        return true;
      for (size_t I = 0; I <= Path.size(); ++I) {
        if (I != 0 && Path[I - 1] != '/')
          continue;
        if (globMatch(Pattern, Path.drop_front(I)))
          return true;
      }
      return false;
    }
    if (Pattern.front() == '*') {
      Pattern = Pattern.drop_front();
      for (size_t I = 0; I <= Path.size(); ++I) {
        if (globMatch(Pattern, Path.drop_front(I)))
          return true;
        if (I < Path.size() && Path[I] == '/')
          break;
      }
      return false;
    }
    if (Path.empty())
      return false;
    if (Pattern.front() == '?') {
      if (Path.front() == '/')
        return false;
      Pattern = Pattern.drop_front();
      Path = Path.drop_front();
      continue;
    }
    if (Pattern.front() != Path.front())
      return false;
    Pattern = Pattern.drop_front();
    Path = Path.drop_front();
  }
  return Path.empty();
}

bool matchesAny(const std::vector<std::string>& Globs, llvm::StringRef Path) {
  for (const std::string& Glob : Globs) {
    if (globMatch(Glob, Path))
      return true;
  }
  return false;
}

void addUnique(std::vector<std::string>& Out, const std::string& Value) {
  if (Value.empty())
    return;
  for (const std::string& Existing : Out) {
    if (Existing == Value)
      return;
  }
  Out.push_back(Value);
}

std::string sidecarPath(const std::string& SnapshotPath, llvm::StringRef Suffix) {
  return SnapshotPath + Suffix.str();
}

} // namespace

std::string defaultSocketPath(const std::string& SnapshotPath) {
  llvm::StringRef Path(SnapshotPath);
  if (endsWith(Path, ".db"))
    return std::string(Path.drop_back(3)) + ".sock";
  return SnapshotPath + ".sock";
}

std::string encodePathList(const std::vector<std::string>& Paths) {
  llvm::json::Array Array;
  for (const std::string& Path : Paths)
    Array.push_back(Path);
  std::string Text;
  llvm::raw_string_ostream OS(Text);
  OS << llvm::json::Value(std::move(Array));
  return Text;
}

bool decodePathList(const std::string& Text, std::vector<std::string>& Paths) {
  Paths.clear();
  if (Text.empty())
    return true;
  llvm::Expected<llvm::json::Value> Parsed = llvm::json::parse(Text);
  if (!Parsed) {
    llvm::consumeError(Parsed.takeError());
    return false;
  }
  const llvm::json::Array* Array = Parsed->getAsArray();
  if (!Array)
    return false;
  for (const llvm::json::Value& Item : *Array) {
    auto Value = Item.getAsString();
    if (!Value)
      return false;
    Paths.push_back(Value->str());
  }
  return true;
}

PathPolicy PathPolicy::create(const std::string& Root, const std::string& SnapshotPath,
                              const std::vector<std::string>& UserIncludes,
                              const std::vector<std::string>& UserExcludes,
                              const std::string& SocketPath) {
  PathPolicy Policy;
  Policy.Root = Root;
  Policy.UserIncludes = UserIncludes;
  Policy.UserExcludes = UserExcludes;
  Policy.Includes = UserIncludes;
  Policy.Excludes = UserExcludes;

  addUnique(Policy.Excludes, ".git/**");
  addUnique(Policy.Excludes, "**/test/**");
  addUnique(Policy.Excludes, "**/tests/**");
  // inTestDirectory also skipped a path whose last component is test or tests.
  addUnique(Policy.Excludes, "**/test");
  addUnique(Policy.Excludes, "**/tests");
  // Directory events for an excluded tree, such as src/generated after a
  // src/generated/** exclude, must stay out of watch and hash dirty checks.
  std::vector<std::string> DirectoryExcludes;
  for (const std::string& Glob : Policy.Excludes) {
    llvm::StringRef Text(Glob);
    if (endsWith(Text, "/**"))
      DirectoryExcludes.push_back(std::string(Text.drop_back(3)));
  }
  for (const std::string& Dir : DirectoryExcludes)
    addUnique(Policy.Excludes, Dir);

  auto addExact = [&](const std::string& Path) {
    if (Path.empty())
      return;
    const std::string Rel = Policy.relative(Path);
    addUnique(Policy.ExactExcludes, Rel);
    addUnique(Policy.Excludes, Rel);
  };
  if (!SnapshotPath.empty()) {
    addExact(SnapshotPath);
    addExact(sidecarPath(SnapshotPath, "-wal"));
    addExact(sidecarPath(SnapshotPath, "-shm"));
    addExact(sidecarPath(SnapshotPath, "-journal"));
    addExact(SocketPath.empty() ? defaultSocketPath(SnapshotPath) : SocketPath);
  } else if (!SocketPath.empty()) {
    addExact(SocketPath);
  }

  Policy.CompileDbFile = "compile_commands.json";
  return Policy;
}

std::string PathPolicy::relative(const std::string& Path) const {
  if (Path.empty())
    return {};
  // relativePath() resolves a relative input against the process cwd, but scan
  // already stores translation-unit paths relative to Root.
  if (!llvm::sys::path::is_absolute(Path))
    return slashPath(Path);
  return slashPath(relativePath(Root, Path));
}

bool PathPolicy::excluded(const std::string& Path) const {
  const std::string Rel = relative(Path);
  if (Rel.empty())
    return false;
  for (const std::string& Exact : ExactExcludes) {
    if (Rel == Exact)
      return true;
  }
  return matchesAny(Excludes, Rel);
}

bool PathPolicy::accepts(const std::string& Path) const {
  const std::string Rel = relative(Path);
  if (Rel.empty() || Rel == ".")
    return false;
  if (!Includes.empty() && !matchesAny(Includes, Rel))
    return false;
  return !excluded(Path);
}

bool PathPolicy::acceptsTranslationUnit(const std::string& Path) const {
  return accepts(Path);
}

bool PathPolicy::acceptsHash(const std::string& Path) const {
  const std::string Rel = relative(Path);
  if (Rel.empty() || Rel == ".")
    return false;
  return !excluded(Path);
}

bool PathPolicy::acceptsWatch(const std::string& Path) const {
  const std::string Rel = relative(Path);
  if (Rel == CompileDbFile || endsWith(Rel, "/compile_commands.json"))
    return true;
  llvm::StringRef Raw = slashPath(Path);
  if (Raw == CompileDbFile || endsWith(Raw, "/compile_commands.json"))
    return true;
  return acceptsHash(Path);
}

bool PathPolicy::sameFilters(const PathPolicy& Other) const {
  return UserIncludes == Other.UserIncludes && UserExcludes == Other.UserExcludes;
}

} // namespace review
} // namespace codelint
