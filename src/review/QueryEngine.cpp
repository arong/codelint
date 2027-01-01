#include "QueryEngine.h"

namespace codelint {
namespace review {

bool QueryEngine::open(const std::string& Path, std::string& Error) {
  Cache.reset();
  Store.close();
  Snap = Snapshot();
  if (!Store.openRead(Path, Error) || !Store.readMeta(Snap, Error))
    return false;
  Store.loadGaps(Snap.Gaps);
  Cache = std::make_unique<QueryCache>(Store, Snap);
  return true;
}

bool QueryEngine::ready(std::string& Error) const {
  if (Cache)
    return true;
  Error = "snapshot is not open";
  return false;
}

llvm::json::Object QueryEngine::queryContext(const QueryRequest& Request, const QueryBudget& Budget,
                                             std::string& Error) {
  if (!ready(Error))
    return {};
  return codelint::review::queryContext(Store, Snap, *Cache, Request, Budget, Error);
}

llvm::json::Object QueryEngine::symbolView(const std::string& SymbolId, llvm::StringRef Relation,
                                           const QueryBudget& Budget, const std::string& Config,
                                           const std::string& Target, std::string& Error) {
  if (!ready(Error))
    return {};
  return codelint::review::symbolView(Store, Snap, *Cache, SymbolId, Relation, Budget, Config,
                                      Target, Error);
}

llvm::json::Object QueryEngine::diffContext(const std::string& Base, const QueryBudget& Budget,
                                            std::string& Error) {
  if (!ready(Error))
    return {};
  return codelint::review::diffContext(Store, Snap, *Cache, Base, Budget, Error);
}

} // namespace review
} // namespace codelint
