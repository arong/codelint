#include "Query.h"

#include "PathPolicy.h"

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

llvm::json::Object symbolJson(IndexStore& Store, const SymbolRecord& Sym) {
  llvm::json::Object Obj{{"id", Sym.Id},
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
  int64_t Row = 0;
  llvm::json::Array Targets;
  if (Store.symbolRowId(Sym.Id, Sym.Config, Row)) {
    std::vector<std::string> Names;
    if (Store.symbolTargets(Row, Names)) {
      for (const std::string& Name : Names)
        Targets.push_back(Name);
    }
  }
  Obj["targets"] = std::move(Targets);
  return Obj;
}

bool symbolHasTarget(IndexStore& Store, const SymbolRecord& Sym, const std::string& Target) {
  if (Target.empty())
    return true;
  int64_t Row = 0;
  if (!Store.symbolRowId(Sym.Id, Sym.Config, Row))
    return false;
  std::vector<std::string> Names;
  if (!Store.symbolTargets(Row, Names))
    return false;
  return std::find(Names.begin(), Names.end(), Target) != Names.end();
}

bool refInTarget(const ReferenceRecord& Ref, const std::string& Target) {
  if (Target.empty())
    return true;
  return Ref.Target == Target;
}

std::string locationKey(const ReferenceRecord& Ref) {
  return Ref.FromId + "\n" + Ref.ToId + "\n" + Ref.Kind + "\n" + Ref.File + "\n" +
         std::to_string(Ref.Line) + "\n" + std::to_string(Ref.Column);
}

void addTarget(ReferenceRecord& Ref, const std::string& Target) {
  if (Target.empty())
    return;
  if (std::find(Ref.Targets.begin(), Ref.Targets.end(), Target) == Ref.Targets.end())
    Ref.Targets.push_back(Target);
  if (Ref.Targets.size() == 1)
    Ref.Target = Ref.Targets.front();
  else
    Ref.Target.clear();
}

void collapseByLocation(std::vector<ReferenceRecord>& Refs) {
  std::vector<ReferenceRecord> Kept;
  std::map<std::string, size_t> Index;
  for (const ReferenceRecord& Ref : Refs) {
    const std::string Key = locationKey(Ref);
    auto It = Index.find(Key);
    if (It == Index.end()) {
      ReferenceRecord Copy = Ref;
      Copy.Targets.clear();
      addTarget(Copy, Ref.Target);
      Index[Key] = Kept.size();
      Kept.push_back(std::move(Copy));
      continue;
    }
    addTarget(Kept[It->second], Ref.Target);
  }
  for (ReferenceRecord& Ref : Kept)
    std::sort(Ref.Targets.begin(), Ref.Targets.end());
  Refs.swap(Kept);
}

bool sameDefinitions(const std::vector<SymbolRecord>& Matches) {
  if (Matches.empty())
    return false;
  const SymbolRecord& First = Matches.front();
  for (const SymbolRecord& Sym : Matches) {
    if (Sym.DefFile != First.DefFile || Sym.DefLine != First.DefLine ||
        Sym.Signature != First.Signature)
      return false;
  }
  return true;
}

void unionTargets(IndexStore& Store, const std::vector<SymbolRecord>& Matches,
                  llvm::json::Object& Symbol) {
  std::set<std::string> Names;
  for (const SymbolRecord& Sym : Matches) {
    int64_t Row = 0;
    if (!Store.symbolRowId(Sym.Id, Sym.Config, Row))
      continue;
    std::vector<std::string> Targets;
    if (!Store.symbolTargets(Row, Targets))
      continue;
    Names.insert(Targets.begin(), Targets.end());
  }
  llvm::json::Array Targets;
  for (const std::string& Name : Names)
    Targets.push_back(Name);
  Symbol["targets"] = std::move(Targets);
}

const SymbolRecord* matchPeer(const std::vector<SymbolRecord>& Symbols, const std::string& Config) {
  if (Symbols.empty())
    return nullptr;
  if (!Config.empty()) {
    for (const SymbolRecord& Sym : Symbols) {
      if (Sym.Config == Config)
        return &Sym;
    }
  }
  return &Symbols.front();
}

llvm::json::Object usageJson(IndexStore& Store, QueryCache& Cache, const ReferenceRecord& Ref,
                             bool AsCaller) {
  std::vector<SymbolRecord> Peers;
  const std::string& PeerId = AsCaller ? Ref.FromId : Ref.ToId;
  if (!PeerId.empty())
    Store.findSymbolsByUrn(PeerId, Ref.Config, Peers);
  const SymbolRecord* Peer = matchPeer(Peers, Ref.Config);
  llvm::json::Object Obj;
  Obj["kind"] = Ref.Kind;
  if (Ref.Targets.size() > 1) {
    llvm::json::Array Targets;
    for (const std::string& Name : Ref.Targets)
      Targets.push_back(Name);
    Obj["targets"] = std::move(Targets);
  } else if (!Ref.Target.empty()) {
    Obj["target"] = Ref.Target;
  } else if (Ref.Targets.size() == 1) {
    Obj["target"] = Ref.Targets.front();
  }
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
  Cache.watch(Ref.File);
  if (Cache.unchanged(Ref.File))
    Obj["snippet"] = snippet(Cache.lines(Ref.File), Ref.Line, 2);
  else {
    Obj["snippet"] = "";
    Obj["note"] = "source changed after scan; snippet omitted";
  }
  return Obj;
}

void addCoverage(llvm::json::Object& Out, IndexStore& Store, const Snapshot& Snap,
                 QueryCache& Cache) {
  Cache.refreshChangedFiles();
  bool Stale = Cache.stale();
  Out["snapshot_id"] = Snap.SnapshotId;
  Out["stale"] = Stale;
  llvm::json::Array ChangedJson;
  for (const std::string& Path : Cache.changedFiles())
    ChangedJson.push_back(Path);
  Out["changed_files"] = std::move(ChangedJson);
  std::vector<GapRecord> Gaps;
  Store.loadGaps(Gaps);
  llvm::json::Array GapsJson;
  for (const GapRecord& Gap : Gaps) {
    GapsJson.push_back(
        llvm::json::Object{{"kind", Gap.Kind}, {"file", Gap.File}, {"message", Gap.Message}});
  }
  Out["gaps"] = std::move(GapsJson);
  Out["complete"] = !Stale && Gaps.empty();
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
    if (shrink("callers") || shrink("callees") || shrink("usages") || shrink("targets") ||
        shrink("candidates"))
      continue;
    break;
  }
  Out["truncated_for_budget"] = serialize(Out).size() > MaxBytes;
}

bool collectIds(IndexStore& Store, const std::vector<SymbolRecord>& Symbols,
                std::vector<int64_t>& Ids) {
  Ids.clear();
  for (const SymbolRecord& Sym : Symbols) {
    int64_t Id = 0;
    if (Store.symbolRowId(Sym.Id, Sym.Config, Id))
      Ids.push_back(Id);
  }
  return !Ids.empty();
}

unsigned distinctUrns(const std::vector<SymbolRecord>& Symbols) {
  std::set<std::string> Ids;
  for (const SymbolRecord& Sym : Symbols)
    Ids.insert(Sym.Id);
  return static_cast<unsigned>(Ids.size());
}

void keepTarget(IndexStore& Store, std::vector<SymbolRecord>& Symbols, const std::string& Target) {
  if (Target.empty())
    return;
  std::vector<SymbolRecord> Kept;
  for (const SymbolRecord& Sym : Symbols) {
    if (symbolHasTarget(Store, Sym, Target))
      Kept.push_back(Sym);
  }
  Symbols.swap(Kept);
}

llvm::json::Object candidateList(IndexStore& Store, const Snapshot& Snap, QueryCache& Cache,
                                 const std::vector<SymbolRecord>& Matches,
                                 const QueryBudget& Budget, const std::string& RequestId) {
  std::vector<SymbolRecord> Unique;
  std::set<std::string> Seen;
  for (const SymbolRecord& Sym : Matches) {
    if (Seen.insert(Sym.Id).second)
      Unique.push_back(Sym);
  }
  Cache.refreshChangedFiles();
  for (const SymbolRecord& Sym : Unique) {
    Cache.watch(Sym.File);
    if (!Sym.DefFile.empty())
      Cache.watch(Sym.DefFile);
  }
  llvm::json::Object Out;
  if (!RequestId.empty())
    Out["request_id"] = RequestId;
  addCoverage(Out, Store, Snap, Cache);
  Out["ambiguous"] = true;
  Out["candidates_found"] = static_cast<int64_t>(Unique.size());
  llvm::json::Array Candidates;
  for (size_t I = 0; I < Unique.size() && I < Budget.Limit; ++I) {
    const SymbolRecord& Sym = Unique[I];
    Candidates.push_back(llvm::json::Object{{"id", Sym.Id},
                                            {"qualified_name", Sym.QualifiedName},
                                            {"signature", Sym.Signature},
                                            {"file", Sym.File},
                                            {"line", static_cast<int64_t>(Sym.Line)}});
  }
  Out["candidates_shown"] = static_cast<int64_t>(Candidates.size());
  Out["truncated"] = Unique.size() > Candidates.size();
  Out["candidates"] = std::move(Candidates);
  trimToBudget(Out, Budget.MaxBytes);
  if (auto* Arr = Out.getArray("candidates"))
    Out["candidates_shown"] = static_cast<int64_t>(Arr->size());
  int64_t Shown = 0;
  if (auto Value = Out.getInteger("candidates_shown"))
    Shown = *Value;
  Out["truncated"] = Shown < static_cast<int64_t>(Unique.size());
  return Out;
}

} // namespace

QueryCache::QueryCache(IndexStore& Store, const Snapshot& Snap) : Store(&Store), Snap(&Snap) {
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

void QueryCache::watch(const std::string& RelPath) {
  if (!Store || !Snap || RelPath.empty() || Hashes.count(RelPath))
    return;
  // Hash fallback uses exclude only: include limits TUs, not their headers.
  PathPolicy Policy = PathPolicy::create(Snap->Root, {}, Snap->PathIncludes, Snap->PathExcludes);
  if (!Policy.acceptsHash(RelPath) && !Policy.acceptsWatch(RelPath))
    return;
  FileRecord File;
  if (!Store->findFile(RelPath, File)) {
    File.Path = RelPath;
    File.Sha256.clear();
    File.Indexed = false;
  }
  noteHash(File, sha256File(absolutePath(Snap->Root, RelPath)));
}

void QueryCache::refreshChangedFiles() {
  if (!Store || !Snap)
    return;
  std::vector<std::string> Pending = Changed;
  PathPolicy Policy = PathPolicy::create(Snap->Root, {}, Snap->PathIncludes, Snap->PathExcludes);
  for (const std::string& Path : Pending) {
    FileRecord File;
    if (!Store->findFile(Path, File))
      continue;
    if (!Policy.acceptsHash(Path) && !Policy.acceptsWatch(Path))
      continue;
    noteHash(File, sha256File(absolutePath(Snap->Root, Path)));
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

llvm::json::Object queryContext(IndexStore& Store, const Snapshot& Snap, QueryCache& Cache,
                                const QueryRequest& Request, const QueryBudget& Budget,
                                std::string& Error) {
  Cache.refreshChangedFiles();
  std::vector<SymbolRecord> Targets;
  if (!Request.SymbolId.empty()) {
    Store.resolveSymbols(Request.SymbolId, Request.Config, Targets);
    if (Targets.empty()) {
      Error = "unknown symbol id " + Request.SymbolId;
      return {};
    }
  } else {
    if (Request.File.empty()) {
      Error = "lookup needs --file or --symbol";
      return {};
    }
    std::string Rel = relativePath(Snap.Root, absolutePath(Snap.Root, Request.File));
    FileRecord File;
    if (!Store.findFile(Rel, File)) {
      Error = "file is not in the snapshot: " + Rel;
      return {};
    }
    if (!File.Indexed) {
      Error = "file was not indexed: " + Rel;
      return {};
    }
    unsigned End = Request.EndLine == 0 ? Request.StartLine : Request.EndLine;
    if (Request.StartLine != 0 && End < Request.StartLine) {
      Error = "line range end is before start";
      return {};
    }
    Cache.watch(Rel);
    Store.findSymbolsInRange(Rel, Request.StartLine, End, Targets);
  }

  if (!Request.Target.empty()) {
    keepTarget(Store, Targets, Request.Target);
    if (Targets.empty()) {
      Error = "no symbol in target " + Request.Target;
      return {};
    }
  }

  if (!Request.SymbolId.empty() && distinctUrns(Targets) > 1)
    return candidateList(Store, Snap, Cache, Targets, Budget, Request.RequestId);

  for (const SymbolRecord& Sym : Targets) {
    Cache.watch(Sym.File);
    if (!Sym.DefFile.empty())
      Cache.watch(Sym.DefFile);
  }

  std::vector<int64_t> TargetIds;
  collectIds(Store, Targets, TargetIds);
  llvm::json::Array TargetJson;
  for (const SymbolRecord& Sym : Targets) {
    llvm::json::Object Item = symbolJson(Store, Sym);
    if (Request.IncludeSource) {
      std::string File = Sym.DefFile.empty() ? Sym.File : Sym.DefFile;
      unsigned Begin = Sym.DefFile.empty() ? Sym.Line : Sym.DefLine;
      unsigned End = Sym.DefFile.empty() ? Sym.EndLine : Sym.DefEndLine;
      Cache.watch(File);
      if (Cache.unchanged(File))
        Item["source"] = rangeText(Cache.lines(File), Begin, End);
      else
        Item["source"] = "";
    }
    TargetJson.push_back(std::move(Item));
  }

  std::vector<ReferenceRecord> Callers;
  std::vector<ReferenceRecord> Callees;
  std::vector<ReferenceRecord> ToRefs;
  std::vector<ReferenceRecord> FromRefs;
  Store.refsTo(TargetIds, {"call", "dynamic_call"}, ToRefs);
  Store.refsFrom(TargetIds, {"call", "dynamic_call"}, FromRefs);
  for (const ReferenceRecord& Ref : ToRefs) {
    if (!refInTarget(Ref, Request.Target))
      continue;
    Callers.push_back(Ref);
  }
  for (const ReferenceRecord& Ref : FromRefs) {
    if (!refInTarget(Ref, Request.Target))
      continue;
    Callees.push_back(Ref);
  }
  collapseByLocation(Callers);
  collapseByLocation(Callees);

  for (const ReferenceRecord& Ref : Callers)
    Cache.watch(Ref.File);
  for (const ReferenceRecord& Ref : Callees)
    Cache.watch(Ref.File);

  llvm::json::Object Out;
  if (!Request.RequestId.empty())
    Out["request_id"] = Request.RequestId;
  addCoverage(Out, Store, Snap, Cache);
  Out["targets"] = std::move(TargetJson);
  Out["callers_found"] = static_cast<int64_t>(Callers.size());
  Out["callees_found"] = static_cast<int64_t>(Callees.size());

  llvm::json::Array CallerJson;
  for (size_t I = 0; I < Callers.size() && I < Budget.Limit; ++I)
    CallerJson.push_back(usageJson(Store, Cache, Callers[I], true));
  llvm::json::Array CalleeJson;
  for (size_t I = 0; I < Callees.size() && I < Budget.Limit; ++I)
    CalleeJson.push_back(usageJson(Store, Cache, Callees[I], false));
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

llvm::json::Object symbolView(IndexStore& Store, const Snapshot& Snap, QueryCache& Cache,
                              const std::string& SymbolId, llvm::StringRef Relation,
                              const QueryBudget& Budget, const std::string& Config,
                              const std::string& Target, std::string& Error) {
  std::vector<SymbolRecord> Matches;
  Store.resolveSymbols(SymbolId, Config, Matches);
  keepTarget(Store, Matches, Target);
  if (Matches.empty()) {
    Error = Target.empty() ? "unknown symbol id " + SymbolId
                           : "unknown symbol id " + SymbolId + " in target " + Target;
    return {};
  }
  if (distinctUrns(Matches) > 1)
    return candidateList(Store, Snap, Cache, Matches, Budget, {});
  if (Matches.size() > 1 && Config.empty() && !sameDefinitions(Matches)) {
    Error = "symbol id is ambiguous across compile configurations; pass --config";
    return {};
  }
  const SymbolRecord& Sym = Matches.front();
  Cache.refreshChangedFiles();
  Cache.watch(Sym.File);
  if (!Sym.DefFile.empty())
    Cache.watch(Sym.DefFile);
  llvm::json::Object Out;
  if (Relation == "inspect")
    addCoverage(Out, Store, Snap, Cache);
  Out["symbol"] = symbolJson(Store, Sym);
  if (Matches.size() > 1) {
    if (llvm::json::Object* Symbol = Out.getObject("symbol"))
      unionTargets(Store, Matches, *Symbol);
  }
  std::string File = Sym.DefFile.empty() ? Sym.File : Sym.DefFile;
  unsigned Begin = Sym.DefFile.empty() ? Sym.Line : Sym.DefLine;
  unsigned End = Sym.DefFile.empty() ? Sym.EndLine : Sym.DefEndLine;
  Cache.watch(File);
  if (Cache.unchanged(File))
    Out["source"] = rangeText(Cache.lines(File), Begin, End);
  else
    Out["source"] = "";

  if (Relation == "inspect")
    return Out;

  std::vector<int64_t> Ids;
  collectIds(Store, Matches, Ids);
  std::vector<ReferenceRecord> Hits;
  std::vector<ReferenceRecord> Found;
  if (Relation == "callers")
    Store.refsTo(Ids, {"call", "dynamic_call"}, Found);
  else if (Relation == "callees")
    Store.refsFrom(Ids, {"call", "dynamic_call"}, Found);
  else if (Relation == "usages")
    Store.refsTo(Ids, {}, Found);
  for (const ReferenceRecord& Ref : Found) {
    if (refInTarget(Ref, Target))
      Hits.push_back(Ref);
  }
  collapseByLocation(Hits);
  for (const ReferenceRecord& Ref : Hits)
    Cache.watch(Ref.File);
  addCoverage(Out, Store, Snap, Cache);
  Out["found"] = static_cast<int64_t>(Hits.size());
  llvm::json::Array Items;
  bool AsCaller = Relation != "callees";
  for (size_t I = 0; I < Hits.size() && I < Budget.Limit; ++I)
    Items.push_back(usageJson(Store, Cache, Hits[I], AsCaller));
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

llvm::json::Object diffContext(IndexStore& Store, const Snapshot& Snap, QueryCache& Cache,
                               const std::string& Base, const QueryBudget& Budget,
                               std::string& Error) {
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
  addCoverage(Out, Store, Snap, Cache);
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
    llvm::json::Object Context = queryContext(Store, Snap, Cache, Req, Budget, QueryError);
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
