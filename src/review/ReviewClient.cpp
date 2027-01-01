#include "ReviewClient.h"

#include "llvm/Support/JSON.h"
#include "llvm/Support/raw_ostream.h"

#include <cerrno>
#include <cstring>
#include <string>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace codelint {
namespace review {
namespace {

constexpr size_t kMaxResponseBytes = 16 * 1024 * 1024;

bool writeAll(int Fd, llvm::StringRef Data, std::string& Error) {
  size_t Offset = 0;
  while (Offset < Data.size()) {
    const ssize_t Wrote = ::send(Fd, Data.data() + Offset, Data.size() - Offset, MSG_NOSIGNAL);
    if (Wrote < 0) {
      if (errno == EINTR)
        continue;
      Error = std::string("cannot write review server request: ") + std::strerror(errno);
      return false;
    }
    Offset += static_cast<size_t>(Wrote);
  }
  return true;
}

bool readLine(int Fd, std::string& Line, std::string& Error) {
  Line.clear();
  char Byte = 0;
  while (Line.size() < kMaxResponseBytes) {
    const ssize_t Got = ::recv(Fd, &Byte, 1, 0);
    if (Got < 0) {
      if (errno == EINTR)
        continue;
      Error = std::string("cannot read review server response: ") + std::strerror(errno);
      return false;
    }
    if (Got == 0) {
      if (Line.empty()) {
        Error = "review server closed the connection";
        return false;
      }
      return true;
    }
    if (Byte == '\n')
      return true;
    Line.push_back(Byte);
  }
  Error = "review server response is too large";
  return false;
}

} // namespace

bool queryServer(const std::string& SocketPath, const llvm::json::Object& Request,
                 llvm::json::Value& Response, std::string& Error) {
  if (SocketPath.size() >= sizeof(sockaddr_un::sun_path)) {
    Error = "review server socket path is too long: " + SocketPath;
    return false;
  }

  const int Fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (Fd < 0) {
    Error = std::string("cannot create review server socket: ") + std::strerror(errno);
    return false;
  }

  sockaddr_un Addr;
  std::memset(&Addr, 0, sizeof(Addr));
  Addr.sun_family = AF_UNIX;
  std::memcpy(Addr.sun_path, SocketPath.c_str(), SocketPath.size());
  if (::connect(Fd, reinterpret_cast<sockaddr*>(&Addr), sizeof(Addr)) != 0) {
    Error = "cannot connect to review server " + SocketPath + ": " + std::strerror(errno);
    ::close(Fd);
    return false;
  }

  std::string Payload;
  llvm::raw_string_ostream OS(Payload);
  OS << llvm::json::Value(llvm::json::Object(Request)) << "\n";
  OS.flush();
  if (!writeAll(Fd, Payload, Error)) {
    ::close(Fd);
    return false;
  }

  std::string Line;
  const bool ReadOk = readLine(Fd, Line, Error);
  ::close(Fd);
  if (!ReadOk)
    return false;

  llvm::Expected<llvm::json::Value> Parsed = llvm::json::parse(Line);
  if (!Parsed) {
    llvm::consumeError(Parsed.takeError());
    Error = "review server returned invalid JSON";
    return false;
  }
  Response = std::move(*Parsed);
  return true;
}

} // namespace review
} // namespace codelint
