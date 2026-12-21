#include "Snapshot.h"

#include "llvm/Support/FileSystem.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/raw_ostream.h"

#include <fstream>
#include <sstream>

namespace codelint {
namespace review {
namespace {

std::string hexHash(const std::array<uint8_t, 32>& Hash) {
  static const char* Digits = "0123456789abcdef";
  std::string Out(64, '0');
  for (size_t I = 0; I < Hash.size(); ++I) {
    Out[I * 2] = Digits[Hash[I] >> 4];
    Out[I * 2 + 1] = Digits[Hash[I] & 0xf];
  }
  return Out;
}

std::string jsonString(const llvm::json::Object* Obj, llvm::StringRef Key) {
  if (!Obj)
    return {};
  if (auto Value = Obj->getString(Key))
    return Value->str();
  return {};
}

unsigned jsonUint(const llvm::json::Object* Obj, llvm::StringRef Key) {
  if (!Obj)
    return 0;
  if (auto Value = Obj->getInteger(Key))
    return static_cast<unsigned>(*Value);
  return 0;
}

bool jsonBool(const llvm::json::Object* Obj, llvm::StringRef Key, bool Fallback) {
  if (!Obj)
    return Fallback;
  if (auto Value = Obj->getBoolean(Key))
    return *Value;
  return Fallback;
}

} // namespace

std::string sha256File(const std::string& AbsolutePath) {
  llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> Buffer =
      llvm::MemoryBuffer::getFile(AbsolutePath, /*IsText=*/false, /*RequiresNullTerminator=*/false);
  if (!Buffer)
    return {};
  llvm::StringRef Data = (*Buffer)->getBuffer();
  auto Hash = llvm::SHA256::hash(
      llvm::ArrayRef<uint8_t>(reinterpret_cast<const uint8_t*>(Data.data()), Data.size()));
  return hexHash(Hash);
}

std::string absolutePath(const std::string& Root, const std::string& Path) {
  llvm::SmallString<256> Out(Path);
  if (!llvm::sys::path::is_absolute(Out)) {
    Out = Root;
    llvm::sys::path::append(Out, Path);
  }
  llvm::sys::path::remove_dots(Out, /*remove_dot_dot=*/true);
  return std::string(Out);
}

std::string relativePath(const std::string& Root, const std::string& Absolute) {
  llvm::SmallString<256> Abs(Absolute);
  llvm::SmallString<256> Base(Root);
  llvm::sys::fs::make_absolute(Abs);
  llvm::sys::fs::make_absolute(Base);
  llvm::sys::path::remove_dots(Abs, true);
  llvm::sys::path::remove_dots(Base, true);
  llvm::SmallString<256> RealAbs;
  llvm::SmallString<256> RealBase;
  if (!llvm::sys::fs::real_path(Abs, RealAbs))
    Abs = RealAbs;
  if (!llvm::sys::fs::real_path(Base, RealBase))
    Base = RealBase;
  const bool UnderRoot = llvm::StringRef(Abs).size() >= Base.size() &&
                         llvm::StringRef(Abs).substr(0, Base.size()) == llvm::StringRef(Base);
  if (UnderRoot &&
      (Abs.size() == Base.size() || Abs[Base.size()] == '/' || Abs[Base.size()] == '\\')) {
    llvm::StringRef Rel = Abs;
    Rel = Rel.drop_front(Base.size());
    if (!Rel.empty() && (Rel.front() == '/' || Rel.front() == '\\'))
      Rel = Rel.drop_front();
    return Rel.empty() ? "." : Rel.str();
  }
  return std::string(Abs);
}

bool saveSnapshot(const Snapshot& Snap, const std::string& Path, std::string& Error) {
  llvm::json::Object Root;
  Root["format"] = Snap.Format;
  Root["snapshot_id"] = Snap.SnapshotId;
  Root["root"] = Snap.Root;
  Root["compile_db"] = Snap.CompileDb;
  Root["translation_units"] = static_cast<int64_t>(Snap.TranslationUnits);
  Root["translation_units_failed"] = static_cast<int64_t>(Snap.TranslationUnitsFailed);

  llvm::json::Array Files;
  for (const FileRecord& File : Snap.Files) {
    Files.push_back(llvm::json::Object{
        {"path", File.Path}, {"sha256", File.Sha256}, {"indexed", File.Indexed}});
  }
  Root["files"] = std::move(Files);

  llvm::json::Array Symbols;
  for (const SymbolRecord& Sym : Snap.Symbols) {
    Symbols.push_back(
        llvm::json::Object{{"id", Sym.Id},
                           {"usr", Sym.Usr},
                           {"config", Sym.Config},
                           {"name", Sym.Name},
                           {"qualified_name", Sym.QualifiedName},
                           {"kind", Sym.Kind},
                           {"signature", Sym.Signature},
                           {"file", Sym.File},
                           {"line", static_cast<int64_t>(Sym.Line)},
                           {"end_line", static_cast<int64_t>(Sym.EndLine)},
                           {"definition_file", Sym.DefFile},
                           {"definition_line", static_cast<int64_t>(Sym.DefLine)},
                           {"definition_end_line", static_cast<int64_t>(Sym.DefEndLine)}});
  }
  Root["symbols"] = std::move(Symbols);

  llvm::json::Array Refs;
  for (const ReferenceRecord& Ref : Snap.References) {
    Refs.push_back(llvm::json::Object{{"from", Ref.FromId},
                                      {"to", Ref.ToId},
                                      {"kind", Ref.Kind},
                                      {"file", Ref.File},
                                      {"line", static_cast<int64_t>(Ref.Line)},
                                      {"column", static_cast<int64_t>(Ref.Column)},
                                      {"config", Ref.Config}});
  }
  Root["references"] = std::move(Refs);

  llvm::json::Array Gaps;
  for (const GapRecord& Gap : Snap.Gaps) {
    Gaps.push_back(
        llvm::json::Object{{"kind", Gap.Kind}, {"file", Gap.File}, {"message", Gap.Message}});
  }
  Root["gaps"] = std::move(Gaps);

  std::error_code EC;
  llvm::raw_fd_ostream Out(Path, EC, llvm::sys::fs::OF_None);
  if (EC) {
    Error = "cannot write snapshot " + Path + ": " + EC.message();
    return false;
  }
  Out << llvm::json::Value(std::move(Root)) << "\n";
  return true;
}

bool loadSnapshot(const std::string& Path, Snapshot& Snap, std::string& Error) {
  auto Buffer = llvm::MemoryBuffer::getFile(Path);
  if (!Buffer) {
    Error = "cannot read snapshot " + Path;
    return false;
  }
  llvm::Expected<llvm::json::Value> Parsed = llvm::json::parse((*Buffer)->getBuffer());
  if (!Parsed) {
    Error = "snapshot is not valid JSON: " + llvm::toString(Parsed.takeError());
    return false;
  }
  const llvm::json::Object* Obj = Parsed->getAsObject();
  if (!Obj) {
    Error = "snapshot root must be a JSON object";
    return false;
  }
  Snap = Snapshot{};
  if (auto Format = Obj->getInteger("format"))
    Snap.Format = static_cast<int>(*Format);
  if (Snap.Format != kSnapshotFormat) {
    Error = "unsupported snapshot format; rescan the project";
    return false;
  }
  Snap.SnapshotId = jsonString(Obj, "snapshot_id");
  Snap.Root = jsonString(Obj, "root");
  Snap.CompileDb = jsonString(Obj, "compile_db");
  Snap.TranslationUnits = jsonUint(Obj, "translation_units");
  Snap.TranslationUnitsFailed = jsonUint(Obj, "translation_units_failed");
  if (Snap.SnapshotId.empty() || Snap.Root.empty()) {
    Error = "snapshot is missing snapshot_id or root";
    return false;
  }

  if (const llvm::json::Array* Files = Obj->getArray("files")) {
    for (const llvm::json::Value& Item : *Files) {
      const llvm::json::Object* FileObj = Item.getAsObject();
      if (!FileObj)
        continue;
      FileRecord File;
      File.Path = jsonString(FileObj, "path");
      File.Sha256 = jsonString(FileObj, "sha256");
      File.Indexed = jsonBool(FileObj, "indexed", false);
      Snap.Files.push_back(std::move(File));
    }
  }
  if (const llvm::json::Array* Symbols = Obj->getArray("symbols")) {
    for (const llvm::json::Value& Item : *Symbols) {
      const llvm::json::Object* SymObj = Item.getAsObject();
      if (!SymObj)
        continue;
      SymbolRecord Sym;
      Sym.Id = jsonString(SymObj, "id");
      Sym.Usr = jsonString(SymObj, "usr");
      Sym.Config = jsonString(SymObj, "config");
      Sym.Name = jsonString(SymObj, "name");
      Sym.QualifiedName = jsonString(SymObj, "qualified_name");
      Sym.Kind = jsonString(SymObj, "kind");
      Sym.Signature = jsonString(SymObj, "signature");
      Sym.File = jsonString(SymObj, "file");
      Sym.Line = jsonUint(SymObj, "line");
      Sym.EndLine = jsonUint(SymObj, "end_line");
      Sym.DefFile = jsonString(SymObj, "definition_file");
      Sym.DefLine = jsonUint(SymObj, "definition_line");
      Sym.DefEndLine = jsonUint(SymObj, "definition_end_line");
      Snap.Symbols.push_back(std::move(Sym));
    }
  }
  if (const llvm::json::Array* Refs = Obj->getArray("references")) {
    for (const llvm::json::Value& Item : *Refs) {
      const llvm::json::Object* RefObj = Item.getAsObject();
      if (!RefObj)
        continue;
      ReferenceRecord Ref;
      Ref.FromId = jsonString(RefObj, "from");
      Ref.ToId = jsonString(RefObj, "to");
      Ref.Kind = jsonString(RefObj, "kind");
      Ref.File = jsonString(RefObj, "file");
      Ref.Line = jsonUint(RefObj, "line");
      Ref.Column = jsonUint(RefObj, "column");
      Ref.Config = jsonString(RefObj, "config");
      Snap.References.push_back(std::move(Ref));
    }
  }
  if (const llvm::json::Array* Gaps = Obj->getArray("gaps")) {
    for (const llvm::json::Value& Item : *Gaps) {
      const llvm::json::Object* GapObj = Item.getAsObject();
      if (!GapObj)
        continue;
      GapRecord Gap;
      Gap.Kind = jsonString(GapObj, "kind");
      Gap.File = jsonString(GapObj, "file");
      Gap.Message = jsonString(GapObj, "message");
      Snap.Gaps.push_back(std::move(Gap));
    }
  }
  return true;
}

const SymbolRecord* findSymbol(const Snapshot& Snap, const std::string& Id) {
  for (const SymbolRecord& Sym : Snap.Symbols) {
    if (Sym.Id == Id)
      return &Sym;
  }
  return nullptr;
}

const FileRecord* findFile(const Snapshot& Snap, const std::string& Path) {
  for (const FileRecord& File : Snap.Files) {
    if (File.Path == Path)
      return &File;
  }
  return nullptr;
}

bool snapshotIsStale(const Snapshot& Snap, std::vector<std::string>& Changed) {
  for (const FileRecord& File : Snap.Files) {
    std::string Current = sha256File(absolutePath(Snap.Root, File.Path));
    if (Current.empty() || Current != File.Sha256)
      Changed.push_back(File.Path);
  }
  return !Changed.empty();
}

} // namespace review
} // namespace codelint
