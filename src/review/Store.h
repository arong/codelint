#pragma once

#include "Snapshot.h"

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

struct sqlite3;
struct sqlite3_stmt;

namespace codelint {
namespace review {

class IndexStore {
public:
  IndexStore() = default;
  ~IndexStore();
  IndexStore(const IndexStore&) = delete;
  IndexStore& operator=(const IndexStore&) = delete;

  bool openRead(const std::string& Path, std::string& Error);
  bool openWrite(const std::string& Path, bool Create, std::string& Error);
  void close();

  bool hasSchema() const;
  bool hasAutoIncrementUnits() const;
  bool readMeta(Snapshot& Snap, std::string& Error) const;
  bool loadFiles(std::vector<FileRecord>& Files, std::string& Error) const;
  bool loadCompileUnits(std::vector<CompileUnitRecord>& Units, std::string& Error) const;
  bool loadIncludes(int64_t TuId, std::vector<std::string>& Files, std::string& Error) const;
  bool loadAllIncludes(std::vector<std::pair<int64_t, std::string>>& Rows,
                       std::string& Error) const;
  bool loadTuFacts(std::vector<TuFact>& Facts, std::string& Error) const;

  bool findFile(const std::string& Path, FileRecord& File) const;
  bool findSymbolsByUrn(const std::string& Urn, const std::string& Config,
                        std::vector<SymbolRecord>& Out) const;
  // Resolve a query pattern to index rows. Prefixes `urn:codelint:` and `c:` /
  // `cxx:` are optional. Matching walks exact URN, file-local `path:name`,
  // names, signature fragments, globs, then substrings. The database is not
  // modified.
  bool resolveSymbols(const std::string& Pattern, const std::string& Config,
                      std::vector<SymbolRecord>& Out) const;
  bool findSymbolsInRange(const std::string& File, unsigned Start, unsigned End,
                          std::vector<SymbolRecord>& Out) const;
  bool findSymbolById(int64_t Id, SymbolRecord& Out) const;
  bool symbolRowId(const std::string& Urn, const std::string& Config, int64_t& Id) const;
  bool symbolTargets(int64_t SymbolId, std::vector<std::string>& Targets) const;
  bool tuTarget(int64_t TuId, std::string& Target) const;
  bool refsTo(const std::vector<int64_t>& SymbolIds, const std::vector<std::string>& Kinds,
              std::vector<ReferenceRecord>& Out) const;
  bool refsFrom(const std::vector<int64_t>& SymbolIds, const std::vector<std::string>& Kinds,
                std::vector<ReferenceRecord>& Out) const;
  bool loadGaps(std::vector<GapRecord>& Gaps) const;
  bool loadFileStats(std::map<std::string, std::pair<int64_t, uint64_t>>& Stats,
                     std::string& Error) const;
  bool writeFileStats(const std::map<std::string, std::pair<int64_t, uint64_t>>& Stats,
                      std::string& Error);

  bool begin(std::string& Error);
  bool commit(std::string& Error);
  bool rollback();
  bool resetSchema(std::string& Error);
  bool prepareSchema(std::string& Error);
  bool writeMeta(const Snapshot& Snap, std::string& Error);
  bool writePathPolicy(const Snapshot& Snap, std::string& Error);
  bool upsertFile(const FileRecord& File, std::string& Error);
  bool replaceFiles(const std::vector<FileRecord>& Files, std::string& Error);
  bool replaceTu(const TuFact& Fact, std::string& Error);
  bool deleteTu(int64_t TuId, std::string& Error);
  bool writeMerged(const Snapshot& Snap, std::string& Error);
  bool writeGaps(const std::vector<GapRecord>& Gaps, std::string& Error);
  bool counts(unsigned& Files, unsigned& Symbols, unsigned& Tus, unsigned& Failed,
              std::string& Error) const;

  const std::string& path() const {
    return Path;
  }
  sqlite3* handle() const {
    return Db;
  }

private:
  bool exec(const char* Sql, std::string& Error) const;
  bool bindText(::sqlite3_stmt* Stmt, int Index, const std::string& Value) const;

  sqlite3* Db = nullptr;
  std::string Path;
  bool ReadOnly = false;
};

std::string encodeDefs(const std::map<std::string, DefSite>& Defs);
std::map<std::string, DefSite> decodeDefs(const std::string& Text);

} // namespace review
} // namespace codelint
