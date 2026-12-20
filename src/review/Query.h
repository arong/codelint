#pragma once

#include "Snapshot.h"

#include "llvm/Support/JSON.h"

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

llvm::json::Object queryContext(const Snapshot& Snap, const QueryRequest& Request,
                                const QueryBudget& Budget, std::string& Error);

llvm::json::Object symbolView(const Snapshot& Snap, const std::string& SymbolId,
                              llvm::StringRef Relation, const QueryBudget& Budget,
                              std::string& Error);

// Attach diff hunks and the current-tree context for each changed range.
llvm::json::Object diffContext(const Snapshot& Snap, const std::string& Base,
                               const QueryBudget& Budget, std::string& Error);

} // namespace review
} // namespace codelint
