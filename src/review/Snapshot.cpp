#include "Snapshot.h"

#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SHA256.h"

#include <array>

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

} // namespace review
} // namespace codelint
