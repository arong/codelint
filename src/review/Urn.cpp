#include "Urn.h"

#include "Snapshot.h"

#ifndef CODELINT_LLVM_VERSION_MAJOR
#define CODELINT_LLVM_VERSION_MAJOR 21
#endif

#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/Type.h"
#include "clang/Basic/Linkage.h"
#include "clang/Basic/SourceManager.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include <cctype>

namespace codelint {
namespace review {
namespace {

std::string stripSpaces(std::string Text) {
  std::string Out;
  Out.reserve(Text.size());
  for (char C : Text) {
    if (C != ' ' && C != '\t' && C != '\n')
      Out.push_back(C);
  }
  return Out;
}

std::string printType(clang::QualType Type, clang::ASTContext& Ctx) {
  clang::PrintingPolicy Policy(Ctx.getLangOpts());
  Policy.FullyQualifiedName = true;
  Policy.SuppressScope = false;
  Policy.AnonymousTagLocations = false;
  Policy.PolishForDeclaration = true;
  Policy.SuppressUnwrittenScope = true;
  Policy.SuppressTagKeyword = true;
  std::string Printed = Type.getCanonicalType().getAsString(Policy);
  return compactType(Printed);
}

clang::PrintingPolicy namePolicy(clang::ASTContext& Ctx) {
  clang::PrintingPolicy Policy(Ctx.getLangOpts());
  Policy.FullyQualifiedName = true;
  Policy.SuppressScope = false;
  Policy.SuppressTagKeyword = true;
  Policy.SuppressUnwrittenScope = true;
  Policy.SuppressTemplateArgsInCXXConstructors = false;
  return Policy;
}

std::string printName(const clang::NamedDecl* ND, clang::ASTContext& Ctx) {
  std::string Text;
  llvm::raw_string_ostream OS(Text);
  ND->printQualifiedName(OS, namePolicy(Ctx));
  return compactType(Text);
}

std::string qualifiedName(const clang::NamedDecl* ND, bool Cxx, clang::ASTContext& Ctx) {
  if (!ND)
    return {};
  if (const auto* Field = llvm::dyn_cast<clang::FieldDecl>(ND)) {
    std::string Parent;
    if (const auto* Record = llvm::dyn_cast<clang::RecordDecl>(Field->getParent())) {
      Parent = Cxx ? printName(Record, Ctx) : Record->getNameAsString();
      if (Parent.empty()) {
        if (const clang::TypedefNameDecl* Typedef = Record->getTypedefNameForAnonDecl())
          Parent = Typedef->getNameAsString();
      }
    }
    if (Parent.empty())
      return Field->getNameAsString();
    return Parent + (Cxx ? "::" : ".") + Field->getNameAsString();
  }
  if (Cxx)
    return printName(ND, Ctx);
  if (const auto* Record = llvm::dyn_cast<clang::RecordDecl>(ND))
    return Record->getNameAsString();
  return ND->getNameAsString();
}

bool fileLocal(const clang::Decl* D) {
  const auto* ND = llvm::dyn_cast<clang::NamedDecl>(D);
  if (!ND)
    return false;
  if (ND->isInAnonymousNamespace())
    return true;
  clang::Linkage Link = ND->getFormalLinkage();
#if CODELINT_LLVM_VERSION_MAJOR >= 19
  return Link == clang::Linkage::Internal;
#else
  return Link == clang::InternalLinkage;
#endif
}

std::string templateArgList(const clang::FunctionDecl* FD, clang::ASTContext& Ctx) {
  const clang::TemplateArgumentList* Args = FD->getTemplateSpecializationArgs();
  if (!Args || Args->size() == 0)
    return {};
  std::string Out = "<";
  for (unsigned I = 0; I < Args->size(); ++I) {
    if (I)
      Out += ",";
    std::string One;
    llvm::raw_string_ostream OS(One);
    Args->get(I).print(namePolicy(Ctx), OS, false);
    Out += compactType(One);
  }
  Out += ">";
  return Out;
}

std::string functionSignature(const clang::FunctionDecl* FD, clang::ASTContext& Ctx) {
  std::string Out = "(";
  bool First = true;
  for (unsigned I = 0; I < FD->getNumParams(); ++I) {
    clang::QualType Type = FD->getParamDecl(I)->getType();
    if (!Ctx.getLangOpts().CPlusPlus && Type->isVoidType() && FD->getNumParams() == 1)
      continue;
    if (!First)
      Out += ",";
    First = false;
    Out += printType(Type, Ctx);
  }
  if (FD->isVariadic()) {
    if (!First)
      Out += ",";
    Out += "...";
  }
  Out += ")";
  if (const auto* Method = llvm::dyn_cast<clang::CXXMethodDecl>(FD)) {
    if (Method->isConst())
      Out += "const";
    clang::RefQualifierKind Ref = Method->getRefQualifier();
    if (Ref == clang::RQ_LValue)
      Out += "&";
    else if (Ref == clang::RQ_RValue)
      Out += "&&";
  }
  return Out;
}

} // namespace

std::string compactType(const std::string& Printed) {
  std::string Text = stripSpaces(Printed);
  // Drop elaborated-type keywords that survive some printing policies.
  const char* Keywords[] = {"struct", "class", "union", "enum"};
  bool Changed = true;
  while (Changed) {
    Changed = false;
    for (const char* Key : Keywords) {
      std::string Prefix = std::string(Key);
      if (Text.rfind(Prefix, 0) == 0 && Text.size() > Prefix.size() &&
          (std::isalpha(static_cast<unsigned char>(Text[Prefix.size()])) ||
           Text[Prefix.size()] == '_' || Text[Prefix.size()] == ':')) {
        Text = Text.substr(Prefix.size());
        Changed = true;
      }
    }
  }
  return Text;
}

std::string urnForDecl(const clang::Decl* D, clang::ASTContext& Ctx, const std::string& Root,
                       const std::string& ResolvedPath) {
  const auto* ND = llvm::dyn_cast<clang::NamedDecl>(D);
  if (!ND)
    return {};
  const bool Cxx = Ctx.getLangOpts().CPlusPlus;
  std::string Nss = qualifiedName(ND, Cxx, Ctx);
  const std::string Rel = relativePath(Root, ResolvedPath);
  if (Nss.empty()) {
    const auto* Tag = llvm::dyn_cast<clang::TagDecl>(ND);
    if (!Tag || Rel.empty())
      return {};
    unsigned Line = Ctx.getSourceManager().getExpansionLineNumber(ND->getLocation());
    if (Line == 0)
      return {};
    const char* Kind = Tag->isEnum() ? "enum" : Tag->isUnion() ? "union" : "struct";
    // Keep the typedef name on the alias. The anonymous tag itself stays file-local
    // so the two declarations do not collapse onto one URN.
    Nss = std::string(Kind) + "@" + std::to_string(Line);
    return withFileScope(std::string("urn:codelint:") + (Cxx ? "cxx:" : "c:") + Nss, Rel);
  }
  if (const auto* FD = llvm::dyn_cast<clang::FunctionDecl>(ND))
    Nss += templateArgList(FD, Ctx) + functionSignature(FD, Ctx);
  std::string Urn = std::string("urn:codelint:") + (Cxx ? "cxx:" : "c:") + Nss;
  if (fileLocal(D))
    Urn = withFileScope(Urn, Rel);
  return Urn;
}

std::string urnForMacro(bool Cxx, const std::string& RelFile, const std::string& Name) {
  return std::string("urn:codelint:") + (Cxx ? "cxx:" : "c:") + "macro:" + RelFile + ":" + Name;
}

std::string withFileScope(const std::string& Urn, const std::string& RelFile) {
  if (RelFile.empty() || urnHasFileScope(Urn))
    return Urn;
  const std::string Cxx = "urn:codelint:cxx:";
  const std::string C = "urn:codelint:c:";
  if (Urn.rfind(Cxx, 0) == 0)
    return Cxx + RelFile + ":" + Urn.substr(Cxx.size());
  if (Urn.rfind(C, 0) == 0)
    return C + RelFile + ":" + Urn.substr(C.size());
  return Urn;
}

bool urnHasFileScope(const std::string& Urn) {
  const std::string CxxMacro = "urn:codelint:cxx:macro:";
  const std::string CMacro = "urn:codelint:c:macro:";
  if (Urn.rfind(CxxMacro, 0) == 0 || Urn.rfind(CMacro, 0) == 0)
    return true;
  std::string Rest;
  if (Urn.rfind("urn:codelint:cxx:", 0) == 0)
    Rest = Urn.substr(std::string("urn:codelint:cxx:").size());
  else if (Urn.rfind("urn:codelint:c:", 0) == 0)
    Rest = Urn.substr(std::string("urn:codelint:c:").size());
  else
    return false;
  auto Colon = Rest.find(':');
  if (Colon == std::string::npos)
    return false;
  llvm::StringRef Prefix(Rest.c_str(), Colon);
  auto ends = [&](llvm::StringRef Suffix) {
    return Prefix.size() >= Suffix.size() && Prefix.substr(Prefix.size() - Suffix.size()) == Suffix;
  };
  return Prefix.contains('/') || Prefix.contains('\\') || ends(".c") || ends(".h") || ends(".cc") ||
         ends(".cpp") || ends(".cxx") || ends(".hh") || ends(".hpp");
}

} // namespace review
} // namespace codelint
