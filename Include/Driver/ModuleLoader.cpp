// ---------------------------------------------------------------------------
// ModuleLoader.cpp: loads imported files and merges them (ModuleLoader.h)
// ---------------------------------------------------------------------------
#include "Driver/ModuleLoader.h"

#include <filesystem>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "Diag/diag.h"
#include "Diag/diagengine.h"
#include "Lex/lexer.h"
#include "Macro/MacroExpander.h"
#include "Parser/parser.h"
#include "Source/SourceManager.h"

namespace MemoLang {
namespace {

namespace fs = std::filesystem;

// A chain of imports this deep is almost certainly generated; stop before
// the recursion below gets deep.
constexpr int kMaxImportDepth = 64;

class Loader {
public:
  Loader(SourceManager &sources, DiagnosticEngine &diags)
      : sources_(sources), diags_(diags) {
    // The main file is the start of every import chain.
    states_[SourceManager::mainFileID().id] = State::Loading;
    chain_.push_back(SourceManager::mainFileID());
  }

  // Loads the files `importer` (parsed from `importerFile`) imports, their
  // imports first, and appends their statements to merged_.
  void load(const Module &importer, FileID importerFile, int depth) {
    for (const Import &import : importer.imports) {
      if (depth >= kMaxImportDepth) {
        diags_.error(import.range, "imports are nested more than " +
                                       std::to_string(kMaxImportDepth) +
                                       " files deep");
        ok_ = false;
        return;
      }
      fs::path path(import.path);
      if (path.is_relative())
        path = fs::path(sources_.fileName(importerFile)).parent_path() / path;
      std::error_code ec;
      if (!fs::is_regular_file(path, ec)) {
        diags_.error(import.range,
                     "can't import " + quoteForMessage(import.path) +
                         ": no file '" + path.lexically_normal().string() +
                         "'");
        ok_ = false;
        continue;
      }
      std::string readError;
      // One spelling for every file: forward slashes, no `..` (diagnostics
      // and cycle messages print it).
      FileID file = sources_.loadFile(path.lexically_normal().generic_string(),
                                      readError);
      if (!file.isValid()) {
        diags_.error(import.range, "can't import " +
                                       quoteForMessage(import.path) + ": " +
                                       readError);
        ok_ = false;
        continue;
      }
      auto state = states_.find(file.id);
      if (state != states_.end() && state->second == State::Loaded)
        continue; // Imported before (e.g. by two files): merged once.
      if (state != states_.end()) {
        // Still loading: it is on the chain that led here, so this import
        // closes a cycle. Name the whole cycle, not just this file.
        reportCycle(import, file);
        continue;
      }

      states_[file.id] = State::Loading;
      chain_.push_back(file);
      Lexer lexer(sources_, diags_, file);
      MacroExpander expander(lexer, diags_);
      Parser parser(expander, diags_);
      Module imported = parser.parseModule(path.stem().string());
      load(imported, file, depth + 1); // Its dependencies come first.
      chain_.pop_back();
      states_[file.id] = State::Loaded;
      for (auto &stmt : imported.body)
        merged_.push_back(std::move(stmt));
    }
  }

  std::vector<std::unique_ptr<Statement>> takeMerged() {
    return std::move(merged_);
  }
  [[nodiscard]] bool ok() const noexcept { return ok_; }

private:
  // "error: import cycle: a.memo -> b.memo -> a.memo", at the import that
  // closes it. Paths are shown relative to the main file's folder.
  void reportCycle(const Import &import, FileID file) {
    fs::path base =
        fs::path(sources_.fileName(SourceManager::mainFileID())).parent_path();
    auto display = [&](FileID id) {
      fs::path name = fs::path(sources_.fileName(id)).lexically_normal();
      fs::path relative = name.lexically_relative(base);
      return (relative.empty() ? name : relative).generic_string();
    };
    std::string cycle;
    bool inCycle = false;
    for (FileID link : chain_) {
      inCycle = inCycle || link == file;
      if (inCycle)
        cycle += display(link) + " -> ";
    }
    cycle += display(file);
    diags_.error(import.range, "import cycle: " + cycle);
    ok_ = false;
  }

  enum class State {
    Loading, // On the current import chain: its imports are being loaded.
    Loaded,  // Parsed, its imports loaded, its statements merged.
  };
  SourceManager &sources_;
  DiagnosticEngine &diags_;
  std::unordered_map<std::uint32_t, State> states_; // By FileID.
  std::vector<FileID> chain_; // The import chain from the main file to here.
  std::vector<std::unique_ptr<Statement>> merged_;
  bool ok_ = true;
};

} // namespace

bool loadImports(Module &module, SourceManager &sources,
                 DiagnosticEngine &diags) {
  if (module.imports.empty())
    return true;
  Loader loader(sources, diags);
  loader.load(module, SourceManager::mainFileID(), 0);
  auto body = loader.takeMerged();
  for (auto &stmt : module.body)
    body.push_back(std::move(stmt));
  module.body = std::move(body);
  return loader.ok();
}

} // namespace MemoLang
