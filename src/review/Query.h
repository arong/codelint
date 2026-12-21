#pragma once

#include "Snapshot.h"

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
  bool IncludeSource = false;
};

struct QueryBudget {
  unsigned Limit = 8;
  unsigned MaxBytes = 12000;
};

// Fingerprints and source lines reused across queries of one snapshot.
// Changed files are rechecked; their current text is not mixed into old relations.
class QueryCache {
public:
  explicit QueryCache(const Snapshot& Snap);

  void refreshChangedFiles();
  bool stale() const;
  const std::vector<std::string>& changedFiles() const;
  bool unchanged(const std::string& RelPath) const;
  const std::vector<std::string>& lines(const std::string& RelPath);

private:
  const Snapshot* Snap = nullptr;
  std::map<std::string, std::string> Hashes;
  std::map<std::string, std::vector<std::string>> LineCache;
  std::vector<std::string> Changed;
  std::set<std::string> ChangedSet;
  std::vector<std::string> EmptyLines;

  void noteHash(const FileRecord& File, const std::string& Current);
};

llvm::json::Object queryContext(const Snapshot& Snap, QueryCache& Cache,
                                const QueryRequest& Request, const QueryBudget& Budget,
                                std::string& Error);

llvm::json::Object symbolView(const Snapshot& Snap, QueryCache& Cache, const std::string& SymbolId,
                              llvm::StringRef Relation, const QueryBudget& Budget,
                              std::string& Error);

// Attach diff hunks and the current-tree context for each changed range.
llvm::json::Object diffContext(const Snapshot& Snap, QueryCache& Cache, const std::string& Base,
                               const QueryBudget& Budget, std::string& Error);

} // namespace review
} // namespace codelint
