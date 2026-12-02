// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 James Kane

#pragma once

#include "vestra/ast/nodes.hpp"
#include "vestra/diag/diagnostic.hpp"
#include "vestra/sema/resolver.hpp"

#include <iosfwd>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace vestra::codegen {

// What the emitter writes for one Vestra source file.
struct EmittedUnit {
    std::string header;  // .hpp — types, function declarations
    std::string source;  // .cpp — function bodies, statics
};

// Translate a parsed Vestra compilation unit to C++26.
//
// The emitter is intentionally simple: it walks the AST and writes
// approximately what each construct would look like in idiomatic Modern C++.
// Coverage is the §13.x scope (primitives, control flow, simple funcs); more
// advanced constructs (capabilities, generics, ownership) emit a
// `#error "Vestra: unsupported construct — ..."` line plus a diagnostic so
// the gap is visible in both the build and the compiler log.
class CppEmitter {
public:
    // `resolution` is optional — when null, the emitter falls back to its
    // resolver-free behaviour (and so e.g. enum case access via `Color.red`
    // is emitted naively). When supplied, enum cases, member access, and
    // match scrutinees lower correctly.
    explicit CppEmitter(diag::DiagnosticReporter& reporter,
                        const sema::Resolution* resolution = nullptr)
        : reporter_(&reporter), resolution_(resolution) {}

    // §A10 (§15.5) freestanding profile marker. When set, the
    // generated header opens with a `// vestra: no_libc = true`
    // comment so downstream link checkers (and the v0.6
    // `vestra audit --no-libc` enumerator) can see the contract.
    void set_no_libc(bool v) { no_libc_ = v; }
    // §4 `--profile=release`: integer `+ - *` wrap instead of trapping, so
    // the prelude is built with VESTRA_RELEASE.
    void set_release(bool v) { release_ = v; }

    // §5 multi-file: hand the emitter a map from each *imported* module's
    // public nominal decl (struct/enum/protocol/opaque) to its C++ namespace
    // ("util::math"). emit_sema_type uses it to spell a computed/inferred
    // imported type fully-qualified (`util::math::Pair`) instead of relying on
    // a `using namespace dep;`. The current unit's own decls are deliberately
    // absent, so they still emit bare. Empty for a single-file build.
    void set_imported_qualifiers(std::unordered_map<const ast::Decl*, std::string> q) {
        imported_qualifiers_ = std::move(q);
    }

    [[nodiscard]] EmittedUnit emit(const ast::CompilationUnit& unit,
                                   std::string_view output_basename);

private:
    void emit_decl(std::ostream& hdr, std::ostream& src, const ast::Decl& d);
    // §14.5.3 a `static [N]@interrupt(T)` under --no-libc on aarch64: the
    // vector table itself, as compiler-emitted code (true when handled).
    bool emit_vector_table(std::ostream& hdr, std::ostream& src, const ast::StaticDecl& s);
    std::string module_label_;  // the unit's module path, `_`-joined (symbol prefixes)
    void emit_func(std::ostream& hdr, std::ostream& src, const ast::FuncDecl& f);
    // §11 — append a trailing `co_return;` to a void async function body
    // when needed so it is a C++20 coroutine.
    void
    emit_async_void_coreturn(std::ostream& os, const ast::FuncDecl& f, const ast::BlockExpr& blk);
    void
    emit_unit_throws_return(std::ostream& os, const ast::FuncDecl& f, const ast::BlockExpr& blk);
    static bool is_unit_result(const ast::FuncDecl& f);
    // §8 a statement-position `match` whose arms leave it (`return`, or a
    // `break` / `continue` aimed outside it): lowered to real statements, an
    // if-chain with arm-local bindings, so the jump leaves the function or
    // loop and not a lambda (F18).
    [[nodiscard]] static bool match_arms_escape(const ast::MatchExpr& m);
    void emit_match_stmt(std::ostream& os, const ast::MatchExpr& m);
    int match_stmt_counter_ = 0;
    // §A12 a closure written where a function type is expected (a `let`
    // annotated with one, or an argument to a function-typed parameter)
    // becomes a C function pointer: a capture-free `[]` lambda with the
    // pointer's parameter types. Set just before emitting such a closure.
    bool closure_to_fn_ptr_ = false;
    [[nodiscard]] bool closure_captures(const ast::ClosureExpr& cx) const;
    // The Vestra function a call resolves to (free function or struct method).
    [[nodiscard]] const ast::FuncDecl* callee_decl(const ast::CallExpr& c) const;
    // §19.6 `if let x = place` over a linear payload borrows the place's
    // value: x binds by reference instead of copying the Optional (F17).
    [[nodiscard]] bool if_let_borrows(const ast::IfExpr& i) const;
    // §14.4 an asm statement, as GCC/Clang extended (or basic) asm.
    void emit_asm(std::ostream& os, const ast::AsmStmt& a, int indent);
    static bool is_never_result(const ast::FuncDecl& f);
    bool is_unit_typed(const ast::Expr& e) const;
    void emit_forward_type(std::ostream& os, const ast::Decl& d);
    void emit_enum_method(std::ostream& hdr, std::ostream& src, const ast::EnumDecl& e,
                          const ast::FuncDecl& m);
    bool emit_enum_method_call(std::ostream& os, const ast::CallExpr& c);
    bool in_enum_method_ = false;  // §6 `self` is a parameter, not `*this`
    [[nodiscard]] static bool hoists_prototype(const ast::FuncDecl& f);
    // §15 a generic function's template prototype is hoisted the same way, so
    // a header body (a method, another template) may call a later one.
    [[nodiscard]] static bool hoists_template_prototype(const ast::FuncDecl& f);
    bool template_prototype_only_ = false;  // emit_func writes the declaration only
    void emit_struct(std::ostream& hdr, const ast::StructDecl& s);
    void emit_deinit_members(std::ostream& hdr, const ast::StructDecl& s);
    void emit_enum(std::ostream& hdr, const ast::EnumDecl& e);
    // §12.3 derive(Hash): emit a `template <> struct std::hash<Q::T>`
    // specialization after the user's namespace closes. `qual_prefix`
    // is the `Q::` part (or empty if the unit has no module decl).
    void emit_hash_spec(std::ostream& os, const ast::StructDecl& s, std::string_view qual_prefix);
    // §12.3 derive(Hash) for a payloaded enum. The body visits the
    // variant, seeds the hash with the alt index (so different cases
    // with equal payload bytes don't collide), and combines each
    // payload field via the same boost-style combine the struct path
    // uses. Bare enums don't need an emitted spec — the standard
    // library already provides `std::hash<E>` for enum types.
    void
    emit_hash_spec_enum(std::ostream& os, const ast::EnumDecl& e, std::string_view qual_prefix);
    // §12.3 derive(Debug): emit a `template <> struct std::formatter<Q::T>`
    // specialization at global scope so `std::format("{}", v)` /
    // `std::println("{}", v)` render the value structurally. Three
    // shapes — struct, bare enum class, sum-type-variant enum.
    void emit_debug_spec_struct(std::ostream& os,
                                const ast::StructDecl& s,
                                std::string_view qual_prefix);
    void
    emit_debug_spec_enum(std::ostream& os, const ast::EnumDecl& e, std::string_view qual_prefix);
    // §3 derive(Hash) / derive(Debug | Display) for an opaque newtype.
    // Both specs delegate to the underlying T's std::hash /
    // std::formatter, through a `static_cast<T>(q)`. Rendered shape is
    // `Q(value)` — keeps the nominal identity visible alongside the
    // underlying value.
    void
    emit_hash_spec_opaque(std::ostream& os, const ast::OpaqueDecl& o, std::string_view qual_prefix);
    void emit_debug_spec_opaque(std::ostream& os,
                                const ast::OpaqueDecl& o,
                                std::string_view qual_prefix);

    void emit_block(std::ostream& os, const ast::BlockExpr& b, int indent);
    // §19 a `sink` parameter whose destruction runs a `deinit` (a struct
    // with one, or a struct or enum holding one): the callee owns it, so it
    // moves into a local at the top of the body (the parameter itself is a
    // T&& named __vstr_sink_<name>), and is destroyed when the callee ends.
    [[nodiscard]] bool runs_deinit(const ast::Type* t, int depth = 0) const;
    void emit_sink_prologue(std::ostream& os, const std::vector<ast::Param>& params, int indent);
    // Written by emit_block right after its `{` (a method's sink prologue).
    std::string block_prologue_;
    void emit_stmt(std::ostream& os, const ast::Stmt& s, int indent);
    void emit_expr(std::ostream& os, const ast::Expr& e);
    // §10 move-on-consume: emit `e`, wrapping it in std::move when `e` is a
    // move-only-typed lvalue (a copy would be a compile error / a needless deep
    // copy). Used at by-value sites — let/var initializers, tuple-literal
    // elements, struct/enum-case construction args. The ownership checker has
    // already verified the value is not used after this consume, so the move is
    // sound; for a read (const-ref) position a std::move'd xvalue still binds, so
    // restricting this to by-value sites keeps borrows untouched.
    void emit_value(std::ostream& os, const ast::Expr& e);
    [[nodiscard]] bool is_move_only(sema::TypePtr t) const;
    [[nodiscard]] bool ast_type_is_move_only(const ast::Type& t) const;
    void compute_move_only_types();
    [[nodiscard]] static bool is_lvalue_expr(const ast::Expr& e) noexcept;
    void emit_match(std::ostream& os, const ast::MatchExpr& m);
    // §8 — write the explicit return type for a match-lowering lambda: the
    // match's resolved result type, so each arm converts to one common type
    // (a bare `int` literal arm beside an `intptr_t` arm would otherwise give
    // the lambda / std::visit inconsistent per-arm return types). Falls back to
    // `auto` for a Unit / Never / unresolved match (a statement-position match,
    // where void deduction is already consistent).
    void emit_match_result_type(std::ostream& os, const ast::MatchExpr& m);
    // §11 `select { … }` — lower to an IIFE that takes the first arm whose
    // Future event is ready (always, in the synchronous v0.5 model), binds
    // the value, and runs the body; default / std::unreachable otherwise.
    void emit_select(std::ostream& os, const ast::SelectExpr& sel);
    // §17.7 match-arm pattern helpers. `emit_pat_predicate` writes a C++
    // expression that returns true when the value spelled by `base`
    // matches the pattern; `emit_pat_bindings` writes the `auto&&
    // name = base;` lines for each binding the pattern introduces.
    // Used by the value-scrutinee if-chain and (predicate only) by the
    // bare-enum OrPat fallback.
    void emit_pat_predicate(std::ostream& os, const ast::Pattern& p, std::string_view base);
    void
    emit_pat_bindings(std::ostream& os, const ast::Pattern& p, std::string_view base, int indent);
    // §17.7 the test a payload sub-pattern makes of the value at `base`, or
    // "" when it always matches; and the bindings below a nested enum pattern.
    std::string payload_pred(const ast::Pattern& p, const std::string& base);
    std::string payload_preds(const ast::EnumPat& ep, const std::string& alt);
    void emit_nested_pat_bindings(std::ostream& os,
                                  const ast::Pattern& p,
                                  const std::string& base,
                                  int indent);
    std::string enum_alt_type(sema::TypePtr t, const ast::EnumDecl& d, std::string_view c);
    // Match over a non-enum scrutinee (integer, bool, string, tuple).
    // Lowers to an IIFE that binds the scrutinee to `__vstr_m` and
    // walks an if/else-if chain over each arm's predicate, with arm
    // bindings emitted inside the matching branch.
    void emit_match_value_scrutinee(std::ostream& os, const ast::MatchExpr& m);
    void emit_type(std::ostream& os, const ast::Type& t);
    // §A12 (§14.6.3) function-pointer-aware "Type name" spelling. C++
    // requires the variable name to be embedded inside the function-
    // pointer parens (`R(*name)(T1, T2)`), not after the type-id; for
    // non-function-pointer types this falls through to `emit_type` +
    // the name. Used at every site that declares a variable / param
    // / field of a function-pointer type.
    // §12.3 derive(Ord): a lexicographic `<` over `fields`, then the
    // other three orderings from `<`.
    void emit_ord_ops(std::ostream& hdr,
                      std::string_view type_name,
                      const std::vector<std::string>& fields);
    void emit_ord_derived(std::ostream& hdr, std::string_view type_name);
    void emit_type_with_name(std::ostream& os,
                             const ast::Type& t,
                             std::string_view name,
                             std::string_view trailing_qual = "");
    // §13 Soa[T] backing type: `std::tuple<std::vector<F0>, std::vector<F1>, …>`,
    // one column per field of the element struct `sd`. Shared by emit_sema_type
    // (struct via the sema type's nominal_decl) and emit_type (struct via the
    // unit's name→struct index).
    void emit_soa_backing(std::ostream& os, const ast::StructDecl& sd);
    // Emit the C++ spelling of a resolver-canonicalized type. Used in a
    // handful of places where the AST type isn't reachable (e.g. the
    // success-T slot of `std::expected<T, E>` for `do { ... } catch
    // (...) { ... }` — T is the do-catch expression's inferred result
    // type, not anything written in the source).
    void emit_sema_type(std::ostream& os, sema::TypePtr t);
    // §5 — emit the `util::math::` namespace prefix when `decl` is an imported
    // nominal (present in imported_qualifiers_); a no-op for the unit's own
    // decls and for single-file builds.
    void emit_nominal_qualifier(std::ostream& os, const ast::Decl* decl);
    // The same prefix as a string (`util::math::`, or empty), for call sites
    // that stream an enum's name inline (`<prefix>No::dead`, F19).
    [[nodiscard]] std::string nominal_prefix(const ast::Decl* decl) const;
    // `::` when this unit is inside a namespace, else empty (see the .cpp).
    [[nodiscard]] std::string_view global_qualifier() const;

    // §9 stmt-position lowering for expressions whose runtime semantics
    // need a statement (a real `return`, an `if/else` chain, etc.). When
    // `return_value` is true the trailing expression of `expr` is the
    // returned value; otherwise it's a discarded side-effect. Handles
    // ThrowExpr, TryExpr::Propagating, IfExpr, BlockExpr, MatchExpr,
    // and falls back to plain `<expr>;` / `return <expr>;` otherwise.
    void emit_stmt_expr(std::ostream& os, const ast::Expr& expr, bool return_value);

    // §9 mid-expression `try` hoisting. A `try EXPR` only escapes
    // cleanly at a statement boundary (a real `return std::unexpected
    // {...};`), so before emitting a statement we walk its expression
    // tree, register every TryExpr-Propagating sub-node, and pre-emit
    // each one as a let-binding of the unwrapped value. emit_expr
    // substitutes the binding name when it later hits the registered
    // TryExpr. The walk skips conditional contexts (IfExpr/MatchExpr
    // branches, short-circuit && / ||) so a hoisted try never runs in a
    // branch that the source program wouldn't have taken.
    //
    // The same machinery is overloaded to hoist a whole IfExpr whose
    // branches contain a propagating try: the conditional becomes a
    // lambda returning `std::expected<T, E>`, and the outer scope
    // unwraps it via the same `if (!r) return std::unexpected{r.error()};`
    // pattern. `node` is widened to `ast::Expr*` to cover that case.
    struct TryHoist {
        const ast::Expr* node;
        std::string name;
    };
    void collect_try_hoists(const ast::Expr& e,
                            std::vector<TryHoist>& out,
                            const std::vector<TryHoist>* exclude = nullptr);
    void collect_stmt_hoists(const ast::Stmt& s, std::vector<TryHoist>& out);
    void emit_try_hoist(std::ostream& os, const TryHoist& h, int indent);
    // Conditional hoist: IfExpr or MatchExpr containing a propagating
    // try. Emits a lambda returning std::expected<T, E> over the body
    // plus the outer propagation check.
    void emit_cond_hoist(std::ostream& os, const TryHoist& h, int indent);
    // §9 statement-form match used inside the conditional hoist's
    // lambda body. Mirrors emit_match's shape (switch for bare enum,
    // if-chain over std::holds_alternative for payloaded enum) but
    // emits each arm body via emit_stmt_expr(..., return_value=true)
    // so propagating tries escape with `return std::unexpected{...}`
    // from the enclosing cond-hoist lambda. No outer IIFE here — the
    // lambda envelope is supplied by emit_cond_hoist.
    void emit_match_in_lambda(std::ostream& os, const ast::MatchExpr& m, int indent);
    // §9 statement-form do/catch-with-where-guard used inside the
    // conditional hoist's lambda body. Emits the inner do-body lambda
    // returning std::expected<T, E>, then the dispatch: success →
    // `return *do_value`, guard-pass → `return CATCH_BODY`, guard-fail
    // → `return std::unexpected{bound_error}` (the propagation path).
    // The outer cond-hoist lambda already has the expected<T, E>
    // return shape, so std::unexpected escapes cleanly.
    void emit_do_catch_in_lambda(std::ostream& os, const ast::DoCatchExpr& dc, int indent);
    const std::string* lookup_try_hoist(const ast::Expr* node) const;

    // True when any sub-expression of `e` (walking into IfExpr branches,
    // MatchExpr arms, BlockExpr trailing positions, …) is a propagating
    // `try`. Used by collect_try_hoists to decide whether to register a
    // conditional hoist for a given IfExpr/MatchExpr.
    [[nodiscard]] bool expr_contains_propagating_try(const ast::Expr& e) const;
    [[nodiscard]] bool stmt_contains_propagating_try(const ast::Stmt& s) const;

    const std::vector<TryHoist>* active_hoists_ = nullptr;
    int hoist_counter_ = 0;
    // §9 self-suppression: while emit_cond_hoist is emitting the body
    // of an IfExpr's IIFE, the IfExpr is its own hoist target — we
    // must not substitute `*name` for it during that emission.
    // lookup_try_hoist consults this and returns nullptr for skip_hoist_.
    const ast::Expr* skip_hoist_ = nullptr;
    // §9 propagation target: the enclosing function's `throws(E)` E type
    // (the AST node — codegen renders it via emit_type). Set at the top
    // of emit_func and restored after; emit_cond_hoist writes it into
    // the lambda's `std::expected<T, E>` return type.
    const ast::Type* current_throws_type_ = nullptr;

    // §6 nested tuple destructuring. C++ structured bindings are
    // single-level, so `let ((a, b), c) = …` needs a sibling-statement
    // hoist: a placeholder name binds the inner tuple in the outer
    // structured binding, then a follow-on `auto [a, b] = placeholder;`
    // unpacks it. `collect_tuple_pat_names` walks one TuplePat level,
    // appending one entry to `names` per element (the real binder name
    // for leaf patterns, a generated placeholder for nested tuple
    // sub-patterns) and recording each nested sub-tuple in `followons`.
    // `emit_tuple_pat_followons` then emits each follow-on as
    // `auto [...] = placeholder;`, recursing for deeper nesting.
    void
    collect_tuple_pat_names(const ast::TuplePat& tp,
                            std::vector<std::string>& names,
                            std::vector<std::pair<std::string, const ast::TuplePat*>>& followons);
    void emit_tuple_pat_followons(
        std::ostream& os,
        const std::vector<std::pair<std::string, const ast::TuplePat*>>& followons,
        int indent);
    int tuple_pat_counter_ = 0;
    // §17.4 the body block of each labeled loop being emitted, and its
    // label: emit_block wraps that body so `continue L` can jump to its end.
    std::unordered_map<const ast::BlockExpr*, std::string> labeled_bodies_;

    void unsupported(std::ostream& os, std::string_view what, diag::SourceRange r);

    static const char* binop_text(ast::BinaryOp op);
    // §17.7 vs C++ precedence: true when `child`, emitted as an operand of
    // a `parent_op` binary operator, must be parenthesized so C++ groups it
    // the way the Vestra tree does (F7: `&`/`^`/`|` bind tighter than the
    // comparisons in Vestra, looser in C++).
    static bool binop_operand_needs_parens(const ast::Expr& child, ast::BinaryOp parent_op,
                                           bool is_rhs);
    static const char* unop_text(ast::UnaryOp op);

    diag::DiagnosticReporter* reporter_;
    const sema::Resolution* resolution_ = nullptr;
    // The unit's module path, for qualifying §12.4 macro-template names.
    std::vector<std::string> module_path_;
    bool no_libc_ = false;
    bool release_ = false;
    // §14.12.3 — true while emitting a function attributed
    // `@no_auto_barrier`. Per-call-site lowering of
    // `Sysreg.X.write(v)` reads this to decide whether to route
    // through the barrier-bearing wrapper or the raw write.
    bool current_no_auto_barrier_ = false;

    // §11 — true while emitting an `async func` body, so a `return` lowers
    // to `co_return` (the function is a C++20 coroutine returning Task<T>).
    bool current_func_is_async_ = false;
    // §19.9 emitting a const / static initializer, which has no block scope
    // for a lazy `??` default to capture from.
    bool global_init_ = false;
    [[nodiscard]] static bool coalesce_is_lazy(const ast::Expr& e);
    [[nodiscard]] static bool may_have_effect(const ast::Expr& e);
    [[nodiscard]] static bool effect_scan(const ast::Expr& e, bool& effect);
    void emit_wrap_operand(std::ostream& os, const ast::Expr& e);
    [[nodiscard]] static bool divisor_is_safe(const ast::Expr& e);

    // §9 — true while emitting the body of a Unit-returning `throws(E)`
    // function (C++ `std::expected<void, E>`). A bare `return` must then
    // carry the success value (`return {};`), and so must the end of the
    // body (F9b). Cleared inside closures, whose `return` is their own.
    bool current_func_unit_throws_ = false;

    // §18.5 — re-entry guard for the string-view→String coercion wrap, so the
    // `std::string(...)` wrap is emitted exactly once around the coerced expr.
    bool in_string_coerce_ = false;
    // §14.9.1 the ordering argument being wrapped in its run-time guard.
    const ast::Expr* in_order_guard_ = nullptr;

    // §12.3 derive layer: a target-type-name → derived-protocol-name
    // index built up front from every `derive(...) for T` top-level
    // decl in the unit. The struct/enum emitters consult this so
    // e.g. `derive(Eq) for Point` injects a defaulted `operator==`
    // into Point's body. Reset each emit() call.
    std::unordered_map<std::string, std::unordered_set<std::string>> derives_by_target_;

    // §5 — imported-nominal → C++ namespace map (see set_imported_qualifiers).
    std::unordered_map<const ast::Decl*, std::string> imported_qualifiers_;

    // §13 — the unit's top-level structs by name, so emit_type can reach a
    // `Soa[Point]` annotation's element fields. Rebuilt each emit() call.
    std::unordered_map<std::string, const ast::StructDecl*> structs_by_name_;

    // §10 — the unit's top-level enums by name (companion to structs_by_name_),
    // so the move-only fixpoint can walk an enum's case payloads.
    std::unordered_map<std::string, const ast::EnumDecl*> enums_by_name_;

    // §10 — nominal struct/enum types whose C++ lowering is non-copyable (they
    // transitively contain a Box → std::unique_ptr). Computed once per emit() by
    // a fixpoint over the decls; consumed by is_move_only.
    std::unordered_set<std::string> move_only_types_;

    // §18 — true when the unit declares a `module`; a module-less `func main()`
    // is the real C++ entry point and captures argc/argv. Set each emit().
    bool unit_has_module_ = false;
};

}  // namespace vestra::codegen
