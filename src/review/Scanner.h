#pragma once

#include "Snapshot.h"

#include <string>

namespace codelint {
namespace review {

// Index the compilation database into Snap. Root is the path base stored in the
// snapshot. Returns false only when the database itself cannot be loaded.
bool scanProject(const std::string& CompileDbDir, const std::string& Root, Snapshot& Snap,
                 std::string& Error);

} // namespace review
} // namespace codelint
