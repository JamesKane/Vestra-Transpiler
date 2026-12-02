// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 James Kane

#include "vestra/driver/driver.hpp"

#include "vestra/ast/printer.hpp"
#include "vestra/codegen/cpp_emitter.hpp"
#include "vestra/codegen/llvm_backend.hpp"
#include "vestra/diag/diagnostic.hpp"
#include "vestra/diag/source_manager.hpp"
#include "vestra/lex/lexer.hpp"
#include "vestra/lex/token.hpp"
#include "vestra/parse/parser.hpp"
#include "vestra/sema/capability.hpp"
#include "vestra/sema/escape.hpp"
#include "vestra/sema/exclusivity.hpp"
#include "vestra/sema/ownership.hpp"
#include "vestra/sema/resolver.hpp"
#include "vestra/sema/sysregs.hpp"
#include "vestra/sema/types.hpp"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vestra::driver {

namespace {

constexpr std::string_view UsageText = R"(usage: vestra <subcommand> [options]

Subcommands:
  build <file.vst> [-o DIR] [-I DIR ...] [--emit-only] [--dump-ast]
                   [--dump-tokens] [--skip-check] [--no-libc]
                   [--target=ARCH] [--target-features=LIST] [--profile=NAME]
                   [--backend=cpp|llvm]
        Parse, semantically check, then transpile a Vestra source file to
        C++ (.hpp + .cpp) under DIR. §5: `import a.b.c` is followed to
        <entry-dir>/a/b/c.vst, and every transitively-imported module is
        transpiled to its own .hpp/.cpp under DIR.
        -I DIR adds an import search root (repeatable): an import resolves
        against the entry file's directory first, then each -I root in
        order, taking the first match.
        --embed-manifest FILE enforces a content-hashed @embed manifest:
        every @embed'ed file must match a recorded hash + size, or the
        build fails (drift / unmanifested embed). --emit-embed-manifest
        FILE instead writes that manifest after a clean build. At most one.
        --skip-check elides sema (debug aid).
        --no-libc marks the build as freestanding (§A10 §15.5): the
        generated header opens with `// vestra: no_libc = true`.
        --target picks the target architecture (host / aarch64 / x86_64 /
        riscv64; default host). --target-features takes a comma-list of
        ISA features (e.g. lse2,cx16). Wide atomics (Atomic[UInt128] /
        AtomicTaggedPointer[T]) require the matching feature when the
        target is non-host: lse2 on aarch64, cx16 on x86_64 (§14.9.4).
        The target also sets `cfg` (§12.6): cfg.arch and cfg.pointerBits
        follow --target, cfg.os is freestanding under --no-libc (else the
        host's), cfg.has("f") is true for each --target-features entry,
        and cfg.profile is --profile (default debug). Under
        --profile=release, integer `+ - *` wrap instead of trapping (§4).
        --backend=llvm writes textual LLVM IR (<stem>.ll) instead of C++.
        It lowers a subset of the language (integer and Bool scalars,
        functions, `@extern("C")`, `if`, `while`) and reports anything
        else as an error; it needs a hosted build with no imports.
  check <file.vst> [-I DIR ...] [--target=ARCH] [--target-features=LIST] [--no-libc]
                   [--profile=NAME]
        Parse and run name resolution + type checking; print any diagnostics.
        Exits 0 on a clean check. -I DIR adds an import search root (as in
        build), so `check` resolves imports identically; the target options
        mean what they do for build, so target-dependent errors match too.
  fmt <file.vst>
        Pretty-print a Vestra source file to stdout.
  expand <file.vst>
        Pretty-print a Vestra source file after §12.4 declaration-macro
        expansion — shows the declarations each `@macro` generated (the
        comptime macro definitions themselves drop out). Runs before sema.
  audit <file.vst> [--sysreg] [--no-libc] [--safety]
        Enumerate every site that crossed a discipline-bearing
        boundary so a cross-architecture review can verify the
        build's contracts at the call site.
        --sysreg : every Sysreg.<name>.{read|write} access plus
                   whether the write carries an auto-emitted
                   post-write barrier (§14.12.3).
        --no-libc: every `@extern + @symbol` declaration so a
                   zero-finding pass under the freestanding
                   profile (§15.5) is the build-time proof the
                   binary is libc-free.
        --safety : every site granting an unsafe capability
                   (RawMemory / Asm / Mmio / Extern) via a `using` row or a
                   `with` block, and whether a `// Safety:` comment
                   justifies it (§6). Zero `safety:no` == every
                   unsafe grant is documented.
  help
        Show this message.

The build subcommand refuses to emit C++ when sema reports errors. Use
--skip-check to bypass that gate while debugging the emitter.
)";

void print_usage(std::ostream& os) {
    os << UsageText;
}

}  // namespace

namespace {
// §14.9.4 `--target-features=a,b`: split the comma-list into the feature
// set. Empty entries from a stray comma are dropped, so `lse2,` and `lse2`
// mean the same.
void split_features(std::string_view arg, std::vector<std::string>& out) {
    auto list = arg.substr(std::string_view{"--target-features="}.size());
    std::size_t start = 0;
    while (start <= list.size()) {
        auto comma = list.find(',', start);
        auto chunk = list.substr(
            start, comma == std::string_view::npos ? list.size() - start : comma - start);
        if (!chunk.empty()) {
            out.emplace_back(chunk);
        }
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
    }
}
}  // namespace

int run(std::span<const std::string_view> argv, std::ostream& out, std::ostream& err) {
    if (argv.size() < 2 || argv[1] == "help" || argv[1] == "-h" || argv[1] == "--help") {
        print_usage(out);
        return 0;
    }
    auto sub = argv[1];
    if (sub == "build") {
        BuildOptions opts;
        for (std::size_t i = 2; i < argv.size(); ++i) {
            auto a = argv[i];
            if (a == "-o" && i + 1 < argv.size()) {
                opts.out_dir = std::string{argv[++i]};
            } else if (a == "-I" && i + 1 < argv.size()) {
                opts.import_paths.emplace_back(std::string{argv[++i]});
            } else if (a == "--embed-manifest" && i + 1 < argv.size()) {
                opts.embed_manifest = std::string{argv[++i]};
            } else if (a == "--emit-embed-manifest" && i + 1 < argv.size()) {
                opts.emit_embed_manifest = std::string{argv[++i]};
            } else if (a == "--emit-only") {
                opts.emit_only = true;
            } else if (a == "--dump-ast") {
                opts.dump_ast = true;
            } else if (a == "--dump-tokens") {
                opts.dump_tokens = true;
            } else if (a == "--skip-check") {
                opts.skip_check = true;
            } else if (a == "--no-libc") {
                opts.no_libc = true;
            } else if (a.starts_with("--target=")) {
                opts.target = std::string{a.substr(std::string_view{"--target="}.size())};
            } else if (a.starts_with("--target-features=")) {
                split_features(a, opts.target_features);
            } else if (a.starts_with("--profile=")) {
                opts.profile = std::string{a.substr(std::string_view{"--profile="}.size())};
            } else if (a == "--llvm-checks") {
                opts.llvm_checks = true;
            } else if (a.starts_with("--backend=")) {
                opts.backend = std::string{a.substr(std::string_view{"--backend="}.size())};
            } else if (!a.empty() && a[0] != '-') {
                opts.input = std::string{a};
            } else {
                err << "vestra: unknown option '" << a << "'\n";
                return 2;
            }
        }
        if (opts.input.empty()) {
            err << "vestra build: missing input file\n";
            print_usage(err);
            return 2;
        }
        return run_build(opts, out, err);
    }
    if (sub == "check") {
        std::filesystem::path input;
        std::vector<std::filesystem::path> import_paths;
        sema::TargetContext target;
        for (std::size_t i = 2; i < argv.size(); ++i) {
            auto a = argv[i];
            if (a == "-I" && i + 1 < argv.size()) {
                import_paths.emplace_back(std::string{argv[++i]});
            } else if (a == "--no-libc") {
                target.freestanding = true;
            } else if (a.starts_with("--target=")) {
                target.arch = std::string{a.substr(std::string_view{"--target="}.size())};
            } else if (a.starts_with("--target-features=")) {
                split_features(a, target.features);
            } else if (a.starts_with("--profile=")) {
                target.profile = std::string{a.substr(std::string_view{"--profile="}.size())};
            } else if (!a.empty() && a[0] != '-') {
                input = std::string{a};
            } else {
                err << "vestra: unknown option '" << a << "'\n";
                return 2;
            }
        }
        if (input.empty()) {
            err << "vestra check: missing input file\n";
            return 2;
        }
        return run_check(input, out, err, import_paths, target);
    }
    if (sub == "fmt") {
        if (argv.size() < 3) {
            err << "vestra fmt: missing input file\n";
            return 2;
        }
        return run_fmt(std::string{argv[2]}, out, err);
    }
    if (sub == "expand") {
        if (argv.size() < 3) {
            err << "vestra expand: missing input file\n";
            return 2;
        }
        return run_expand(std::string{argv[2]}, out, err);
    }
    if (sub == "audit") {
        AuditOptions opts;
        for (std::size_t i = 2; i < argv.size(); ++i) {
            auto a = argv[i];
            if (a == "--sysreg") {
                opts.sysreg = true;
            } else if (a == "--no-libc") {
                opts.no_libc = true;
            } else if (a == "--safety") {
                opts.safety = true;
            } else if (!a.empty() && a[0] != '-') {
                opts.input = std::string{a};
            } else {
                err << "vestra: unknown audit option '" << a << "'\n";
                return 2;
            }
        }
        if (opts.input.empty()) {
            err << "vestra audit: missing input file\n";
            print_usage(err);
            return 2;
        }
        if (!opts.sysreg && !opts.no_libc && !opts.safety) {
            err << "vestra audit: pick an enumerator (--sysreg, --no-libc, --safety)\n";
            return 2;
        }
        return run_audit(opts, out, err);
    }
    err << "vestra: unknown subcommand '" << sub << "'\n";
    print_usage(err);
    return 2;
}

namespace {

// §8 content-hashed `@embed` manifest. FNV-1a (64-bit) over the file bytes — a
// fast, non-cryptographic content hash. The goal is reproducibility / drift
// detection (identical bytes → identical entry; a changed file → a different
// hash), not tamper resistance.
std::uint64_t fnv1a64(const std::vector<std::uint8_t>& bytes) {
    std::uint64_t h = 1469598103934665603ULL;  // FNV-1a 64-bit offset basis
    for (auto b : bytes) {
        h ^= b;
        h *= 1099511628211ULL;  // FNV-1a 64-bit prime
    }
    return h;
}

struct EmbedManifest {
    enum class Mode { Off, Enforce, Emit };
    struct Entry {
        std::uint64_t hash = 0;
        std::uintmax_t size = 0;
    };
    Mode mode = Mode::Off;
    std::map<std::string, Entry> expected;  // loaded entries (enforce mode)
    std::map<std::string, Entry> recorded;  // entries observed during this build
    // Paths already reported as drift/unmanifested, so a re-folded @embed (the
    // const initializer is evaluated more than once) reports the failure once.
    std::unordered_set<std::string> reported;
};

// Parse a manifest into `expected`. Each non-comment line is
// `<hex-hash>  <size>  <path>`; the path is the line remainder (may contain
// spaces). Returns false only when the file can't be opened.
bool load_embed_manifest(const std::filesystem::path& file, EmbedManifest& mf, std::ostream& err) {
    std::ifstream f(file);
    if (!f) {
        err << "vestra: cannot read embed manifest " << file << "\n";
        return false;
    }
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        std::istringstream ls(line);
        std::string hash_hex;
        std::uintmax_t size = 0;
        if (!(ls >> hash_hex >> size)) {
            continue;  // malformed line — skip
        }
        std::string rest;
        std::getline(ls, rest);
        std::size_t s = rest.find_first_not_of(" \t");
        if (s == std::string::npos) {
            continue;
        }
        EmbedManifest::Entry e;
        e.hash = std::strtoull(hash_hex.c_str(), nullptr, 16);
        e.size = size;
        mf.expected[rest.substr(s)] = e;
    }
    return true;
}

// Write `recorded` to the manifest file. std::map iterates by key, so the
// output is sorted by path and byte-stable across regenerations.
bool write_embed_manifest(const std::filesystem::path& file,
                          const EmbedManifest& mf,
                          std::ostream& err) {
    std::ofstream f(file, std::ios::trunc);
    if (!f) {
        err << "vestra: cannot write embed manifest " << file << "\n";
        return false;
    }
    f << "# vestra embed manifest v1 -- <fnv1a64-hex>  <size>  <path>\n";
    for (const auto& [path, e] : mf.recorded) {
        f << std::format("{:016x}  {}  {}\n", e.hash, e.size, path);
    }
    return true;
}

// §12.1 `@embed` reader rooted at `base`: resolves a relative path against the
// source file's directory and returns its bytes (nullopt on any failure). When
// a manifest is active (`mf` non-null, mode != Off) it records each embed's
// content hash + size, and in Enforce mode fails (nullopt + a line to `err`)
// when a path is unmanifested or its on-disk content has drifted from the
// recorded hash — turning a silent content change into a build error.
sema::ComptimeFolder::EmbedReader
make_embed_reader(std::filesystem::path base, EmbedManifest* mf, std::ostream& err) {
    return [base = std::move(base), mf, &err](
               std::string_view path) -> std::optional<std::vector<std::uint8_t>> {
        std::filesystem::path p{path};
        if (p.is_relative()) {
            p = base / p;
        }
        std::ifstream f(p, std::ios::binary);
        if (!f) {
            return std::nullopt;
        }
        std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(f)),
                                        std::istreambuf_iterator<char>());
        if (mf != nullptr && mf->mode != EmbedManifest::Mode::Off) {
            const std::string key{path};
            const EmbedManifest::Entry seen{fnv1a64(bytes), bytes.size()};
            mf->recorded[key] = seen;
            if (mf->mode == EmbedManifest::Mode::Enforce) {
                auto it = mf->expected.find(key);
                const bool first = mf->reported.insert(key).second;
                if (it == mf->expected.end()) {
                    if (first) {
                        err << "vestra: @embed \"" << key
                            << "\" is not listed in the embed manifest (unmanifested embed)\n";
                    }
                    return std::nullopt;
                }
                if (it->second.hash != seen.hash || it->second.size != seen.size) {
                    if (first) {
                        err << std::format(
                            "vestra: @embed \"{}\" content drift -- manifest {:016x} "
                            "({} bytes), on disk {:016x} ({} bytes)\n",
                            key,
                            it->second.hash,
                            it->second.size,
                            seen.hash,
                            seen.size);
                    }
                    return std::nullopt;
                }
            }
        }
        return bytes;
    };
}

// §5 the parsed module graph for an entry file: the entry and every
// transitively-imported unit (owned, heap-stable), each unit's source path, and
// each unit's direct-import indices into `units`. `entry` indexes the root.
struct ModuleGraph {
    std::vector<std::unique_ptr<ast::CompilationUnit>> units;
    std::vector<std::filesystem::path> files;
    std::vector<std::vector<int>> deps;
    // §5 output path for each unit relative to the -o directory (no extension):
    // the entry keeps its file stem; a dependency uses its import path as a
    // directory path (`import util.math` → "util/math"), so same-named modules
    // in different packages don't collide and the importer's `#include` (which
    // mirrors the import path) finds it.
    std::vector<std::string> relpaths;
    int entry = -1;
};

// Load `input` and follow `import a.b.c` to <entry-dir>/a/b/c.vst transitively,
// deduping by canonical path (a diamond loads once). Parse diagnostics go to
// `rep`; so do located §5 import errors — a missing imported file and a cyclic
// import each report at the offending `import` statement, so the build aborts
// (via `rep.has_errors()`) before resolution. A failure to load the *entry*
// itself is reported to `err` and yields a graph whose `entry` is -1. Used by
// both `build` and `check` so they agree on which modules are in play.
ModuleGraph load_module_graph(const std::filesystem::path& input,
                              diag::SourceManager& sm,
                              diag::DiagnosticReporter& rep,
                              std::ostream& err,
                              const std::vector<std::filesystem::path>& import_roots = {}) {
    namespace fs = std::filesystem;
    // §5 search roots, in priority order: the entry file's directory first,
    // then each `-I` root. An import resolves to the first existing candidate;
    // its output relpath stays the import path regardless of which root held it.
    std::vector<fs::path> search_dirs;
    search_dirs.push_back(input.parent_path());
    for (const auto& r : import_roots) {
        search_dirs.push_back(r);
    }
    ModuleGraph g;
    std::unordered_map<std::string, int> visited;
    // Canonical keys of the units currently on the DFS recursion stack. An
    // `import` whose target is already on this stack closes a cycle (a
    // back-edge); a target merely in `visited` but off the stack is a diamond
    // re-import and is fine.
    std::unordered_set<std::string> on_stack;

    auto canon_key = [](const fs::path& p) -> std::string {
        std::error_code ec;
        auto c = fs::weakly_canonical(p, ec);
        return (ec ? p : c).string();
    };

    std::function<int(const fs::path&, std::string)> load = [&](const fs::path& file,
                                                                std::string relpath) -> int {
        std::string key = canon_key(file);
        if (auto it = visited.find(key); it != visited.end()) {
            return it->second;
        }
        diag::FileId fid;
        try {
            fid = sm.load_file(file);
        } catch (const std::exception& e) {
            err << "vestra: " << e.what() << "\n";
            return -1;
        }
        lex::Lexer lx(sm, fid, rep);
        auto toks = lx.tokenize();
        parse::Parser ps(toks, rep);
        const int idx = static_cast<int>(g.units.size());
        g.units.push_back(std::make_unique<ast::CompilationUnit>(ps.parse_unit()));
        g.files.push_back(file);
        g.relpaths.push_back(std::move(relpath));
        g.deps.emplace_back();
        visited[key] = idx;
        on_stack.insert(key);
        // Resolve each `import` to a file and recurse. The unit object is
        // heap-stable, so caching its pointer across the recursion (which may
        // reallocate `g.units`) is safe.
        auto* up = g.units[static_cast<std::size_t>(idx)].get();
        for (const auto& imp : up->imports) {
            if (imp == nullptr || imp->is_c_header || imp->path.empty()) {
                continue;
            }
            // Build the import as a relative directory path (`a.b.c` →
            // `a/b/c.vst`) and the dotted name for diagnostics.
            fs::path rel;
            std::string dep_rel;
            std::string dotted;
            for (const auto& seg : imp->path) {
                rel /= seg;
                if (!dep_rel.empty()) {
                    dep_rel += '/';
                }
                dep_rel += seg;
                if (!dotted.empty()) {
                    dotted += '.';
                }
                dotted += seg;
            }
            rel += ".vst";
            // §5 resolve against each search root in order; the first existing
            // candidate wins. The relpath that drives output layout stays
            // `dep_rel` (the import path), independent of which root matched.
            fs::path dep;
            bool found = false;
            for (const auto& base : search_dirs) {
                std::error_code ec;
                fs::path cand = base / rel;
                if (fs::exists(cand, ec) && !ec) {
                    dep = std::move(cand);
                    found = true;
                    break;
                }
            }
            // §5 missing-import diagnostic, located at the `import` statement;
            // names every root searched so a misconfigured `-I` is obvious.
            if (!found) {
                std::string searched;
                for (const auto& base : search_dirs) {
                    if (!searched.empty()) {
                        searched += ", ";
                    }
                    searched += (base / rel).string();
                }
                rep.report(diag::Diagnostic::error(
                               std::format("cannot find imported module '{}' (searched: {})",
                                           dotted,
                                           searched))
                               .at(imp->range));
                continue;
            }
            // §5 cyclic-import diagnostic: the target is still on the DFS stack,
            // so this `import` closes a cycle. Report and drop the back-edge
            // (don't recurse), keeping the dependency graph acyclic for topo.
            if (on_stack.contains(canon_key(dep))) {
                rep.report(diag::Diagnostic::error(
                               std::format("cyclic import: '{}' is already being imported "
                                           "(import cycle)",
                                           dotted))
                               .at(imp->range));
                continue;
            }
            const int di = load(dep, dep_rel);
            if (di >= 0) {
                g.deps[static_cast<std::size_t>(idx)].push_back(di);
            }
        }
        on_stack.erase(key);
        return idx;
    };

    // The entry keeps its file stem as its output name (so single-file builds
    // are unchanged); dependencies get an import-path-derived relpath above.
    g.entry = load(input, input.stem().string());
    return g;
}

// A unit's dotted `module` path ("util.math"), or empty if it declares none.
std::string module_path_of(const ast::CompilationUnit& u) {
    if (u.module == nullptr) {
        return {};
    }
    std::string dotted;
    for (const auto& seg : u.module->path) {
        if (!dotted.empty()) {
            dotted += '.';
        }
        dotted += seg;
    }
    return dotted;
}

// A unit's C++ namespace ("util::math"), or empty if it declares no module.
std::string module_namespace_of(const ast::CompilationUnit& u) {
    if (u.module == nullptr) {
        return {};
    }
    std::string ns;
    for (const auto& seg : u.module->path) {
        if (!ns.empty()) {
            ns += "::";
        }
        ns += seg;
    }
    return ns;
}

// §5 — build the importer-side map the emitter uses to fully-qualify a
// computed/inferred imported nominal: every top-level struct/enum/protocol/
// opaque decl of every *other* module unit, keyed by its decl pointer (the
// same pointer a sema type's `nominal_decl()` carries), mapped to that unit's
// C++ namespace. The current unit `self` is excluded so its own types stay
// bare; module-less units (global scope) contribute nothing.
std::unordered_map<const ast::Decl*, std::string> imported_qualifiers_for(const ModuleGraph& g,
                                                                          std::size_t self) {
    std::unordered_map<const ast::Decl*, std::string> q;
    for (std::size_t j = 0; j < g.units.size(); ++j) {
        if (j == self) {
            continue;
        }
        std::string ns = module_namespace_of(*g.units[j]);
        if (ns.empty()) {
            continue;
        }
        for (const auto& d : g.units[j]->decls) {
            switch (d->kind) {
            case ast::NodeKind::Struct:
            case ast::NodeKind::Enum:
            case ast::NodeKind::Protocol:
            case ast::NodeKind::Opaque:
                q[d.get()] = ns;
                break;
            default:
                break;
            }
        }
    }
    return q;
}

// Dependency-first ordering of the units in `g` (post-order DFS over deps), so
// a module is resolved — and its exports harvested — before any importer.
std::vector<std::size_t> topo_order(const ModuleGraph& g) {
    std::vector<std::size_t> order;
    std::vector<bool> seen(g.units.size(), false);
    std::function<void(std::size_t)> visit = [&](std::size_t i) {
        if (seen[i]) {
            return;
        }
        seen[i] = true;
        for (int d : g.deps[i]) {
            visit(static_cast<std::size_t>(d));
        }
        order.push_back(i);
    };
    for (std::size_t i = 0; i < g.units.size(); ++i) {
        visit(i);
    }
    return order;
}

}  // namespace

int run_build(const BuildOptions& opts, std::ostream& out, std::ostream& err) {
    diag::SourceManager sm;
    diag::DiagnosticReporter rep(sm);
    namespace fs = std::filesystem;

    // §8 content-hashed @embed manifest setup. At most one of enforce / emit.
    EmbedManifest embed_mf;
    if (!opts.embed_manifest.empty() && !opts.emit_embed_manifest.empty()) {
        err << "vestra: --embed-manifest and --emit-embed-manifest are mutually exclusive\n";
        return 2;
    }
    if (!opts.embed_manifest.empty()) {
        embed_mf.mode = EmbedManifest::Mode::Enforce;
        if (!load_embed_manifest(opts.embed_manifest, embed_mf, err)) {
            return 1;
        }
    } else if (!opts.emit_embed_manifest.empty()) {
        embed_mf.mode = EmbedManifest::Mode::Emit;
    }

    // §5 multi-file: load the entry and every transitively-imported module,
    // resolving imports against the entry dir then any `-I` roots.
    ModuleGraph graph = load_module_graph(opts.input, sm, rep, err, opts.import_paths);
    if (graph.entry < 0) {
        return 1;
    }
    if (opts.backend != "cpp" && opts.backend != "llvm") {
        err << "vestra: unknown backend '" << opts.backend << "' (expected cpp or llvm)\n";
        return 2;
    }
    auto& units = graph.units;
    auto& files = graph.files;
    auto& deps = graph.deps;
    auto& relpaths = graph.relpaths;
    const int entry = graph.entry;
    if (opts.dump_tokens) {
        diag::FileId fid = sm.load_file(opts.input);
        for (const auto& t : lex::Lexer(sm, fid, rep).tokenize()) {
            out << "  " << lex::spelling(t.kind) << "  '" << t.lexeme << "'\n";
        }
    }

    // §12.4 / §5: expand declaration macros and fold extensions on every unit
    // before any resolution (so an importer collecting a dependency's decls
    // sees them in fully-lowered form).
    for (auto& u : units) {
        sema::expand_declaration_macros(*u, rep);
        sema::fold_extensions(*u);
    }
    if (opts.dump_ast) {
        ast::Printer pr;
        pr.print_to(out, *units[static_cast<std::size_t>(entry)]);
    }
    if (rep.has_errors()) {
        rep.render_to(err);
        return 1;
    }

    const sema::TargetContext target_ctx{opts.target, opts.target_features, opts.no_libc,
                                         opts.profile};
    if (!opts.emit_only) {
        fs::create_directories(opts.out_dir);
    }

    // §5 one TypeArena for the whole build, so a type computed while resolving a
    // dependency is valid when an importer reuses its exported symbols. Resolve
    // dependency-first; harvest each module's public exports into `store` for
    // its importers to reference (no signature re-derivation).
    sema::TypeArena arena;
    sema::Resolver::ModuleExports store;
    for (std::size_t i : topo_order(graph)) {
        auto& unit = *units[i];
        sema::Resolver resolver(unit,
                                arena,
                                rep,
                                make_embed_reader(files[i].parent_path(), &embed_mf, err),
                                target_ctx);
        sema::Resolver::ModuleExports visible;
        for (int d : deps[i]) {
            const std::string dep_mod = module_path_of(*units[static_cast<std::size_t>(d)]);
            if (auto it = store.find(dep_mod); it != store.end()) {
                visible[dep_mod] = it->second;
            }
        }
        resolver.set_module_exports(std::move(visible));
        if (!opts.skip_check) {
            resolver.resolve();
            if (rep.has_errors()) {
                rep.render_to(err);
                return 1;
            }
            sema::OwnershipChecker ownership(unit, resolver.resolution(), rep);
            ownership.check();
            resolver.resolution_mut().set_moves(ownership.take_moves());
            sema::ExclusivityChecker exclusivity(unit, resolver.resolution(), rep);
            exclusivity.check();
            sema::CapabilityChecker capability(unit, resolver.resolution(), rep);
            capability.check();
            sema::EscapeChecker escape(unit, resolver.resolution(), rep);
            escape.check();
            if (rep.has_errors()) {
                rep.render_to(err);
                return 1;
            }
            // Harvest this module's public exports for its importers (later in
            // topo order). Symbols are copied; their types live in the shared
            // arena, which outlives the build.
            if (auto mod = module_path_of(unit); !mod.empty()) {
                store[mod] = resolver.public_exports();
            }
        }

        if (opts.backend == "llvm") {
            if (opts.skip_check) {
                err << "vestra: --backend=llvm needs sema; drop --skip-check\n";
                return 2;
            }
            if (opts.no_libc && opts.llvm_checks) {
                err << "vestra: --llvm-checks needs libc (ASan and the leak count); drop "
                       "--no-libc\n";
                return 2;
            }
            auto mod = codegen::lower_to_mir(
                unit, resolver.resolution(), rep,
                codegen::LlvmOptions{opts.profile == "release", opts.llvm_checks, opts.no_libc,
                                     opts.target});
            if (!mod) {
                rep.render_to(err);
                return 1;
            }
            const auto ll = codegen::print_llvm(*mod);
            const auto& basename = relpaths[i];
            if (opts.emit_only) {
                out << "// === " << basename << ".ll ===\n" << ll;
            } else {
                auto lpath = opts.out_dir / (basename + ".ll");
                fs::create_directories(lpath.parent_path());
                std::ofstream l(lpath);
                l << ll;
                out << "wrote " << lpath << "\n";
            }
            continue;
        }
        codegen::CppEmitter emitter(rep, opts.skip_check ? nullptr : &resolver.resolution());
        emitter.set_no_libc(opts.no_libc);
        emitter.set_release(opts.profile == "release");
        emitter.set_imported_qualifiers(imported_qualifiers_for(graph, i));
        // The output relpath (entry = stem; dependency = import path) is also the
        // emitter's `output_basename`, so a unit's `#include "<self>.hpp"` and an
        // importer's `#include "<dep>.hpp"` both spell the same -I-relative path.
        const auto& basename = relpaths[i];
        auto em = emitter.emit(unit, basename);
        if (opts.emit_only) {
            out << "// === " << basename << ".hpp ===\n" << em.header << "\n";
            out << "// === " << basename << ".cpp ===\n" << em.source << "\n";
        } else {
            auto hpath = opts.out_dir / (basename + ".hpp");
            auto cpath = opts.out_dir / (basename + ".cpp");
            fs::create_directories(hpath.parent_path());
            {
                std::ofstream h(hpath);
                h << em.header;
            }
            {
                std::ofstream c(cpath);
                c << em.source;
            }
            out << "wrote " << hpath << "\nwrote " << cpath << "\n";
        }
    }

    rep.render_to(err);
    if (rep.has_errors()) {
        return 1;
    }
    // §8 emit the manifest only after a clean build, so a failed build never
    // leaves a stale/partial manifest behind.
    if (embed_mf.mode == EmbedManifest::Mode::Emit) {
        if (!write_embed_manifest(opts.emit_embed_manifest, embed_mf, err)) {
            return 1;
        }
        out << "wrote " << opts.emit_embed_manifest << " (" << embed_mf.recorded.size()
            << " embed entr" << (embed_mf.recorded.size() == 1 ? "y" : "ies") << ")\n";
    }
    return 0;
}

int run_check(const std::filesystem::path& input,
              std::ostream& out,
              std::ostream& err,
              const std::vector<std::filesystem::path>& import_paths,
              const sema::TargetContext& target) {
    diag::SourceManager sm;
    diag::DiagnosticReporter rep(sm);

    // §5 multi-file: load + check the entry and every imported module, so
    // `check` agrees with `build` on which cross-module references resolve.
    ModuleGraph graph = load_module_graph(input, sm, rep, err, import_paths);
    if (graph.entry < 0) {
        return 1;
    }
    for (auto& u : graph.units) {
        sema::expand_declaration_macros(*u, rep);  // §12.4
        sema::fold_extensions(*u);                 // §5
    }
    if (rep.has_errors()) {
        rep.render_to(err);
        return 1;
    }
    // §5 dependency-first, one shared arena, harvest exports for importers —
    // mirrors run_build so `check` and `build` resolve identically.
    sema::TypeArena arena;
    sema::Resolver::ModuleExports store;
    for (std::size_t i : topo_order(graph)) {
        auto& unit = *graph.units[i];
        sema::Resolver resolver(unit,
                                arena,
                                rep,
                                make_embed_reader(graph.files[i].parent_path(), nullptr, err),
                                target);
        sema::Resolver::ModuleExports visible;
        for (int d : graph.deps[i]) {
            const std::string dep_mod = module_path_of(*graph.units[static_cast<std::size_t>(d)]);
            if (auto it = store.find(dep_mod); it != store.end()) {
                visible[dep_mod] = it->second;
            }
        }
        resolver.set_module_exports(std::move(visible));
        resolver.resolve();
        if (!rep.has_errors()) {
            sema::OwnershipChecker ownership(unit, resolver.resolution(), rep);
            ownership.check();
            resolver.resolution_mut().set_moves(ownership.take_moves());
            sema::ExclusivityChecker exclusivity(unit, resolver.resolution(), rep);
            exclusivity.check();
            sema::CapabilityChecker capability(unit, resolver.resolution(), rep);
            capability.check();
            sema::EscapeChecker escape(unit, resolver.resolution(), rep);
            escape.check();
        }
        if (rep.has_errors()) {
            rep.render_to(err);
            return 1;
        }
        if (auto mod = module_path_of(unit); !mod.empty()) {
            store[mod] = resolver.public_exports();
        }
    }
    out << "vestra: " << input.string() << " checked OK\n";
    return 0;
}

int run_fmt(const std::filesystem::path& input, std::ostream& out, std::ostream& err) {
    diag::SourceManager sm;
    diag::FileId fid;
    try {
        fid = sm.load_file(input);
    } catch (const std::exception& ex) {
        err << "vestra: " << ex.what() << "\n";
        return 1;
    }
    diag::DiagnosticReporter rep(sm);
    lex::Lexer lex(sm, fid, rep);
    auto tokens = lex.tokenize();
    parse::Parser parser(tokens, rep);
    auto unit = parser.parse_unit();
    if (rep.has_errors()) {
        rep.render_to(err);
        return 1;
    }
    ast::Printer pr;
    pr.print_to(out, unit);
    return 0;
}

// §12.4 `vestra expand` — pretty-print a source file *after* declaration-macro
// expansion, so a macro author can see exactly what `@name` annotations
// generated (the macro definitions themselves are comptime-only and drop out).
// Like `fmt`, but with the expansion pass in between; runs before sema so the
// output is the program the resolver would then check.
int run_expand(const std::filesystem::path& input, std::ostream& out, std::ostream& err) {
    diag::SourceManager sm;
    diag::FileId fid;
    try {
        fid = sm.load_file(input);
    } catch (const std::exception& ex) {
        err << "vestra: " << ex.what() << "\n";
        return 1;
    }
    diag::DiagnosticReporter rep(sm);
    lex::Lexer lex(sm, fid, rep);
    auto tokens = lex.tokenize();
    parse::Parser parser(tokens, rep);
    auto unit = parser.parse_unit();
    sema::expand_declaration_macros(unit, rep);  // §12.4
    sema::fold_extensions(unit);                 // §5 — show the lowered form
    if (rep.has_errors()) {
        rep.render_to(err);
        return 1;
    }
    ast::Printer pr;
    pr.print_to(out, unit);
    return 0;
}

// §14.12.3 sysreg audit walker. Recursively walks the unit's decls
// looking for `Sysreg.<name>.{read|write}(...)` calls; for each site,
// prints `<file>:<line>:<col>: Sysreg.<name>.<op> [barrier:{yes|no}]`.
// The barrier flag fires when the name is in the gated set
// (sctlr_el1 / vbar_el1 / ttbr0_el1) AND the enclosing function isn't
// carrying @no_auto_barrier — same logic as the codegen-side
// dispatch.
namespace {

struct SysregAuditor {
    const diag::SourceManager& sm;
    std::ostream& out;
    bool in_no_auto_barrier = false;

    void walk_unit(const ast::CompilationUnit& unit) {
        for (const auto& d : unit.decls) {
            if (d != nullptr) {
                walk_decl(*d);
            }
        }
    }

    void walk_decl(const ast::Decl& d) {
        if (d.kind == ast::NodeKind::Func) {
            const auto& f = static_cast<const ast::FuncDecl&>(d);
            const bool prev = in_no_auto_barrier;
            for (const auto& a : f.attributes) {
                if (a.name == "no_auto_barrier") {
                    in_no_auto_barrier = true;
                    break;
                }
            }
            if (f.body != nullptr) {
                walk_expr(*f.body);
            }
            in_no_auto_barrier = prev;
        }
    }

    void walk_expr(const ast::Expr& e) {
        if (e.kind == ast::NodeKind::CallExpr) {
            const auto& c = static_cast<const ast::CallExpr&>(e);
            if (c.callee != nullptr && c.callee->kind == ast::NodeKind::MemberExpr) {
                const auto& mem = static_cast<const ast::MemberExpr&>(*c.callee);
                if ((mem.member == "read" || mem.member == "write") && mem.base != nullptr
                    && mem.base->kind == ast::NodeKind::MemberExpr) {
                    const auto& bm = static_cast<const ast::MemberExpr&>(*mem.base);
                    if (bm.base != nullptr && bm.base->kind == ast::NodeKind::IdentExpr) {
                        const auto& root = static_cast<const ast::IdentExpr&>(*bm.base);
                        if (root.name == "Sysreg") {
                            emit_record(e.range, bm.member, mem.member);
                        }
                    }
                }
            }
            if (c.callee) {
                walk_expr(*c.callee);
            }
            for (const auto& a : c.args) {
                if (a.value) {
                    walk_expr(*a.value);
                }
            }
            return;
        }
        if (e.kind == ast::NodeKind::BlockExpr) {
            const auto& b = static_cast<const ast::BlockExpr&>(e);
            for (const auto& s : b.stmts) {
                if (s != nullptr) {
                    walk_stmt(*s);
                }
            }
            return;
        }
        if (e.kind == ast::NodeKind::IfExpr) {
            const auto& i = static_cast<const ast::IfExpr&>(e);
            if (i.cond) {
                walk_expr(*i.cond);
            }
            if (i.then_branch) {
                walk_expr(*i.then_branch);
            }
            if (i.else_branch) {
                walk_expr(*i.else_branch);
            }
            return;
        }
        if (e.kind == ast::NodeKind::MemberExpr) {
            const auto& m = static_cast<const ast::MemberExpr&>(e);
            if (m.base) {
                walk_expr(*m.base);
            }
            return;
        }
        if (e.kind == ast::NodeKind::BinaryExpr) {
            const auto& b = static_cast<const ast::BinaryExpr&>(e);
            if (b.lhs) {
                walk_expr(*b.lhs);
            }
            if (b.rhs) {
                walk_expr(*b.rhs);
            }
            return;
        }
        // Other expression shapes (literals, idents, …) carry no nested
        // call sites we need to visit for the v0.5 sysreg audit.
    }

    void walk_stmt(const ast::Stmt& s) {
        switch (s.kind) {
        case ast::NodeKind::ExprStmt: {
            const auto& es = static_cast<const ast::ExprStmt&>(s);
            if (es.expr) {
                walk_expr(*es.expr);
            }
            break;
        }
        case ast::NodeKind::LetStmt: {
            const auto& l = static_cast<const ast::LetStmt&>(s);
            if (l.value) {
                walk_expr(*l.value);
            }
            break;
        }
        case ast::NodeKind::VarStmt: {
            const auto& v = static_cast<const ast::VarStmt&>(s);
            if (v.value) {
                walk_expr(*v.value);
            }
            break;
        }
        case ast::NodeKind::ReturnStmt: {
            const auto& r = static_cast<const ast::ReturnStmt&>(s);
            if (r.value) {
                walk_expr(*r.value);
            }
            break;
        }
        case ast::NodeKind::AssignStmt: {
            const auto& a = static_cast<const ast::AssignStmt&>(s);
            if (a.target) {
                walk_expr(*a.target);
            }
            if (a.value) {
                walk_expr(*a.value);
            }
            break;
        }
        case ast::NodeKind::WithStmt: {
            const auto& w = static_cast<const ast::WithStmt&>(s);
            for (const auto& b : w.bindings) {
                if (b.value) {
                    walk_expr(*b.value);
                }
            }
            if (w.body) {
                walk_expr(*w.body);
            }
            break;
        }
        default:
            break;
        }
    }

    void emit_record(diag::SourceRange range, std::string_view name, std::string_view op) {
        auto lc = sm.line_col(range.begin);
        auto path = sm.name(range.begin.file);
        // §14.12.3 the same gated set codegen uses (the target table).
        const bool is_gated_write = (op == "write") && sema::sysreg_write_is_gated(name);
        const bool barrier = is_gated_write && !in_no_auto_barrier;
        out << path << ":" << lc.line << ":" << lc.col << ": Sysreg." << name << "." << op
            << " [barrier:" << (barrier ? "yes" : "no") << "]\n";
    }
};

// §15.5 no_libc audit walker. Enumerates every `@extern + @symbol`
// declaration in the unit so a freestanding profile can prove no
// external symbol slipped in undeclared. Each finding emits one line
// `<file>:<line>:<col>: extern <symbol-name> [conv:<calling-conv>]`.
// A zero-finding pass under `profile.freestanding.no_libc = true` is
// the build-time proof §15.5 calls for.
struct NoLibcAuditor {
    const diag::SourceManager& sm;
    std::ostream& out;

    void walk_unit(const ast::CompilationUnit& unit) {
        for (const auto& d : unit.decls) {
            if (d == nullptr) {
                continue;
            }
            if (d->kind == ast::NodeKind::Func) {
                emit_for_attrs(d->range, static_cast<const ast::FuncDecl&>(*d).attributes);
            } else if (d->kind == ast::NodeKind::Static) {
                emit_for_attrs(d->range, static_cast<const ast::StaticDecl&>(*d).attributes);
            }
        }
    }

    void emit_for_attrs(diag::SourceRange decl_range, const std::vector<ast::Attribute>& attrs) {
        // The audit is interested in declarations that *create* an
        // external symbol entry: either an `@extern("conv")` that
        // names the calling convention or a `@symbol("name")` that
        // pins the link-time name. Either by itself produces an
        // external symbol; both together is the common kernel
        // shape (e.g., `@extern("C") @symbol("__stack_chk_guard")`).
        std::string_view symbol;
        std::string_view conv;
        diag::SourceRange site = decl_range;
        for (const auto& a : attrs) {
            if (a.name == "symbol" && a.predicate != nullptr
                && a.predicate->kind == ast::NodeKind::StringLit) {
                symbol = static_cast<const ast::StringLit&>(*a.predicate).text;
                site = a.range;
            } else if (a.name == "extern" && a.predicate != nullptr
                       && a.predicate->kind == ast::NodeKind::StringLit) {
                conv = static_cast<const ast::StringLit&>(*a.predicate).text;
                site = a.range;
            }
        }
        if (symbol.empty() && conv.empty()) {
            return;
        }
        auto lc = sm.line_col(site.begin);
        auto path = sm.name(site.begin.file);
        out << path << ":" << lc.line << ":" << lc.col << ": extern ";
        if (!symbol.empty()) {
            out << symbol;
        } else {
            out << "(unnamed)";
        }
        if (!conv.empty()) {
            out << " [conv:" << conv << "]";
        }
        out << "\n";
    }
};

// §6 safety-audit walker. Enumerates every site that grants an *unsafe*
// capability — RawMemory / Asm / Mmio / Extern, the low-level rows whose discharges
// bypass the safe model — through a function's `using` row or a `with` block,
// and reports whether a `// Safety:` comment justifies it. Each finding is
// `<file>:<line>:<col>: unsafe <Cap> [safety:{yes|no}]`. A pass with zero
// `safety:no` is the spec's audit trail: every unsafe grant is documented.
struct SafetyAuditor {
    const diag::SourceManager& sm;
    std::ostream& out;
    std::vector<std::string_view> lines;  // 1-based: lines[L-1] is source line L

    static bool is_unsafe_cap(std::string_view name) {
        // §14: the four unsafe capabilities.
        return name == "RawMemory" || name == "Asm" || name == "Mmio" || name == "Extern";
    }

    static std::string_view trim(std::string_view s) {
        const auto* ws = " \t\r";
        auto b = s.find_first_not_of(ws);
        if (b == std::string_view::npos) {
            return {};
        }
        auto e = s.find_last_not_of(ws);
        return s.substr(b, e - b + 1);
    }

    // The capability name of an AST type (a `NamedType`'s first path segment).
    static std::string_view cap_name(const ast::Type& t) {
        if (t.kind != ast::NodeKind::NamedType) {
            return {};
        }
        const auto& n = static_cast<const ast::NamedType&>(t);
        return n.path.empty() ? std::string_view{} : std::string_view{n.path.front()};
    }

    void walk_unit(const ast::CompilationUnit& unit) {
        // Find the unit's source file from the module decl, else the first
        // top-level decl. Never call sm.source on an invalid id (it throws).
        diag::FileId fid = diag::FileId::Invalid;
        if (unit.module != nullptr) {
            fid = unit.module->range.begin.file;
        } else if (!unit.decls.empty() && unit.decls.front() != nullptr) {
            fid = unit.decls.front()->range.begin.file;
        }
        if (fid == diag::FileId::Invalid) {
            return;
        }
        std::string_view src = sm.source(fid);
        for (std::size_t off = 0, start = 0; off <= src.size(); ++off) {
            if (off == src.size() || src[off] == '\n') {
                lines.push_back(src.substr(start, off - start));
                start = off + 1;
            }
        }
        for (const auto& d : unit.decls) {
            if (d != nullptr) {
                walk_decl(*d);
            }
        }
    }

    void walk_decl(const ast::Decl& d) {
        switch (d.kind) {
        case ast::NodeKind::Func:
            walk_func(static_cast<const ast::FuncDecl&>(d));
            break;
        case ast::NodeKind::Struct:
            for (const auto& m : static_cast<const ast::StructDecl&>(d).methods) {
                if (m != nullptr) {
                    walk_decl(*m);
                }
            }
            break;
        case ast::NodeKind::Enum:
            for (const auto& m : static_cast<const ast::EnumDecl&>(d).methods) {
                if (m != nullptr) {
                    walk_decl(*m);
                }
            }
            break;
        case ast::NodeKind::Extension:
            for (const auto& m : static_cast<const ast::ExtensionDecl&>(d).members) {
                if (m != nullptr) {
                    walk_decl(*m);
                }
            }
            break;
        default:
            break;
        }
    }

    void walk_func(const ast::FuncDecl& f) {
        for (const auto& cap : f.effects.using_caps) {
            if (cap != nullptr && is_unsafe_cap(cap_name(*cap))) {
                emit_record(f.range, cap_name(*cap));
            }
        }
        if (f.body != nullptr) {
            walk_expr(*f.body);
        }
    }

    void walk_expr(const ast::Expr& e) {
        switch (e.kind) {
        case ast::NodeKind::BlockExpr:
            for (const auto& s : static_cast<const ast::BlockExpr&>(e).stmts) {
                if (s != nullptr) {
                    walk_stmt(*s);
                }
            }
            break;
        case ast::NodeKind::IfExpr: {
            const auto& i = static_cast<const ast::IfExpr&>(e);
            if (i.then_branch) {
                walk_expr(*i.then_branch);
            }
            if (i.else_branch) {
                walk_expr(*i.else_branch);
            }
            break;
        }
        case ast::NodeKind::MatchExpr:
            for (const auto& arm : static_cast<const ast::MatchExpr&>(e).arms) {
                if (arm.body) {
                    walk_expr(*arm.body);
                }
            }
            break;
        default:
            break;
        }
    }

    void walk_stmt(const ast::Stmt& s) {
        switch (s.kind) {
        case ast::NodeKind::WithStmt: {
            const auto& w = static_cast<const ast::WithStmt&>(s);
            for (const auto& b : w.bindings) {
                if (b.cap_type != nullptr && is_unsafe_cap(cap_name(*b.cap_type))) {
                    emit_record(w.range, cap_name(*b.cap_type));
                }
            }
            if (w.body) {
                walk_expr(*w.body);
            }
            break;
        }
        case ast::NodeKind::ExprStmt:
            walk_expr(*static_cast<const ast::ExprStmt&>(s).expr);
            break;
        case ast::NodeKind::WhileStmt:
            if (auto* b = static_cast<const ast::WhileStmt&>(s).body.get()) {
                walk_expr(*b);
            }
            break;
        case ast::NodeKind::ForStmt:
            if (auto* b = static_cast<const ast::ForStmt&>(s).body.get()) {
                walk_expr(*b);
            }
            break;
        default:
            break;
        }
    }

    // True when a `// Safety:` comment precedes the site's line, skipping blank
    // lines, attribute lines (`@…`), and other comment lines in between.
    bool has_safety_comment(std::uint32_t line) const {
        for (int L = static_cast<int>(line) - 1; L >= 1; --L) {
            std::string_view t = trim(lines[static_cast<std::size_t>(L - 1)]);
            if (t.empty() || t.starts_with("@")) {
                continue;
            }
            if (t.starts_with("//")) {
                std::string_view body = trim(t.substr(2));
                if (body.starts_with("Safety:")) {
                    return true;
                }
                continue;  // some other comment — keep scanning upward
            }
            return false;  // hit code / a declaration — stop
        }
        return false;
    }

    void emit_record(diag::SourceRange range, std::string_view cap) {
        auto lc = sm.line_col(range.begin);
        out << sm.name(range.begin.file) << ":" << lc.line << ":" << lc.col << ": unsafe " << cap
            << " [safety:" << (has_safety_comment(lc.line) ? "yes" : "no") << "]\n";
    }
};

}  // namespace

int run_audit(const AuditOptions& opts, std::ostream& out, std::ostream& err) {
    diag::SourceManager sm;
    diag::FileId fid;
    try {
        fid = sm.load_file(opts.input);
    } catch (const std::exception& ex) {
        err << "vestra: " << ex.what() << "\n";
        return 1;
    }
    diag::DiagnosticReporter rep(sm);
    lex::Lexer lex(sm, fid, rep);
    auto tokens = lex.tokenize();
    parse::Parser parser(tokens, rep);
    auto unit = parser.parse_unit();
    if (rep.has_errors()) {
        rep.render_to(err);
        return 1;
    }
    if (opts.sysreg) {
        SysregAuditor a{sm, out};
        a.walk_unit(unit);
    }
    if (opts.no_libc) {
        NoLibcAuditor a{sm, out};
        a.walk_unit(unit);
    }
    if (opts.safety) {
        SafetyAuditor a{sm, out, {}};
        a.walk_unit(unit);
    }
    return 0;
}

}  // namespace vestra::driver
