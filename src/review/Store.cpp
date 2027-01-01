#include "Store.h"

#include "PathPolicy.h"

#include "llvm/Support/FileSystem.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include <sqlite3.h>

#include <algorithm>
#include <cstdint>
#include <exception>
#include <sstream>

namespace codelint {
namespace review {
namespace {

std::string columnText(sqlite3_stmt* Stmt, int Index) {
  const unsigned char* Text = sqlite3_column_text(Stmt, Index);
  if (!Text)
    return {};
  return reinterpret_cast<const char*>(Text);
}

unsigned columnUint(sqlite3_stmt* Stmt, int Index) {
  return static_cast<unsigned>(sqlite3_column_int64(Stmt, Index));
}

SymbolRecord symbolFrom(sqlite3_stmt* Stmt) {
  SymbolRecord Sym;
  Sym.Id = columnText(Stmt, 0);
  Sym.Usr = columnText(Stmt, 1);
  Sym.Config = columnText(Stmt, 2);
  Sym.Name = columnText(Stmt, 3);
  Sym.QualifiedName = columnText(Stmt, 4);
  Sym.Kind = columnText(Stmt, 5);
  Sym.Signature = columnText(Stmt, 6);
  Sym.File = columnText(Stmt, 7);
  Sym.Line = columnUint(Stmt, 8);
  Sym.EndLine = columnUint(Stmt, 9);
  Sym.DefFile = columnText(Stmt, 10);
  Sym.DefLine = columnUint(Stmt, 11);
  Sym.DefEndLine = columnUint(Stmt, 12);
  return Sym;
}

const char* kSymbolSelect =
    "SELECT urn, usr, config, name, qualified_name, kind, signature, file, line, end_line, "
    "definition_file, definition_line, definition_end_line FROM symbols";

std::string urnNss(const std::string& Urn) {
  const std::string Cxx = "urn:codelint:cxx:";
  const std::string C = "urn:codelint:c:";
  if (Urn.rfind(Cxx, 0) == 0)
    return Urn.substr(Cxx.size());
  if (Urn.rfind(C, 0) == 0)
    return Urn.substr(C.size());
  return Urn;
}

std::string urnLang(const std::string& Urn) {
  if (Urn.rfind("urn:codelint:cxx:", 0) == 0)
    return "cxx";
  if (Urn.rfind("urn:codelint:c:", 0) == 0)
    return "c";
  return {};
}

struct SymbolQuery {
  std::string Lang;
  std::string Text;
  bool Glob = false;
};

SymbolQuery parseSymbolQuery(std::string Pattern) {
  if (Pattern.rfind("urn:codelint:", 0) == 0)
    Pattern = Pattern.substr(std::string("urn:codelint:").size());
  SymbolQuery Query;
  if (Pattern.rfind("cxx:", 0) == 0) {
    Query.Lang = "cxx";
    Pattern = Pattern.substr(4);
  } else if (Pattern.rfind("c:", 0) == 0) {
    Query.Lang = "c";
    Pattern = Pattern.substr(2);
  }
  Query.Text = Pattern;
  Query.Glob = Pattern.find('*') != std::string::npos || Pattern.find('?') != std::string::npos;
  return Query;
}

bool globMatch(const std::string& Text, const std::string& Pattern) {
  size_t Ti = 0;
  size_t Pi = 0;
  size_t Star = std::string::npos;
  size_t Match = 0;
  while (Ti < Text.size()) {
    if (Pi < Pattern.size() && (Pattern[Pi] == '?' || Pattern[Pi] == Text[Ti])) {
      ++Ti;
      ++Pi;
    } else if (Pi < Pattern.size() && Pattern[Pi] == '*') {
      Star = Pi++;
      Match = Ti;
    } else if (Star != std::string::npos) {
      Pi = Star + 1;
      Ti = ++Match;
    } else {
      return false;
    }
  }
  while (Pi < Pattern.size() && Pattern[Pi] == '*')
    ++Pi;
  return Pi == Pattern.size();
}

std::string globEscape(const std::string& Text) {
  std::string Out;
  Out.reserve(Text.size());
  for (char C : Text) {
    if (C == '*' || C == '?' || C == '[') {
      Out.push_back('[');
      Out.push_back(C);
      Out.push_back(']');
    } else {
      Out.push_back(C);
    }
  }
  return Out;
}

bool endsWith(const std::string& Text, const std::string& Suffix) {
  return Text.size() >= Suffix.size() &&
         Text.compare(Text.size() - Suffix.size(), Suffix.size(), Suffix) == 0;
}

bool parseFileLocal(const std::string& Text, std::string& Path, std::string& Rest) {
  if (Text.rfind("macro:", 0) == 0)
    return false;
  size_t Colon = std::string::npos;
  for (size_t I = 0; I < Text.size(); ++I) {
    if (Text[I] != ':')
      continue;
    if (I + 1 < Text.size() && Text[I + 1] == ':') {
      ++I;
      continue;
    }
    if (I > 0 && Text[I - 1] == ':')
      continue;
    Colon = I;
    break;
  }
  if (Colon == std::string::npos || Colon == 0 || Colon + 1 >= Text.size())
    return false;
  Path = Text.substr(0, Colon);
  Rest = Text.substr(Colon + 1);
  return Path.find('/') != std::string::npos || Path.find('.') != std::string::npos;
}

bool signatureHit(const SymbolRecord& Sym, const std::string& Text) {
  const std::string Nss = urnNss(Sym.Id);
  if (Nss == Text || endsWith(Nss, ":" + Text) || endsWith(Nss, Text))
    return true;
  return !Sym.Signature.empty() && Sym.Signature.find(Text) != std::string::npos;
}

bool globHit(const SymbolRecord& Sym, const std::string& Pattern) {
  return globMatch(urnNss(Sym.Id), Pattern) || globMatch(Sym.QualifiedName, Pattern) ||
         globMatch(Sym.Name, Pattern);
}

void keepLang(std::vector<SymbolRecord>& Rows, const std::string& Lang) {
  if (Lang.empty())
    return;
  Rows.erase(std::remove_if(Rows.begin(), Rows.end(),
                            [&](const SymbolRecord& Sym) { return urnLang(Sym.Id) != Lang; }),
             Rows.end());
}

} // namespace

std::string encodeDefs(const std::map<std::string, DefSite>& Defs) {
  llvm::json::Object Obj;
  for (const auto& Item : Defs) {
    Obj[Item.first] = llvm::json::Array{static_cast<int64_t>(Item.second.Line),
                                        static_cast<int64_t>(Item.second.EndLine)};
  }
  std::string Text;
  llvm::raw_string_ostream OS(Text);
  OS << llvm::json::Value(std::move(Obj));
  return Text;
}

std::map<std::string, DefSite> decodeDefs(const std::string& Text) {
  std::map<std::string, DefSite> Defs;
  if (Text.empty())
    return Defs;
  llvm::Expected<llvm::json::Value> Parsed = llvm::json::parse(Text);
  if (!Parsed) {
    llvm::consumeError(Parsed.takeError());
    return Defs;
  }
  const llvm::json::Object* Obj = Parsed->getAsObject();
  if (!Obj)
    return Defs;
  for (const auto& Item : *Obj) {
    const llvm::json::Array* Arr = Item.second.getAsArray();
    if (!Arr || Arr->size() < 2)
      continue;
    DefSite Site;
    if (auto A = (*Arr)[0].getAsInteger())
      Site.Line = static_cast<unsigned>(*A);
    if (auto B = (*Arr)[1].getAsInteger())
      Site.EndLine = static_cast<unsigned>(*B);
    Defs[Item.first.str()] = Site;
  }
  return Defs;
}

IndexStore::~IndexStore() {
  close();
}

void IndexStore::close() {
  if (Db) {
    if (ReadOnly)
      sqlite3_exec(Db, "ROLLBACK;", nullptr, nullptr, nullptr);
    sqlite3_close(Db);
    Db = nullptr;
  }
}

bool IndexStore::exec(const char* Sql, std::string& Error) const {
  char* Msg = nullptr;
  if (sqlite3_exec(Db, Sql, nullptr, nullptr, &Msg) != SQLITE_OK) {
    Error = Msg ? Msg : "sqlite exec failed";
    sqlite3_free(Msg);
    return false;
  }
  return true;
}

bool IndexStore::bindText(sqlite3_stmt* Stmt, int Index, const std::string& Value) const {
  return sqlite3_bind_text(Stmt, Index, Value.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK;
}

bool IndexStore::openRead(const std::string& Path, std::string& Error) {
  close();
  this->Path = Path;
  ReadOnly = true;
  if (!llvm::sys::fs::exists(Path)) {
    Error = "cannot read snapshot " + Path;
    return false;
  }
  std::string Uri = "file:" + Path + "?mode=ro";
  if (sqlite3_open_v2(Uri.c_str(), &Db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) !=
      SQLITE_OK) {
    Error = "snapshot is not a SQLite review database; rescan the project";
    close();
    return false;
  }
  sqlite3_busy_timeout(Db, 5000);
  sqlite3_exec(Db, "PRAGMA query_only=ON;", nullptr, nullptr, nullptr);
  if (!exec("BEGIN;", Error)) {
    close();
    return false;
  }
  if (!hasSchema()) {
    Error = "snapshot is not a SQLite review database; rescan the project";
    close();
    return false;
  }
  Snapshot Snap;
  if (!readMeta(Snap, Error)) {
    close();
    return false;
  }
  return true;
}

bool IndexStore::openWrite(const std::string& Path, bool Create, std::string& Error) {
  close();
  this->Path = Path;
  ReadOnly = false;
  int Flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_URI;
  if (Create)
    Flags |= SQLITE_OPEN_CREATE;
  if (sqlite3_open_v2(Path.c_str(), &Db, Flags, nullptr) != SQLITE_OK) {
    Error = "cannot write snapshot " + Path;
    close();
    return false;
  }
  sqlite3_busy_timeout(Db, 5000);
  if (!exec("PRAGMA journal_mode=WAL;", Error) || !exec("PRAGMA synchronous=NORMAL;", Error) ||
      !exec("PRAGMA foreign_keys=ON;", Error))
    return false;
  return true;
}

bool IndexStore::hasSchema() const {
  if (!Db)
    return false;
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db, "SELECT value FROM meta WHERE key='schema_version'", -1, &Stmt,
                         nullptr) != SQLITE_OK)
    return false;
  bool Ok = sqlite3_step(Stmt) == SQLITE_ROW;
  sqlite3_finalize(Stmt);
  return Ok;
}

bool IndexStore::hasAutoIncrementUnits() const {
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(
          Db, "SELECT sql FROM sqlite_master WHERE type='table' AND name='compile_units'", -1,
          &Stmt, nullptr) != SQLITE_OK)
    return false;
  bool Ok = false;
  if (sqlite3_step(Stmt) == SQLITE_ROW) {
    std::string Sql = columnText(Stmt, 0);
    Ok = Sql.find("AUTOINCREMENT") != std::string::npos;
  }
  sqlite3_finalize(Stmt);
  return Ok;
}

bool IndexStore::prepareSchema(std::string& Error) {
  const char* Sql = R"SQL(
CREATE TABLE IF NOT EXISTS meta (
  key TEXT PRIMARY KEY,
  value TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS files (
  path TEXT PRIMARY KEY,
  sha256 TEXT NOT NULL,
  indexed INTEGER NOT NULL
);
CREATE TABLE IF NOT EXISTS compile_units (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  file TEXT NOT NULL,
  config TEXT NOT NULL,
  command_fingerprint TEXT NOT NULL,
  output TEXT NOT NULL,
  target TEXT NOT NULL,
  UNIQUE(file, config, command_fingerprint)
);
CREATE TABLE IF NOT EXISTS includes (
  tu_id INTEGER NOT NULL REFERENCES compile_units(id) ON DELETE CASCADE,
  included_file TEXT NOT NULL,
  PRIMARY KEY (tu_id, included_file)
);
CREATE TABLE IF NOT EXISTS symbols (
  id INTEGER PRIMARY KEY,
  urn TEXT NOT NULL,
  usr TEXT NOT NULL,
  config TEXT NOT NULL,
  name TEXT,
  qualified_name TEXT,
  kind TEXT,
  signature TEXT,
  file TEXT,
  line INTEGER,
  end_line INTEGER,
  definition_file TEXT,
  definition_line INTEGER,
  definition_end_line INTEGER,
  UNIQUE(urn, config)
);
CREATE TABLE IF NOT EXISTS symbol_tus (
  symbol_id INTEGER NOT NULL REFERENCES symbols(id) ON DELETE CASCADE,
  tu_id INTEGER NOT NULL REFERENCES compile_units(id) ON DELETE CASCADE,
  PRIMARY KEY (symbol_id, tu_id)
);
CREATE TABLE IF NOT EXISTS refs (
  id INTEGER PRIMARY KEY,
  from_id INTEGER,
  to_id INTEGER NOT NULL,
  from_urn TEXT,
  to_urn TEXT NOT NULL,
  kind TEXT NOT NULL,
  file TEXT,
  line INTEGER,
  column INTEGER,
  config TEXT,
  tu_id INTEGER REFERENCES compile_units(id) ON DELETE CASCADE
);
CREATE TABLE IF NOT EXISTS gaps (
  tu_id INTEGER REFERENCES compile_units(id) ON DELETE CASCADE,
  kind TEXT,
  file TEXT,
  message TEXT
);
CREATE TABLE IF NOT EXISTS tu_symbols (
  tu_id INTEGER NOT NULL REFERENCES compile_units(id) ON DELETE CASCADE,
  usr TEXT NOT NULL,
  config TEXT NOT NULL,
  urn TEXT,
  name TEXT,
  qualified_name TEXT,
  kind TEXT,
  signature TEXT,
  file TEXT,
  line INTEGER,
  end_line INTEGER,
  definition_file TEXT,
  definition_line INTEGER,
  definition_end_line INTEGER,
  defs TEXT
);
CREATE TABLE IF NOT EXISTS tu_refs (
  tu_id INTEGER NOT NULL REFERENCES compile_units(id) ON DELETE CASCADE,
  from_usr TEXT,
  to_usr TEXT NOT NULL,
  kind TEXT NOT NULL,
  file TEXT,
  tu_file TEXT,
  line INTEGER,
  column INTEGER,
  config TEXT
);
CREATE INDEX IF NOT EXISTS symbols_urn ON symbols(urn);
CREATE INDEX IF NOT EXISTS symbols_name ON symbols(name);
CREATE INDEX IF NOT EXISTS symbols_qualified_name ON symbols(qualified_name);
CREATE INDEX IF NOT EXISTS symbols_usr_config ON symbols(usr, config);
CREATE INDEX IF NOT EXISTS symbols_file_line ON symbols(file, line, end_line);
CREATE INDEX IF NOT EXISTS symbols_def_line ON symbols(definition_file, definition_line, definition_end_line);
CREATE INDEX IF NOT EXISTS refs_to_kind ON refs(to_id, kind);
CREATE INDEX IF NOT EXISTS refs_from_kind ON refs(from_id, kind);
CREATE INDEX IF NOT EXISTS includes_file ON includes(included_file);
CREATE INDEX IF NOT EXISTS refs_tu ON refs(tu_id);
CREATE INDEX IF NOT EXISTS symbol_tus_tu ON symbol_tus(tu_id);
CREATE INDEX IF NOT EXISTS tu_symbols_tu ON tu_symbols(tu_id);
CREATE INDEX IF NOT EXISTS tu_refs_tu ON tu_refs(tu_id);
CREATE INDEX IF NOT EXISTS compile_units_target ON compile_units(target);
)SQL";
  return exec(Sql, Error);
}

bool IndexStore::resetSchema(std::string& Error) {
  const char* Drop = R"SQL(
DROP TABLE IF EXISTS tu_refs;
DROP TABLE IF EXISTS tu_symbols;
DROP TABLE IF EXISTS gaps;
DROP TABLE IF EXISTS refs;
DROP TABLE IF EXISTS symbol_tus;
DROP TABLE IF EXISTS symbols;
DROP TABLE IF EXISTS includes;
DROP TABLE IF EXISTS compile_units;
DROP TABLE IF EXISTS files;
DROP TABLE IF EXISTS meta;
)SQL";
  return exec(Drop, Error) && prepareSchema(Error);
}

bool IndexStore::readMeta(Snapshot& Snap, std::string& Error) const {
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db, "SELECT key, value FROM meta", -1, &Stmt, nullptr) != SQLITE_OK) {
    Error = "cannot read snapshot metadata";
    return false;
  }
  Snap = Snapshot{};
  while (sqlite3_step(Stmt) == SQLITE_ROW) {
    std::string Key = columnText(Stmt, 0);
    std::string Value = columnText(Stmt, 1);
    if (Key == "format")
      Snap.Format = std::stoi(Value);
    else if (Key == "schema_version")
      Snap.SchemaVersion = std::stoi(Value);
    else if (Key == "snapshot_id")
      Snap.SnapshotId = Value;
    else if (Key == "root")
      Snap.Root = Value;
    else if (Key == "compile_db")
      Snap.CompileDb = Value;
    else if (Key == "repo")
      Snap.Repo = Value;
    else if (Key == "branch")
      Snap.Branch = Value;
    else if (Key == "tag")
      Snap.Tag = Value;
    else if (Key == "commit")
      Snap.Commit = Value;
    else if (Key == "translation_units")
      Snap.TranslationUnits = static_cast<unsigned>(std::stoul(Value));
    else if (Key == "translation_units_failed")
      Snap.TranslationUnitsFailed = static_cast<unsigned>(std::stoul(Value));
    else if (Key == "path_includes") {
      if (!decodePathList(Value, Snap.PathIncludes)) {
        sqlite3_finalize(Stmt);
        Error = "snapshot path_includes metadata is invalid";
        return false;
      }
      Snap.HasPathPolicy = true;
    } else if (Key == "path_excludes") {
      if (!decodePathList(Value, Snap.PathExcludes)) {
        sqlite3_finalize(Stmt);
        Error = "snapshot path_excludes metadata is invalid";
        return false;
      }
      Snap.HasPathPolicy = true;
    } else if (Key == "path_policy") {
      Snap.HasPathPolicy = true;
    }
  }
  sqlite3_finalize(Stmt);
  if (Snap.Format != kSnapshotFormat) {
    Error = "unsupported snapshot format; rescan the project";
    return false;
  }
  if (Snap.SchemaVersion != kSchemaVersion) {
    Error = "unsupported snapshot schema; rescan the project";
    return false;
  }
  if (Snap.SnapshotId.empty() || Snap.Root.empty()) {
    Error = "snapshot is missing snapshot_id or root";
    return false;
  }
  return true;
}

bool IndexStore::loadFiles(std::vector<FileRecord>& Files, std::string& Error) const {
  Files.clear();
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db, "SELECT path, sha256, indexed FROM files ORDER BY path", -1, &Stmt,
                         nullptr) != SQLITE_OK) {
    Error = "cannot read files";
    return false;
  }
  while (sqlite3_step(Stmt) == SQLITE_ROW) {
    FileRecord File;
    File.Path = columnText(Stmt, 0);
    File.Sha256 = columnText(Stmt, 1);
    File.Indexed = sqlite3_column_int(Stmt, 2) != 0;
    Files.push_back(std::move(File));
  }
  sqlite3_finalize(Stmt);
  return true;
}

bool IndexStore::loadCompileUnits(std::vector<CompileUnitRecord>& Units, std::string& Error) const {
  Units.clear();
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db,
                         "SELECT id, file, config, command_fingerprint, output, target "
                         "FROM compile_units",
                         -1, &Stmt, nullptr) != SQLITE_OK) {
    Error = "cannot read compile units";
    return false;
  }
  while (sqlite3_step(Stmt) == SQLITE_ROW) {
    CompileUnitRecord Unit;
    Unit.Id = sqlite3_column_int64(Stmt, 0);
    Unit.File = columnText(Stmt, 1);
    Unit.Config = columnText(Stmt, 2);
    Unit.CommandFingerprint = columnText(Stmt, 3);
    Unit.Output = columnText(Stmt, 4);
    Unit.Target = columnText(Stmt, 5);
    Units.push_back(std::move(Unit));
  }
  sqlite3_finalize(Stmt);
  return true;
}

bool IndexStore::loadIncludes(int64_t TuId, std::vector<std::string>& Files,
                              std::string& Error) const {
  Files.clear();
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db, "SELECT included_file FROM includes WHERE tu_id=?", -1, &Stmt,
                         nullptr) != SQLITE_OK) {
    Error = "cannot read includes";
    return false;
  }
  sqlite3_bind_int64(Stmt, 1, TuId);
  while (sqlite3_step(Stmt) == SQLITE_ROW)
    Files.push_back(columnText(Stmt, 0));
  sqlite3_finalize(Stmt);
  return true;
}

bool IndexStore::loadAllIncludes(std::vector<std::pair<int64_t, std::string>>& Rows,
                                 std::string& Error) const {
  Rows.clear();
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db, "SELECT tu_id, included_file FROM includes", -1, &Stmt, nullptr) !=
      SQLITE_OK) {
    Error = "cannot read includes";
    return false;
  }
  while (sqlite3_step(Stmt) == SQLITE_ROW)
    Rows.emplace_back(sqlite3_column_int64(Stmt, 0), columnText(Stmt, 1));
  sqlite3_finalize(Stmt);
  return true;
}

bool IndexStore::loadTuFacts(std::vector<TuFact>& Facts, std::string& Error) const {
  Facts.clear();
  std::vector<CompileUnitRecord> Units;
  if (!loadCompileUnits(Units, Error))
    return false;
  std::map<int64_t, size_t> Index;
  for (const CompileUnitRecord& Unit : Units) {
    TuFact Fact;
    Fact.Unit = Unit;
    Index[Unit.Id] = Facts.size();
    Facts.push_back(std::move(Fact));
  }

  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db, "SELECT tu_id, included_file FROM includes", -1, &Stmt, nullptr) !=
      SQLITE_OK) {
    Error = "cannot read includes";
    return false;
  }
  while (sqlite3_step(Stmt) == SQLITE_ROW) {
    auto It = Index.find(sqlite3_column_int64(Stmt, 0));
    if (It != Index.end())
      Facts[It->second].Includes.push_back(columnText(Stmt, 1));
  }
  sqlite3_finalize(Stmt);

  if (sqlite3_prepare_v2(Db,
                         "SELECT tu_id, usr, config, urn, name, qualified_name, kind, signature, "
                         "file, line, end_line, definition_file, definition_line, "
                         "definition_end_line, defs FROM tu_symbols",
                         -1, &Stmt, nullptr) != SQLITE_OK) {
    Error = "cannot read tu symbols";
    return false;
  }
  while (sqlite3_step(Stmt) == SQLITE_ROW) {
    auto It = Index.find(sqlite3_column_int64(Stmt, 0));
    if (It == Index.end())
      continue;
    TuSymbolFact Sym;
    Sym.Usr = columnText(Stmt, 1);
    Sym.Config = columnText(Stmt, 2);
    Sym.Urn = columnText(Stmt, 3);
    Sym.Name = columnText(Stmt, 4);
    Sym.QualifiedName = columnText(Stmt, 5);
    Sym.Kind = columnText(Stmt, 6);
    Sym.Signature = columnText(Stmt, 7);
    Sym.File = columnText(Stmt, 8);
    Sym.Line = columnUint(Stmt, 9);
    Sym.EndLine = columnUint(Stmt, 10);
    Sym.DefFile = columnText(Stmt, 11);
    Sym.DefLine = columnUint(Stmt, 12);
    Sym.DefEndLine = columnUint(Stmt, 13);
    Sym.Defs = decodeDefs(columnText(Stmt, 14));
    Facts[It->second].Symbols.push_back(std::move(Sym));
  }
  sqlite3_finalize(Stmt);

  if (sqlite3_prepare_v2(
          Db,
          "SELECT tu_id, from_usr, to_usr, kind, file, tu_file, line, column, config "
          "FROM tu_refs",
          -1, &Stmt, nullptr) != SQLITE_OK) {
    Error = "cannot read tu refs";
    return false;
  }
  while (sqlite3_step(Stmt) == SQLITE_ROW) {
    auto It = Index.find(sqlite3_column_int64(Stmt, 0));
    if (It == Index.end())
      continue;
    TuRefFact Ref;
    Ref.FromUsr = columnText(Stmt, 1);
    Ref.ToUsr = columnText(Stmt, 2);
    Ref.Kind = columnText(Stmt, 3);
    Ref.File = columnText(Stmt, 4);
    Ref.TuFile = columnText(Stmt, 5);
    Ref.Line = columnUint(Stmt, 6);
    Ref.Column = columnUint(Stmt, 7);
    Ref.Config = columnText(Stmt, 8);
    Facts[It->second].Refs.push_back(std::move(Ref));
  }
  sqlite3_finalize(Stmt);

  if (sqlite3_prepare_v2(Db, "SELECT tu_id, kind, file, message FROM gaps", -1, &Stmt, nullptr) !=
      SQLITE_OK) {
    Error = "cannot read gaps";
    return false;
  }
  while (sqlite3_step(Stmt) == SQLITE_ROW) {
    GapRecord Gap;
    Gap.TuId = sqlite3_column_int64(Stmt, 0);
    Gap.Kind = columnText(Stmt, 1);
    Gap.File = columnText(Stmt, 2);
    Gap.Message = columnText(Stmt, 3);
    auto It = Index.find(Gap.TuId);
    if (It != Index.end())
      Facts[It->second].Gaps.push_back(Gap);
  }
  sqlite3_finalize(Stmt);
  return true;
}

bool IndexStore::findFile(const std::string& Path, FileRecord& File) const {
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db, "SELECT path, sha256, indexed FROM files WHERE path=?", -1, &Stmt,
                         nullptr) != SQLITE_OK)
    return false;
  bindText(Stmt, 1, Path);
  bool Found = false;
  if (sqlite3_step(Stmt) == SQLITE_ROW) {
    File.Path = columnText(Stmt, 0);
    File.Sha256 = columnText(Stmt, 1);
    File.Indexed = sqlite3_column_int(Stmt, 2) != 0;
    Found = true;
  }
  sqlite3_finalize(Stmt);
  return Found;
}

bool IndexStore::findSymbolsByUrn(const std::string& Urn, const std::string& Config,
                                  std::vector<SymbolRecord>& Out) const {
  Out.clear();
  sqlite3_stmt* Stmt = nullptr;
  std::string Sql = std::string(kSymbolSelect) + " WHERE urn=?";
  if (!Config.empty())
    Sql += " AND config=?";
  Sql += " ORDER BY config";
  if (sqlite3_prepare_v2(Db, Sql.c_str(), -1, &Stmt, nullptr) != SQLITE_OK)
    return false;
  bindText(Stmt, 1, Urn);
  if (!Config.empty())
    bindText(Stmt, 2, Config);
  while (sqlite3_step(Stmt) == SQLITE_ROW)
    Out.push_back(symbolFrom(Stmt));
  sqlite3_finalize(Stmt);
  return true;
}

bool IndexStore::resolveSymbols(const std::string& Pattern, const std::string& Config,
                                std::vector<SymbolRecord>& Out) const {
  Out.clear();
  if (Pattern.empty() || !Db)
    return true;

  const SymbolQuery Query = parseSymbolQuery(Pattern);
  if (Query.Text.empty())
    return true;

  auto fetch = [&](const std::string& Sql, const std::vector<std::string>& Binds) -> bool {
    sqlite3_stmt* Stmt = nullptr;
    if (sqlite3_prepare_v2(Db, Sql.c_str(), -1, &Stmt, nullptr) != SQLITE_OK)
      return false;
    for (size_t I = 0; I < Binds.size(); ++I)
      bindText(Stmt, static_cast<int>(I + 1), Binds[I]);
    while (sqlite3_step(Stmt) == SQLITE_ROW)
      Out.push_back(symbolFrom(Stmt));
    sqlite3_finalize(Stmt);
    return true;
  };

  auto finish = [&]() {
    keepLang(Out, Query.Lang);
    std::sort(Out.begin(), Out.end(), [](const SymbolRecord& A, const SymbolRecord& B) {
      if (A.Id != B.Id)
        return A.Id < B.Id;
      return A.Config < B.Config;
    });
    Out.erase(std::unique(Out.begin(), Out.end(),
                          [](const SymbolRecord& A, const SymbolRecord& B) {
                            return A.Id == B.Id && A.Config == B.Config;
                          }),
              Out.end());
  };

  auto addExact = [&](const std::string& Lang) -> bool {
    std::vector<SymbolRecord> Rows;
    if (!findSymbolsByUrn("urn:codelint:" + Lang + ":" + Query.Text, Config, Rows))
      return false;
    Out.insert(Out.end(), Rows.begin(), Rows.end());
    return true;
  };

  if (Query.Lang.empty()) {
    if (!addExact("c") || !addExact("cxx"))
      return false;
  } else if (!addExact(Query.Lang)) {
    return false;
  }
  if (!Out.empty()) {
    finish();
    return true;
  }

  std::string Where = " WHERE 1=1";
  std::vector<std::string> Binds;
  if (!Config.empty()) {
    Where += " AND config=?";
    Binds.push_back(Config);
  }
  if (Query.Lang == "c")
    Where += " AND urn LIKE 'urn:codelint:c:%'";
  else if (Query.Lang == "cxx")
    Where += " AND urn LIKE 'urn:codelint:cxx:%'";

  if (!Query.Glob) {
    std::string LocalPath;
    std::string LocalRest;
    if (parseFileLocal(Query.Text, LocalPath, LocalRest)) {
      std::string LocalName = LocalRest;
      const size_t Paren = LocalRest.find('(');
      if (Paren != std::string::npos)
        LocalName = LocalRest.substr(0, Paren);
      if (!LocalName.empty()) {
        std::string Sql = std::string(kSymbolSelect) + Where +
                          " AND (file=? OR definition_file=?) AND (name=? OR qualified_name=?) "
                          "ORDER BY urn, config";
        std::vector<std::string> LocalBinds = Binds;
        LocalBinds.push_back(LocalPath);
        LocalBinds.push_back(LocalPath);
        LocalBinds.push_back(LocalName);
        LocalBinds.push_back(LocalName);
        if (!fetch(Sql, LocalBinds))
          return false;
        if (LocalRest.find('(') != std::string::npos) {
          std::vector<SymbolRecord> Hits;
          for (const SymbolRecord& Sym : Out) {
            if (signatureHit(Sym, LocalRest) || signatureHit(Sym, Query.Text))
              Hits.push_back(Sym);
          }
          Out.swap(Hits);
        }
        if (!Out.empty()) {
          finish();
          return true;
        }
      }
    }

    std::string Sql = std::string(kSymbolSelect) + Where +
                      " AND (name=? OR qualified_name=?) ORDER BY urn, config";
    std::vector<std::string> NameBinds = Binds;
    NameBinds.push_back(Query.Text);
    NameBinds.push_back(Query.Text);
    if (!fetch(Sql, NameBinds))
      return false;
    if (!Out.empty()) {
      finish();
      return true;
    }

    if (Query.Text.find('(') != std::string::npos) {
      const std::string Like = "*" + globEscape(Query.Text) + "*";
      Sql = std::string(kSymbolSelect) + Where +
            " AND (urn GLOB ? OR signature GLOB ?) ORDER BY urn, config";
      std::vector<std::string> SigBinds = Binds;
      SigBinds.push_back(Like);
      SigBinds.push_back(Like);
      if (!fetch(Sql, SigBinds))
        return false;
      std::vector<SymbolRecord> Hits;
      for (const SymbolRecord& Sym : Out) {
        if (signatureHit(Sym, Query.Text))
          Hits.push_back(Sym);
      }
      Out.swap(Hits);
      if (!Out.empty()) {
        finish();
        return true;
      }
    }
  } else {
    std::string Sql = std::string(kSymbolSelect) + Where +
                      " AND (name GLOB ? OR qualified_name GLOB ? OR urn GLOB ? OR urn GLOB ?) "
                      "ORDER BY urn, config";
    std::vector<std::string> GlobBinds = Binds;
    GlobBinds.push_back(Query.Text);
    GlobBinds.push_back(Query.Text);
    GlobBinds.push_back("urn:codelint:c:" + Query.Text);
    GlobBinds.push_back("urn:codelint:cxx:" + Query.Text);
    if (!fetch(Sql, GlobBinds))
      return false;
    std::vector<SymbolRecord> Hits;
    for (const SymbolRecord& Sym : Out) {
      if (globHit(Sym, Query.Text))
        Hits.push_back(Sym);
    }
    Out.swap(Hits);
    finish();
    return true;
  }

  const std::string Sub = "*" + globEscape(Query.Text) + "*";
  std::string Sql = std::string(kSymbolSelect) + Where +
                    " AND (name GLOB ? OR qualified_name GLOB ?) ORDER BY urn, config";
  std::vector<std::string> SubBinds = Binds;
  SubBinds.push_back(Sub);
  SubBinds.push_back(Sub);
  if (!fetch(Sql, SubBinds))
    return false;
  finish();
  return true;
}

bool IndexStore::findSymbolsInRange(const std::string& File, unsigned Start, unsigned End,
                                    std::vector<SymbolRecord>& Out) const {
  Out.clear();
  sqlite3_stmt* Stmt = nullptr;
  const char* SqlAll =
      "SELECT urn, usr, config, name, qualified_name, kind, signature, file, line, end_line, "
      "definition_file, definition_line, definition_end_line FROM symbols "
      "WHERE file=? OR definition_file=? ORDER BY config, line, urn";
  const char* SqlRange =
      "SELECT urn, usr, config, name, qualified_name, kind, signature, file, line, end_line, "
      "definition_file, definition_line, definition_end_line FROM symbols WHERE "
      "((file=? AND line<=? AND CASE WHEN end_line<line THEN line ELSE end_line END>=?) OR "
      "(definition_file=? AND definition_line<=? AND CASE WHEN definition_end_line<definition_line "
      "THEN definition_line ELSE definition_end_line END>=?)) "
      "ORDER BY config, line, urn";
  if (Start == 0) {
    if (sqlite3_prepare_v2(Db, SqlAll, -1, &Stmt, nullptr) != SQLITE_OK)
      return false;
    bindText(Stmt, 1, File);
    bindText(Stmt, 2, File);
  } else {
    if (sqlite3_prepare_v2(Db, SqlRange, -1, &Stmt, nullptr) != SQLITE_OK)
      return false;
    bindText(Stmt, 1, File);
    sqlite3_bind_int64(Stmt, 2, End);
    sqlite3_bind_int64(Stmt, 3, Start);
    bindText(Stmt, 4, File);
    sqlite3_bind_int64(Stmt, 5, End);
    sqlite3_bind_int64(Stmt, 6, Start);
  }
  while (sqlite3_step(Stmt) == SQLITE_ROW)
    Out.push_back(symbolFrom(Stmt));
  sqlite3_finalize(Stmt);
  return true;
}

bool IndexStore::findSymbolById(int64_t Id, SymbolRecord& Out) const {
  sqlite3_stmt* Stmt = nullptr;
  std::string Sql = std::string(kSymbolSelect) + " WHERE id=?";
  if (sqlite3_prepare_v2(Db, Sql.c_str(), -1, &Stmt, nullptr) != SQLITE_OK)
    return false;
  sqlite3_bind_int64(Stmt, 1, Id);
  bool Found = sqlite3_step(Stmt) == SQLITE_ROW;
  if (Found)
    Out = symbolFrom(Stmt);
  sqlite3_finalize(Stmt);
  return Found;
}

bool IndexStore::symbolTargets(int64_t SymbolId, std::vector<std::string>& Targets) const {
  Targets.clear();
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db,
                         "SELECT DISTINCT u.target FROM symbol_tus s "
                         "JOIN compile_units u ON u.id = s.tu_id "
                         "WHERE s.symbol_id=? AND u.target != '' ORDER BY u.target",
                         -1, &Stmt, nullptr) != SQLITE_OK)
    return false;
  sqlite3_bind_int64(Stmt, 1, SymbolId);
  while (sqlite3_step(Stmt) == SQLITE_ROW)
    Targets.push_back(columnText(Stmt, 0));
  sqlite3_finalize(Stmt);
  return true;
}

bool IndexStore::tuTarget(int64_t TuId, std::string& Target) const {
  Target.clear();
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db, "SELECT target FROM compile_units WHERE id=?", -1, &Stmt, nullptr) !=
      SQLITE_OK)
    return false;
  sqlite3_bind_int64(Stmt, 1, TuId);
  bool Found = sqlite3_step(Stmt) == SQLITE_ROW;
  if (Found)
    Target = columnText(Stmt, 0);
  sqlite3_finalize(Stmt);
  return Found;
}

bool IndexStore::symbolRowId(const std::string& Urn, const std::string& Config, int64_t& Id) const {
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db, "SELECT id FROM symbols WHERE urn=? AND config=?", -1, &Stmt,
                         nullptr) != SQLITE_OK)
    return false;
  bindText(Stmt, 1, Urn);
  bindText(Stmt, 2, Config);
  bool Found = sqlite3_step(Stmt) == SQLITE_ROW;
  if (Found)
    Id = sqlite3_column_int64(Stmt, 0);
  sqlite3_finalize(Stmt);
  return Found;
}

static bool loadRefs(sqlite3* Db, const char* Column, const std::vector<int64_t>& SymbolIds,
                     const std::vector<std::string>& Kinds, std::vector<ReferenceRecord>& Out) {
  Out.clear();
  if (SymbolIds.empty())
    return true;
  std::string Sql =
      std::string("SELECT refs.from_urn, refs.to_urn, refs.kind, refs.file, refs.line, "
                  "refs.column, refs.config, refs.tu_id, compile_units.target "
                  "FROM refs LEFT JOIN compile_units ON compile_units.id = refs.tu_id "
                  "WHERE refs.") +
      Column + " IN (";
  for (size_t I = 0; I < SymbolIds.size(); ++I) {
    if (I)
      Sql += ",";
    Sql += std::to_string(SymbolIds[I]);
  }
  Sql += ")";
  if (!Kinds.empty()) {
    Sql += " AND refs.kind IN (";
    for (size_t I = 0; I < Kinds.size(); ++I) {
      if (I)
        Sql += ",";
      Sql += "'" + Kinds[I] + "'";
    }
    Sql += ")";
  }
  Sql += " ORDER BY refs.file, refs.line, refs.column";
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db, Sql.c_str(), -1, &Stmt, nullptr) != SQLITE_OK)
    return false;
  while (sqlite3_step(Stmt) == SQLITE_ROW) {
    ReferenceRecord Ref;
    Ref.FromId = columnText(Stmt, 0);
    Ref.ToId = columnText(Stmt, 1);
    Ref.Kind = columnText(Stmt, 2);
    Ref.File = columnText(Stmt, 3);
    Ref.Line = columnUint(Stmt, 4);
    Ref.Column = columnUint(Stmt, 5);
    Ref.Config = columnText(Stmt, 6);
    Ref.TuId = sqlite3_column_int64(Stmt, 7);
    Ref.Target = columnText(Stmt, 8);
    Out.push_back(std::move(Ref));
  }
  sqlite3_finalize(Stmt);
  return true;
}

bool IndexStore::refsTo(const std::vector<int64_t>& SymbolIds,
                        const std::vector<std::string>& Kinds,
                        std::vector<ReferenceRecord>& Out) const {
  return loadRefs(Db, "to_id", SymbolIds, Kinds, Out);
}

bool IndexStore::refsFrom(const std::vector<int64_t>& SymbolIds,
                          const std::vector<std::string>& Kinds,
                          std::vector<ReferenceRecord>& Out) const {
  return loadRefs(Db, "from_id", SymbolIds, Kinds, Out);
}

bool IndexStore::loadGaps(std::vector<GapRecord>& Gaps) const {
  Gaps.clear();
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db, "SELECT tu_id, kind, file, message FROM gaps", -1, &Stmt, nullptr) !=
      SQLITE_OK)
    return false;
  while (sqlite3_step(Stmt) == SQLITE_ROW) {
    GapRecord Gap;
    Gap.TuId = sqlite3_column_int64(Stmt, 0);
    Gap.Kind = columnText(Stmt, 1);
    Gap.File = columnText(Stmt, 2);
    Gap.Message = columnText(Stmt, 3);
    Gaps.push_back(std::move(Gap));
  }
  sqlite3_finalize(Stmt);
  return true;
}

bool IndexStore::begin(std::string& Error) {
  return exec("BEGIN IMMEDIATE;", Error);
}

bool IndexStore::commit(std::string& Error) {
  return exec("COMMIT;", Error);
}

bool IndexStore::rollback() {
  std::string Ignore;
  return exec("ROLLBACK;", Ignore);
}

bool IndexStore::writeMeta(const Snapshot& Snap, std::string& Error) {
  if (!exec("DELETE FROM meta;", Error))
    return false;
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db, "INSERT INTO meta(key, value) VALUES(?, ?)", -1, &Stmt, nullptr) !=
      SQLITE_OK) {
    Error = "cannot write metadata";
    return false;
  }
  auto put = [&](const char* Key, const std::string& Value) {
    sqlite3_reset(Stmt);
    sqlite3_clear_bindings(Stmt);
    bindText(Stmt, 1, Key);
    bindText(Stmt, 2, Value);
    return sqlite3_step(Stmt) == SQLITE_DONE;
  };
  bool Ok = put("format", std::to_string(kSnapshotFormat)) &&
            put("schema_version", std::to_string(kSchemaVersion)) &&
            put("snapshot_id", Snap.SnapshotId) && put("root", Snap.Root) &&
            put("compile_db", Snap.CompileDb) && put("repo", Snap.Repo) &&
            put("branch", Snap.Branch) && put("tag", Snap.Tag) && put("commit", Snap.Commit) &&
            put("translation_units", std::to_string(Snap.TranslationUnits)) &&
            put("translation_units_failed", std::to_string(Snap.TranslationUnitsFailed)) &&
            put("path_policy", "1") && put("path_includes", encodePathList(Snap.PathIncludes)) &&
            put("path_excludes", encodePathList(Snap.PathExcludes));
  sqlite3_finalize(Stmt);
  if (!Ok)
    Error = "cannot write metadata";
  return Ok;
}

bool IndexStore::writePathPolicy(const Snapshot& Snap, std::string& Error) {
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db, "INSERT OR REPLACE INTO meta(key, value) VALUES(?, ?)", -1, &Stmt,
                         nullptr) != SQLITE_OK) {
    Error = "cannot write path policy";
    return false;
  }
  auto put = [&](const char* Key, const std::string& Value) {
    sqlite3_reset(Stmt);
    sqlite3_clear_bindings(Stmt);
    bindText(Stmt, 1, Key);
    bindText(Stmt, 2, Value);
    return sqlite3_step(Stmt) == SQLITE_DONE;
  };
  const bool Ok = put("path_policy", "1") &&
                  put("path_includes", encodePathList(Snap.PathIncludes)) &&
                  put("path_excludes", encodePathList(Snap.PathExcludes));
  sqlite3_finalize(Stmt);
  if (!Ok)
    Error = "cannot write path policy";
  return Ok;
}

bool IndexStore::upsertFile(const FileRecord& File, std::string& Error) {
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db,
                         "INSERT INTO files(path, sha256, indexed) VALUES(?,?,?) "
                         "ON CONFLICT(path) DO UPDATE SET sha256=excluded.sha256, "
                         "indexed=excluded.indexed",
                         -1, &Stmt, nullptr) != SQLITE_OK) {
    Error = "cannot write file";
    return false;
  }
  bindText(Stmt, 1, File.Path);
  bindText(Stmt, 2, File.Sha256);
  sqlite3_bind_int(Stmt, 3, File.Indexed ? 1 : 0);
  bool Ok = sqlite3_step(Stmt) == SQLITE_DONE;
  sqlite3_finalize(Stmt);
  if (!Ok)
    Error = "cannot write file " + File.Path;
  return Ok;
}

bool IndexStore::replaceFiles(const std::vector<FileRecord>& Files, std::string& Error) {
  if (!exec("DELETE FROM files;", Error))
    return false;
  for (const FileRecord& File : Files) {
    if (!upsertFile(File, Error))
      return false;
  }
  return true;
}

bool IndexStore::deleteTu(int64_t TuId, std::string& Error) {
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db, "DELETE FROM compile_units WHERE id=?", -1, &Stmt, nullptr) !=
      SQLITE_OK) {
    Error = "cannot delete translation unit facts";
    return false;
  }
  sqlite3_bind_int64(Stmt, 1, TuId);
  bool Ok = sqlite3_step(Stmt) == SQLITE_DONE;
  sqlite3_finalize(Stmt);
  if (!Ok)
    Error = "cannot delete translation unit facts";
  return Ok;
}

bool IndexStore::replaceTu(const TuFact& Fact, std::string& Error) {
  int64_t TuId = Fact.Unit.Id;
  if (TuId != 0) {
    if (!deleteTu(TuId, Error))
      return false;
  }
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db,
                         "INSERT INTO compile_units(id, file, config, command_fingerprint, output, "
                         "target) VALUES(?,?,?,?,?,?)",
                         -1, &Stmt, nullptr) != SQLITE_OK) {
    Error = "cannot write compile unit";
    return false;
  }
  if (TuId != 0)
    sqlite3_bind_int64(Stmt, 1, TuId);
  else
    sqlite3_bind_null(Stmt, 1);
  bindText(Stmt, 2, Fact.Unit.File);
  bindText(Stmt, 3, Fact.Unit.Config);
  bindText(Stmt, 4, Fact.Unit.CommandFingerprint);
  bindText(Stmt, 5, Fact.Unit.Output);
  bindText(Stmt, 6, Fact.Unit.Target);
  bool Ok = sqlite3_step(Stmt) == SQLITE_DONE;
  sqlite3_finalize(Stmt);
  if (!Ok) {
    Error = "cannot write compile unit " + Fact.Unit.File;
    return false;
  }
  if (TuId == 0)
    TuId = sqlite3_last_insert_rowid(Db);

  if (sqlite3_prepare_v2(Db, "INSERT INTO includes(tu_id, included_file) VALUES(?,?)", -1, &Stmt,
                         nullptr) != SQLITE_OK) {
    Error = "cannot write includes";
    return false;
  }
  for (const std::string& Inc : Fact.Includes) {
    sqlite3_reset(Stmt);
    sqlite3_clear_bindings(Stmt);
    sqlite3_bind_int64(Stmt, 1, TuId);
    bindText(Stmt, 2, Inc);
    if (sqlite3_step(Stmt) != SQLITE_DONE) {
      sqlite3_finalize(Stmt);
      Error = "cannot write includes";
      return false;
    }
  }
  sqlite3_finalize(Stmt);

  if (sqlite3_prepare_v2(Db,
                         "INSERT INTO tu_symbols(tu_id, usr, config, urn, name, qualified_name, "
                         "kind, signature, file, line, end_line, definition_file, definition_line, "
                         "definition_end_line, defs) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                         -1, &Stmt, nullptr) != SQLITE_OK) {
    Error = "cannot write tu symbols";
    return false;
  }
  for (const TuSymbolFact& Sym : Fact.Symbols) {
    sqlite3_reset(Stmt);
    sqlite3_clear_bindings(Stmt);
    sqlite3_bind_int64(Stmt, 1, TuId);
    bindText(Stmt, 2, Sym.Usr);
    bindText(Stmt, 3, Sym.Config);
    bindText(Stmt, 4, Sym.Urn);
    bindText(Stmt, 5, Sym.Name);
    bindText(Stmt, 6, Sym.QualifiedName);
    bindText(Stmt, 7, Sym.Kind);
    bindText(Stmt, 8, Sym.Signature);
    bindText(Stmt, 9, Sym.File);
    sqlite3_bind_int64(Stmt, 10, Sym.Line);
    sqlite3_bind_int64(Stmt, 11, Sym.EndLine);
    bindText(Stmt, 12, Sym.DefFile);
    sqlite3_bind_int64(Stmt, 13, Sym.DefLine);
    sqlite3_bind_int64(Stmt, 14, Sym.DefEndLine);
    bindText(Stmt, 15, encodeDefs(Sym.Defs));
    if (sqlite3_step(Stmt) != SQLITE_DONE) {
      sqlite3_finalize(Stmt);
      Error = "cannot write tu symbols";
      return false;
    }
  }
  sqlite3_finalize(Stmt);

  if (sqlite3_prepare_v2(Db,
                         "INSERT INTO tu_refs(tu_id, from_usr, to_usr, kind, file, tu_file, line, "
                         "column, config) VALUES(?,?,?,?,?,?,?,?,?)",
                         -1, &Stmt, nullptr) != SQLITE_OK) {
    Error = "cannot write tu refs";
    return false;
  }
  for (const TuRefFact& Ref : Fact.Refs) {
    sqlite3_reset(Stmt);
    sqlite3_clear_bindings(Stmt);
    sqlite3_bind_int64(Stmt, 1, TuId);
    bindText(Stmt, 2, Ref.FromUsr);
    bindText(Stmt, 3, Ref.ToUsr);
    bindText(Stmt, 4, Ref.Kind);
    bindText(Stmt, 5, Ref.File);
    bindText(Stmt, 6, Ref.TuFile);
    sqlite3_bind_int64(Stmt, 7, Ref.Line);
    sqlite3_bind_int64(Stmt, 8, Ref.Column);
    bindText(Stmt, 9, Ref.Config);
    if (sqlite3_step(Stmt) != SQLITE_DONE) {
      sqlite3_finalize(Stmt);
      Error = "cannot write tu refs";
      return false;
    }
  }
  sqlite3_finalize(Stmt);

  if (sqlite3_prepare_v2(Db, "INSERT INTO gaps(tu_id, kind, file, message) VALUES(?,?,?,?)", -1,
                         &Stmt, nullptr) != SQLITE_OK) {
    Error = "cannot write gaps";
    return false;
  }
  for (const GapRecord& Gap : Fact.Gaps) {
    sqlite3_reset(Stmt);
    sqlite3_clear_bindings(Stmt);
    sqlite3_bind_int64(Stmt, 1, TuId);
    bindText(Stmt, 2, Gap.Kind);
    bindText(Stmt, 3, Gap.File);
    bindText(Stmt, 4, Gap.Message);
    if (sqlite3_step(Stmt) != SQLITE_DONE) {
      sqlite3_finalize(Stmt);
      Error = "cannot write gaps";
      return false;
    }
  }
  sqlite3_finalize(Stmt);
  return true;
}

bool IndexStore::writeMerged(const Snapshot& Snap, std::string& Error) {
  if (!exec("DELETE FROM refs; DELETE FROM symbol_tus; DELETE FROM symbols;", Error))
    return false;

  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db,
                         "INSERT INTO symbols(urn, usr, config, name, qualified_name, kind, "
                         "signature, file, line, end_line, definition_file, definition_line, "
                         "definition_end_line) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
                         -1, &Stmt, nullptr) != SQLITE_OK) {
    Error = "cannot write symbols";
    return false;
  }
  std::map<std::string, int64_t> Ids;
  for (const SymbolRecord& Sym : Snap.Symbols) {
    sqlite3_reset(Stmt);
    sqlite3_clear_bindings(Stmt);
    bindText(Stmt, 1, Sym.Id);
    bindText(Stmt, 2, Sym.Usr);
    bindText(Stmt, 3, Sym.Config);
    bindText(Stmt, 4, Sym.Name);
    bindText(Stmt, 5, Sym.QualifiedName);
    bindText(Stmt, 6, Sym.Kind);
    bindText(Stmt, 7, Sym.Signature);
    bindText(Stmt, 8, Sym.File);
    sqlite3_bind_int64(Stmt, 9, Sym.Line);
    sqlite3_bind_int64(Stmt, 10, Sym.EndLine);
    bindText(Stmt, 11, Sym.DefFile);
    sqlite3_bind_int64(Stmt, 12, Sym.DefLine);
    sqlite3_bind_int64(Stmt, 13, Sym.DefEndLine);
    if (sqlite3_step(Stmt) != SQLITE_DONE) {
      Error = std::string("cannot write symbol ") + Sym.Id + ": " + sqlite3_errmsg(Db);
      sqlite3_finalize(Stmt);
      return false;
    }
    Ids[Sym.Config + "\n" + Sym.Id] = sqlite3_last_insert_rowid(Db);
  }
  sqlite3_finalize(Stmt);

  if (sqlite3_prepare_v2(Db,
                         "INSERT INTO refs(from_id, to_id, from_urn, to_urn, kind, file, line, "
                         "column, config, tu_id) VALUES(?,?,?,?,?,?,?,?,?,?)",
                         -1, &Stmt, nullptr) != SQLITE_OK) {
    Error = "cannot write refs";
    return false;
  }
  for (const ReferenceRecord& Ref : Snap.References) {
    auto To = Ids.find(Ref.Config + "\n" + Ref.ToId);
    if (To == Ids.end())
      continue;
    sqlite3_reset(Stmt);
    sqlite3_clear_bindings(Stmt);
    if (Ref.FromId.empty()) {
      sqlite3_bind_null(Stmt, 1);
    } else {
      auto From = Ids.find(Ref.Config + "\n" + Ref.FromId);
      if (From == Ids.end())
        sqlite3_bind_null(Stmt, 1);
      else
        sqlite3_bind_int64(Stmt, 1, From->second);
    }
    sqlite3_bind_int64(Stmt, 2, To->second);
    bindText(Stmt, 3, Ref.FromId);
    bindText(Stmt, 4, Ref.ToId);
    bindText(Stmt, 5, Ref.Kind);
    bindText(Stmt, 6, Ref.File);
    sqlite3_bind_int64(Stmt, 7, Ref.Line);
    sqlite3_bind_int64(Stmt, 8, Ref.Column);
    bindText(Stmt, 9, Ref.Config);
    sqlite3_bind_int64(Stmt, 10, Ref.TuId);
    if (sqlite3_step(Stmt) != SQLITE_DONE) {
      sqlite3_finalize(Stmt);
      Error = "cannot write refs";
      return false;
    }
  }
  sqlite3_finalize(Stmt);

  // Rebuild symbol ownership from the final URNs each translation unit saw.
  if (!exec("DELETE FROM symbol_tus;", Error))
    return false;
  if (sqlite3_prepare_v2(Db, "INSERT OR IGNORE INTO symbol_tus(symbol_id, tu_id) VALUES(?,?)", -1,
                         &Stmt, nullptr) != SQLITE_OK) {
    Error = "cannot write symbol ownership";
    return false;
  }
  for (const SymbolOwner& Owner : Snap.SymbolOwners) {
    auto Id = Ids.find(Owner.Config + "\n" + Owner.Urn);
    if (Id == Ids.end())
      continue;
    sqlite3_reset(Stmt);
    sqlite3_clear_bindings(Stmt);
    sqlite3_bind_int64(Stmt, 1, Id->second);
    sqlite3_bind_int64(Stmt, 2, Owner.TuId);
    if (sqlite3_step(Stmt) != SQLITE_DONE) {
      sqlite3_finalize(Stmt);
      Error = "cannot write symbol ownership";
      return false;
    }
  }
  sqlite3_finalize(Stmt);
  return writeMeta(Snap, Error);
}

bool IndexStore::writeGaps(const std::vector<GapRecord>& Gaps, std::string& Error) {
  if (!exec("DELETE FROM gaps;", Error))
    return false;
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db, "INSERT INTO gaps(tu_id, kind, file, message) VALUES(?,?,?,?)", -1,
                         &Stmt, nullptr) != SQLITE_OK) {
    Error = "cannot write gaps";
    return false;
  }
  for (const GapRecord& Gap : Gaps) {
    sqlite3_reset(Stmt);
    sqlite3_clear_bindings(Stmt);
    if (Gap.TuId == 0)
      sqlite3_bind_null(Stmt, 1);
    else
      sqlite3_bind_int64(Stmt, 1, Gap.TuId);
    bindText(Stmt, 2, Gap.Kind);
    bindText(Stmt, 3, Gap.File);
    bindText(Stmt, 4, Gap.Message);
    if (sqlite3_step(Stmt) != SQLITE_DONE) {
      sqlite3_finalize(Stmt);
      Error = "cannot write gaps";
      return false;
    }
  }
  sqlite3_finalize(Stmt);
  return true;
}

bool IndexStore::loadFileStats(std::map<std::string, std::pair<int64_t, uint64_t>>& Stats,
                               std::string& Error) const {
  Stats.clear();
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db, "SELECT value FROM meta WHERE key='file_stats'", -1, &Stmt, nullptr) !=
      SQLITE_OK) {
    Error = "cannot read file stats";
    return false;
  }
  std::string Blob;
  const int Rc = sqlite3_step(Stmt);
  if (Rc == SQLITE_ROW)
    Blob = columnText(Stmt, 0);
  sqlite3_finalize(Stmt);
  if (Rc != SQLITE_ROW && Rc != SQLITE_DONE) {
    Error = "cannot read file stats";
    return false;
  }
  size_t Start = 0;
  while (Start < Blob.size()) {
    size_t End = Blob.find('\n', Start);
    if (End == std::string::npos)
      End = Blob.size();
    const std::string Line = Blob.substr(Start, End - Start);
    Start = End + 1;
    if (Line.empty())
      continue;
    const size_t Tab1 = Line.find('\t');
    if (Tab1 == std::string::npos)
      continue;
    const size_t Tab2 = Line.find('\t', Tab1 + 1);
    if (Tab2 == std::string::npos)
      continue;
    const std::string Path = Line.substr(Tab2 + 1);
    if (Path.empty())
      continue;
    try {
      const int64_t Mtime = std::stoll(Line.substr(0, Tab1));
      const uint64_t Size =
          static_cast<uint64_t>(std::stoull(Line.substr(Tab1 + 1, Tab2 - Tab1 - 1)));
      Stats[Path] = {Mtime, Size};
    } catch (const std::exception&) {
      continue;
    }
  }
  return true;
}

bool IndexStore::writeFileStats(const std::map<std::string, std::pair<int64_t, uint64_t>>& Stats,
                                std::string& Error) {
  std::ostringstream Blob;
  for (const auto& Item : Stats)
    Blob << Item.second.first << '\t' << Item.second.second << '\t' << Item.first << '\n';
  sqlite3_stmt* Stmt = nullptr;
  if (sqlite3_prepare_v2(Db, "INSERT OR REPLACE INTO meta(key, value) VALUES('file_stats', ?)", -1,
                         &Stmt, nullptr) != SQLITE_OK) {
    Error = "cannot write file stats";
    return false;
  }
  bindText(Stmt, 1, Blob.str());
  const bool Ok = sqlite3_step(Stmt) == SQLITE_DONE;
  sqlite3_finalize(Stmt);
  if (!Ok)
    Error = "cannot write file stats";
  return Ok;
}

bool IndexStore::counts(unsigned& Files, unsigned& Symbols, unsigned& Tus, unsigned& Failed,
                        std::string& Error) const {
  auto one = [&](const char* Sql, unsigned& Out) {
    sqlite3_stmt* Stmt = nullptr;
    if (sqlite3_prepare_v2(Db, Sql, -1, &Stmt, nullptr) != SQLITE_OK)
      return false;
    bool Ok = sqlite3_step(Stmt) == SQLITE_ROW;
    if (Ok)
      Out = static_cast<unsigned>(sqlite3_column_int64(Stmt, 0));
    sqlite3_finalize(Stmt);
    return Ok;
  };
  Snapshot Snap;
  if (!readMeta(Snap, Error))
    return false;
  Tus = Snap.TranslationUnits;
  Failed = Snap.TranslationUnitsFailed;
  if (!one("SELECT COUNT(*) FROM files", Files) || !one("SELECT COUNT(*) FROM symbols", Symbols)) {
    Error = "cannot count snapshot rows";
    return false;
  }
  return true;
}

} // namespace review
} // namespace codelint
