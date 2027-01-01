#pragma once

#include "PathPolicy.h"
#include "Snapshot.h"

#include <string>

namespace codelint {
namespace review {

// Index the compilation database into the SQLite snapshot at SnapshotPath.
// Root is the path base stored in the snapshot. Policy skips compile units
// outside include/exclude. Returns false only when the database itself cannot
// be loaded or the snapshot cannot be written.
bool scanProject(const std::string& CompileDbDir, const std::string& Root,
                 const std::string& SnapshotPath, const PathPolicy& Policy, Snapshot& Snap,
                 std::string& Error);

} // namespace review
} // namespace codelint
