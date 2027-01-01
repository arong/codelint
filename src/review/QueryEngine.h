#pragma once

#include "Query.h"

#include "llvm/ADT/StringRef.h"
#include "llvm/Support/JSON.h"

#include <memory>
#include <string>

namespace codelint {
namespace review {

// Opens a read-only snapshot and answers queries through one QueryCache.
class QueryEngine {
public:
  QueryEngine() = default;
  QueryEngine(const QueryEngine&) = delete;
  QueryEngine& operator=(const QueryEngine&) = delete;

  bool open(const std::string& Path, std::string& Error);

  llvm::json::Object queryContext(const QueryRequest& Request, const QueryBudget& Budget,
                                  std::string& Error);

  llvm::json::Object symbolView(const std::string& SymbolId, llvm::StringRef Relation,
                                const QueryBudget& Budget, const std::string& Config,
                                const std::string& Target, std::string& Error);

  llvm::json::Object diffContext(const std::string& Base, const QueryBudget& Budget,
                                 std::string& Error);

private:
  bool ready(std::string& Error) const;

  IndexStore Store;
  Snapshot Snap;
  std::unique_ptr<QueryCache> Cache;
};

} // namespace review
} // namespace codelint
