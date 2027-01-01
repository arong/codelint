#pragma once

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace codelint {
namespace review {

constexpr int kSnapshotFormat = 3;
constexpr int kSchemaVersion = 4;

struct FileRecord {
  std::string Path;
  std::string Sha256;
  bool Indexed = false;
};

struct SymbolRecord {
  std::string Id;
  std::string Usr;
  std::string Config;
  std::string Name;
  std::string QualifiedName;
  std::string Kind;
  std::string Signature;
  std::string File;
  unsigned Line = 0;
  unsigned EndLine = 0;
  std::string DefFile;
  unsigned DefLine = 0;
  unsigned DefEndLine = 0;
};

struct ReferenceRecord {
  std::string FromId;
  std::string ToId;
  std::string Kind;
  std::string File;
  unsigned Line = 0;
  unsigned Column = 0;
  std::string Config;
  int64_t TuId = 0;
  std::string Target;
  std::vector<std::string> Targets;
};

struct GapRecord {
  std::string Kind;
  std::string File;
  std::string Message;
  int64_t TuId = 0;
};

struct DefSite {
  unsigned Line = 0;
  unsigned EndLine = 0;
};

// Per-TU facts kept so incremental scan can remesh without Clang on clean TUs.
struct TuSymbolFact {
  std::string Usr;
  std::string Config;
  std::string Urn;
  std::string Name;
  std::string QualifiedName;
  std::string Kind;
  std::string Signature;
  std::string File;
  unsigned Line = 0;
  unsigned EndLine = 0;
  std::string DefFile;
  unsigned DefLine = 0;
  unsigned DefEndLine = 0;
  std::map<std::string, DefSite> Defs;
};

struct TuRefFact {
  std::string FromUsr;
  std::string ToUsr;
  std::string Kind;
  std::string File;
  std::string TuFile;
  unsigned Line = 0;
  unsigned Column = 0;
  std::string Config;
};

struct CompileUnitRecord {
  int64_t Id = 0;
  std::string File;
  std::string Config;
  std::string CommandFingerprint;
  std::string Output;
  std::string Target;
};

// Final URN ownership: one translation unit only owns the split symbol it saw.
struct SymbolOwner {
  std::string Urn;
  std::string Config;
  int64_t TuId = 0;
};

struct TuFact {
  CompileUnitRecord Unit;
  std::vector<std::string> Includes;
  std::vector<TuSymbolFact> Symbols;
  std::vector<TuRefFact> Refs;
  std::vector<GapRecord> Gaps;
};

struct Snapshot {
  int Format = kSnapshotFormat;
  int SchemaVersion = 0;
  std::string SnapshotId;
  std::string Root;
  std::string CompileDb;
  std::string Repo;
  std::string Branch;
  std::string Tag;
  std::string Commit;
  std::vector<std::string> PathIncludes;
  std::vector<std::string> PathExcludes;
  bool HasPathPolicy = false;
  std::vector<FileRecord> Files;
  std::vector<SymbolRecord> Symbols;
  std::vector<ReferenceRecord> References;
  std::vector<SymbolOwner> SymbolOwners;
  std::vector<GapRecord> Gaps;
  unsigned TranslationUnits = 0;
  unsigned TranslationUnitsFailed = 0;
  unsigned FilesIndexed = 0;
  unsigned SymbolCount = 0;
};

// Current on-disk fingerprint. Empty when the file cannot be read.
std::string sha256File(const std::string& AbsolutePath);

std::string absolutePath(const std::string& Root, const std::string& Path);
std::string relativePath(const std::string& Root, const std::string& Absolute);

const SymbolRecord* findSymbol(const Snapshot& Snap, const std::string& Id);
const FileRecord* findFile(const Snapshot& Snap, const std::string& Path);

} // namespace review
} // namespace codelint
