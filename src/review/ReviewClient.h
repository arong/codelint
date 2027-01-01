#pragma once

#include "llvm/Support/JSON.h"

#include <string>

namespace codelint {
namespace review {

// Sends one JSON request to a Unix-socket review server and returns the JSON
// object the server printed. Query result fields match the local CLI.
bool queryServer(const std::string& SocketPath, const llvm::json::Object& Request,
                 llvm::json::Value& Response, std::string& Error);

} // namespace review
} // namespace codelint
