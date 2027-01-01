#include "ReviewServer.h"

#include "FileWatch.h"
#include "Query.h"
#include "QueryEngine.h"
#include "Scanner.h"
#include "Snapshot.h"
#include "Store.h"

#include "clang/Tooling/CompilationDatabase.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <set>
#include <string>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>

namespace codelint {
namespace review {
namespace {

constexpr size_t kMaxRequestBytes = 4 * 1024 * 1024;
constexpr int kPollTimeoutMs = 200;

std::atomic<bool> StopRequested{false};

void onStopSignal(int) {
  StopRequested.store(true);
}

std::string scanLockPath(const std::string& SnapshotPath) {
  return SnapshotPath + ".scan.lock";
}

std::string absoluteExisting(const std::string& Path) {
  llvm::SmallString<256> Abs(Path);
  llvm::sys::fs::make_absolute(Abs);
  llvm::SmallString<256> Real;
  if (!llvm::sys::fs::real_path(Abs, Real))
    return std::string(Real);
  llvm::sys::path::remove_dots(Abs, /*remove_dot_dot=*/true);
  return std::string(Abs);
}

bool writeAll(int Fd, llvm::StringRef Data, std::string& Error) {
  size_t Offset = 0;
  while (Offset < Data.size()) {
    const ssize_t Wrote = ::send(Fd, Data.data() + Offset, Data.size() - Offset, MSG_NOSIGNAL);
    if (Wrote < 0) {
      if (errno == EINTR)
        continue;
      Error = std::string("cannot write review client response: ") + std::strerror(errno);
      return false;
    }
    Offset += static_cast<size_t>(Wrote);
  }
  return true;
}

bool readLine(int Fd, std::string& Line, std::string& Error) {
  Line.clear();
  char Byte = 0;
  while (Line.size() < kMaxRequestBytes) {
    const ssize_t Got = ::recv(Fd, &Byte, 1, 0);
    if (Got < 0) {
      if (errno == EINTR)
        continue;
      Error = std::string("cannot read review client request: ") + std::strerror(errno);
      return false;
    }
    if (Got == 0)
      return !Line.empty();
    if (Byte == '\n')
      return true;
    Line.push_back(Byte);
  }
  Error = "review client request is too large";
  return false;
}

llvm::json::Object errorObject(const std::string& Message) {
  return llvm::json::Object{{"error", Message}};
}

class ScanLock {
public:
  ScanLock() = default;
  ScanLock(const ScanLock&) = delete;
  ScanLock& operator=(const ScanLock&) = delete;
  ~ScanLock() {
    unlock();
  }

  bool lock(const std::string& Path, std::string& Error) {
    unlock();
    Fd = ::open(Path.c_str(), O_CREAT | O_RDWR, 0644);
    if (Fd < 0) {
      Error = "cannot open snapshot scan lock " + Path + ": " + std::strerror(errno);
      return false;
    }
    while (::flock(Fd, LOCK_EX) != 0) {
      if (errno == EINTR)
        continue;
      Error = std::string("cannot lock snapshot scan: ") + std::strerror(errno);
      unlock();
      return false;
    }
    return true;
  }

  void unlock() {
    if (Fd < 0)
      return;
    ::flock(Fd, LOCK_UN);
    ::close(Fd);
    Fd = -1;
  }

private:
  int Fd = -1;
};

bool fileMtime(const std::string& Path, time_t& Mtime) {
  struct stat Info;
  if (::stat(Path.c_str(), &Info) != 0)
    return false;
  Mtime = Info.st_mtime;
  return true;
}

bool plannedUnitFiles(const ReviewServerOptions& Options, std::set<std::string>& Files,
                      std::string& Error) {
  Files.clear();
  std::string DbError;
  std::unique_ptr<clang::tooling::CompilationDatabase> Db =
      clang::tooling::CompilationDatabase::loadFromDirectory(Options.CompileDb, DbError);
  if (!Db) {
    Error = "compile_commands.json not found in " + Options.CompileDb;
    return false;
  }
  for (const std::string& Source : Db->getAllFiles()) {
    const std::string Rel = relativePath(Options.Root, Source);
    if (Options.Policy.acceptsTranslationUnit(Rel))
      Files.insert(Rel);
  }
  return true;
}

std::string snapshotCheapStaleReason(const ReviewServerOptions& Options) {
  if (!llvm::sys::fs::exists(Options.SnapshotPath))
    return "snapshot is missing";

  IndexStore Store;
  Snapshot Snap;
  std::string Error;
  if (!Store.openRead(Options.SnapshotPath, Error) || !Store.readMeta(Snap, Error))
    return Error.empty() ? "snapshot cannot be opened" : Error;

  if (absoluteExisting(Snap.Root) != absoluteExisting(Options.Root))
    return "snapshot root does not match the current tree";
  if (!Snap.CompileDb.empty() &&
      absoluteExisting(Snap.CompileDb) != absoluteExisting(Options.CompileDb))
    return "snapshot compile database does not match the current build";

  const std::string CompileDbFile = Options.CompileDb + "/compile_commands.json";
  time_t SnapshotMtime = 0;
  time_t CompileDbMtime = 0;
  if (fileMtime(Options.SnapshotPath, SnapshotMtime) && fileMtime(CompileDbFile, CompileDbMtime) &&
      CompileDbMtime > SnapshotMtime)
    return "compile_commands.json is newer than the snapshot";

  std::vector<CompileUnitRecord> Units;
  if (!Store.loadCompileUnits(Units, Error))
    return "snapshot compile units cannot be read";
  std::set<std::string> Stored;
  for (const CompileUnitRecord& Unit : Units)
    Stored.insert(Unit.File);

  std::set<std::string> Expected;
  if (!plannedUnitFiles(Options, Expected, Error))
    return Error;
  if (Expected != Stored)
    return "compile_commands.json no longer matches the snapshot";
  return {};
}

class ReviewServer {
public:
  explicit ReviewServer(ReviewServerOptions Options) : Options(std::move(Options)) {
  }

  bool start(std::string& Error) {
    if (Options.SocketPath.empty())
      Options.SocketPath = defaultSocketPath(Options.SnapshotPath);
    if (Options.SocketPath.size() >= sizeof(sockaddr_un::sun_path)) {
      Error = "review server socket path is too long: " + Options.SocketPath;
      return false;
    }
    llvm::SmallString<256> Parent(Options.SnapshotPath);
    llvm::sys::path::remove_filename(Parent);
    if (!Parent.empty()) {
      if (std::error_code Ec = llvm::sys::fs::create_directories(Parent)) {
        Error = "cannot create snapshot directory: " + Ec.message();
        return false;
      }
    }
    if (!refreshIndex(/*Force=*/false, Error))
      return false;
    startWatcher();
    return bindSocket(Error);
  }

  bool serve(std::string& Error) {
    StopRequested.store(false);
    std::signal(SIGINT, onStopSignal);
    std::signal(SIGTERM, onStopSignal);
    llvm::errs() << "serving " << Options.SocketPath << "\n";

    std::mutex WorkerMutex;
    std::condition_variable WorkerCv;
    unsigned ActiveWorkers = 0;
    while (!StopRequested.load()) {
      pollfd Pfd;
      Pfd.fd = ListenFd;
      Pfd.events = POLLIN;
      Pfd.revents = 0;
      const int Ready = ::poll(&Pfd, 1, kPollTimeoutMs);
      if (Ready < 0) {
        if (errno == EINTR)
          continue;
        Error = std::string("review server poll failed: ") + std::strerror(errno);
        break;
      }
      if (Ready == 0)
        continue;
      const int Client = ::accept(ListenFd, nullptr, nullptr);
      if (Client < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
          continue;
        if (StopRequested.load())
          break;
        Error = std::string("review server accept failed: ") + std::strerror(errno);
        break;
      }
      {
        std::lock_guard<std::mutex> Guard(WorkerMutex);
        ++ActiveWorkers;
      }
      std::thread([this, Client, &WorkerMutex, &WorkerCv, &ActiveWorkers]() {
        handleClient(Client);
        std::lock_guard<std::mutex> Guard(WorkerMutex);
        --ActiveWorkers;
        WorkerCv.notify_all();
      }).detach();
    }

    std::unique_lock<std::mutex> Guard(WorkerMutex);
    WorkerCv.wait(Guard, [&ActiveWorkers]() { return ActiveWorkers == 0; });
    Watch.stop();
    closeSocket();
    return Error.empty();
  }

  ~ReviewServer() {
    Watch.stop();
    closeSocket();
  }

private:
  void startWatcher() {
    std::string WatchError;
    const std::string CompileDbFile = Options.CompileDb + "/compile_commands.json";
    if (!Watch.start(Options.Root, CompileDbFile, Options.Policy, WatchError)) {
      llvm::errs() << "warning: file watcher failed to start";
      if (!WatchError.empty())
        llvm::errs() << ": " << WatchError;
      llvm::errs() << "; falling back to content hashes\n";
      WatchFailed = true;
    }
    // Events that happened while the server was down are not in the dirty set.
    NeedHashFallback = true;
  }

  bool indexedHashesChanged(std::string& Error) {
    IndexStore Store;
    Snapshot Snap;
    if (!Store.openRead(Options.SnapshotPath, Error) || !Store.readMeta(Snap, Error))
      return true;
    std::vector<FileRecord> Files;
    if (!Store.loadFiles(Files, Error))
      return true;
    for (const FileRecord& File : Files) {
      if (!Options.Policy.acceptsHash(File.Path) && !Options.Policy.acceptsWatch(File.Path))
        continue;
      const std::string Now = sha256File(absolutePath(Options.Root, File.Path));
      if (Now != File.Sha256)
        return true;
    }
    const std::string CompileDbFile = Options.CompileDb + "/compile_commands.json";
    if (!llvm::sys::fs::exists(CompileDbFile))
      return true;
    return false;
  }

  bool refreshBeforeAnswer(std::string& Error) {
    const bool WatcherDown = WatchFailed || !Watch.running();
    const bool Overflowed = Watch.overflowed();
    const bool HashFallback = WatcherDown || NeedHashFallback || Overflowed;

    std::set<std::string> Dirty;
    bool CompileDbDirty = false;
    bool TakenOverflow = false;
    Watch.take(Dirty, CompileDbDirty, TakenOverflow);

    bool NeedScan = CompileDbDirty || !Dirty.empty();
    const std::string CheapReason = snapshotCheapStaleReason(Options);
    if (!CheapReason.empty())
      NeedScan = true;

    if (HashFallback) {
      std::string HashError;
      if (indexedHashesChanged(HashError))
        NeedScan = true;
      NeedHashFallback = false;
    }

    if (!NeedScan)
      return true;
    if (!refreshIndex(/*Force=*/true, Error))
      return false;
    return true;
  }

  bool refreshIndex(bool Force, std::string& Error) {
    std::unique_lock<std::mutex> Lock(ScanMutex);
    ScanCv.wait(Lock, [this]() { return !Scanning; });
    Scanning = true;
    Lock.unlock();

    bool Ok = false;
    std::string ScanError;
    {
      ScanLock FileLock;
      if (!FileLock.lock(scanLockPath(Options.SnapshotPath), ScanError)) {
        Ok = false;
      } else if (!Force) {
        const std::string Reason = snapshotCheapStaleReason(Options);
        if (Reason.empty()) {
          Ok = true;
        } else {
          Snapshot Snap;
          Ok = scanProject(Options.CompileDb, Options.Root, Options.SnapshotPath, Options.Policy,
                           Snap, ScanError);
        }
      } else {
        Snapshot Snap;
        Ok = scanProject(Options.CompileDb, Options.Root, Options.SnapshotPath, Options.Policy,
                         Snap, ScanError);
      }
    }

    Lock.lock();
    Scanning = false;
    LastScanError = Ok ? std::string() : ScanError;
    ScanCv.notify_all();
    if (!Ok)
      Error = LastScanError.empty() ? "snapshot scan failed" : LastScanError;
    return Ok;
  }

  bool bindSocket(std::string& Error) {
    ListenFd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (ListenFd < 0) {
      Error = std::string("cannot create review server socket: ") + std::strerror(errno);
      return false;
    }
    sockaddr_un Addr;
    std::memset(&Addr, 0, sizeof(Addr));
    Addr.sun_family = AF_UNIX;
    std::memcpy(Addr.sun_path, Options.SocketPath.c_str(), Options.SocketPath.size());

    if (llvm::sys::fs::exists(Options.SocketPath)) {
      const int Probe = ::socket(AF_UNIX, SOCK_STREAM, 0);
      bool Live = false;
      if (Probe >= 0) {
        Live = ::connect(Probe, reinterpret_cast<sockaddr*>(&Addr), sizeof(Addr)) == 0;
        ::close(Probe);
      }
      if (Live) {
        Error = "review server is already listening on " + Options.SocketPath;
        closeSocket();
        return false;
      }
      ::unlink(Options.SocketPath.c_str());
    }

    if (::bind(ListenFd, reinterpret_cast<sockaddr*>(&Addr), sizeof(Addr)) != 0) {
      Error =
          "cannot bind review server socket " + Options.SocketPath + ": " + std::strerror(errno);
      closeSocket();
      return false;
    }
    if (::listen(ListenFd, 16) != 0) {
      Error = std::string("cannot listen on review server socket: ") + std::strerror(errno);
      closeSocket();
      return false;
    }
    return true;
  }

  void closeSocket() {
    if (ListenFd >= 0) {
      ::close(ListenFd);
      ListenFd = -1;
    }
    if (!Options.SocketPath.empty())
      ::unlink(Options.SocketPath.c_str());
  }

  void handleClient(int Client) {
    std::string Line;
    std::string Error;
    llvm::json::Object Response;
    if (!readLine(Client, Line, Error)) {
      Response = errorObject(Error.empty() ? "empty review request" : Error);
    } else {
      llvm::Expected<llvm::json::Value> Parsed = llvm::json::parse(Line);
      if (!Parsed) {
        llvm::consumeError(Parsed.takeError());
        Response = errorObject("review request is not JSON");
      } else if (const llvm::json::Object* Obj = Parsed->getAsObject()) {
        Response = answer(*Obj);
      } else {
        Response = errorObject("review request must be a JSON object");
      }
    }

    std::string Payload;
    llvm::raw_string_ostream OS(Payload);
    OS << llvm::json::Value(std::move(Response)) << "\n";
    OS.flush();
    std::string WriteError;
    if (!writeAll(Client, Payload, WriteError))
      llvm::errs() << "error: " << WriteError << "\n";
    ::close(Client);
  }

  llvm::json::Object answer(const llvm::json::Object& Request) {
    std::string Error;
    if (!refreshBeforeAnswer(Error))
      return errorObject(Error);

    // Re-open the read-only snapshot after any incremental scan.
    QueryEngine Engine;
    if (!Engine.open(Options.SnapshotPath, Error))
      return errorObject(Error);

    QueryBudget Budget;
    if (auto Limit = Request.getInteger("limit"))
      Budget.Limit = static_cast<unsigned>(*Limit);
    if (auto MaxBytes = Request.getInteger("max_bytes"))
      Budget.MaxBytes = static_cast<unsigned>(*MaxBytes);

    const std::string Command = Request.getString("command").value_or("").str();
    llvm::json::Object Result;
    if (Command == "lookup") {
      QueryRequest Req;
      if (auto Id = Request.getString("id"))
        Req.RequestId = Id->str();
      if (auto File = Request.getString("file"))
        Req.File = File->str();
      if (auto Symbol = Request.getString("symbol"))
        Req.SymbolId = Symbol->str();
      if (auto Source = Request.getBoolean("include_source"))
        Req.IncludeSource = *Source;
      if (auto Config = Request.getString("config"))
        Req.Config = Config->str();
      if (auto Target = Request.getString("target"))
        Req.Target = Target->str();
      if (const llvm::json::Array* Range = Request.getArray("lines")) {
        if (Range->size() == 2) {
          if (auto Start = (*Range)[0].getAsInteger())
            Req.StartLine = static_cast<unsigned>(*Start);
          if (auto End = (*Range)[1].getAsInteger())
            Req.EndLine = static_cast<unsigned>(*End);
        }
      }
      Result = Engine.queryContext(Req, Budget, Error);
    } else if (Command == "inspect" || Command == "usages" || Command == "callers" ||
               Command == "callees") {
      const std::string Symbol = Request.getString("symbol").value_or("").str();
      if (Symbol.empty())
        return errorObject(Command + " requires a symbol id");
      const std::string Config = Request.getString("config").value_or("").str();
      const std::string Target = Request.getString("target").value_or("").str();
      Result = Engine.symbolView(Symbol, Command, Budget, Config, Target, Error);
    } else if (Command == "diff") {
      const std::string Base = Request.getString("base").value_or("").str();
      Result = Engine.diffContext(Base, Budget, Error);
    } else {
      return errorObject("unknown command " + Command);
    }
    if (!Error.empty())
      return errorObject(Error);
    return Result;
  }

  ReviewServerOptions Options;
  FileWatch Watch;
  int ListenFd = -1;
  std::mutex ScanMutex;
  std::condition_variable ScanCv;
  bool Scanning = false;
  bool WatchFailed = false;
  bool NeedHashFallback = true;
  std::string LastScanError;
};

} // namespace

bool runReviewServer(const ReviewServerOptions& Options, std::string& Error) {
  ReviewServer Server(Options);
  if (!Server.start(Error))
    return false;
  return Server.serve(Error);
}

} // namespace review
} // namespace codelint
