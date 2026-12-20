#pragma once

#include <string>
#include <vector>

namespace codelint {
namespace review {

constexpr int kSnapshotFormat = 1;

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
};

struct GapRecord {
  std::string Kind;
  std::string File;
  std::string Message;
};

struct Snapshot {
  int Format = kSnapshotFormat;
  std::string SnapshotId;
  std::string Root;
  std::string CompileDb;
  std::vector<FileRecord> Files;
  std::vector<SymbolRecord> Symbols;
  std::vector<ReferenceRecord> References;
  std::vector<GapRecord> Gaps;
  unsigned TranslationUnits = 0;
  unsigned TranslationUnitsFailed = 0;
};

bool saveSnapshot(const Snapshot& Snap, const std::string& Path, std::string& Error);
bool loadSnapshot(const std::string& Path, Snapshot& Snap, std::string& Error);

// Current on-disk fingerprint. Empty when the file cannot be read.
std::string sha256File(const std::string& AbsolutePath);

std::string absolutePath(const std::string& Root, const std::string& Path);
std::string relativePath(const std::string& Root, const std::string& Absolute);

const SymbolRecord* findSymbol(const Snapshot& Snap, const std::string& Id);
const FileRecord* findFile(const Snapshot& Snap, const std::string& Path);

// True when any indexed file no longer matches the stored fingerprint.
bool snapshotIsStale(const Snapshot& Snap, std::vector<std::string>& Changed);

} // namespace review
} // namespace codelint
