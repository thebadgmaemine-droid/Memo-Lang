#ifndef MEMOLANG_MODULE_LOADER_H_
#define MEMOLANG_MODULE_LOADER_H_
// ---------------------------------------------------------------------------
// ModuleLoader.h: `import`
//
//   main.memo -> Parser -> [loadImports] -> one Module -> sema -> ...
//
// `import "lib.memo";` (or `import lib;`) makes lib.memo's top-level
// functions, externs and variables part of the importing program. The loader
// reads and parses every imported file, then moves its top-level statements
// in front of the importing module's own, so semantic analysis, destructive
// analysis, the interpreter and code generation all see one module and need
// nothing special for imports.
//
// Rules:
//   - The path is relative to the folder of the file that imports it.
//   - Each file is loaded once, however many files import it (a "diamond":
//     b and c both import d, which is merged once).
//   - An import cycle (a imports b, b imports a, or a file importing
//     itself) is an error, reported at the import that closes it with the
//     whole cycle: "import cycle: a.memo -> b.memo -> a.memo". (2026-11-29:
//     cycles used to be skipped silently, and then one file's module-level
//     code could run before the code it depended on.) A file is "loading"
//     while its own imports are loaded and "loaded" once merged; meeting a
//     loading file again means a cycle.
//   - Code runs dependencies first: a file's module-level statements run
//     before those of every file that imports it, in import order.
//   - Everything is in one namespace: two files defining the same function
//     name is a "redefinition" error, pointing into the second file. No
//     `import x as y` / qualified names yet (decided 2026-11-29: they need
//     a real module representation in sema, codegen and the interpreter).
//   - Macros stay in their own file (decided 2026-11-29): each file has its
//     own macro expander, and the importing file is expanded before its
//     imports are read. Cross-file macros would need the imports found
//     first and a rule for which macros a file exports.
//   - --dump-tokens / --dump-expanded show the main file only.
// Errors in an imported file name that file (every location carries its
// FileID).
//
// 2026-11-28: added.
// ---------------------------------------------------------------------------
#include "AST/AST.h"

namespace MemoLang {
class DiagnosticEngine;
class SourceManager;

// Loads everything `module` (the main file of `sources`) imports, directly or
// not, and merges it into `module.body`. Returns false if an import failed;
// the problem is reported to `diags`.
bool loadImports(Module &module, SourceManager &sources,
                 DiagnosticEngine &diags);

} // namespace MemoLang

#endif // MEMOLANG_MODULE_LOADER_H_
