#include "Query.h"

#include <cstdio>

#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <map>
#include <set>
#include <sstream>

namespace codelint {
namespace review {
namespace {

std::vector<std::string> readLinesFromDisk(const Snapshot& Snap, const std::string& RelPath) {
  std::vector<std::string> Lines;
  auto Buffer = llvm::MemoryBuffer::getFile(absolutePath(Snap.Root, RelPath));
  if (!Buffer)
    return Lines;
  std::string Current;
  for (char C : (*Buffer)->getBuffer()) {
    if (C == '\n') {
      if (!Current.empty() && Current.back() == '\r')
        Current.pop_back();
      Lines.push_back(Current);
      Current.clear();
    } else {
      Current.push_back(C);
    }
  }
  if (!Current.empty())
    Lines.push_back(Current);
  return Lines;
}

std::string snippet(const std::vector<std::string>& Lines, unsigned Line, unsigned Radius) {
  if (Line == 0 || Lines.empty())
    return {};
  unsigned Begin = Line > Radius ? Line - Radius : 1;
  unsigned End = std::min<unsigned>(static_cast<unsigned>(Lines.size()), Line + Radius);
  std::string Out;
  for (unsigned I = Begin; I <= End; ++I) {
    if (!Out.empty())
      Out.push_back('\n');
    Out += std::to_string(I);
    Out += " | ";
    Out += Lines[I - 1];
  }
  return Out;
}

std::string rangeText(const std::vector<std::string>& Lines, unsigned Begin, unsigned End) {
  if (Begin == 0 || Lines.empty())
    return {};
  End = std::min<unsigned>(End == 0 ? Begin : End, static_cast<unsigned>(Lines.size()));
  Begin = std::min(Begin, End);
  // Keep function bodies readable but bounded.
  if (End > Begin + 40)
    End = Begin + 40;
  std::string Out;
  for (unsigned I = Begin; I <= End; ++I) {
    if (!Out.empty())
      Out.push_back('\n');
    Out += Lines[I - 1];
  }
  return Out;
}

bool overlaps(const SymbolRecord& Sym, const std::string& File, unsigned Start, unsigned End) {
  auto hit = [&](const std::string& SymFile, unsigned A, unsigned B) {
    if (SymFile != File || A == 0)
      return false;
    if (B < A)
      B = A;
    if (Start == 0)
      return true;
    return !(B < Start || A > End);
  };
  return hit(Sym.File, Sym.Line, Sym.EndLine) || hit(Sym.DefFile, Sym.DefLine, Sym.DefEndLine);
}

llvm::json::Object symbolJson(const SymbolRecord& Sym) {
  return llvm::json::Object{{"id", Sym.Id},
                            {"name", Sym.Name},
                            {"qualified_name", Sym.QualifiedName},
                            {"kind", Sym.Kind},
                            {"signature", Sym.Signature},
                            {"config", Sym.Config},
                            {"file", Sym.File},
                            {"line", static_cast<int64_t>(Sym.Line)},
                            {"end_line", static_cast<int64_t>(Sym.EndLine)},
                            {"definition_file", Sym.DefFile},
                            {"definition_line", static_cast<int64_t>(Sym.DefLine)},
                            {"definition_end_line", static_cast<int64_t>(Sym.DefEndLine)}};
}

llvm::json::Object usageJson(const Snapshot& Snap, QueryCache& Cache, const ReferenceRecord& Ref,
                             bool AsCaller) {
  const SymbolRecord* Peer = findSymbol(Snap, AsCaller ? Ref.FromId : Ref.ToId);
  llvm::json::Object Obj;
  Obj["kind"] = Ref.Kind;
  Obj["file"] = Ref.File;
  Obj["line"] = static_cast<int64_t>(Ref.Line);
  Obj["column"] = static_cast<int64_t>(Ref.Column);
  if (Peer) {
    Obj["symbol_id"] = Peer->Id;
    Obj["qualified_name"] = Peer->QualifiedName;
    Obj["signature"] = Peer->Signature;
  } else if (AsCaller) {
    Obj["symbol_id"] = "";
    Obj["qualified_name"] = "";
    Obj["note"] = "caller could not be resolved to an indexed function";
  }
  if (Cache.unchanged(Ref.File))
    Obj["snippet"] = snippet(Cache.lines(Ref.File), Ref.Line, 2);
  else {
    Obj["snippet"] = "";
    Obj["note"] = "source changed after scan; snippet omitted";
  }
  return Obj;
}

void addCoverage(llvm::json::Object& Out, const Snapshot& Snap, QueryCache& Cache) {
  Cache.refreshChangedFiles();
  bool Stale = Cache.stale();
  Out["snapshot_id"] = Snap.SnapshotId;
  Out["stale"] = Stale;
  llvm::json::Array ChangedJson;
  for (const std::string& Path : Cache.changedFiles())
    ChangedJson.push_back(Path);
  Out["changed_files"] = std::move(ChangedJson);
  llvm::json::Array Gaps;
  for (const GapRecord& Gap : Snap.Gaps) {
    Gaps.push_back(
        llvm::json::Object{{"kind", Gap.Kind}, {"file", Gap.File}, {"message", Gap.Message}});
  }
  Out["gaps"] = std::move(Gaps);
  Out["complete"] = !Stale && Snap.Gaps.empty();
  if (Stale)
    Out["warning"] = "snapshot does not match the files on disk; rescan before trusting references";
}

std::string serialize(const llvm::json::Object& Obj) {
  std::string Text;
  llvm::raw_string_ostream OS(Text);
  OS << llvm::json::Value(llvm::json::Object(Obj));
  return Text;
}

void trimToBudget(llvm::json::Object& Out, unsigned MaxBytes) {
  if (MaxBytes == 0)
    return;
  auto shrink = [&](llvm::StringRef Key) {
    llvm::json::Array* Items = Out.getArray(Key);
    if (!Items || Items->empty())
      return false;
    Items->pop_back();
    return true;
  };
  while (serialize(Out).size() > MaxBytes) {
    if (shrink("callers") || shrink("callees") || shrink("usages") || shrink("targets"))
      continue;
    break;
  }
  Out["truncated_for_budget"] = serialize(Out).size() > MaxBytes;
}

} // namespace

QueryCache::QueryCache(const Snapshot& Snap) : Snap(&Snap) {
  for (const FileRecord& File : Snap.Files)
    noteHash(File, sha256File(absolutePath(Snap.Root, File.Path)));
}

void QueryCache::noteHash(const FileRecord& File, const std::string& Current) {
  Hashes[File.Path] = Current;
  const bool Match = !Current.empty() && Current == File.Sha256;
  if (Match) {
    if (ChangedSet.erase(File.Path)) {
      Changed.erase(std::remove(Changed.begin(), Changed.end(), File.Path), Changed.end());
      LineCache.erase(File.Path);
    }
    return;
  }
  if (ChangedSet.insert(File.Path).second)
    Changed.push_back(File.Path);
  LineCache.erase(File.Path);
}

void QueryCache::refreshChangedFiles() {
  if (!Snap)
    return;
  std::vector<std::string> Pending = Changed;
  for (const std::string& Path : Pending) {
    const FileRecord* File = findFile(*Snap, Path);
    if (!File)
      continue;
    noteHash(*File, sha256File(absolutePath(Snap->Root, Path)));
  }
}

bool QueryCache::stale() const {
  return !Changed.empty();
}

const std::vector<std::string>& QueryCache::changedFiles() const {
  return Changed;
}

bool QueryCache::unchanged(const std::string& RelPath) const {
  return ChangedSet.count(RelPath) == 0;
}

const std::vector<std::string>& QueryCache::lines(const std::string& RelPath) {
  if (!Snap || !unchanged(RelPath))
    return EmptyLines;
  auto It = LineCache.find(RelPath);
  if (It != LineCache.end())
    return It->second;
  LineCache[RelPath] = readLinesFromDisk(*Snap, RelPath);
  return LineCache[RelPath];
}

llvm::json::Object queryContext(const Snapshot& Snap, QueryCache& Cache,
                                const QueryRequest& Request, const QueryBudget& Budget,
                                std::string& Error) {
  Cache.refreshChangedFiles();
  std::vector<const SymbolRecord*> Targets;
  if (!Request.SymbolId.empty()) {
    const SymbolRecord* Sym = findSymbol(Snap, Request.SymbolId);
    if (!Sym) {
      Error = "unknown symbol id " + Request.SymbolId;
      return {};
    }
    Targets.push_back(Sym);
  } else {
    if (Request.File.empty()) {
      Error = "query needs --file or --symbol";
      return {};
    }
    std::string Rel = relativePath(Snap.Root, absolutePath(Snap.Root, Request.File));
    const FileRecord* File = findFile(Snap, Rel);
    if (!File) {
      Error = "file is not in the snapshot: " + Rel;
      return {};
    }
    if (!File->Indexed) {
      Error = "file was not indexed: " + Rel;
      return {};
    }
    unsigned End = Request.EndLine == 0 ? Request.StartLine : Request.EndLine;
    if (Request.StartLine != 0 && End < Request.StartLine) {
      Error = "line range end is before start";
      return {};
    }
    for (const SymbolRecord& Sym : Snap.Symbols) {
      if (overlaps(Sym, Rel, Request.StartLine, End))
        Targets.push_back(&Sym);
    }
  }

  std::set<std::string> TargetIds;
  llvm::json::Array TargetJson;
  for (const SymbolRecord* Sym : Targets) {
    TargetIds.insert(Sym->Id);
    llvm::json::Object Item = symbolJson(*Sym);
    if (Request.IncludeSource) {
      std::string File = Sym->DefFile.empty() ? Sym->File : Sym->DefFile;
      unsigned Begin = Sym->DefFile.empty() ? Sym->Line : Sym->DefLine;
      unsigned End = Sym->DefFile.empty() ? Sym->EndLine : Sym->DefEndLine;
      if (Cache.unchanged(File))
        Item["source"] = rangeText(Cache.lines(File), Begin, End);
      else
        Item["source"] = "";
    }
    TargetJson.push_back(std::move(Item));
  }

  std::vector<ReferenceRecord> Callers;
  std::vector<ReferenceRecord> Callees;
  std::set<std::string> SeenCaller;
  std::set<std::string> SeenCallee;
  for (const ReferenceRecord& Ref : Snap.References) {
    if (TargetIds.count(Ref.ToId) && (Ref.Kind == "call" || Ref.Kind == "dynamic_call")) {
      std::string Key = Ref.FromId + "@" + Ref.File + ":" + std::to_string(Ref.Line);
      if (SeenCaller.insert(Key).second)
        Callers.push_back(Ref);
    }
    if (TargetIds.count(Ref.FromId) && (Ref.Kind == "call" || Ref.Kind == "dynamic_call")) {
      std::string Key = Ref.ToId + "@" + Ref.File + ":" + std::to_string(Ref.Line);
      if (SeenCallee.insert(Key).second)
        Callees.push_back(Ref);
    }
  }

  llvm::json::Object Out;
  if (!Request.RequestId.empty())
    Out["request_id"] = Request.RequestId;
  addCoverage(Out, Snap, Cache);
  Out["targets"] = std::move(TargetJson);
  Out["callers_found"] = static_cast<int64_t>(Callers.size());
  Out["callees_found"] = static_cast<int64_t>(Callees.size());

  llvm::json::Array CallerJson;
  for (size_t I = 0; I < Callers.size() && I < Budget.Limit; ++I)
    CallerJson.push_back(usageJson(Snap, Cache, Callers[I], true));
  llvm::json::Array CalleeJson;
  for (size_t I = 0; I < Callees.size() && I < Budget.Limit; ++I)
    CalleeJson.push_back(usageJson(Snap, Cache, Callees[I], false));
  Out["callers_shown"] = static_cast<int64_t>(CallerJson.size());
  Out["callees_shown"] = static_cast<int64_t>(CalleeJson.size());
  Out["callers"] = std::move(CallerJson);
  Out["callees"] = std::move(CalleeJson);
  Out["truncated"] = Callers.size() > Budget.Limit || Callees.size() > Budget.Limit;
  trimToBudget(Out, Budget.MaxBytes);
  if (auto* CallersArr = Out.getArray("callers"))
    Out["callers_shown"] = static_cast<int64_t>(CallersArr->size());
  if (auto* CalleesArr = Out.getArray("callees"))
    Out["callees_shown"] = static_cast<int64_t>(CalleesArr->size());
  int64_t CallersShown = 0;
  int64_t CalleesShown = 0;
  if (auto Value = Out.getInteger("callers_shown"))
    CallersShown = *Value;
  if (auto Value = Out.getInteger("callees_shown"))
    CalleesShown = *Value;
  Out["truncated"] = CallersShown < static_cast<int64_t>(Callers.size()) ||
                     CalleesShown < static_cast<int64_t>(Callees.size());
  return Out;
}

llvm::json::Object symbolView(const Snapshot& Snap, QueryCache& Cache, const std::string& SymbolId,
                              llvm::StringRef Relation, const QueryBudget& Budget,
                              std::string& Error) {
  const SymbolRecord* Sym = findSymbol(Snap, SymbolId);
  if (!Sym) {
    Error = "unknown symbol id " + SymbolId;
    return {};
  }
  Cache.refreshChangedFiles();
  llvm::json::Object Out;
  addCoverage(Out, Snap, Cache);
  Out["symbol"] = symbolJson(*Sym);
  std::string File = Sym->DefFile.empty() ? Sym->File : Sym->DefFile;
  unsigned Begin = Sym->DefFile.empty() ? Sym->Line : Sym->DefLine;
  unsigned End = Sym->DefFile.empty() ? Sym->EndLine : Sym->DefEndLine;
  if (Cache.unchanged(File))
    Out["source"] = rangeText(Cache.lines(File), Begin, End);
  else
    Out["source"] = "";

  if (Relation == "inspect")
    return Out;

  std::vector<ReferenceRecord> Hits;
  for (const ReferenceRecord& Ref : Snap.References) {
    if (Relation == "callers" && Ref.ToId == SymbolId &&
        (Ref.Kind == "call" || Ref.Kind == "dynamic_call"))
      Hits.push_back(Ref);
    else if (Relation == "callees" && Ref.FromId == SymbolId &&
             (Ref.Kind == "call" || Ref.Kind == "dynamic_call"))
      Hits.push_back(Ref);
    else if (Relation == "usages" && Ref.ToId == SymbolId)
      Hits.push_back(Ref);
  }
  Out["found"] = static_cast<int64_t>(Hits.size());
  llvm::json::Array Items;
  bool AsCaller = Relation != "callees";
  for (size_t I = 0; I < Hits.size() && I < Budget.Limit; ++I)
    Items.push_back(usageJson(Snap, Cache, Hits[I], AsCaller));
  Out["shown"] = static_cast<int64_t>(Items.size());
  Out["truncated"] = Hits.size() > Items.size();
  Out[Relation == "usages" ? "usages" : std::string(Relation)] = std::move(Items);
  trimToBudget(Out, Budget.MaxBytes);
  return Out;
}

namespace {

bool runGit(const std::string& Root, const std::vector<std::string>& Args, std::string& Output,
            std::string& Error) {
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
  if (!Pipe) {
    Error = "failed to run git";
    return false;
  }
  char Buf[4096];
  while (fgets(Buf, sizeof(Buf), Pipe))
    Output += Buf;
  int Rc = pclose(Pipe);
  if (Rc != 0) {
    Error = "git command failed";
    return false;
  }
  return true;
}

struct Hunk {
  std::string File;
  unsigned NewStart = 0;
  unsigned NewCount = 0;
  std::string Text;
  bool DeletedFile = false;
};

std::vector<Hunk> parseDiff(const std::string& Diff) {
  std::vector<Hunk> Hunks;
  std::istringstream In(Diff);
  std::string Line;
  std::string CurrentFile;
  bool Deleted = false;
  Hunk* Current = nullptr;
  while (std::getline(In, Line)) {
    if (Line.rfind("diff --git ", 0) == 0) {
      Current = nullptr;
      Deleted = false;
      continue;
    }
    if (Line.rfind("+++ ", 0) == 0) {
      std::string Path = Line.substr(4);
      if (Path == "/dev/null") {
        Deleted = true;
        CurrentFile.clear();
      } else {
        if (Path.rfind("b/", 0) == 0)
          Path = Path.substr(2);
        CurrentFile = Path;
        Deleted = false;
      }
      continue;
    }
    if (Line.rfind("--- ", 0) == 0)
      continue;
    if (Line.rfind("@@ ", 0) == 0) {
      Hunk H;
      H.File = CurrentFile;
      H.DeletedFile = Deleted || CurrentFile.empty();
      // @@ -a,b +c,d @@
      auto Plus = Line.find('+');
      if (Plus != std::string::npos) {
        unsigned Start = 0;
        unsigned Count = 1;
        std::sscanf(Line.c_str() + Plus, "+%u,%u", &Start, &Count);
        if (Line.find(',', Plus) == std::string::npos)
          std::sscanf(Line.c_str() + Plus, "+%u", &Start);
        H.NewStart = Start;
        H.NewCount = Count;
      }
      H.Text = Line + "\n";
      Hunks.push_back(std::move(H));
      Current = &Hunks.back();
      continue;
    }
    if (Current)
      Current->Text += Line + "\n";
  }
  return Hunks;
}

} // namespace

llvm::json::Object diffContext(const Snapshot& Snap, QueryCache& Cache, const std::string& Base,
                               const QueryBudget& Budget, std::string& Error) {
  Cache.refreshChangedFiles();
  std::string DiffArgsBase = Base;
  if (!DiffArgsBase.empty()) {
    std::string Merge;
    if (!runGit(Snap.Root, {"merge-base", DiffArgsBase, "HEAD"}, Merge, Error))
      return {};
    while (!Merge.empty() && (Merge.back() == '\n' || Merge.back() == '\r'))
      Merge.pop_back();
    DiffArgsBase = Merge;
  }

  std::string DiffText;
  std::vector<std::string> Args = {"diff", "--no-ext-diff", "-U3"};
  if (DiffArgsBase.empty())
    Args.push_back("HEAD");
  else
    Args.push_back(DiffArgsBase);
  if (!runGit(Snap.Root, Args, DiffText, Error))
    return {};

  llvm::json::Object Out;
  addCoverage(Out, Snap, Cache);
  Out["base"] = DiffArgsBase.empty() ? "HEAD" : DiffArgsBase;
  llvm::json::Array Changes;
  for (const Hunk& H : parseDiff(DiffText)) {
    llvm::json::Object Item;
    Item["file"] = H.File;
    Item["deleted"] = H.DeletedFile;
    Item["diff"] = H.Text;
    if (H.DeletedFile || H.File.empty()) {
      Item["parsed"] = false;
      Item["note"] = "deleted content is kept as the old-side diff and is not resolved in the "
                     "current snapshot";
      Changes.push_back(std::move(Item));
      continue;
    }
    QueryRequest Req;
    Req.File = H.File;
    Req.StartLine = H.NewStart;
    Req.EndLine = H.NewCount == 0 ? H.NewStart : H.NewStart + H.NewCount - 1;
    Req.IncludeSource = true;
    std::string QueryError;
    llvm::json::Object Context = queryContext(Snap, Cache, Req, Budget, QueryError);
    if (!QueryError.empty()) {
      Item["parsed"] = false;
      Item["note"] = QueryError;
    } else {
      Item["parsed"] = true;
      Item["context"] = std::move(Context);
    }
    Changes.push_back(std::move(Item));
  }
  Out["changes"] = std::move(Changes);
  return Out;
}

} // namespace review
} // namespace codelint
