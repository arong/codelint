#pragma once

#include "Snapshot.h"
#include "Store.h"

#include "llvm/Support/JSON.h"

#include <map>
#include <set>
#include <string>
#include <vector>

namespace codelint {
namespace review {

struct QueryRequest {
  std::string RequestId;
  std::string File;
  unsigned StartLine = 0;
  unsigned EndLine = 0;
  std::string SymbolId;
  std::string Config;
  std::string Target;
  bool IncludeSource = false;
};

struct QueryBudget {
  unsigned Limit = 8;
  unsigned MaxBytes = 12000;
};

// Fingerprints and source lines reused across queries of one snapshot.
// Only files touched by a query are hashed.
class QueryCache {
public:
  QueryCache(IndexStore& Store, const Snapshot& Snap);

  void refreshChangedFiles();
  bool stale() const;
  const std::vector<std::string>& changedFiles() const;
  bool unchanged(const std::string& RelPath) const;
  const std::vector<std::string>& lines(const std::string& RelPath);
  void watch(const std::string& RelPath);

private:
  IndexStore* Store = nullptr;
  const Snapshot* Snap = nullptr;
  std::map<std::string, std::string> Hashes;
  std::map<std::string, std::vector<std::string>> LineCache;
  std::vector<std::string> Changed;
  std::set<std::string> ChangedSet;
  std::vector<std::string> EmptyLines;

  void noteHash(const FileRecord& File, const std::string& Current);
};

llvm::json::Object queryContext(IndexStore& Store, const Snapshot& Snap, QueryCache& Cache,
                                const QueryRequest& Request, const QueryBudget& Budget,
                                std::string& Error);

llvm::json::Object symbolView(IndexStore& Store, const Snapshot& Snap, QueryCache& Cache,
                              const std::string& SymbolId, llvm::StringRef Relation,
                              const QueryBudget& Budget, const std::string& Config,
                              const std::string& Target, std::string& Error);

// Attach diff hunks and the current-tree context for each changed range.
llvm::json::Object diffContext(IndexStore& Store, const Snapshot& Snap, QueryCache& Cache,
                               const std::string& Base, const QueryBudget& Budget,
                               std::string& Error);

} // namespace review
} // namespace codelint
