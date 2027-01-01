#include "FileWatch.h"

#include "Snapshot.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/Path.h"

#include "libfswatch/c++/event.hpp"
#include "libfswatch/c++/filter.hpp"
#include "libfswatch/c++/libfswatch_exception.hpp"
#include "libfswatch/c++/monitor.hpp"
#include "libfswatch/c++/monitor_factory.hpp"
#include "libfswatch/c/cevent.h"
#include "libfswatch/c/cfilter.h"
#include "libfswatch/c/cmonitor.h"
#include "libfswatch/c/libfswatch.h"

#include <chrono>
#include <thread>
#include <utility>

namespace codelint {
namespace review {
namespace {

constexpr double kWatchLatencySeconds = 0.05;
constexpr size_t kMaxDirtyPaths = 100000;
constexpr auto kStartTimeout = std::chrono::seconds(2);

bool isRegexSpecial(char C) {
  switch (C) {
  case '.':
  case '^':
  case '$':
  case '+':
  case '{':
  case '}':
  case '[':
  case ']':
  case '(':
  case ')':
  case '|':
  case '\\':
    return true;
  default:
    return false;
  }
}

std::string slashPath(std::string Path) {
  for (char& C : Path) {
    if (C == '\\')
      C = '/';
  }
  while (Path.size() >= 2 && Path[0] == '.' && Path[1] == '/')
    Path.erase(0, 2);
  while (Path.size() > 1 && Path.back() == '/')
    Path.pop_back();
  return Path;
}

bool endsWith(llvm::StringRef Text, llvm::StringRef Suffix) {
  return Text.size() >= Suffix.size() && Text.substr(Text.size() - Suffix.size()) == Suffix;
}

fsw::monitor_filter makeFilter(const std::string& Regex, fsw_filter_type Type) {
  fsw::monitor_filter Filter;
  Filter.text = Regex;
  Filter.type = Type;
  Filter.case_sensitive = true;
  Filter.extended = true;
  return Filter;
}

} // namespace

std::string globToWatchRegex(const std::string& Glob) {
  std::string Converted;
  Converted.reserve(Glob.size() * 2);
  for (size_t I = 0; I < Glob.size(); ++I) {
    const char C = Glob[I];
    if (C == '*' && I + 1 < Glob.size() && Glob[I + 1] == '*') {
      Converted += ".*";
      ++I;
      if (I + 1 < Glob.size() && Glob[I + 1] == '/')
        ++I;
      continue;
    }
    if (C == '*') {
      Converted += "[^/]*";
      continue;
    }
    if (C == '?') {
      Converted += "[^/]";
      continue;
    }
    if (isRegexSpecial(C))
      Converted.push_back('\\');
    Converted.push_back(C);
  }
  // Event paths from libfswatch are absolute; PathPolicy globs are relative.
  return std::string("(^|.*/)(") + Converted + ")(/.*)?$";
}

FileWatch::~FileWatch() {
  stop();
}

bool FileWatch::start(const std::string& RootPath, const std::string& CompileDbPath,
                      const PathPolicy& WatchPolicy, std::string& Error) {
  stop();
  if (fsw_init_library() != FSW_OK) {
    Error = "cannot initialize libfswatch";
    return false;
  }

  Root = RootPath;
  CompileDbFile = CompileDbPath;
  Policy = WatchPolicy;
  CompileDbRel = Policy.relative(CompileDbFile);
  if (CompileDbRel.empty())
    CompileDbRel = "compile_commands.json";

  {
    std::lock_guard<std::mutex> Guard(Mutex);
    Dirty.clear();
    CompileDbDirty = false;
    Overflowed = false;
    Running = false;
  }

  if (!startMonitor(RootMonitor, RootThread, {Root}, /*Recursive=*/true, /*ApplyPolicy=*/true,
                    Error)) {
    stop();
    return false;
  }

  // Always watch compile_commands.json on its own monitor so include/exclude
  // filters cannot drop the event.
  llvm::SmallString<256> CompileDbParent(CompileDbFile);
  llvm::sys::path::remove_filename(CompileDbParent);
  const std::string CompileDbWatch =
      CompileDbParent.empty() ? CompileDbFile : std::string(CompileDbParent);
  if (!startMonitor(CompileDbMonitor, CompileDbThread, {CompileDbWatch}, /*Recursive=*/false,
                    /*ApplyPolicy=*/false, Error)) {
    stop();
    return false;
  }

  std::lock_guard<std::mutex> Guard(Mutex);
  Running = true;
  return true;
}

void FileWatch::stop() {
  stopMonitor(RootMonitor, RootThread);
  stopMonitor(CompileDbMonitor, CompileDbThread);
  std::lock_guard<std::mutex> Guard(Mutex);
  Running = false;
}

bool FileWatch::running() const {
  std::lock_guard<std::mutex> Guard(Mutex);
  return Running && RootMonitor && RootMonitor->is_running();
}

bool FileWatch::overflowed() const {
  std::lock_guard<std::mutex> Guard(Mutex);
  return Overflowed;
}

bool FileWatch::compileDbDirty() const {
  std::lock_guard<std::mutex> Guard(Mutex);
  return CompileDbDirty;
}

bool FileWatch::hasDirty() const {
  std::lock_guard<std::mutex> Guard(Mutex);
  return !Dirty.empty();
}

void FileWatch::take(std::set<std::string>& OutDirty, bool& OutCompileDbDirty,
                     bool& OutOverflowed) {
  std::lock_guard<std::mutex> Guard(Mutex);
  OutDirty.swap(Dirty);
  Dirty.clear();
  OutCompileDbDirty = CompileDbDirty;
  OutOverflowed = Overflowed;
  CompileDbDirty = false;
  Overflowed = false;
}

void FileWatch::onRootEvents(const std::vector<fsw::event>& Events, void* Context) {
  static_cast<FileWatch*>(Context)->handleEvents(Events, /*CompileDbMonitor=*/false);
}

void FileWatch::onCompileDbEvents(const std::vector<fsw::event>& Events, void* Context) {
  static_cast<FileWatch*>(Context)->handleEvents(Events, /*CompileDbMonitor=*/true);
}

void FileWatch::handleEvents(const std::vector<fsw::event>& Events, bool FromCompileDbMonitor) {
  std::lock_guard<std::mutex> Guard(Mutex);
  for (const fsw::event& Event : Events) {
    bool OverflowEvent = false;
    for (fsw_event_flag Flag : Event.get_flags()) {
      if (Flag == fsw_event_flag::Overflow)
        OverflowEvent = true;
    }
    if (OverflowEvent) {
      Overflowed = true;
      continue;
    }

    const std::string Path = Event.get_path();
    if (isCompileDbPath(Path)) {
      CompileDbDirty = true;
      continue;
    }
    if (FromCompileDbMonitor)
      continue;

    if (!acceptsEventPath(Path))
      continue;
    const std::string Rel = Policy.relative(Path);
    if (Rel.empty() || Rel == ".")
      continue;
    if (Dirty.size() >= kMaxDirtyPaths) {
      Overflowed = true;
      Dirty.clear();
      continue;
    }
    Dirty.insert(Rel);
  }
}

bool FileWatch::startMonitor(fsw::monitor*& Monitor, std::thread& Thread,
                             const std::vector<std::string>& Paths, bool Recursive,
                             bool ApplyPolicy, std::string& Error) {
  try {
    Monitor = fsw::monitor_factory::create_monitor(
        fsw_monitor_type::system_default_monitor_type, Paths,
        ApplyPolicy ? &FileWatch::onRootEvents : &FileWatch::onCompileDbEvents, this);
    Monitor->set_latency(kWatchLatencySeconds);
    Monitor->set_recursive(Recursive);
    Monitor->set_allow_overflow(true);
    Monitor->set_follow_symlinks(false);
    if (ApplyPolicy) {
      Monitor->set_filter_mode(fsw_filter_mode::filter_mode_conjunctive);
      std::vector<fsw::monitor_filter> Filters;
      // Dirty tracking follows exclude, not include, so headers outside
      // --include still reach the callback. PathPolicy re-checks every event.
      for (const std::string& Glob : Policy.excludes())
        Filters.push_back(makeFilter(globToWatchRegex(Glob), fsw_filter_type::filter_exclude));
      Monitor->set_filters(Filters);

      std::vector<fsw::monitor_filter> Prune;
      Prune.push_back(makeFilter("(^|/)\\.git$", fsw_filter_type::filter_exclude));
      Prune.push_back(makeFilter("(^|/)test$", fsw_filter_type::filter_exclude));
      Prune.push_back(makeFilter("(^|/)tests$", fsw_filter_type::filter_exclude));
      for (const std::string& Glob : Policy.userExcludes()) {
        llvm::StringRef Text(Glob);
        if (endsWith(Text, "/**"))
          Prune.push_back(makeFilter(globToWatchRegex(std::string(Text.drop_back(3))),
                                     fsw_filter_type::filter_exclude));
      }
      Monitor->set_prune_filters(Prune);
    }
  } catch (const fsw::libfsw_exception& Ex) {
    Error = std::string("cannot create file watcher: ") + Ex.what();
    Monitor = nullptr;
    return false;
  } catch (const std::exception& Ex) {
    Error = std::string("cannot create file watcher: ") + Ex.what();
    Monitor = nullptr;
    return false;
  }

  Thread = std::thread([Monitor]() {
    try {
      Monitor->start();
    } catch (...) {
    }
  });

  const auto Deadline = std::chrono::steady_clock::now() + kStartTimeout;
  while (std::chrono::steady_clock::now() < Deadline) {
    if (Monitor->is_running())
      return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  Error = "file watcher did not start";
  return false;
}

void FileWatch::stopMonitor(fsw::monitor*& Monitor, std::thread& Thread) {
  if (Monitor) {
    try {
      Monitor->stop();
    } catch (...) {
    }
  }
  if (Thread.joinable())
    Thread.join();
  delete Monitor;
  Monitor = nullptr;
}

bool FileWatch::acceptsEventPath(const std::string& Path) const {
  const std::string Rel = Policy.relative(Path);
  if (isServerArtifact(Rel))
    return false;
  if (Rel == ".git" || Rel.find(".git/") == 0 || Rel.find("/.git/") != std::string::npos)
    return false;
  return Policy.acceptsWatch(Path);
}

bool FileWatch::isCompileDbPath(const std::string& Path) const {
  const std::string Rel = Policy.relative(Path);
  if (Rel == CompileDbRel || Rel == "compile_commands.json" ||
      endsWith(Rel, "/compile_commands.json"))
    return true;
  const std::string Slashed = slashPath(Path);
  return Slashed == slashPath(CompileDbFile) || endsWith(Slashed, "/compile_commands.json");
}

bool FileWatch::isServerArtifact(const std::string& Rel) const {
  return endsWith(Rel, ".scan.lock") || endsWith(Rel, ".sock") || endsWith(Rel, ".db-wal") ||
         endsWith(Rel, ".db-shm") || endsWith(Rel, ".db-journal");
}

} // namespace review
} // namespace codelint
