#include "PathPolicy.h"
#include "Query.h"
#include "QueryEngine.h"
#include "ReviewClient.h"
#include "ReviewServer.h"
#include "Scanner.h"
#include "Snapshot.h"
#include "Store.h"

#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"

#include <iostream>
#include <string>
#include <vector>

namespace {

void usage() {
  llvm::errs()
      << "cpp-review-context: C/C++ context for AI code review\n\n"
      << "  cpp-review-context scan -p <build-dir> --snapshot <file> [--root <dir>]\n"
         "      [--include <glob>] [--exclude <glob>]\n"
      << "  cpp-review-context serve -p <build-dir> --snapshot <file> [--root <dir>]\n"
         "      [--include <glob>] [--exclude <glob>]\n"
      << "  cpp-review-context lookup --snapshot <file> --file <path> [--lines A:B] "
         "[--include-source]\n"
      << "  cpp-review-context lookup --snapshot <file> --symbol <name>\n"
      << "  cpp-review-context lookup --snapshot <file> --batch -\n"
      << "  cpp-review-context lookup --server <socket> --file <path> [--lines A:B]\n"
      << "  cpp-review-context inspect <name> --snapshot <file> [--config <id>] [--target <name>]\n"
      << "  cpp-review-context usages|callers|callees <name> --snapshot <file> [--limit N] "
         "[--target <name>]\n"
      << "  cpp-review-context diff --snapshot <file> [--base <rev>]\n";
}

bool takeValue(int& I, int Argc, char** Argv, std::string& Out, std::string& Error) {
  if (I + 1 >= Argc) {
    Error = std::string("missing value for ") + Argv[I];
    return false;
  }
  Out = Argv[++I];
  return true;
}

int fail(const std::string& Message) {
  llvm::errs() << "error: " << Message << "\n";
  return 1;
}

void printJson(const llvm::json::Value& Value) {
  llvm::outs() << Value << "\n";
}

} // namespace

int main(int argc, char** argv) {
  if (argc < 2 || std::string(argv[1]) == "--help" || std::string(argv[1]) == "-h") {
    usage();
    return argc < 2 ? 1 : 0;
  }

  const std::string Command = argv[1];
  std::string CompileDb;
  std::string SnapshotPath;
  std::string ServerPath;
  std::string Root;
  std::string File;
  std::string Lines;
  std::string Symbol;
  std::string Batch;
  std::string Base;
  std::string Config;
  std::string Target;
  bool IncludeSource = false;
  bool IncludeSet = false;
  bool ExcludeSet = false;
  unsigned Limit = 8;
  unsigned MaxBytes = 12000;
  std::string Positional;
  std::vector<std::string> Includes;
  std::vector<std::string> Excludes;

  for (int I = 2; I < argc; ++I) {
    std::string Arg = argv[I];
    std::string Error;
    if (Arg == "-p" || Arg == "--compile-db") {
      if (!takeValue(I, argc, argv, CompileDb, Error))
        return fail(Error);
    } else if (Arg == "--snapshot") {
      if (!takeValue(I, argc, argv, SnapshotPath, Error))
        return fail(Error);
    } else if (Arg == "--server") {
      if (!takeValue(I, argc, argv, ServerPath, Error))
        return fail(Error);
    } else if (Arg == "--root") {
      if (!takeValue(I, argc, argv, Root, Error))
        return fail(Error);
    } else if (Arg == "--file") {
      if (!takeValue(I, argc, argv, File, Error))
        return fail(Error);
    } else if (Arg == "--lines") {
      if (!takeValue(I, argc, argv, Lines, Error))
        return fail(Error);
    } else if (Arg == "--symbol") {
      if (!takeValue(I, argc, argv, Symbol, Error))
        return fail(Error);
    } else if (Arg == "--batch") {
      if (!takeValue(I, argc, argv, Batch, Error))
        return fail(Error);
    } else if (Arg == "--base") {
      if (!takeValue(I, argc, argv, Base, Error))
        return fail(Error);
    } else if (Arg == "--config") {
      if (!takeValue(I, argc, argv, Config, Error))
        return fail(Error);
    } else if (Arg == "--target") {
      if (!takeValue(I, argc, argv, Target, Error))
        return fail(Error);
    } else if (Arg == "--limit") {
      std::string Value;
      if (!takeValue(I, argc, argv, Value, Error))
        return fail(Error);
      Limit = static_cast<unsigned>(std::stoul(Value));
    } else if (Arg == "--max-bytes") {
      std::string Value;
      if (!takeValue(I, argc, argv, Value, Error))
        return fail(Error);
      MaxBytes = static_cast<unsigned>(std::stoul(Value));
    } else if (Arg == "--include-source") {
      IncludeSource = true;
    } else if (Arg == "--include") {
      std::string Value;
      if (!takeValue(I, argc, argv, Value, Error))
        return fail(Error);
      Includes.push_back(Value);
      IncludeSet = true;
    } else if (Arg == "--exclude") {
      std::string Value;
      if (!takeValue(I, argc, argv, Value, Error))
        return fail(Error);
      Excludes.push_back(Value);
      ExcludeSet = true;
    } else if (!Arg.empty() && Arg[0] == '-') {
      return fail("unknown option " + Arg);
    } else if (Positional.empty()) {
      Positional = Arg;
    } else {
      return fail("unexpected argument " + Arg);
    }
  }

  const bool QueryCommand = Command == "lookup" || Command == "inspect" || Command == "usages" ||
                            Command == "callers" || Command == "callees" || Command == "diff";
  if (SnapshotPath.empty() && !(QueryCommand && !ServerPath.empty()))
    return fail("--snapshot is required");

  codelint::review::QueryBudget Budget{Limit, MaxBytes};

  auto resolveRoot = [&]() {
    if (Root.empty()) {
      llvm::SmallString<256> Cwd;
      llvm::sys::fs::current_path(Cwd);
      Root = std::string(Cwd);
    }
    llvm::SmallString<256> AbsRoot(Root);
    llvm::sys::fs::make_absolute(AbsRoot);
    Root = std::string(AbsRoot);
  };

  auto loadStoredPolicy = [&]() {
    if (!IncludeSet && !ExcludeSet && llvm::sys::fs::exists(SnapshotPath)) {
      codelint::review::IndexStore Store;
      codelint::review::Snapshot Existing;
      std::string MetaError;
      if (Store.openRead(SnapshotPath, MetaError) && Store.readMeta(Existing, MetaError) &&
          Existing.HasPathPolicy) {
        Includes = Existing.PathIncludes;
        Excludes = Existing.PathExcludes;
      }
    }
  };

  if (Command == "scan") {
    if (CompileDb.empty())
      return fail("scan requires -p <build-dir>");
    resolveRoot();
    loadStoredPolicy();
    const codelint::review::PathPolicy Policy =
        codelint::review::PathPolicy::create(Root, SnapshotPath, Includes, Excludes);
    codelint::review::Snapshot Snap;
    std::string Error;
    if (!codelint::review::scanProject(CompileDb, Root, SnapshotPath, Policy, Snap, Error))
      return fail(Error);
    llvm::json::Array Gaps;
    for (const auto& Gap : Snap.Gaps)
      Gaps.push_back(
          llvm::json::Object{{"kind", Gap.Kind}, {"file", Gap.File}, {"message", Gap.Message}});
    printJson(llvm::json::Object{
        {"snapshot", SnapshotPath},
        {"snapshot_id", Snap.SnapshotId},
        {"files_indexed",
         static_cast<int64_t>(Snap.FilesIndexed ? Snap.FilesIndexed : Snap.Files.size())},
        {"symbols",
         static_cast<int64_t>(Snap.SymbolCount ? Snap.SymbolCount : Snap.Symbols.size())},
        {"translation_units", static_cast<int64_t>(Snap.TranslationUnits)},
        {"translation_units_failed", static_cast<int64_t>(Snap.TranslationUnitsFailed)},
        {"gaps", std::move(Gaps)}});
    return 0;
  }

  if (Command == "serve") {
    if (CompileDb.empty())
      return fail("serve requires -p <build-dir>");
    resolveRoot();
    loadStoredPolicy();
    llvm::SmallString<256> AbsCompileDb(CompileDb);
    llvm::sys::fs::make_absolute(AbsCompileDb);
    llvm::SmallString<256> AbsSnapshot(SnapshotPath);
    llvm::sys::fs::make_absolute(AbsSnapshot);
    const std::string SocketPath = codelint::review::defaultSocketPath(std::string(AbsSnapshot));
    const codelint::review::PathPolicy Policy = codelint::review::PathPolicy::create(
        Root, std::string(AbsSnapshot), Includes, Excludes, SocketPath);
    codelint::review::ReviewServerOptions Options;
    Options.CompileDb = std::string(AbsCompileDb);
    Options.Root = Root;
    Options.SnapshotPath = std::string(AbsSnapshot);
    Options.SocketPath = SocketPath;
    Options.Policy = Policy;
    std::string Error;
    if (!codelint::review::runReviewServer(Options, Error))
      return fail(Error);
    return 0;
  }

  auto printServerResult = [&](llvm::json::Object Request) -> int {
    Request["limit"] = static_cast<int64_t>(Limit);
    Request["max_bytes"] = static_cast<int64_t>(MaxBytes);
    llvm::json::Value Response(nullptr);
    std::string Error;
    if (!codelint::review::queryServer(ServerPath, Request, Response, Error))
      return fail(Error);
    const llvm::json::Object* Obj = Response.getAsObject();
    if (!Obj)
      return fail("review server returned a non-object JSON value");
    if (auto Message = Obj->getString("error"))
      return fail(Message->str());
    printJson(Response);
    return 0;
  };

  if (!ServerPath.empty()) {
    if (!QueryCommand)
      return fail("--server is only valid for query commands");
    if (Command == "lookup") {
      if (Batch == "-") {
        std::string Line;
        while (std::getline(std::cin, Line)) {
          if (Line.empty())
            continue;
          llvm::Expected<llvm::json::Value> Parsed = llvm::json::parse(Line);
          if (!Parsed)
            return fail("batch line is not JSON");
          const llvm::json::Object* Obj = Parsed->getAsObject();
          if (!Obj)
            return fail("batch line must be a JSON object");
          llvm::json::Object Request{{"command", "lookup"}};
          if (auto Id = Obj->getString("id"))
            Request["id"] = Id->str();
          if (auto FileName = Obj->getString("file"))
            Request["file"] = FileName->str();
          if (auto Sym = Obj->getString("symbol"))
            Request["symbol"] = Sym->str();
          if (auto Source = Obj->getBoolean("include_source"))
            Request["include_source"] = *Source;
          if (auto Cfg = Obj->getString("config"))
            Request["config"] = Cfg->str();
          if (auto TargetName = Obj->getString("target"))
            Request["target"] = TargetName->str();
          if (const llvm::json::Array* Range = Obj->getArray("lines"))
            Request["lines"] = llvm::json::Array(*Range);
          const int Status = printServerResult(std::move(Request));
          if (Status != 0)
            return Status;
        }
        return 0;
      }

      llvm::json::Object Request{{"command", "lookup"}};
      if (!File.empty())
        Request["file"] = File;
      const std::string SymbolId = Symbol.empty() ? Positional : Symbol;
      if (!SymbolId.empty())
        Request["symbol"] = SymbolId;
      if (!Config.empty())
        Request["config"] = Config;
      if (!Target.empty())
        Request["target"] = Target;
      if (IncludeSource)
        Request["include_source"] = true;
      if (!Lines.empty()) {
        auto Colon = Lines.find(':');
        if (Colon == std::string::npos)
          return fail("--lines must look like START:END");
        Request["lines"] =
            llvm::json::Array{static_cast<int64_t>(std::stoul(Lines.substr(0, Colon))),
                              static_cast<int64_t>(std::stoul(Lines.substr(Colon + 1)))};
      }
      return printServerResult(std::move(Request));
    }

    if (Command == "inspect" || Command == "usages" || Command == "callers" ||
        Command == "callees") {
      if (Positional.empty())
        return fail(Command + " requires a symbol id");
      llvm::json::Object Request{{"command", Command}, {"symbol", Positional}};
      if (!Config.empty())
        Request["config"] = Config;
      if (!Target.empty())
        Request["target"] = Target;
      return printServerResult(std::move(Request));
    }

    if (Command == "diff") {
      llvm::json::Object Request{{"command", "diff"}};
      if (!Base.empty())
        Request["base"] = Base;
      return printServerResult(std::move(Request));
    }
  }

  if (!QueryCommand) {
    usage();
    return fail("unknown command " + Command);
  }

  codelint::review::QueryEngine Engine;
  {
    std::string Error;
    if (!Engine.open(SnapshotPath, Error))
      return fail(Error);
  }

  if (Command == "lookup") {
    if (Batch == "-") {
      std::string Line;
      while (std::getline(std::cin, Line)) {
        if (Line.empty())
          continue;
        llvm::Expected<llvm::json::Value> Parsed = llvm::json::parse(Line);
        if (!Parsed)
          return fail("batch line is not JSON");
        const llvm::json::Object* Obj = Parsed->getAsObject();
        if (!Obj)
          return fail("batch line must be a JSON object");
        codelint::review::QueryRequest Req;
        if (auto Id = Obj->getString("id"))
          Req.RequestId = Id->str();
        if (auto FileName = Obj->getString("file"))
          Req.File = FileName->str();
        if (auto Sym = Obj->getString("symbol"))
          Req.SymbolId = Sym->str();
        if (auto Source = Obj->getBoolean("include_source"))
          Req.IncludeSource = *Source;
        if (auto Cfg = Obj->getString("config"))
          Req.Config = Cfg->str();
        if (auto TargetName = Obj->getString("target"))
          Req.Target = TargetName->str();
        if (const llvm::json::Array* Range = Obj->getArray("lines")) {
          if (Range->size() == 2) {
            if (auto A = (*Range)[0].getAsInteger())
              Req.StartLine = static_cast<unsigned>(*A);
            if (auto B = (*Range)[1].getAsInteger())
              Req.EndLine = static_cast<unsigned>(*B);
          }
        }
        std::string Error;
        llvm::json::Object Result = Engine.queryContext(Req, Budget, Error);
        if (!Error.empty())
          return fail(Error);
        printJson(std::move(Result));
      }
      return 0;
    }

    codelint::review::QueryRequest Req;
    Req.File = File;
    Req.SymbolId = Symbol.empty() ? Positional : Symbol;
    Req.Config = Config;
    Req.Target = Target;
    Req.IncludeSource = IncludeSource;
    if (!Lines.empty()) {
      auto Colon = Lines.find(':');
      if (Colon == std::string::npos)
        return fail("--lines must look like START:END");
      Req.StartLine = static_cast<unsigned>(std::stoul(Lines.substr(0, Colon)));
      Req.EndLine = static_cast<unsigned>(std::stoul(Lines.substr(Colon + 1)));
    }
    std::string Error;
    llvm::json::Object Result = Engine.queryContext(Req, Budget, Error);
    if (!Error.empty())
      return fail(Error);
    printJson(std::move(Result));
    return 0;
  }

  if (Command == "inspect" || Command == "usages" || Command == "callers" || Command == "callees") {
    if (Positional.empty())
      return fail(Command + " requires a symbol id");
    std::string Error;
    llvm::json::Object Result =
        Engine.symbolView(Positional, Command, Budget, Config, Target, Error);
    if (!Error.empty())
      return fail(Error);
    printJson(std::move(Result));
    return 0;
  }

  if (Command == "diff") {
    std::string Error;
    llvm::json::Object Result = Engine.diffContext(Base, Budget, Error);
    if (!Error.empty())
      return fail(Error);
    printJson(std::move(Result));
    return 0;
  }

  usage();
  return fail("unknown command " + Command);
}
