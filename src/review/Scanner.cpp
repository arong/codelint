#include "Scanner.h"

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
#include "clang/Tooling/CompilationDatabase.h"
#include "clang/Tooling/Tooling.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SHA256.h"

#include <algorithm>
#include <map>
#include <set>
#include <sstream>

namespace codelint {
namespace review {
namespace {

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

struct DefSite {
  unsigned Line = 0;
  unsigned EndLine = 0;
};

struct PendingSymbol {
  SymbolRecord Record;
  std::map<std::string, DefSite> Defs;
  std::set<std::string> SeenDecl;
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
      }
      Slot.Record.Signature = signatureOf(D);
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
      std::string Rel = relativePath(Root, Path);
      if (IsDecl && !IsDef) {
        if (Slot.Record.File.empty() || Slot.Record.File == Slot.Record.DefFile) {
          Slot.Record.File = Rel;
          Slot.Record.Line = BeginLine;
          Slot.Record.EndLine = EndLine;
        } else if (Slot.Record.File == Rel) {
          Slot.Record.Line = std::min(Slot.Record.Line, BeginLine);
          Slot.Record.EndLine = std::max(Slot.Record.EndLine, EndLine);
        }
      } else if (Slot.Record.File.empty()) {
        Slot.Record.File = Rel;
        Slot.Record.Line = BeginLine;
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
  std::map<std::string, PendingSymbol> Symbols;
  std::vector<PendingRef> References;
  std::set<std::string> Files;
};

void mergeSymbol(PendingSymbol& Existing, const PendingSymbol& Incoming) {
  if (Existing.Record.Usr.empty()) {
    Existing = Incoming;
    return;
  }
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
    if (!In.Signature.empty())
      Out.Signature = In.Signature;
  }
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

} // namespace

bool scanProject(const std::string& CompileDbDir, const std::string& Root, Snapshot& Snap,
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

  Snap = Snapshot{};
  Snap.Root = Root;
  Snap.CompileDb = CompileDbDir;

  std::map<std::string, PendingSymbol> Merged;
  std::vector<PendingRef> AllRefs;
  std::set<std::string> AllFiles;
  std::set<std::string> Configs;
  std::map<std::string, std::set<std::string>> DefFiles;

  for (const std::string& Source : Sources) {
    std::vector<clang::tooling::CompileCommand> Commands = Db->getCompileCommands(Source);
    if (Commands.empty()) {
      Snap.TranslationUnits++;
      Snap.TranslationUnitsFailed++;
      Snap.Gaps.push_back({"missing_command", relativePath(Root, Source),
                           "no compile command for this translation unit"});
      continue;
    }
    for (clang::tooling::CompileCommand Command : Commands) {
      Snap.TranslationUnits++;
      injectResourceDir(Command);
      const std::string Config = configKey(Command);
      Configs.insert(Config);
      Command.Filename = absoluteCompileFile(Command, Source, Root);
      const std::string TuFile = relativePath(Root, Command.Filename);
      auto CollectorPtr = std::make_shared<Collector>(Root, Config, TuFile, Command.Directory);
      SingleCommandDatabase One(Command);
      clang::tooling::ClangTool Tool(One, {Command.Filename});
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
          return clang::index::createIndexingAction(Data, Opts);
        }
        std::shared_ptr<Collector> Data;
      };

      ActionFactory Factory(CollectorPtr);
      int Rc = Tool.run(&Factory);
      if (Rc != 0 || Diagnostics.Errors != 0) {
        Snap.TranslationUnitsFailed++;
        std::string Message =
            "translation unit did not parse cleanly; references may be incomplete";
        if (!Diagnostics.FirstError.empty())
          Message += ": " + Diagnostics.FirstError;
        Snap.Gaps.push_back({"parse_failed", TuFile, Message});
      }
      for (auto& Item : CollectorPtr->Symbols) {
        mergeSymbol(Merged[Item.first], Item.second);
        for (const auto& Def : Item.second.Defs)
          DefFiles[Item.first].insert(Def.first);
      }
      AllRefs.insert(AllRefs.end(), CollectorPtr->References.begin(),
                     CollectorPtr->References.end());
      AllFiles.insert(CollectorPtr->Files.begin(), CollectorPtr->Files.end());
      AllFiles.insert(Source);
    }
  }

  std::map<std::string, PendingSymbol> Split;
  std::set<std::string> Ambiguous;
  for (auto& Item : Merged) {
    const std::set<std::string>& FilesForUsr = DefFiles[Item.first];
    if (FilesForUsr.size() <= 1) {
      Split[Item.first] = Item.second;
      continue;
    }
    Ambiguous.insert(Item.first);
    for (const std::string& DefFile : FilesForUsr) {
      PendingSymbol Copy = Item.second;
      auto Site = Item.second.Defs.find(DefFile);
      if (Site == Item.second.Defs.end())
        continue;
      Copy.Record.DefFile = DefFile;
      Copy.Record.DefLine = Site->second.Line;
      Copy.Record.DefEndLine = Site->second.EndLine;
      // A shared header declaration stays on every split definition. A
      // definition-only symbol keeps the defining file as its source range.
      if (Copy.Record.File.empty() || Item.second.Defs.count(Copy.Record.File)) {
        Copy.Record.File = DefFile;
        Copy.Record.Line = Site->second.Line;
        Copy.Record.EndLine = Site->second.EndLine;
      }
      Split[symbolKey(Copy.Record.Config, Copy.Record.Usr, DefFile)] = Copy;
    }
  }

  std::vector<SymbolRecord> Ordered;
  for (auto& Item : Split) {
    if (Item.second.Record.File.empty() && Item.second.Record.DefFile.empty())
      continue;
    if (!Item.second.Defs.empty() && Item.second.Record.DefLine == 0)
      continue;
    Ordered.push_back(Item.second.Record);
  }
  std::sort(Ordered.begin(), Ordered.end(), [](const SymbolRecord& A, const SymbolRecord& B) {
    if (A.Config != B.Config)
      return A.Config < B.Config;
    const std::string& AF = A.DefFile.empty() ? A.File : A.DefFile;
    const std::string& BF = B.DefFile.empty() ? B.File : B.DefFile;
    if (AF != BF)
      return AF < BF;
    unsigned AL = A.DefFile.empty() ? A.Line : A.DefLine;
    unsigned BL = B.DefFile.empty() ? B.Line : B.DefLine;
    if (AL != BL)
      return AL < BL;
    if (A.QualifiedName != B.QualifiedName)
      return A.QualifiedName < B.QualifiedName;
    return A.Usr < B.Usr;
  });
  std::map<std::string, std::string> IdByKey;
  std::map<std::string, std::vector<std::string>> IdsByUsr;
  for (size_t I = 0; I < Ordered.size(); ++I) {
    Ordered[I].Id = "S" + std::to_string(I + 1);
    const std::string Base = Ordered[I].Config + "\n" + Ordered[I].Usr;
    if (Ambiguous.count(Base))
      IdByKey[symbolKey(Ordered[I].Config, Ordered[I].Usr, Ordered[I].DefFile)] = Ordered[I].Id;
    else
      IdByKey[Base] = Ordered[I].Id;
    IdsByUsr[Base].push_back(Ordered[I].Id);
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
      return Ids->second.front();
    return {};
  };

  std::set<std::string> SeenRef;
  for (const PendingRef& Ref : AllRefs) {
    std::string ToId = resolveId(Ref.Config, Ref.ToUsr, Ref.File, Ref.TuFile);
    if (ToId.empty())
      continue;
    std::string FromId;
    if (!Ref.FromUsr.empty())
      FromId = resolveId(Ref.Config, Ref.FromUsr, Ref.File, Ref.TuFile);
    if (FromId.empty()) {
      if (const SymbolRecord* Owner = enclosing(Functions, Ref.File, Ref.Line, Ref.Config))
        FromId = Owner->Id;
    }
    std::string Dedup = FromId + "|" + ToId + "|" + Ref.Kind + "|" + Ref.File + "|" +
                        std::to_string(Ref.Line) + "|" + std::to_string(Ref.Column);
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
    Snap.References.push_back(std::move(Out));
  }

  for (const std::string& Abs : AllFiles) {
    FileRecord File;
    File.Path = relativePath(Root, Abs);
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
  return true;
}

} // namespace review
} // namespace codelint
