#pragma once

#include "Snapshot.h"

#include <string>

namespace codelint {
namespace review {

// Index the compilation database into the SQLite snapshot at SnapshotPath.
// Root is the path base stored in the snapshot. Returns false only when the
// database itself cannot be loaded or the snapshot cannot be written.
bool scanProject(const std::string& CompileDbDir, const std::string& Root,
                 const std::string& SnapshotPath, Snapshot& Snap, std::string& Error);

} // namespace review
} // namespace codelint
