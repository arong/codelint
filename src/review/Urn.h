#pragma once

#include <string>

namespace clang {
class ASTContext;
class Decl;
} // namespace clang

namespace codelint {
namespace review {

std::string compactType(const std::string& Printed);

// Public symbol identity. Clang USR stays an internal merge key.
std::string urnForDecl(const clang::Decl* D, clang::ASTContext& Ctx, const std::string& Root,
                       const std::string& ResolvedPath);
std::string urnForMacro(bool Cxx, const std::string& RelFile, const std::string& Name);
std::string withFileScope(const std::string& Urn, const std::string& RelFile);
bool urnHasFileScope(const std::string& Urn);

} // namespace review
} // namespace codelint
