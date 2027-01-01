#include "Scanner.h"

#include "PathPolicy.h"
#include "Store.h"
#include "Urn.h"

#ifndef CODELINT_LLVM_VERSION_MAJOR
#define CODELINT_LLVM_VERSION_MAJOR 21
#endif

#ifndef CODELINT_CLANG_RESOURCE_DIR
#define CODELINT_CLANG_RESOURCE_DIR ""
#endif

#include "clang/AST/Decl.h"
#include "clang/AST/Stmt.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/FrontendAction.h"
#include "clang/Index/IndexDataConsumer.h"
#include "clang/Index/IndexSymbol.h"
#include "clang/Index/IndexingAction.h"
#include "clang/Index/IndexingOptions.h"
#include "clang/Index/USRGeneration.h"
#include "clang/Lex/PPCallbacks.h"
#include "clang/Lex/Preprocessor.h"
#include "clang/Tooling/CompilationDatabase.h"
#include "clang/Tooling/Tooling.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SHA256.h"

#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <utility>

namespace codelint {
namespace review {
namespace {

bool readFileStamp(const std::string& AbsolutePath, int64_t& MtimeNs, uint64_t& Size) {
  llvm::sys::fs::file_status Status;
  if (llvm::sys::fs::status(AbsolutePath, Status))
    return false;
  Size = Status.getSize();
  MtimeNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                Status.getLastModificationTime().time_since_epoch())
                .count();
  return true;
}

std::string hashText(llvm::StringRef Text) {
  auto Hash = llvm::SHA256::hash(
      llvm::ArrayRef<uint8_t>(reinterpret_cast<const uint8_t*>(Text.data()), Text.size()));
  static const char* Digits = "0123456789abcdef";
  std::string Out(64, '0');
  for (size_t I = 0; I < Hash.size(); ++I) {
    Out[I * 2] = Digits[Hash[I] >> 4];
    Out[I * 2 + 1] = Digits[Hash[I] & 0xf];
  }
  return Out;
}

bool startsWith(llvm::StringRef Text, llvm::StringRef Prefix) {
  return Text.size() >= Prefix.size() && Text.substr(0, Prefix.size()) == Prefix;
}

bool endsWith(llvm::StringRef Text, llvm::StringRef Suffix) {
  return Text.size() >= Suffix.size() && Text.substr(Text.size() - Suffix.size()) == Suffix;
}

std::string normalizePath(const std::string& Directory, const std::string& Path) {
  llvm::SmallString<256> Out(Path);
  if (!llvm::sys::path::is_absolute(Out) && !Directory.empty()) {
    llvm::SmallString<256> Joined(Directory);
    llvm::sys::path::append(Joined, Path);
    Out = Joined;
  }
  llvm::sys::path::remove_dots(Out, /*remove_dot_dot=*/true);
  llvm::SmallString<256> Real;
  if (!llvm::sys::fs::real_path(Out, Real))
    return std::string(Real);
  return std::string(Out);
}

// compile_commands.json may store "file" relative to "directory". ClangTool
// otherwise resolves that relative path against the process cwd.
std::string absoluteCompileFile(const clang::tooling::CompileCommand& Command,
                                const std::string& Fallback, const std::string& Root) {
  std::string Directory = Command.Directory.empty() ? Root : Command.Directory;
  llvm::SmallString<256> AbsDir(Directory);
  llvm::sys::fs::make_absolute(AbsDir);
  const std::string Raw = Command.Filename.empty() ? Fallback : Command.Filename;
  return normalizePath(std::string(AbsDir), Raw);
}

bool isSourceArgument(const std::string& Arg, const clang::tooling::CompileCommand& Cmd) {
  if (Arg.empty() || Arg[0] == '-')
    return false;
  if (Arg == Cmd.Filename)
    return true;
  return normalizePath(Cmd.Directory, Arg) == normalizePath(Cmd.Directory, Cmd.Filename);
}

bool takesSeparateValue(llvm::StringRef Arg) {
  return Arg == "-o" || Arg == "-MF" || Arg == "-MT" || Arg == "-MQ" || Arg == "-MJ" ||
         Arg == "-dependency-file" || Arg == "--dependency-file" ||
         Arg == "-serialize-diagnostics" || Arg == "--serialize-diagnostics";
}

bool isJoinedOutputOrDep(llvm::StringRef Arg) {
  if (startsWith(Arg, "-MF") || startsWith(Arg, "-MT") || startsWith(Arg, "-MQ") ||
      startsWith(Arg, "-MJ"))
    return Arg.size() > 3;
  // Joined -oPATH from some generators. Leave language flags such as -objc.
  if (startsWith(Arg, "-o") && Arg.size() > 2) {
    llvm::StringRef Rest = Arg.drop_front(2);
    return Rest.find('/') != llvm::StringRef::npos || endsWith(Rest, ".o") ||
           endsWith(Rest, ".obj");
  }
  return false;
}

bool isDroppedFlag(llvm::StringRef Arg) {
  return Arg == "-c" || Arg == "-MD" || Arg == "-MMD" || Arg == "-MP" || Arg == "-MG" ||
         Arg == "-M" || Arg == "-MM";
}

bool hasResourceDir(const std::vector<std::string>& Args) {
  for (size_t I = 0; I < Args.size(); ++I) {
    llvm::StringRef Arg(Args[I]);
    if (Arg == "-resource-dir" || Arg == "--resource-dir")
      return true;
    if (startsWith(Arg, "-resource-dir=") || startsWith(Arg, "--resource-dir="))
      return true;
  }
  return false;
}

std::string configKey(const clang::tooling::CompileCommand& Cmd) {
  std::string Joined = normalizePath("", Cmd.Directory);
  for (size_t I = 0; I < Cmd.CommandLine.size(); ++I) {
    const std::string& Arg = Cmd.CommandLine[I];
    if (I == 0)
      continue;
    if (isSourceArgument(Arg, Cmd) || isDroppedFlag(Arg) || isJoinedOutputOrDep(Arg))
      continue;
    if (takesSeparateValue(Arg)) {
      if (I + 1 < Cmd.CommandLine.size())
        ++I;
      continue;
    }
    Joined.push_back('\x1f');
    Joined += Arg;
  }
  return hashText(Joined).substr(0, 16);
}

void injectResourceDir(clang::tooling::CompileCommand& Cmd) {
  if (hasResourceDir(Cmd.CommandLine))
    return;
  const char* Resource = CODELINT_CLANG_RESOURCE_DIR;
  if (!Resource || Resource[0] == '\0' || !llvm::sys::fs::exists(Resource))
    return;
  Cmd.CommandLine.push_back(std::string("-resource-dir=") + Resource);
}

class SingleCommandDatabase : public clang::tooling::CompilationDatabase {
public:
  explicit SingleCommandDatabase(clang::tooling::CompileCommand Command)
      : Command(std::move(Command)) {
  }

  std::vector<clang::tooling::CompileCommand>
  getCompileCommands(llvm::StringRef FilePath) const override {
    if (FilePath == Command.Filename)
      return {Command};
    const std::string Wanted = absoluteCompileFile(Command, Command.Filename, Command.Directory);
    const std::string Got = absoluteCompileFile(Command, std::string(FilePath), Command.Directory);
    if (Wanted == Got)
      return {Command};
    return {};
  }

  std::vector<std::string> getAllFiles() const override {
    return {Command.Filename};
  }

private:
  clang::tooling::CompileCommand Command;
};

std::string kindName(clang::index::SymbolKind Kind) {
  using clang::index::SymbolKind;
  switch (Kind) {
  case SymbolKind::Function:
    return "function";
  case SymbolKind::InstanceMethod:
  case SymbolKind::ClassMethod:
  case SymbolKind::StaticMethod:
  case SymbolKind::Constructor:
  case SymbolKind::Destructor:
  case SymbolKind::ConversionFunction:
    return "method";
  case SymbolKind::Class:
    return "class";
  case SymbolKind::Struct:
    return "struct";
  case SymbolKind::Union:
    return "union";
  case SymbolKind::Enum:
    return "enum";
  case SymbolKind::Variable:
    return "variable";
  case SymbolKind::Field:
    return "field";
  case SymbolKind::Macro:
    return "macro";
  case SymbolKind::TypeAlias:
    return "type";
  case SymbolKind::Namespace:
    return "namespace";
  default:
    return "symbol";
  }
}

bool keepKind(clang::index::SymbolKind Kind) {
  using clang::index::SymbolKind;
  switch (Kind) {
  case SymbolKind::Function:
  case SymbolKind::InstanceMethod:
  case SymbolKind::ClassMethod:
  case SymbolKind::StaticMethod:
  case SymbolKind::Constructor:
  case SymbolKind::Destructor:
  case SymbolKind::ConversionFunction:
  case SymbolKind::Class:
  case SymbolKind::Struct:
  case SymbolKind::Union:
  case SymbolKind::Enum:
  case SymbolKind::Variable:
  case SymbolKind::Field:
  case SymbolKind::Macro:
  case SymbolKind::TypeAlias:
    return true;
  default:
    return false;
  }
}

std::string signatureOf(const clang::Decl* D) {
  if (!D)
    return {};
  std::string Text;
  llvm::raw_string_ostream OS(Text);
  if (const auto* FD = llvm::dyn_cast<clang::FunctionDecl>(D)) {
    FD->getReturnType().print(OS, FD->getASTContext().getPrintingPolicy());
    OS << ' ';
    FD->printQualifiedName(OS);
    OS << '(';
    for (unsigned I = 0; I < FD->getNumParams(); ++I) {
      if (I)
        OS << ", ";
      FD->getParamDecl(I)->getType().print(OS, FD->getASTContext().getPrintingPolicy());
    }
    OS << ')';
    if (const auto* Method = llvm::dyn_cast<clang::CXXMethodDecl>(FD)) {
      if (Method->isConst())
        OS << " const";
    }
    return Text;
  }
  if (const auto* ND = llvm::dyn_cast<clang::NamedDecl>(D))
    return ND->getQualifiedNameAsString();
  return {};
}

bool fileLocation(clang::ASTContext& Ctx, clang::SourceLocation Loc, std::string& Path,
                  unsigned& Line, unsigned& Column) {
  if (Loc.isInvalid())
    return false;
  const clang::SourceManager& SM = Ctx.getSourceManager();
  Loc = SM.getExpansionLoc(Loc);
  if (Loc.isInvalid() || SM.isInSystemHeader(Loc))
    return false;
#if CODELINT_LLVM_VERSION_MAJOR >= 16
  auto Entry = SM.getFileEntryRefForID(SM.getFileID(Loc));
  if (!Entry)
    return false;
  Path = std::string(Entry->getName());
#else
  const clang::FileEntry* Entry = SM.getFileEntryForID(SM.getFileID(Loc));
  if (!Entry)
    return false;
  Path = std::string(Entry->getName());
#endif
  Line = SM.getExpansionLineNumber(Loc);
  Column = SM.getExpansionColumnNumber(Loc);
  return Line != 0;
}

bool sameFile(const std::string& Left, const std::string& Right) {
  if (Left == Right)
    return true;
  return normalizePath("", Left) == normalizePath("", Right);
}

bool extentOf(clang::ASTContext& Ctx, const clang::Decl* D, const std::string& Directory,
              const std::string& Root, const std::string& Path, unsigned Line, unsigned& BeginLine,
              unsigned& EndLine) {
  BeginLine = Line;
  EndLine = Line;
  if (!D)
    return false;
  auto resolve = [&](const std::string& Raw) {
    if (Raw.empty() || llvm::sys::path::is_absolute(Raw))
      return Raw;
    std::string FromCompile = normalizePath(Directory, Raw);
    if (llvm::sys::fs::exists(FromCompile))
      return FromCompile;
    std::string FromRoot = normalizePath(Root, Raw);
    if (llvm::sys::fs::exists(FromRoot))
      return FromRoot;
    return FromCompile;
  };
  clang::SourceLocation Begin = D->getBeginLoc();
  clang::SourceLocation End = D->getEndLoc();
  if (const auto* FD = llvm::dyn_cast<clang::FunctionDecl>(D)) {
    if (FD->doesThisDeclarationHaveABody()) {
      if (const clang::Stmt* Body = FD->getBody())
        End = Body->getEndLoc();
    }
  }
  std::string BeginPath;
  unsigned BeginCol = 0;
  unsigned MappedBegin = Line;
  if (fileLocation(Ctx, Begin, BeginPath, MappedBegin, BeginCol) &&
      sameFile(resolve(BeginPath), Path))
    BeginLine = std::min(Line, MappedBegin);
  std::string EndPath;
  unsigned EndCol = 0;
  unsigned MappedEnd = Line;
  if (fileLocation(Ctx, End, EndPath, MappedEnd, EndCol) && sameFile(resolve(EndPath), Path) &&
      MappedEnd >= BeginLine)
    EndLine = MappedEnd;
  else
    EndLine = BeginLine;
  return true;
}

struct PendingSymbol {
  SymbolRecord Record;
  std::map<std::string, DefSite> Defs;
  std::set<std::string> SeenDecl;
  bool NeedsFileScope = false;
};

struct PendingRef {
  std::string FromUsr;
  std::string ToUsr;
  std::string Kind;
  std::string File;
  std::string TuFile;
  unsigned Line = 0;
  unsigned Column = 0;
  std::string Config;
  int64_t TuId = 0;
};

class ErrorCounter : public clang::DiagnosticConsumer {
public:
  unsigned Errors = 0;
  std::string FirstError;
  void HandleDiagnostic(clang::DiagnosticsEngine::Level Level,
                        const clang::Diagnostic& Info) override {
    DiagnosticConsumer::HandleDiagnostic(Level, Info);
    if (Level < clang::DiagnosticsEngine::Error)
      return;
    ++Errors;
    if (!FirstError.empty())
      return;
    llvm::SmallString<256> Message;
    Info.FormatDiagnostic(Message);
    FirstError = std::string(Message);
  }
};

class Collector : public clang::index::IndexDataConsumer {
public:
  Collector(std::string Root, std::string Config, std::string TuFile, std::string Directory)
      : Root(std::move(Root)), Config(std::move(Config)), TuFile(std::move(TuFile)),
        Directory(std::move(Directory)) {
    Includes.insert(TuFile);
  }

  void addInclude(const std::string& Path) {
    if (Path.empty())
      return;
    std::string Rel = relativePath(Root, resolvePath(Path));
    if (Rel.empty() || Rel == ".")
      return;
    Includes.insert(Rel);
  }

  std::string resolvePath(const std::string& Path) const {
    if (Path.empty() || llvm::sys::path::is_absolute(Path))
      return Path;
    std::string FromCompile = normalizePath(Directory, Path);
    if (llvm::sys::fs::exists(FromCompile))
      return FromCompile;
    std::string FromRoot = normalizePath(Root, Path);
    if (llvm::sys::fs::exists(FromRoot))
      return FromRoot;
    return FromCompile;
  }

  void initialize(clang::ASTContext& Ctx) override {
    Context = &Ctx;
    LangCxx = Ctx.getLangOpts().CPlusPlus;
  }

  bool handleDeclOccurrence(const clang::Decl* D, clang::index::SymbolRoleSet Roles,
                            llvm::ArrayRef<clang::index::SymbolRelation> Relations,
                            clang::SourceLocation Loc,
                            clang::index::IndexDataConsumer::ASTNodeInfo Node) override {
    if (!Context || !D || D->isImplicit())
      return true;
    clang::index::SymbolInfo Info = clang::index::getSymbolInfo(D);
    if (!keepKind(Info.Kind))
      return true;

    std::string Path;
    unsigned Line = 0;
    unsigned Column = 0;
    if (!fileLocation(*Context, Loc, Path, Line, Column))
      return true;
    Path = resolvePath(Path);

    llvm::SmallString<128> Usr;
    if (clang::index::generateUSRForDecl(D, Usr) || Usr.empty())
      return true;

    const clang::Decl* RangeDecl = Node.OrigD ? Node.OrigD : D;
    const std::string Key = Config + "\n" + std::string(Usr);
    PendingSymbol& Slot = Symbols[Key];
    if (Slot.Record.Usr.empty()) {
      Slot.Record.Usr = std::string(Usr);
      Slot.Record.Config = Config;
      Slot.Record.Kind = kindName(Info.Kind);
      if (const auto* ND = llvm::dyn_cast<clang::NamedDecl>(D)) {
        Slot.Record.Name = ND->getNameAsString();
        Slot.Record.QualifiedName = ND->getQualifiedNameAsString();
        if (Slot.Record.Name.empty()) {
          if (const auto* Tag = llvm::dyn_cast<clang::TagDecl>(ND)) {
            if (const clang::TypedefNameDecl* Typedef = Tag->getTypedefNameForAnonDecl()) {
              Slot.Record.Name = Typedef->getNameAsString();
              Slot.Record.QualifiedName = Slot.Record.Name;
            }
          }
        }
      }
      Slot.Record.Signature = signatureOf(D);
      Slot.Record.Id = urnForDecl(D, *Context, Root, Path);
      Slot.NeedsFileScope = urnHasFileScope(Slot.Record.Id);
    }

    const bool IsDecl =
        (Roles & static_cast<clang::index::SymbolRoleSet>(clang::index::SymbolRole::Declaration)) !=
        0;
    const bool IsDef =
        (Roles & static_cast<clang::index::SymbolRoleSet>(clang::index::SymbolRole::Definition)) !=
        0;
    if (IsDecl || IsDef) {
      unsigned BeginLine = Line;
      unsigned EndLine = Line;
      extentOf(*Context, RangeDecl, Directory, Root, Path, Line, BeginLine, EndLine);
      unsigned NameLine = Line;
      if (const auto* ND = llvm::dyn_cast<clang::NamedDecl>(RangeDecl)) {
        std::string NamePath;
        unsigned MappedName = 0;
        unsigned NameCol = 0;
        if (fileLocation(*Context, ND->getLocation(), NamePath, MappedName, NameCol)) {
          NamePath = resolvePath(NamePath);
          if (sameFile(NamePath, Path) && MappedName != 0)
            NameLine = MappedName;
        }
      }
      std::string Rel = relativePath(Root, Path);
      if (IsDecl && !IsDef) {
        if (Slot.Record.File.empty() || Slot.Record.File == Slot.Record.DefFile) {
          Slot.Record.File = Rel;
          Slot.Record.Line = NameLine;
          Slot.Record.EndLine = EndLine;
        } else if (Slot.Record.File == Rel) {
          Slot.Record.Line = std::min(Slot.Record.Line, NameLine);
          Slot.Record.EndLine = std::max(Slot.Record.EndLine, EndLine);
        }
      } else if (Slot.Record.File.empty()) {
        Slot.Record.File = Rel;
        Slot.Record.Line = NameLine;
        Slot.Record.EndLine = EndLine;
      }
      if (IsDef) {
        DefSite& Site = Slot.Defs[Rel];
        if (Site.Line == 0) {
          Site.Line = BeginLine;
          Site.EndLine = EndLine;
        } else {
          Site.Line = std::min(Site.Line, BeginLine);
          Site.EndLine = std::max(Site.EndLine, EndLine);
        }
        if (Slot.Record.DefFile.empty() || Slot.Record.DefFile == Rel) {
          Slot.Record.DefFile = Rel;
          Slot.Record.DefLine = Site.Line;
          Slot.Record.DefEndLine = Site.EndLine;
        }
        if (Slot.Record.Signature.empty())
          Slot.Record.Signature = signatureOf(RangeDecl);
      }
      Files.insert(absolutePath(Root, Rel));
    }

    const bool IsRef =
        (Roles & static_cast<clang::index::SymbolRoleSet>(clang::index::SymbolRole::Reference)) !=
        0;
    const bool IsCall =
        (Roles & static_cast<clang::index::SymbolRoleSet>(clang::index::SymbolRole::Call)) != 0;
    if (!IsRef && !IsCall)
      return true;

    const bool Dynamic =
        (Roles & static_cast<clang::index::SymbolRoleSet>(clang::index::SymbolRole::Dynamic)) != 0;
    PendingRef Ref;
    Ref.ToUsr = std::string(Usr);
    Ref.Kind = IsCall ? (Dynamic ? "dynamic_call" : "call") : "reference";
    Ref.File = relativePath(Root, Path);
    Ref.TuFile = TuFile;
    Ref.Line = Line;
    Ref.Column = Column;
    Ref.Config = Config;
    for (const clang::index::SymbolRelation& Rel : Relations) {
      if ((Rel.Roles & static_cast<clang::index::SymbolRoleSet>(
                           clang::index::SymbolRole::RelationCalledBy)) == 0)
        continue;
      llvm::SmallString<128> CallerUsr;
      if (Rel.RelatedSymbol && !clang::index::generateUSRForDecl(Rel.RelatedSymbol, CallerUsr))
        Ref.FromUsr = std::string(CallerUsr);
    }
    References.push_back(std::move(Ref));
    Files.insert(Path);
    return true;
  }

  bool handleMacroOccurrence(const clang::IdentifierInfo* Name, const clang::MacroInfo* MI,
                             clang::index::SymbolRoleSet Roles,
                             clang::SourceLocation Loc) override {
    if (!Context || !Name)
      return true;
    std::string Path;
    unsigned Line = 0;
    unsigned Column = 0;
    if (!fileLocation(*Context, Loc, Path, Line, Column))
      return true;
    Path = resolvePath(Path);
    llvm::SmallString<128> Usr;
    if (clang::index::generateUSRForMacro(Name->getName(), Loc, Context->getSourceManager(), Usr) ||
        Usr.empty())
      return true;
    const std::string Key = Config + "\n" + std::string(Usr);
    PendingSymbol& Slot = Symbols[Key];
    if (Slot.Record.Usr.empty()) {
      Slot.Record.Usr = std::string(Usr);
      Slot.Record.Config = Config;
      Slot.Record.Kind = "macro";
      Slot.Record.Name = std::string(Name->getName());
      Slot.Record.QualifiedName = Slot.Record.Name;
      Slot.Record.Signature = Slot.Record.Name;
      Slot.Record.Id = urnForMacro(LangCxx, relativePath(Root, Path), Slot.Record.Name);
      Slot.NeedsFileScope = true;
    }
    const bool IsDef =
        (Roles & static_cast<clang::index::SymbolRoleSet>(clang::index::SymbolRole::Definition)) !=
        0;
    if (IsDef && MI) {
      Slot.Record.File = relativePath(Root, Path);
      Slot.Record.Line = Line;
      Slot.Record.EndLine = Line;
      Slot.Record.DefFile = Slot.Record.File;
      Slot.Record.DefLine = Line;
      Slot.Record.DefEndLine = Line;
    }
    const bool IsRef =
        (Roles & static_cast<clang::index::SymbolRoleSet>(clang::index::SymbolRole::Reference)) !=
        0;
    if (IsRef) {
      PendingRef Ref;
      Ref.ToUsr = std::string(Usr);
      Ref.Kind = "reference";
      Ref.File = relativePath(Root, Path);
      Ref.TuFile = TuFile;
      Ref.Line = Line;
      Ref.Column = Column;
      Ref.Config = Config;
      References.push_back(std::move(Ref));
    }
    Files.insert(Path);
    return true;
  }

  std::string Root;
  std::string Config;
  std::string TuFile;
  std::string Directory;
  clang::ASTContext* Context = nullptr;
  bool LangCxx = false;
  std::map<std::string, PendingSymbol> Symbols;
  std::vector<PendingRef> References;
  std::set<std::string> Files;
  std::set<std::string> Includes;
};

class IncludeCallbacks : public clang::PPCallbacks {
public:
  explicit IncludeCallbacks(Collector* Data) : Data(Data) {
  }

#if CODELINT_LLVM_VERSION_MAJOR >= 19
  void InclusionDirective(clang::SourceLocation, const clang::Token&, llvm::StringRef, bool,
                          clang::CharSourceRange, clang::OptionalFileEntryRef File, llvm::StringRef,
                          llvm::StringRef, const clang::Module*, bool,
                          clang::SrcMgr::CharacteristicKind FileType) override {
    recordInclude(File, FileType);
  }
#elif CODELINT_LLVM_VERSION_MAJOR >= 16
  void InclusionDirective(clang::SourceLocation, const clang::Token&, llvm::StringRef, bool,
                          clang::CharSourceRange, clang::OptionalFileEntryRef File, llvm::StringRef,
                          llvm::StringRef, const clang::Module*,
                          clang::SrcMgr::CharacteristicKind FileType) override {
    recordInclude(File, FileType);
  }
#else
  void InclusionDirective(clang::SourceLocation, const clang::Token&, llvm::StringRef, bool,
                          clang::CharSourceRange, llvm::Optional<clang::FileEntryRef> File,
                          llvm::StringRef, llvm::StringRef, const clang::Module*,
                          clang::SrcMgr::CharacteristicKind FileType) override {
    recordInclude(File, FileType);
  }
#endif

private:
  template <typename FileRef>
  void recordInclude(const FileRef& File, clang::SrcMgr::CharacteristicKind FileType) {
    if (!File || FileType == clang::SrcMgr::C_System || FileType == clang::SrcMgr::C_ExternCSystem)
      return;
    Data->addInclude(std::string(File->getName()));
  }

  Collector* Data;
};

class ReviewIndexAction : public clang::WrapperFrontendAction {
public:
  ReviewIndexAction(std::unique_ptr<clang::FrontendAction> Inner, std::shared_ptr<Collector> Data)
      : clang::WrapperFrontendAction(std::move(Inner)), Data(std::move(Data)) {
  }

  bool BeginSourceFileAction(clang::CompilerInstance& CI) override {
    if (!clang::WrapperFrontendAction::BeginSourceFileAction(CI))
      return false;
    CI.getPreprocessor().addPPCallbacks(std::make_unique<IncludeCallbacks>(Data.get()));
    return true;
  }

private:
  std::shared_ptr<Collector> Data;
};

void mergeSymbol(PendingSymbol& Existing, const PendingSymbol& Incoming) {
  if (Existing.Record.Usr.empty()) {
    Existing = Incoming;
    return;
  }
  if (Existing.Record.Id.empty())
    Existing.Record.Id = Incoming.Record.Id;
  Existing.NeedsFileScope = Existing.NeedsFileScope || Incoming.NeedsFileScope;
  const SymbolRecord& In = Incoming.Record;
  SymbolRecord& Out = Existing.Record;
  for (const auto& Item : Incoming.Defs) {
    DefSite& Site = Existing.Defs[Item.first];
    if (Site.Line == 0) {
      Site = Item.second;
    } else {
      Site.Line = std::min(Site.Line, Item.second.Line);
      Site.EndLine = std::max(Site.EndLine, Item.second.EndLine);
    }
  }
  if (!Existing.Defs.empty()) {
    const auto& First = *Existing.Defs.begin();
    Out.DefFile = First.first;
    Out.DefLine = First.second.Line;
    Out.DefEndLine = First.second.EndLine;
  }
  const bool IncomingDef = !Incoming.Defs.empty() || !In.DefFile.empty();
  const bool ExistingDef = !Existing.Defs.empty() || !Out.DefFile.empty();
  if (!In.Signature.empty() && (IncomingDef || !ExistingDef || Out.Signature.empty()))
    Out.Signature = In.Signature;
  if (!In.File.empty()) {
    const bool IncomingIsDecl = In.DefFile.empty() || In.File != In.DefFile;
    const bool ExistingIsDefSite = !Out.DefFile.empty() && Out.File == Out.DefFile;
    if (Out.File.empty() || (IncomingIsDecl && ExistingIsDefSite)) {
      Out.File = In.File;
      Out.Line = In.Line;
      Out.EndLine = In.EndLine;
    } else if (Out.File == In.File) {
      Out.Line = std::min(Out.Line, In.Line);
      Out.EndLine = std::max(Out.EndLine, In.EndLine);
    }
  }
}

std::string functionIndexKey(const std::string& Config, const std::string& File) {
  return Config + "\n" + File;
}

// Functions grouped by config and definition file. Caller lookup used to scan
// every symbol for every reference, which does not finish on large generated
// projects.
std::map<std::string, std::vector<const SymbolRecord*>>
buildFunctionIndex(const std::vector<SymbolRecord>& Symbols) {
  std::map<std::string, std::vector<const SymbolRecord*>> Index;
  for (const SymbolRecord& Sym : Symbols) {
    if (Sym.Kind != "function" && Sym.Kind != "method")
      continue;
    std::string SymFile = Sym.DefFile.empty() ? Sym.File : Sym.DefFile;
    if (SymFile.empty())
      continue;
    Index[functionIndexKey(Sym.Config, SymFile)].push_back(&Sym);
  }
  return Index;
}

const SymbolRecord* enclosing(const std::map<std::string, std::vector<const SymbolRecord*>>& Index,
                              const std::string& File, unsigned Line, const std::string& Config) {
  auto Found = Index.find(functionIndexKey(Config, File));
  if (Found == Index.end())
    return nullptr;
  const SymbolRecord* Best = nullptr;
  unsigned BestSpan = ~0u;
  for (const SymbolRecord* Sym : Found->second) {
    unsigned Begin = Sym->DefFile.empty() ? Sym->Line : Sym->DefLine;
    unsigned End = Sym->DefFile.empty() ? Sym->EndLine : Sym->DefEndLine;
    if (Begin == 0 || Line < Begin || Line > End)
      continue;
    unsigned Span = End - Begin;
    if (Span < BestSpan) {
      BestSpan = Span;
      Best = Sym;
    }
  }
  return Best;
}

std::string symbolKey(const std::string& Config, const std::string& Usr,
                      const std::string& DefFile) {
  if (DefFile.empty())
    return Config + "\n" + Usr;
  return Config + "\n" + Usr + "\n" + DefFile;
}

std::string mergeKey(const std::string& Config, const std::string& Usr, const std::string& Urn) {
  return Config + "\n" + Usr + "\n" + Urn;
}

std::string compileOutput(const clang::tooling::CompileCommand& Cmd) {
  for (size_t I = 0; I < Cmd.CommandLine.size(); ++I) {
    llvm::StringRef Arg(Cmd.CommandLine[I]);
    if (Arg == "-o" && I + 1 < Cmd.CommandLine.size())
      return Cmd.CommandLine[I + 1];
    if (startsWith(Arg, "-o") && Arg.size() > 2 && !startsWith(Arg, "-objc"))
      return std::string(Arg.drop_front(2));
  }
  return {};
}

// CMake Makefile and Ninja generators write objects under CMakeFiles/<target>.dir/.
std::string cmakeTarget(llvm::StringRef Output) {
  std::string Path = Output.str();
  for (char& C : Path) {
    if (C == '\\')
      C = '/';
  }
  const std::string Marker = "CMakeFiles/";
  size_t Pos = Path.find(Marker);
  if (Pos == std::string::npos)
    return {};
  size_t Start = Pos + Marker.size();
  size_t Dir = Path.find(".dir", Start);
  if (Dir == std::string::npos || Dir == Start)
    return {};
  if (Dir + 4 < Path.size() && Path[Dir + 4] != '/')
    return {};
  std::string Target = Path.substr(Start, Dir - Start);
  size_t Slash = Target.rfind('/');
  if (Slash != std::string::npos)
    Target = Target.substr(Slash + 1);
  return Target;
}

std::string commandFingerprint(const clang::tooling::CompileCommand& Cmd) {
  std::string Joined = normalizePath("", Cmd.Directory);
  Joined.push_back('\x1f');
  Joined += Cmd.Filename;
  for (const std::string& Arg : Cmd.CommandLine) {
    Joined.push_back('\x1f');
    Joined += Arg;
  }
  return hashText(Joined);
}

std::string unitKey(const std::string& File, const std::string& Config,
                    const std::string& Fingerprint) {
  return File + "\n" + Config + "\n" + Fingerprint;
}

TuFact factFromCollector(const Collector& Collected, const CompileUnitRecord& Unit,
                         const std::vector<GapRecord>& Gaps) {
  TuFact Fact;
  Fact.Unit = Unit;
  for (const std::string& Inc : Collected.Includes) {
    if (!Inc.empty() && Inc != ".")
      Fact.Includes.push_back(Inc);
  }
  for (const auto& Item : Collected.Symbols) {
    TuSymbolFact Sym;
    Sym.Usr = Item.second.Record.Usr;
    Sym.Config = Item.second.Record.Config;
    Sym.Urn = Item.second.Record.Id;
    Sym.Name = Item.second.Record.Name;
    Sym.QualifiedName = Item.second.Record.QualifiedName;
    Sym.Kind = Item.second.Record.Kind;
    Sym.Signature = Item.second.Record.Signature;
    Sym.File = Item.second.Record.File;
    Sym.Line = Item.second.Record.Line;
    Sym.EndLine = Item.second.Record.EndLine;
    Sym.DefFile = Item.second.Record.DefFile;
    Sym.DefLine = Item.second.Record.DefLine;
    Sym.DefEndLine = Item.second.Record.DefEndLine;
    Sym.Defs = Item.second.Defs;
    Fact.Symbols.push_back(std::move(Sym));
  }
  for (const PendingRef& Ref : Collected.References) {
    TuRefFact Out;
    Out.FromUsr = Ref.FromUsr;
    Out.ToUsr = Ref.ToUsr;
    Out.Kind = Ref.Kind;
    Out.File = Ref.File;
    Out.TuFile = Ref.TuFile;
    Out.Line = Ref.Line;
    Out.Column = Ref.Column;
    Out.Config = Ref.Config;
    Fact.Refs.push_back(std::move(Out));
  }
  Fact.Gaps = Gaps;
  for (GapRecord& Gap : Fact.Gaps)
    Gap.TuId = Unit.Id;
  return Fact;
}

PendingSymbol pendingFromFact(const TuSymbolFact& Sym) {
  PendingSymbol Slot;
  Slot.Record.Id = Sym.Urn;
  Slot.Record.Usr = Sym.Usr;
  Slot.Record.Config = Sym.Config;
  Slot.Record.Name = Sym.Name;
  Slot.Record.QualifiedName = Sym.QualifiedName;
  Slot.Record.Kind = Sym.Kind;
  Slot.Record.Signature = Sym.Signature;
  Slot.Record.File = Sym.File;
  Slot.Record.Line = Sym.Line;
  Slot.Record.EndLine = Sym.EndLine;
  Slot.Record.DefFile = Sym.DefFile;
  Slot.Record.DefLine = Sym.DefLine;
  Slot.Record.DefEndLine = Sym.DefEndLine;
  Slot.Defs = Sym.Defs;
  Slot.NeedsFileScope = urnHasFileScope(Sym.Urn);
  return Slot;
}

bool mergeFacts(const std::vector<TuFact>& Facts, const std::string& Root, Snapshot& Snap,
                std::string& Error) {
  std::map<std::string, PendingSymbol> Merged;
  std::map<std::string, std::map<std::string, PendingSymbol>> PerDef;
  std::vector<PendingRef> AllRefs;
  std::set<std::string> AllFiles;
  std::set<std::string> Configs;
  std::map<std::string, std::set<std::string>> DefFiles;
  Snap.Symbols.clear();
  Snap.References.clear();
  Snap.SymbolOwners.clear();
  Snap.Files.clear();
  Snap.Gaps.clear();
  Snap.TranslationUnits = static_cast<unsigned>(Facts.size());
  Snap.TranslationUnitsFailed = 0;

  for (const TuFact& Fact : Facts) {
    Configs.insert(Fact.Unit.Config);
    if (!Fact.Unit.File.empty() && Fact.Unit.File != ".")
      AllFiles.insert(absolutePath(Root, Fact.Unit.File));
    for (const std::string& Inc : Fact.Includes) {
      if (!Inc.empty() && Inc != ".")
        AllFiles.insert(absolutePath(Root, Inc));
    }
    bool Failed = false;
    for (const GapRecord& Gap : Fact.Gaps) {
      Snap.Gaps.push_back(Gap);
      if (Gap.Kind == "parse_failed" || Gap.Kind == "missing_command")
        Failed = true;
    }
    if (Failed)
      Snap.TranslationUnitsFailed++;
    for (const TuSymbolFact& Sym : Fact.Symbols) {
      const std::string Key = mergeKey(Sym.Config, Sym.Usr, Sym.Urn);
      PendingSymbol Incoming = pendingFromFact(Sym);
      mergeSymbol(Merged[Key], Incoming);
      for (const auto& Def : Sym.Defs) {
        DefFiles[Key].insert(Def.first);
        mergeSymbol(PerDef[Key][Def.first], Incoming);
      }
    }
    for (const TuRefFact& Ref : Fact.Refs) {
      PendingRef Out;
      Out.FromUsr = Ref.FromUsr;
      Out.ToUsr = Ref.ToUsr;
      Out.Kind = Ref.Kind;
      Out.File = Ref.File;
      Out.TuFile = Ref.TuFile;
      Out.Line = Ref.Line;
      Out.Column = Ref.Column;
      Out.Config = Ref.Config;
      Out.TuId = Fact.Unit.Id;
      AllRefs.push_back(std::move(Out));
    }
  }

  std::map<std::string, PendingSymbol> Split;
  for (auto& Item : Merged) {
    const std::set<std::string>& FilesForUrn = DefFiles[Item.first];
    if (FilesForUrn.size() <= 1) {
      Split[Item.first] = Item.second;
      continue;
    }
    for (const std::string& DefFile : FilesForUrn) {
      auto FileFacts = PerDef[Item.first].find(DefFile);
      if (FileFacts == PerDef[Item.first].end())
        continue;
      PendingSymbol Copy = FileFacts->second;
      auto Site = Copy.Defs.find(DefFile);
      if (Site == Copy.Defs.end())
        continue;
      const DefSite Kept = Site->second;
      Copy.Defs.clear();
      Copy.Defs[DefFile] = Kept;
      Copy.Record.DefFile = DefFile;
      Copy.Record.DefLine = Kept.Line;
      Copy.Record.DefEndLine = Kept.EndLine;
      if (Copy.Record.Signature.empty())
        Copy.Record.Signature = Item.second.Record.Signature;
      if (!Item.second.Record.File.empty() && FilesForUrn.count(Item.second.Record.File) == 0) {
        Copy.Record.File = Item.second.Record.File;
        Copy.Record.Line = Item.second.Record.Line;
        Copy.Record.EndLine = Item.second.Record.EndLine;
      } else if (Copy.Record.File.empty()) {
        Copy.Record.File = DefFile;
        if (Copy.Record.Line == 0)
          Copy.Record.Line = Kept.Line;
        if (Copy.Record.EndLine == 0)
          Copy.Record.EndLine = Kept.EndLine;
      }
      Copy.Record.Id = withFileScope(Copy.Record.Id, DefFile);
      Split[Item.first + "\n" + DefFile] = Copy;
    }
  }

  std::vector<SymbolRecord> Ordered;
  for (auto& Item : Split) {
    if (Item.second.Record.File.empty() && Item.second.Record.DefFile.empty())
      continue;
    if (!Item.second.Defs.empty() && Item.second.Record.DefLine == 0)
      continue;
    if (Item.second.NeedsFileScope && !urnHasFileScope(Item.second.Record.Id)) {
      const std::string& Scope =
          Item.second.Record.DefFile.empty() ? Item.second.Record.File : Item.second.Record.DefFile;
      Item.second.Record.Id = withFileScope(Item.second.Record.Id, Scope);
    }
    if (Item.second.Record.Id.empty()) {
      Error = "symbol is missing a URN";
      return false;
    }
    Ordered.push_back(Item.second.Record);
  }
  std::map<std::string, std::vector<size_t>> ByUrn;
  for (size_t I = 0; I < Ordered.size(); ++I)
    ByUrn[Ordered[I].Config + "\n" + Ordered[I].Id].push_back(I);
  for (auto& Item : ByUrn) {
    if (Item.second.size() <= 1)
      continue;
    for (size_t I : Item.second) {
      const std::string& Scope = Ordered[I].DefFile.empty() ? Ordered[I].File : Ordered[I].DefFile;
      Ordered[I].Id = withFileScope(Ordered[I].Id, Scope);
    }
  }
  ByUrn.clear();
  for (size_t I = 0; I < Ordered.size(); ++I)
    ByUrn[Ordered[I].Config + "\n" + Ordered[I].Id].push_back(I);
  for (auto& Item : ByUrn) {
    if (Item.second.size() <= 1)
      continue;
    for (size_t I : Item.second) {
      unsigned Line = Ordered[I].DefLine ? Ordered[I].DefLine : Ordered[I].Line;
      Ordered[I].Id += ":" + Ordered[I].Kind + ":" + std::to_string(Line);
    }
  }
  ByUrn.clear();
  for (size_t I = 0; I < Ordered.size(); ++I)
    ByUrn[Ordered[I].Config + "\n" + Ordered[I].Id].push_back(I);
  for (auto& Item : ByUrn) {
    if (Item.second.size() <= 1)
      continue;
    for (size_t I : Item.second)
      Ordered[I].Id += ":" + hashText(Ordered[I].Usr).substr(0, 8);
  }
  std::sort(Ordered.begin(), Ordered.end(), [](const SymbolRecord& A, const SymbolRecord& B) {
    if (A.Config != B.Config)
      return A.Config < B.Config;
    if (A.Id != B.Id)
      return A.Id < B.Id;
    return A.Usr < B.Usr;
  });
  std::map<std::string, std::string> IdByKey;
  std::map<std::string, std::set<std::string>> IdsByUsr;
  std::set<std::string> Ambiguous;
  for (const SymbolRecord& Sym : Ordered) {
    const std::string Base = Sym.Config + "\n" + Sym.Usr;
    IdsByUsr[Base].insert(Sym.Id);
    if (!Sym.File.empty())
      IdByKey[symbolKey(Sym.Config, Sym.Usr, Sym.File)] = Sym.Id;
    if (!Sym.DefFile.empty())
      IdByKey[symbolKey(Sym.Config, Sym.Usr, Sym.DefFile)] = Sym.Id;
  }
  for (auto& Item : IdsByUsr) {
    if (Item.second.size() > 1)
      Ambiguous.insert(Item.first);
    else if (Item.second.size() == 1)
      IdByKey[Item.first] = *Item.second.begin();
  }
  Snap.Symbols = std::move(Ordered);
  auto Functions = buildFunctionIndex(Snap.Symbols);

  auto resolveId = [&](const std::string& Config, const std::string& Usr, const std::string& File,
                       const std::string& TuFile) -> std::string {
    const std::string Base = Config + "\n" + Usr;
    if (!Ambiguous.count(Base)) {
      auto It = IdByKey.find(Base);
      return It == IdByKey.end() ? std::string() : It->second;
    }
    for (const std::string& Candidate : {File, TuFile}) {
      if (Candidate.empty())
        continue;
      auto It = IdByKey.find(symbolKey(Config, Usr, Candidate));
      if (It != IdByKey.end())
        return It->second;
    }
    auto Ids = IdsByUsr.find(Base);
    if (Ids != IdsByUsr.end() && Ids->second.size() == 1)
      return *Ids->second.begin();
    return {};
  };

  auto resolveTuSymbol = [&](const TuSymbolFact& Sym, const std::string& TuFile) -> std::string {
    const std::string Base = Sym.Config + "\n" + Sym.Usr;
    auto Ids = IdsByUsr.find(Base);
    if (Ids == IdsByUsr.end() || Ids->second.empty())
      return {};
    if (Ids->second.size() == 1)
      return *Ids->second.begin();
    if (!Sym.Urn.empty() && Ids->second.count(Sym.Urn))
      return Sym.Urn;
    const std::string Hint = !Sym.DefFile.empty() ? Sym.DefFile : Sym.File;
    return resolveId(Sym.Config, Sym.Usr, Hint, TuFile);
  };

  std::map<std::string, std::string> TuUsr;
  std::set<std::string> SeenOwner;
  for (const TuFact& Fact : Facts) {
    for (const TuSymbolFact& Sym : Fact.Symbols) {
      std::string Urn = resolveTuSymbol(Sym, Fact.Unit.File);
      if (Urn.empty())
        continue;
      TuUsr[std::to_string(Fact.Unit.Id) + "\n" + Sym.Usr] = Urn;
      const std::string OwnerKey = Sym.Config + "\n" + Urn + "\n" + std::to_string(Fact.Unit.Id);
      if (!SeenOwner.insert(OwnerKey).second)
        continue;
      Snap.SymbolOwners.push_back({Urn, Sym.Config, Fact.Unit.Id});
    }
  }

  auto resolveRefId = [&](const PendingRef& Ref, const std::string& Usr) -> std::string {
    if (Usr.empty())
      return {};
    auto It = TuUsr.find(std::to_string(Ref.TuId) + "\n" + Usr);
    if (It != TuUsr.end())
      return It->second;
    return resolveId(Ref.Config, Usr, Ref.File, Ref.TuFile);
  };

  std::set<std::string> SeenRef;
  for (const PendingRef& Ref : AllRefs) {
    std::string ToId = resolveRefId(Ref, Ref.ToUsr);
    if (ToId.empty())
      continue;
    std::string FromId;
    if (!Ref.FromUsr.empty())
      FromId = resolveRefId(Ref, Ref.FromUsr);
    if (FromId.empty()) {
      if (const SymbolRecord* Owner = enclosing(Functions, Ref.File, Ref.Line, Ref.Config))
        FromId = Owner->Id;
    }
    // Declaration-site mentions such as parameter types have no function owner.
    if (FromId.empty())
      continue;
    std::string Dedup = FromId + "|" + ToId + "|" + Ref.Kind + "|" + Ref.File + "|" +
                        std::to_string(Ref.Line) + "|" + std::to_string(Ref.Column) + "|" +
                        Ref.Config + "|" + std::to_string(Ref.TuId);
    if (!SeenRef.insert(Dedup).second)
      continue;
    ReferenceRecord Out;
    Out.FromId = FromId;
    Out.ToId = ToId;
    Out.Kind = Ref.Kind;
    Out.File = Ref.File;
    Out.Line = Ref.Line;
    Out.Column = Ref.Column;
    Out.Config = Ref.Config;
    Out.TuId = Ref.TuId;
    Snap.References.push_back(std::move(Out));
  }

  for (const std::string& Abs : AllFiles) {
    FileRecord File;
    File.Path = relativePath(Root, Abs);
    if (File.Path.empty() || File.Path == "." || llvm::sys::fs::is_directory(Abs))
      continue;
    File.Sha256 = sha256File(Abs);
    File.Indexed = !File.Sha256.empty();
    if (!File.Indexed) {
      Snap.Gaps.push_back({"unreadable", File.Path, "file could not be read after indexing"});
      continue;
    }
    bool Known = false;
    for (const FileRecord& Existing : Snap.Files) {
      if (Existing.Path == File.Path) {
        Known = true;
        break;
      }
    }
    if (!Known)
      Snap.Files.push_back(std::move(File));
  }
  std::sort(Snap.Files.begin(), Snap.Files.end(),
            [](const FileRecord& A, const FileRecord& B) { return A.Path < B.Path; });

  std::string Identity =
      std::to_string(kSnapshotFormat) + "\n" + Snap.Root + "\n" + Snap.CompileDb + "\n";
  for (const std::string& Config : Configs)
    Identity += Config + "\n";
  for (const FileRecord& File : Snap.Files)
    Identity += File.Path + ":" + File.Sha256 + "\n";
  Snap.SnapshotId = hashText(Identity).substr(0, 16);
  Snap.FilesIndexed = static_cast<unsigned>(Snap.Files.size());
  Snap.SymbolCount = static_cast<unsigned>(Snap.Symbols.size());
  return true;
}

std::string trimGit(std::string Text) {
  while (!Text.empty() && (Text.back() == '\n' || Text.back() == '\r' || Text.back() == ' '))
    Text.pop_back();
  size_t Start = 0;
  while (Start < Text.size() && (Text[Start] == ' ' || Text[Start] == '\t'))
    ++Start;
  return Text.substr(Start);
}

bool runGit(const std::string& Root, const std::vector<std::string>& Args, std::string& Output) {
  Output.clear();
  std::string Cmd = "git -C '" + Root + "'";
  for (const std::string& Arg : Args) {
    Cmd += " '";
    for (char C : Arg) {
      if (C == '\'')
        Cmd += "'\\''";
      else
        Cmd.push_back(C);
    }
    Cmd += "'";
  }
  Cmd += " 2>/dev/null";
  FILE* Pipe = popen(Cmd.c_str(), "r");
  if (!Pipe)
    return false;
  char Buf[4096];
  while (fgets(Buf, sizeof(Buf), Pipe))
    Output += Buf;
  return pclose(Pipe) == 0;
}

void collectGitMeta(const std::string& Root, Snapshot& Snap) {
  Snap.Repo.clear();
  Snap.Branch.clear();
  Snap.Tag.clear();
  Snap.Commit.clear();
  std::string Inside;
  if (!runGit(Root, {"rev-parse", "--is-inside-work-tree"}, Inside) || trimGit(Inside) != "true")
    return;
  std::string Value;
  if (runGit(Root, {"rev-parse", "HEAD"}, Value))
    Snap.Commit = trimGit(Value);
  if (runGit(Root, {"rev-parse", "--abbrev-ref", "HEAD"}, Value)) {
    Snap.Branch = trimGit(Value);
    if (Snap.Branch == "HEAD")
      Snap.Branch.clear();
  }
  if (runGit(Root, {"describe", "--tags", "--exact-match", "HEAD"}, Value))
    Snap.Tag = trimGit(Value);
  if (runGit(Root, {"remote", "get-url", "origin"}, Value)) {
    Snap.Repo = trimGit(Value);
  } else if (runGit(Root, {"remote"}, Value)) {
    std::string Remotes = trimGit(Value);
    auto End = Remotes.find('\n');
    std::string First = End == std::string::npos ? Remotes : Remotes.substr(0, End);
    if (!First.empty() && runGit(Root, {"remote", "get-url", First}, Value))
      Snap.Repo = trimGit(Value);
  }
}

} // namespace

bool scanProject(const std::string& CompileDbDir, const std::string& Root,
                 const std::string& SnapshotPath, const PathPolicy& Policy, Snapshot& Snap,
                 std::string& Error) {
  std::string DbError;
  std::unique_ptr<clang::tooling::CompilationDatabase> Db =
      clang::tooling::CompilationDatabase::loadFromDirectory(CompileDbDir, DbError);
  if (!Db) {
    Error = "compile_commands.json not found in " + CompileDbDir +
            ". Generate it with CMAKE_EXPORT_COMPILE_COMMANDS=ON. " + DbError;
    return false;
  }

  std::vector<std::string> Sources = Db->getAllFiles();
  if (Sources.empty()) {
    Error = "compilation database in " + CompileDbDir + " lists no source files";
    return false;
  }

  struct PlannedTu {
    clang::tooling::CompileCommand Command;
    std::string Source;
    std::string File;
    std::string Config;
    std::string Fingerprint;
    bool Missing = false;
  };
  std::vector<PlannedTu> Planned;
  for (const std::string& Source : Sources) {
    std::vector<clang::tooling::CompileCommand> Commands = Db->getCompileCommands(Source);
    if (Commands.empty()) {
      PlannedTu Item;
      Item.Source = Source;
      Item.File = relativePath(Root, Source);
      if (!Policy.acceptsTranslationUnit(Item.File))
        continue;
      Item.Missing = true;
      Item.Fingerprint = "missing";
      Planned.push_back(std::move(Item));
      continue;
    }
    for (clang::tooling::CompileCommand Command : Commands) {
      injectResourceDir(Command);
      PlannedTu Item;
      Item.Command = Command;
      Item.Source = Source;
      Item.Command.Filename = absoluteCompileFile(Command, Source, Root);
      Item.File = relativePath(Root, Item.Command.Filename);
      if (!Policy.acceptsTranslationUnit(Item.File))
        continue;
      Item.Config = configKey(Command);
      Item.Fingerprint = commandFingerprint(Item.Command);
      Planned.push_back(std::move(Item));
    }
  }
  if (Planned.empty()) {
    Error = "compilation database has no source files inside the include/exclude policy";
    return false;
  }

  IndexStore Store;
  const bool Exists = llvm::sys::fs::exists(SnapshotPath);
  if (!Store.openWrite(SnapshotPath, /*Create=*/true, Error))
    return false;

  Snapshot ExistingMeta;
  bool Incremental = false;
  if (Exists && Store.hasSchema()) {
    std::string MetaError;
    if (Store.readMeta(ExistingMeta, MetaError) && ExistingMeta.Root == Root &&
        ExistingMeta.CompileDb == CompileDbDir && ExistingMeta.Format == kSnapshotFormat &&
        ExistingMeta.SchemaVersion == kSchemaVersion && Store.hasAutoIncrementUnits())
      Incremental = true;
  }
  const bool PolicyChanged = Incremental && (ExistingMeta.PathIncludes != Policy.userIncludes() ||
                                             ExistingMeta.PathExcludes != Policy.userExcludes());
  if (!Incremental) {
    if (!Store.resetSchema(Error))
      return false;
  } else if (!Store.prepareSchema(Error)) {
    // Existing databases keep their rows; this write path adds any missing indexes.
    return false;
  }

  std::map<std::string, CompileUnitRecord> ExistingUnits;
  std::map<int64_t, std::vector<std::string>> ExistingIncludes;
  std::map<std::string, FileRecord> ExistingFiles;
  std::set<int64_t> RetryTu;
  if (Incremental) {
    std::vector<CompileUnitRecord> Units;
    std::vector<FileRecord> Files;
    std::vector<std::pair<int64_t, std::string>> Includes;
    std::vector<GapRecord> Gaps;
    if (!Store.loadCompileUnits(Units, Error) || !Store.loadFiles(Files, Error) ||
        !Store.loadAllIncludes(Includes, Error))
      return false;
    if (!Store.loadGaps(Gaps)) {
      Error = "cannot read snapshot gaps";
      return false;
    }
    for (const CompileUnitRecord& Unit : Units)
      ExistingUnits[unitKey(Unit.File, Unit.Config, Unit.CommandFingerprint)] = Unit;
    for (const FileRecord& File : Files)
      ExistingFiles[File.Path] = File;
    for (const auto& Row : Includes)
      ExistingIncludes[Row.first].push_back(Row.second);
    for (const GapRecord& Gap : Gaps) {
      if (Gap.TuId != 0 && (Gap.Kind == "parse_failed" || Gap.Kind == "missing_command"))
        RetryTu.insert(Gap.TuId);
    }
  }

  std::map<std::string, std::pair<int64_t, uint64_t>> PreviousStats;
  std::map<std::string, std::pair<int64_t, uint64_t>> CurrentStats;
  if (Incremental && !Store.loadFileStats(PreviousStats, Error))
    return false;

  auto currentStamp = [&](const std::string& Rel, std::pair<int64_t, uint64_t>& Stamp) {
    auto It = CurrentStats.find(Rel);
    if (It != CurrentStats.end()) {
      Stamp = It->second;
      return true;
    }
    int64_t MtimeNs = 0;
    uint64_t Size = 0;
    if (!readFileStamp(absolutePath(Root, Rel), MtimeNs, Size))
      return false;
    Stamp = {MtimeNs, Size};
    CurrentStats[Rel] = Stamp;
    return true;
  };
  std::map<std::string, std::string> CurrentHashes;
  auto currentHash = [&](const std::string& Rel) -> std::string {
    auto It = CurrentHashes.find(Rel);
    if (It != CurrentHashes.end())
      return It->second;
    std::string Hash = sha256File(absolutePath(Root, Rel));
    CurrentHashes[Rel] = Hash;
    return Hash;
  };
  auto fileChanged = [&](const std::string& Rel) {
    // Include closure stays in hashing; exclude still drops the path.
    if (!Policy.acceptsHash(Rel))
      return false;
    auto Existing = ExistingFiles.find(Rel);
    std::pair<int64_t, uint64_t> Stamp;
    const bool HaveStamp = currentStamp(Rel, Stamp);
    // mtime+size is only a cheap hint. Matching stamp is not proof that the
    // file is unchanged; a timestamp-preserving rewrite must still reindex.
    if (Existing != ExistingFiles.end() && HaveStamp) {
      auto Prev = PreviousStats.find(Rel);
      if (Prev != PreviousStats.end() && Prev->second.second != Stamp.second)
        return true;
    }
    std::string Now = currentHash(Rel);
    if (Existing == ExistingFiles.end())
      return Now.empty() ? false : true;
    return Now.empty() || Now != Existing->second.Sha256;
  };

  std::set<std::string> LiveKeys;
  std::vector<size_t> Dirty;
  for (size_t I = 0; I < Planned.size(); ++I) {
    const PlannedTu& Item = Planned[I];
    const std::string Key = unitKey(Item.File, Item.Config, Item.Fingerprint);
    LiveKeys.insert(Key);
    if (!Incremental || PolicyChanged) {
      Dirty.push_back(I);
      continue;
    }
    auto Found = ExistingUnits.find(Key);
    if (Found == ExistingUnits.end() || fileChanged(Item.File) || RetryTu.count(Found->second.Id)) {
      Dirty.push_back(I);
      continue;
    }
    bool DirtyTu = false;
    for (const std::string& Inc : ExistingIncludes[Found->second.Id]) {
      if (fileChanged(Inc)) {
        DirtyTu = true;
        break;
      }
    }
    if (DirtyTu)
      Dirty.push_back(I);
  }

  bool CompileUnitsUnchanged = Incremental && LiveKeys.size() == ExistingUnits.size();
  if (CompileUnitsUnchanged) {
    for (const auto& Item : ExistingUnits) {
      if (!LiveKeys.count(Item.first)) {
        CompileUnitsUnchanged = false;
        break;
      }
    }
  }
  if (Incremental && CompileUnitsUnchanged && Dirty.empty()) {
    Snap = ExistingMeta;
    unsigned Files = 0;
    unsigned Symbols = 0;
    unsigned Tus = 0;
    unsigned Failed = 0;
    if (!Store.counts(Files, Symbols, Tus, Failed, Error))
      return false;
    Snap.FilesIndexed = Files;
    Snap.SymbolCount = Symbols;
    Snap.TranslationUnits = Tus;
    Snap.TranslationUnitsFailed = Failed;
    if (!Store.loadGaps(Snap.Gaps)) {
      Error = "cannot read snapshot gaps";
      return false;
    }
    bool StatsChanged = PreviousStats.size() != CurrentStats.size();
    if (!StatsChanged) {
      for (const auto& Item : CurrentStats) {
        auto Prev = PreviousStats.find(Item.first);
        if (Prev == PreviousStats.end() || Prev->second != Item.second) {
          StatsChanged = true;
          break;
        }
      }
    }
    if (StatsChanged && !CurrentStats.empty()) {
      auto Merged = PreviousStats;
      for (const auto& Item : CurrentStats)
        Merged[Item.first] = Item.second;
      if (!Store.writeFileStats(Merged, Error))
        return false;
    }
    Snap.PathIncludes = Policy.userIncludes();
    Snap.PathExcludes = Policy.userExcludes();
    Snap.HasPathPolicy = true;
    if (!ExistingMeta.HasPathPolicy && !Store.writePathPolicy(Snap, Error))
      return false;
    llvm::errs() << "reindexed " << Dirty.size() << " of " << Planned.size()
                 << " translation units\n";
    return true;
  }

  if (!Store.begin(Error))
    return false;

  if (Incremental) {
    for (const auto& Item : ExistingUnits) {
      if (!LiveKeys.count(Item.first)) {
        if (!Store.deleteTu(Item.second.Id, Error)) {
          Store.rollback();
          return false;
        }
      }
    }
  }

  std::set<size_t> DirtySet(Dirty.begin(), Dirty.end());
  for (size_t I : Dirty) {
    PlannedTu& Item = Planned[I];
    CompileUnitRecord Unit;
    const std::string Key = unitKey(Item.File, Item.Config, Item.Fingerprint);
    if (Incremental) {
      auto Found = ExistingUnits.find(Key);
      if (Found != ExistingUnits.end())
        Unit.Id = Found->second.Id;
    }
    Unit.File = Item.File;
    Unit.Config = Item.Config;
    Unit.CommandFingerprint = Item.Fingerprint;
    if (!Item.Missing) {
      Unit.Output = compileOutput(Item.Command);
      Unit.Target = cmakeTarget(Unit.Output);
    }

    TuFact Fact;
    if (Item.Missing) {
      Fact.Unit = Unit;
      Fact.Includes.push_back(Item.File);
      Fact.Gaps.push_back(
          {"missing_command", Item.File, "no compile command for this translation unit"});
    } else {
      auto CollectorPtr =
          std::make_shared<Collector>(Root, Item.Config, Item.File, Item.Command.Directory);
      SingleCommandDatabase One(Item.Command);
      clang::tooling::ClangTool Tool(One, {Item.Command.Filename});
      ErrorCounter Diagnostics;
      Tool.setDiagnosticConsumer(&Diagnostics);

      class ActionFactory : public clang::tooling::FrontendActionFactory {
      public:
        explicit ActionFactory(std::shared_ptr<Collector> Data) : Data(std::move(Data)) {
        }
        std::unique_ptr<clang::FrontendAction> create() override {
          clang::index::IndexingOptions Opts;
          Opts.SystemSymbolFilter = clang::index::IndexingOptions::SystemSymbolFilterKind::None;
          Opts.IndexFunctionLocals = false;
          Opts.IndexMacros = true;
          return std::make_unique<ReviewIndexAction>(clang::index::createIndexingAction(Data, Opts),
                                                     Data);
        }
        std::shared_ptr<Collector> Data;
      };

      ActionFactory Factory(CollectorPtr);
      int Rc = Tool.run(&Factory);
      std::vector<GapRecord> Gaps;
      if (Rc != 0 || Diagnostics.Errors != 0) {
        std::string Message =
            "translation unit did not parse cleanly; references may be incomplete";
        if (!Diagnostics.FirstError.empty())
          Message += ": " + Diagnostics.FirstError;
        Gaps.push_back({"parse_failed", Item.File, Message});
      }
      CollectorPtr->Includes.insert(Item.File);
      for (const std::string& Abs : CollectorPtr->Files)
        CollectorPtr->Includes.insert(relativePath(Root, Abs));
      Fact = factFromCollector(*CollectorPtr, Unit, Gaps);
    }
    if (!Store.replaceTu(Fact, Error)) {
      Store.rollback();
      return false;
    }
  }

  std::vector<TuFact> Facts;
  if (!Store.loadTuFacts(Facts, Error)) {
    Store.rollback();
    return false;
  }
  Snap = Snapshot{};
  Snap.Root = Root;
  Snap.CompileDb = CompileDbDir;
  Snap.PathIncludes = Policy.userIncludes();
  Snap.PathExcludes = Policy.userExcludes();
  Snap.HasPathPolicy = true;
  if (!mergeFacts(Facts, Root, Snap, Error)) {
    Store.rollback();
    return false;
  }
  collectGitMeta(Root, Snap);
  if (!Store.replaceFiles(Snap.Files, Error)) {
    Store.rollback();
    return false;
  }
  std::map<std::string, std::pair<int64_t, uint64_t>> NextStats;
  for (const FileRecord& File : Snap.Files) {
    int64_t MtimeNs = 0;
    uint64_t Size = 0;
    if (readFileStamp(absolutePath(Root, File.Path), MtimeNs, Size))
      NextStats[File.Path] = {MtimeNs, Size};
  }
  if (!Store.writeMerged(Snap, Error) || !Store.writeGaps(Snap.Gaps, Error) ||
      !Store.writeFileStats(NextStats, Error) || !Store.commit(Error)) {
    Store.rollback();
    return false;
  }

  llvm::errs() << "reindexed " << Dirty.size() << " of " << Planned.size()
               << " translation units\n";
  return true;
}

} // namespace review
} // namespace codelint
