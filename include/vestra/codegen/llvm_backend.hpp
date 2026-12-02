// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 James Kane

#pragma once

// The LLVM backend (ROADMAP, "The next phase: lower to LLVM IR"): a checked
// compilation unit is lowered to the mid-level IR (mir.hpp), and the IR is
// printed as textual LLVM IR (`.ll`) for clang / llc to compile.
//
// It covers a growing subset of the language. A construct outside the subset
// is reported as an error ("the LLVM backend doesn't lower ... yet") rather
// than lowered approximately: the backend never emits code whose meaning it
// hasn't pinned.

#include "vestra/ast/nodes.hpp"
#include "vestra/codegen/mir.hpp"
#include "vestra/diag/diagnostic.hpp"
#include "vestra/sema/resolver.hpp"

#include <optional>
#include <string>

namespace vestra::codegen {

struct LlvmOptions {
    // `--profile=release`: integer `+ - *`, unary `-` and `MIN / -1` wrap
    // instead of panicking (§4).
    bool release = false;
    // A test build (`--llvm-checks`): ASan on every function, and a leak
    // check of the runtime's heap allocations at exit.
    bool checked = false;
    // §15.5 `--no-libc`: the freestanding profile. Nothing from libc: a
    // panic calls the `@panic_handler` (if the unit has one) and parks the
    // CPU, and `abort()` parks it.
    bool no_libc = false;
    // `--target=ARCH` (aarch64, x86_64, riscv64), or empty for the host:
    // the module's target triple when freestanding, and the instruction
    // that parks the CPU.
    std::string target;
};

// Lowers one checked unit. Returns nothing (with errors on `rep`) when the
// unit uses something the backend doesn't lower yet.
[[nodiscard]] std::optional<mir::Module> lower_to_mir(const ast::CompilationUnit& unit,
                                                      const sema::Resolution& resolution,
                                                      diag::DiagnosticReporter& rep,
                                                      const LlvmOptions& opts);

// Prints a module as textual LLVM IR. Output depends only on the module, in
// declaration order, so it is reproducible.
[[nodiscard]] std::string print_llvm(const mir::Module& module);

}  // namespace vestra::codegen
