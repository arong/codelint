#pragma once

#include "PathPolicy.h"

#include <string>

namespace codelint {
namespace review {

struct ReviewServerOptions {
  std::string CompileDb;
  std::string Root;
  std::string SnapshotPath;
  std::string SocketPath;
  PathPolicy Policy;
};

// Listens on a Unix socket, refreshes the snapshot before each query, and
// answers with the same JSON the local CLI prints. Blocks until SIGINT/SIGTERM.
bool runReviewServer(const ReviewServerOptions& Options, std::string& Error);

} // namespace review
} // namespace codelint
