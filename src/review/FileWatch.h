#pragma once

#include "PathPolicy.h"

#include "libfswatch/c++/event.hpp"

#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace fsw {
class monitor;
}

namespace codelint {
namespace review {

// Wraps libfswatch for the review server. Tracks dirty relative paths and an
// overflow flag. Include globs are not applied as watcher includes: dirty
// tracking follows PathPolicy::acceptsWatch so a TU include closure still
// marks the snapshot dirty. compile_commands.json is always watched.
class FileWatch {
public:
  FileWatch() = default;
  FileWatch(const FileWatch&) = delete;
  FileWatch& operator=(const FileWatch&) = delete;
  ~FileWatch();

  bool start(const std::string& Root, const std::string& CompileDbFile, const PathPolicy& Policy,
             std::string& Error);
  void stop();

  bool running() const;
  bool overflowed() const;
  bool compileDbDirty() const;
  bool hasDirty() const;

  // Copies and clears the dirty set, compile-db flag, and overflow flag.
  void take(std::set<std::string>& Dirty, bool& CompileDbDirty, bool& Overflowed);

private:
  static void onRootEvents(const std::vector<fsw::event>& Events, void* Context);
  static void onCompileDbEvents(const std::vector<fsw::event>& Events, void* Context);

  void handleEvents(const std::vector<fsw::event>& Events, bool CompileDbMonitor);
  bool startMonitor(fsw::monitor*& Monitor, std::thread& Thread,
                    const std::vector<std::string>& Paths, bool Recursive, bool ApplyPolicy,
                    std::string& Error);
  void stopMonitor(fsw::monitor*& Monitor, std::thread& Thread);
  bool acceptsEventPath(const std::string& Path) const;
  bool isCompileDbPath(const std::string& Path) const;
  bool isServerArtifact(const std::string& Rel) const;

  PathPolicy Policy;
  std::string Root;
  std::string CompileDbFile;
  std::string CompileDbRel;

  mutable std::mutex Mutex;
  std::set<std::string> Dirty;
  bool CompileDbDirty = false;
  bool Overflowed = false;
  bool Running = false;

  fsw::monitor* RootMonitor = nullptr;
  fsw::monitor* CompileDbMonitor = nullptr;
  std::thread RootThread;
  std::thread CompileDbThread;
};

std::string globToWatchRegex(const std::string& Glob);

} // namespace review
} // namespace codelint
