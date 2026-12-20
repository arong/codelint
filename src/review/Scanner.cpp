#include "Scanner.h"

#ifndef CODELINT_LLVM_VERSION_MAJOR
#define CODELINT_LLVM_VERSION_MAJOR 21
#endif

#include "clang/AST/Decl.h"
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

std::string configKey(const clang::tooling::CompileCommand& Cmd) {
  std::string Joined;
  for (const std::string& Arg : Cmd.CommandLine) {
    if (Arg == Cmd.Filename)
      continue;
    if (!Joined.empty())
      Joined.push_back('\x1f');
    Joined += Arg;
  }
  return hashText(Joined).substr(0, 16);
}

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

struct PendingSymbol {
  SymbolRecord Record;
  std::set<std::string> SeenDecl;
};

struct PendingRef {
  std::string FromUsr;
  std::string ToUsr;
  std::string Kind;
  std::string File;
  unsigned Line = 0;
  unsigned Column = 0;
  std::string Config;
};

class ErrorCounter : public clang::DiagnosticConsumer {
public:
  unsigned Errors = 0;
  void HandleDiagnostic(clang::DiagnosticsEngine::Level Level,
                        const clang::Diagnostic& Info) override {
    DiagnosticConsumer::HandleDiagnostic(Level, Info);
    if (Level >= clang::DiagnosticsEngine::Error)
      ++Errors;
  }
};

class Collector : public clang::index::IndexDataConsumer {
public:
  Collector(std::string Root, std::string Config)
      : Root(std::move(Root)), Config(std::move(Config)) {
  }

  void initialize(clang::ASTContext& Ctx) override {
    Context = &Ctx;
  }

  bool handleDeclOccurrence(const clang::Decl* D, clang::index::SymbolRoleSet Roles,
                            llvm::ArrayRef<clang::index::SymbolRelation> Relations,
                            clang::SourceLocation Loc, ASTNodeInfo) override {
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

    llvm::SmallString<128> Usr;
    if (clang::index::generateUSRForDecl(D, Usr) || Usr.empty())
      return true;

    const std::string Key = Config + "\n" + std::string(Usr);
    PendingSymbol& Slot = Symbols[Key];
    if (Slot.Record.Usr.empty()) {
      Slot.Record.Usr = std::string(Usr);
      Slot.Record.Config = Config;
      Slot.Record.Kind = kindName(Info.Kind);
      if (const auto* ND = llvm::dyn_cast<clang::NamedDecl>(D)) {
        Slot.Record.Name = std::string(ND->getName());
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
      unsigned EndLine = Line;
      clang::SourceLocation End = D->getSourceRange().getEnd();
      std::string EndPath;
      unsigned EndCol = 0;
      if (fileLocation(*Context, End, EndPath, EndLine, EndCol) && EndPath == Path &&
          EndLine >= Line) {
        // keep the declaration extent when both ends are in the same file
      } else {
        EndLine = Line;
      }
      std::string Rel = relativePath(Root, Path);
      if (Slot.Record.File.empty() || IsDef) {
        if (Slot.Record.File.empty()) {
          Slot.Record.File = Rel;
          Slot.Record.Line = Line;
          Slot.Record.EndLine = EndLine;
        }
      }
      if (IsDef) {
        Slot.Record.DefFile = Rel;
        Slot.Record.DefLine = Line;
        Slot.Record.DefEndLine = std::max(EndLine, Line);
        if (Slot.Record.Signature.empty())
          Slot.Record.Signature = signatureOf(D);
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
  clang::ASTContext* Context = nullptr;
  std::map<std::string, PendingSymbol> Symbols;
  std::vector<PendingRef> References;
  std::set<std::string> Files;
};

const SymbolRecord* enclosing(const std::vector<SymbolRecord>& Symbols, const std::string& File,
                              unsigned Line, const std::string& Config) {
  const SymbolRecord* Best = nullptr;
  unsigned BestSpan = ~0u;
  for (const SymbolRecord& Sym : Symbols) {
    if (Sym.Config != Config)
      continue;
    if (Sym.Kind != "function" && Sym.Kind != "method")
      continue;
    std::string SymFile = Sym.DefFile.empty() ? Sym.File : Sym.DefFile;
    unsigned Begin = Sym.DefFile.empty() ? Sym.Line : Sym.DefLine;
    unsigned End = Sym.DefFile.empty() ? Sym.EndLine : Sym.DefEndLine;
    if (SymFile != File || Begin == 0 || Line < Begin || Line > End)
      continue;
    unsigned Span = End - Begin;
    if (Span < BestSpan) {
      BestSpan = Span;
      Best = &Sym;
    }
  }
  return Best;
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
  Snap.TranslationUnits = static_cast<unsigned>(Sources.size());

  std::map<std::string, PendingSymbol> Merged;
  std::vector<PendingRef> AllRefs;
  std::set<std::string> AllFiles;

  for (const std::string& Source : Sources) {
    std::vector<clang::tooling::CompileCommand> Commands = Db->getCompileCommands(Source);
    if (Commands.empty()) {
      Snap.TranslationUnitsFailed++;
      Snap.Gaps.push_back({"missing_command", relativePath(Root, Source),
                           "no compile command for this translation unit"});
      continue;
    }
    const std::string Config = configKey(Commands.front());
    auto CollectorPtr = std::make_shared<Collector>(Root, Config);
    clang::tooling::ClangTool Tool(*Db, {Source});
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
      Snap.Gaps.push_back({"parse_failed", relativePath(Root, Source),
                           "translation unit did not parse cleanly; references may be incomplete"});
    }
    for (auto& Item : CollectorPtr->Symbols) {
      PendingSymbol& Existing = Merged[Item.first];
      if (Existing.Record.Usr.empty())
        Existing = Item.second;
      else {
        if (Existing.Record.DefFile.empty() && !Item.second.Record.DefFile.empty()) {
          Existing.Record.DefFile = Item.second.Record.DefFile;
          Existing.Record.DefLine = Item.second.Record.DefLine;
          Existing.Record.DefEndLine = Item.second.Record.DefEndLine;
          Existing.Record.Signature = Item.second.Record.Signature;
        }
        if (Existing.Record.File.empty()) {
          Existing.Record.File = Item.second.Record.File;
          Existing.Record.Line = Item.second.Record.Line;
          Existing.Record.EndLine = Item.second.Record.EndLine;
        }
      }
    }
    AllRefs.insert(AllRefs.end(), CollectorPtr->References.begin(), CollectorPtr->References.end());
    AllFiles.insert(CollectorPtr->Files.begin(), CollectorPtr->Files.end());
    AllFiles.insert(Source);
  }

  std::vector<SymbolRecord> Ordered;
  for (auto& Item : Merged) {
    if (Item.second.Record.File.empty() && Item.second.Record.DefFile.empty())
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
  for (size_t I = 0; I < Ordered.size(); ++I) {
    Ordered[I].Id = "S" + std::to_string(I + 1);
    IdByKey[Ordered[I].Config + "\n" + Ordered[I].Usr] = Ordered[I].Id;
  }
  Snap.Symbols = std::move(Ordered);

  std::set<std::string> SeenRef;
  for (const PendingRef& Ref : AllRefs) {
    auto To = IdByKey.find(Ref.Config + "\n" + Ref.ToUsr);
    if (To == IdByKey.end())
      continue;
    std::string FromId;
    if (!Ref.FromUsr.empty()) {
      auto From = IdByKey.find(Ref.Config + "\n" + Ref.FromUsr);
      if (From != IdByKey.end())
        FromId = From->second;
    }
    if (FromId.empty()) {
      if (const SymbolRecord* Owner = enclosing(Snap.Symbols, Ref.File, Ref.Line, Ref.Config))
        FromId = Owner->Id;
    }
    std::string Dedup = FromId + "|" + To->second + "|" + Ref.Kind + "|" + Ref.File + "|" +
                        std::to_string(Ref.Line) + "|" + std::to_string(Ref.Column);
    if (!SeenRef.insert(Dedup).second)
      continue;
    ReferenceRecord Out;
    Out.FromId = FromId;
    Out.ToId = To->second;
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

  std::string Identity = Snap.Root + "\n" + Snap.CompileDb + "\n";
  for (const FileRecord& File : Snap.Files)
    Identity += File.Path + ":" + File.Sha256 + "\n";
  Snap.SnapshotId = hashText(Identity).substr(0, 16);
  return true;
}

} // namespace review
} // namespace codelint
