// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 James Kane

#pragma once

#include "vestra/ast/nodes.hpp"
#include "vestra/diag/diagnostic.hpp"
#include "vestra/sema/comptime.hpp"
#include "vestra/sema/scope.hpp"
#include "vestra/sema/types.hpp"

#include <deque>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vestra::sema {

// The result of name-resolving + type-checking a compilation unit.
//
// The side tables here are append-only: the resolver fills them and consumers
// (codegen, the future ownership checker) read them. AST nodes are not
// modified.
class Resolution {
public:
    [[nodiscard]] TypePtr type_of(const ast::Expr* e) const;
    [[nodiscard]] const Symbol* symbol_of(const ast::Expr* e) const;
    // §12.1 fold result — only expressions the comptime folder could
    // evaluate at compile time get an entry here. Codegen uses it to emit
    // a literal in place of the source expression.
    [[nodiscard]] const ComptimeValue* folded_value(const ast::Expr* e) const;
    // §12.6: was this decl skipped because an `@when(predicate)` on it
    // folded to false? Codegen consults this to keep its emission in
    // lockstep with sema.
    [[nodiscard]] bool is_gated_out(const ast::Decl* d) const;
    // §9 bare `catch NAME` — sema infers the error type from the
    // body's try-calls and stashes it here. Codegen reads this when
    // the DoCatchExpr's AST error_type is null.
    [[nodiscard]] TypePtr do_catch_error_type(const ast::DoCatchExpr* dc) const;

    // §18.5 string-lattice coercion: this expression is a string view
    // (StrConst/Str) flowing into a `String` slot. C++'s std::string(string_view)
    // ctor is explicit, so codegen wraps the expr in `std::string(...)`.
    [[nodiscard]] bool needs_string_coercion(const ast::Expr* e) const;
    void mark_string_coercion(const ast::Expr* e);

    // §19.2 the places the ownership checker found moved (a non-trivial
    // binding passed to `sink`, returned, bound by `let` / `var`, put into a
    // constructor), parentheses stripped. The LLVM backend moves an owned
    // local's value out at these and copies at every other by-value use.
    [[nodiscard]] bool is_move(const ast::Expr* e) const;
    void set_moves(std::unordered_set<const ast::Expr*> moves);

    // §14.9.1 an ordering held in a variable can't be judged at compile
    // time, so codegen checks it where it's used: a load's ordering (which
    // can't release), a store's (which can't acquire), and a CAS call with a
    // non-literal success or failure ordering (checked as a pair).
    enum class OrderingGuard { None, Load, Store };
    [[nodiscard]] OrderingGuard ordering_guard(const ast::Expr* e) const;
    void set_ordering_guard(const ast::Expr* e, OrderingGuard g);
    [[nodiscard]] bool cas_guarded(const ast::CallExpr* c) const;
    void mark_cas_guarded(const ast::CallExpr* c);
    // §18 an enum pattern tested against an optional: `.some(p)` matches a
    // present value (its child against the wrapped value), `.none` an empty one.
    [[nodiscard]] bool is_optional_pattern(const ast::Pattern* p) const;
    // §17.6 a bare name in a match pattern that compares against a value.
    [[nodiscard]] bool is_value_pattern(const ast::Pattern* p) const;
    void mark_value_pattern(const ast::Pattern* p);
    // §17.7 the user enum type an enum pattern matches against.
    [[nodiscard]] TypePtr pattern_type(const ast::Pattern* p) const;
    // §17.6 the Local Symbol a `let NAME` pattern binds (the LLVM backend
    // keys an arm's bindings by it), and the value a bare-name pattern
    // compares against.
    [[nodiscard]] const Symbol* pattern_symbol(const ast::Pattern* p) const;
    void set_pattern_symbol(const ast::Pattern* p, const Symbol* sym);
    void set_pattern_type(const ast::Pattern* p, TypePtr t);
    void mark_optional_pattern(const ast::Pattern* p);

    void set_type(const ast::Expr* e, TypePtr t);
    void set_symbol(const ast::Expr* e, const Symbol* s);
    void set_folded_value(const ast::Expr* e, ComptimeValue v);
    void mark_gated_out(const ast::Decl* d);
    void set_do_catch_error_type(const ast::DoCatchExpr* dc, TypePtr t);
    // §5/§19.6 — the Local Symbol a `let`/`var` statement binds, so the
    // ownership checker can register a linear binding at its declaration
    // (a never-used linear binding must still be flagged as a leak).
    [[nodiscard]] const Symbol* binding_symbol(const ast::Stmt* s) const;
    void set_binding_symbol(const ast::Stmt* s, const Symbol* sym);
    // §5 qualified module reference: a `util.math.add` member chain that
    // resolves to an imported module's export carries the fully-qualified C++
    // name ("util::math::add") so codegen emits the namespaced reference
    // instead of a member access. Empty/absent for ordinary member exprs.
    [[nodiscard]] const std::string* qualified_name_of(const ast::Expr* e) const;
    void set_qualified_name(const ast::Expr* e, std::string name);
    // §10 the views a closure literal captured where it was admitted to (a
    // `map` / `filter` closure the lazy iterator then holds): what an
    // iterator built over it views.
    [[nodiscard]] const std::vector<const Symbol*>* view_captures_of(const ast::Expr* c) const;
    void add_view_capture(const ast::Expr* c, const Symbol* sym);
    // §9 the Local Symbol an `if let NAME = INIT` binds in its then-branch.
    [[nodiscard]] const Symbol* let_symbol(const ast::IfExpr* i) const;
    void set_let_symbol(const ast::IfExpr* i, const Symbol* sym);
    // §9 the Local Symbol a `catch NAME` binds in its handler.
    [[nodiscard]] const Symbol* catch_symbol(const ast::DoCatchExpr* dc) const;
    void set_catch_symbol(const ast::DoCatchExpr* dc, const Symbol* sym);
    // §19.6 the named parameter Symbols a function binds, in order.
    [[nodiscard]] std::vector<const Symbol*> param_symbols(const ast::FuncDecl* f) const;
    void add_param_symbol(const ast::FuncDecl* f, const Symbol* sym);
    // The build's shared arena (member types of imported structs live there;
    // linearity reads them, see vestra/sema/linearity.hpp).
    [[nodiscard]] const TypeArena* types() const noexcept { return types_; }
    void set_types(const TypeArena* t) noexcept { types_ = t; }

private:
    const TypeArena* types_ = nullptr;
    std::unordered_map<const ast::IfExpr*, const Symbol*> let_symbols_;
    std::unordered_map<const ast::DoCatchExpr*, const Symbol*> catch_symbols_;
    std::unordered_map<const ast::FuncDecl*, std::vector<const Symbol*>> param_symbols_;
    std::unordered_map<const ast::Expr*, TypePtr> expr_types_;
    std::unordered_map<const ast::Expr*, const Symbol*> expr_symbols_;
    std::unordered_map<const ast::Expr*, std::string> qualified_names_;
    std::unordered_map<const ast::Expr*, std::vector<const Symbol*>> view_captures_;
    std::unordered_set<const ast::Expr*> string_coercions_;
    std::unordered_set<const ast::Expr*> moves_;
    std::unordered_map<const ast::Expr*, OrderingGuard> ordering_guards_;
    std::unordered_set<const ast::CallExpr*> cas_guarded_;
    std::unordered_set<const ast::Pattern*> optional_patterns_;
    std::unordered_set<const ast::Pattern*> value_patterns_;
    std::unordered_map<const ast::Pattern*, TypePtr> pattern_types_;
    std::unordered_map<const ast::Pattern*, const Symbol*> pattern_symbols_;
    std::unordered_map<const ast::Expr*, ComptimeValue> folded_;
    std::unordered_set<const ast::Decl*> gated_decls_;
    std::unordered_map<const ast::DoCatchExpr*, TypePtr> do_catch_error_;
    std::unordered_map<const ast::Stmt*, const Symbol*> binding_symbols_;
};

// The resolver. Run `.resolve()` once; afterwards `resolution()` carries the
// findings and the reporter carries the diagnostics.
// §A4 (§14.9.4) target-feature context. The resolver consults this
// at every wide-atomic / AtomicTaggedPointer use site to decide
// whether to admit the type. `arch == "host"` is the v0.5 hosted
// default and bypasses the check (the host C++ compiler decides
// via libatomic fallback); a non-host target requires the matching
// architectural feature in the features set.
struct TargetContext {
    std::string arch = "host";
    std::vector<std::string> features;
    // §15.5 `--no-libc`: no hosted runtime behind the program, so the
    // capabilities and types that need one (heap, logging, files, async,
    // clock, network, randomness) are rejected in Vestra, not left to the
    // C++ compiler.
    bool freestanding = false;
    // §12.6 `cfg.profile` (`--profile=NAME`).
    std::string profile = "debug";

    [[nodiscard]] bool has_feature(std::string_view name) const noexcept {
        for (const auto& f : features) {
            if (f == name) {
                return true;
            }
        }
        return false;
    }
};

class Resolver {
public:
    Resolver(const ast::CompilationUnit& unit,
             TypeArena& types,
             diag::DiagnosticReporter& reporter,
             ComptimeFolder::EmbedReader embed_reader = {},
             TargetContext target = {});

    Resolver(const Resolver&) = delete;
    Resolver& operator=(const Resolver&) = delete;

    void resolve();

    // §5 multi-file. A module's public exports: name → its already-resolved
    // Symbol (carrying a type computed in the shared arena, so it is valid
    // here). The dotted module path keys the outer map.
    using ExportMap = std::unordered_map<std::string, Symbol>;
    using ModuleExports = std::unordered_map<std::string, ExportMap>;

    // Make the exports of imported modules available for qualified references
    // (`util.math.add`). Resolved by the dependency's own resolver and handed
    // here — never re-derived — so a signature mentioning the module's own
    // types resolves correctly. Call before resolve().
    void set_module_exports(ModuleExports mods) { module_exports_ = std::move(mods); }

    // This unit's public top-level exports, harvested after resolve() for its
    // importers. Symbols are copied; their types live in the shared arena.
    [[nodiscard]] ExportMap public_exports();

    [[nodiscard]] const Resolution& resolution() const noexcept { return resolution_; }
    // For the checkers that run after resolution and leave facts for codegen.
    [[nodiscard]] Resolution& resolution_mut() noexcept { return resolution_; }

    // §4 `x.to[T]()` / `x.toWrapping[T]()`: the callee's `x.to` member
    // expression, or nullptr when `c` is not one.
    [[nodiscard]] static const ast::Expr* numeric_conversion_call(const ast::CallExpr& c);

private:
    // ---- pass 1: collect top-level decls ---------------------------------
    void register_builtin_capabilities();
    void register_builtin_math();
    void register_builtin_reflection();
    // §10 panic primitives: `panic(msg: Str) -> Never`, `abort() -> Never`,
    // `unreachable() -> Never`. Each is registered as a Func symbol so a
    // user call type-checks through the standard call path; the codegen
    // intercepts the three names and lowers to `__vstr_panic` /
    // `std::abort()` / `std::unreachable()` respectively.
    void register_builtin_panic();
    // §A5 (§14.10) sync-intrinsic builtins: nine free functions
    // (compilerFence, memoryBarrier, syncBarrier, instructionBarrier,
    // waitForInterrupt, waitForEvent, signalEvent, relax, nop).
    // Registered as Func symbols so user calls type-check normally;
    // codegen intercepts the names and lowers each to the matching
    // __vstr runtime shim. Depends on the Ordering / BarrierScope /
    // BarrierKind enums registered in register_builtin_reflection.
    void register_builtin_sync();
    // §18 I/O builtins: `print(Str)` / `println(Str)` write to stdout. Free
    // functions gated by the `Log` capability (stdout is a side effect);
    // codegen lowers them to std::print / std::println.
    void register_builtin_io();
    void collect_top_level();
    void collect_decl(const ast::Decl& d);
    void collect_func(const ast::FuncDecl& f);
    void collect_struct(const ast::StructDecl& s);
    void collect_enum(const ast::EnumDecl& e);
    void collect_protocol(const ast::ProtocolDecl& p);
    void collect_opaque(const ast::OpaqueDecl& o);
    void collect_const(const ast::ConstDecl& c);
    void collect_static(const ast::StaticDecl& s);
    const Symbol* insert_top_level(Symbol s);
    void bind_const_generics_in(const ast::Expr& e, ComptimeFolder::Env& env);
    std::string non_const_length_name(const ast::Expr& e);

    // ---- pass 2: resolve bodies ------------------------------------------
    void check_decl(const ast::Decl& d);
    void check_func(const ast::FuncDecl& f);
    // The function whose body is being checked (a method's receiver mode
    // decides whether it may assign through `self`).
    const ast::FuncDecl* current_func_ = nullptr;
    // §7 the type of `self` in the methods being checked: the struct or
    // enum (over its own type parameters when generic); null outside one,
    // or where the owner can't be named (an extension of a generic type).
    TypePtr current_self_type_ = nullptr;
    [[nodiscard]] TypePtr self_type_of(const ast::Decl& owner, const std::string& name,
                                       const std::vector<ast::GenericParam>& generics);
    // §5 record this unit's struct-field / enum-payload types in the shared
    // arena for importers (TypeArena::record_member_type).
    void record_member_types();
    // `Enum.case` once the base has resolved to the enum's symbol (local, or
    // imported through `mod.Enum`).
    TypePtr check_enum_case_member(const ast::MemberExpr& m, const Symbol& sym, TypePtr expected);
    // §4 `-> Never`: conservative "cannot complete normally" over a checked
    // body (F9). Diverging: `return`, a Never-typed expression (a call to a
    // Never function, `panic`, `throw`), `while true` with no `break` out of
    // it, and an `if`/`else` or `match` whose every branch diverges.
    [[nodiscard]] bool stmt_diverges(const ast::Stmt& s) const;
    [[nodiscard]] bool expr_diverges(const ast::Expr& e) const;

    // §A1 (§6.7): validate shapes of the link-attribute family —
    // @section / @symbol / @alias / @weak / @noinit / @visibility.
    // No type-system effect; this just shapes the arguments so codegen
    // can lower them cleanly. Called from both Static and Func checks.
    void check_link_attributes(const std::vector<ast::Attribute>& attrs);

    void check_stmt(const ast::Stmt& s);
    // §14.4 inline assembly: operands, template placeholders, register names.
    void check_asm(const ast::AsmStmt& a);
    void check_asm_writes(const ast::AsmStmt& a, std::string_view arch);
    // §14.7 a @naked (or @boot) body is operand-free asm only.
    void check_naked_body(const ast::FuncDecl& f);
    // §15.5 a hosted-runtime capability or type under --no-libc.
    [[nodiscard]] static bool needs_hosted_runtime(std::string_view cap);
    [[nodiscard]] static bool is_number_literal_tree(const ast::Expr& e);
    // One report per source position (a parameter type resolves more than once).
    std::unordered_set<std::size_t> hosted_reported_;
    void reject_hosted_cap(std::string_view cap, diag::SourceRange r);
    // §15.5 a heap type anywhere in a field / payload type tree.
    void reject_hosted_types(const ast::Type* t);
    // §14.5 interrupt-handler body rules.
    [[nodiscard]] bool in_interrupt_handler() const;
    void check_interrupt_static_write(const ast::Expr& target, diag::SourceRange site);

    // Compute and record an expression's type. `expected` is the type the
    // context wants — used for literal adaptation; pass nullptr when there
    // is no contextual type (the result then defaults).
    TypePtr check_expr(const ast::Expr& e, TypePtr expected = nullptr);
    TypePtr check_binary(const ast::BinaryExpr& b, TypePtr expected);
    TypePtr check_unary(const ast::UnaryExpr& u, TypePtr expected);
    // §4: an integer literal must fit the integer type it adopts. `negated`
    // is set while the literal is the operand of a unary `-`, so `-128` is
    // checked as a value and not as `128` then negated.
    void check_int_literal_range(const ast::IntLit& lit, TypePtr t);
    // §6 an opaque type inherits none of its representation's operations,
    // and a struct has none until derived: equality needs `derive(Eq)`, an
    // ordering `derive(Ord)`.
    static bool nominal_cmp_kind(TypePtr t);
    // An enum lowered as a sum type (a case carries a payload, or it is
    // generic): C++ gives it no ordering of its own.
    static bool payload_enum(TypePtr t);
    void check_nominal_comparison(const ast::BinaryExpr& b, TypePtr lhs);
    std::string opaque_underlying_text(TypePtr t);
    // §4 a compound assignment `x op= y` obeys the rules of `x op y`.
    void check_compound_assign(const ast::AssignStmt& a, TypePtr lhs);
    // §12.3 a structural derive needs each field / payload to conform.
    void check_derive_fields(const ast::DeriveDecl& dd);
    bool negating_int_lit_ = false;
    // §7 the uses of a `nonescaping` parameter that don't let it escape: a
    // call's callee, and an argument to another `nonescaping` parameter.
    std::unordered_set<const ast::Expr*> nonesc_ok_;
    std::unordered_set<const ast::Expr*> nonesc_reported_;
    // §10 a non-escapable value may not be captured by an escaping closure:
    // the closures around the current point, innermost last. One passed
    // straight to a `nonescaping` parameter or a synchronous builtin is in
    // `nonesc_ok_`.
    std::vector<const ast::ClosureExpr*> closures_;
    std::set<std::pair<const ast::Expr*, const Symbol*>> view_capture_reported_;
    void check_view_capture(const Symbol& sym, diag::SourceRange at);
    // §3 a name spelled as a C++ keyword can't be emitted yet.
    void check_cpp_keyword_names();
    // §5 mark the small structs of Trivial fields that copy implicitly.
    void mark_trivial_copy_structs();
    [[nodiscard]] ByteLayout trivial_copy_layout(TypePtr t, int depth);
    [[nodiscard]] static bool is_cpp_keyword(std::string_view name);
    static const ast::Expr* peel_parens(const ast::Expr* e);
    diag::SourceRange neg_lit_range_{};
    std::unordered_set<const ast::IntLit*> lit_range_reported_;
    // §4 constant arithmetic that overflows its type, by source offset.
    // §17.4 the labels of the loops enclosing the statement being checked
    // ("" for an unlabeled one); a closure body starts with none.
    std::vector<std::string> loop_labels_;
    std::unordered_set<std::size_t> overflow_reported_;
    void check_constant_overflow(const ast::Expr& e, TypePtr t);
    TypePtr check_call(const ast::CallExpr& c, TypePtr expected = nullptr);
    TypePtr check_call_inner(const ast::CallExpr& c, TypePtr expected);
    // §4 the writes a typed call makes: `&` arguments and a mutating receiver.
    void check_call_writes(const ast::CallExpr& c);
    TypePtr check_if(const ast::IfExpr& i, TypePtr expected);
    TypePtr check_match(const ast::MatchExpr& m, TypePtr expected);
    // §11 `select { on … : … }` — each arm's event must be a Future[T]
    // (v0.5; channels / timeout are deferred); a binding arm unwraps the
    // future to T. The result type joins the arm + default body types.
    TypePtr check_select(const ast::SelectExpr& s, TypePtr expected);
    TypePtr check_block_expr(const ast::BlockExpr& b, TypePtr expected);
    TypePtr check_member(const ast::MemberExpr& m, TypePtr expected = nullptr);
    // §5 if `m` is a qualified reference into an imported module
    // (`util.math.add`), resolve it to that module's export, record its
    // fully-qualified name for codegen, and return its type. Returns nullptr
    // (no diagnostic) when `m` is not a module-qualified reference, so the
    // caller falls through to ordinary member-access resolution.
    TypePtr check_qualified_module_ref(const ast::MemberExpr& m);
    // §18.5 if `from` is a string view (StrConst/Str) and `to` is `String`,
    // record that `e` needs a `std::string(...)` wrap at codegen (the C++
    // string_view→string ctor is explicit). No-op otherwise.
    void note_string_coercion(const ast::Expr& e, TypePtr from, TypePtr to);
    TypePtr check_leading_dot(const ast::LeadingDotExpr& d, TypePtr expected);

    // Resolve an `ast::Type` node into a `sema::TypePtr`.
    TypePtr resolve_type(const ast::Type& t);
    // §8 the capability names of a `using` row (plus Async for an async func).
    [[nodiscard]] static std::vector<std::string> row_of(const ast::Effects& e, bool is_async);

    // §7 — interpret an index-expression entry as a type, for explicit type
    // arguments at a construction site (`Pair[Int32](...)`, whose `Int32`
    // parses as a value expression). Handles a bare type name (primitive or
    // nominal/generic-param); returns nullptr for anything else, so nested
    // generics fall back to inference rather than erroring.
    [[nodiscard]] TypePtr type_from_index_expr(const ast::Expr* e);
    // §4 `E.from(raw)` on an enum type with no case named `from`: E's decl.
    [[nodiscard]] const ast::EnumDecl* enum_from_call(const ast::CallExpr& c);

    // §7 generics phase 2 — build the interleaved type + const generic
    // arguments for a use-site `Name[...]`, in declaration order, against a
    // struct/enum's parameter list. Returns nullopt (after emitting the
    // right diagnostic) when the type isn't generic or no args were given,
    // in which case the caller falls back to the bare nominal. `kind` is
    // "struct" / "enum" for the messages.
    [[nodiscard]] std::optional<std::vector<TypePtr>>
    resolve_generic_instance_args(const std::vector<ast::GenericParam>& generics,
                                  const ast::NamedType& n,
                                  std::string_view kind,
                                  std::string_view name,
                                  diag::SourceRange range);

    // ---- struct / enum lookup helpers ------------------------------------

    // Look up a field by name on the struct type. Walks `embed` fields
    // recursively per §6 so embedded fields surface in the enclosing
    // namespace. `out_field` is populated with the resolved AST field when
    // the lookup succeeds. Returns nullptr if the field is not found.
    [[nodiscard]] TypePtr lookup_field(TypePtr struct_type,
                                       std::string_view name,
                                       const ast::StructDecl::Field** out_field = nullptr);

    // §7 generics phase 2 — resolve a generic struct field or enum-case
    // payload type with the declaring type's parameters bound. When `args`
    // is non-empty each parameter binds to the corresponding instance
    // argument, so a member typed `T` resolves to the concrete argument.
    // When `args` is empty each parameter binds to an opaque GenericParam
    // placeholder, so a member typed `T` resolves to GenericParam("T")
    // (used during decl checking and construction inference). With an empty
    // `generics` this is just plain resolve_type.
    [[nodiscard]] TypePtr
    resolve_member_type_with_generics(const std::vector<ast::GenericParam>& generics,
                                      const ast::Type& member_type,
                                      const std::vector<TypePtr>& args);

    // Look up a method by name on a struct/enum type. Returns the method's
    // full function type. `out_method` is set to the resolved FuncDecl.
    [[nodiscard]] TypePtr lookup_method(TypePtr owner_type,
                                        std::string_view name,
                                        const ast::FuncDecl** out_method = nullptr);

    // §7 generics — does type `t` satisfy a protocol bound named `protocol`
    // (a generic parameter's `where T: P` / `[T: P]` constraint)? The
    // derivable built-ins (Eq, Hash, Comparable/Ordered, Display, Debug,
    // Clone, Default) are checked against primitives + the relevant
    // derive(P). A GenericParam satisfies exactly the bounds its declaring
    // parameter lists (transitive bound checking); an unrecognized
    // (user-defined) protocol on a concrete type is accepted, since v0.5 has
    // no general conformance table.
    [[nodiscard]] bool type_satisfies_bound(TypePtr t, std::string_view protocol) const;

    // §7 does the in-scope generic parameter `t` carry a bound implying
    // `protocol`? `Ord`/`Comparable` imply `Eq`, and a user protocol implies
    // what it refines. A parameter with no in-scope declaration is accepted.
    [[nodiscard]] bool generic_param_has_bound(TypePtr t, std::string_view protocol) const;
    [[nodiscard]] bool bound_implies(std::string_view have, std::string_view want, int depth) const;

    // §7 generics — enforce every bound on a generic parameter list against
    // the inferred/supplied argument types. `bindings` maps each parameter
    // name to its resolved type. Emits a diagnostic at `range` per
    // violation. Used at function call sites and struct/enum instantiations.
    // §14.9 ordering legality and CAS argument labels on an Atomic /
    // AtomicTaggedPointer method call.
    void check_atomic_call(const ast::CallExpr& c);
    // §7 the call's argument labels against the callee's parameters.
    void check_argument_labels(const ast::FuncDecl& fn, const ast::CallExpr& c);

    // §6 exhaustiveness over a pattern matrix; see resolver_match.cpp.
    std::optional<std::vector<std::string>>
    uncovered_patterns(std::vector<std::vector<const ast::Pattern*>> rows,
                       const std::vector<TypePtr>& cols,
                       int depth);

    void check_generic_bounds(const std::vector<ast::GenericParam>& generics,
                              const std::unordered_map<std::string, TypePtr>& bindings,
                              diag::SourceRange range);

    // True when the unit has `derive(Proto, …) for T` for the given
    // nominal decl + protocol simple-name (last path segment). Used to
    // surface synthetic methods like `.clone()` from derive(Clone)
    // without materializing them in the AST.
    [[nodiscard]] bool decl_derives(const ast::Decl* decl, std::string_view protocol) const;

    // §6 tuple destructuring: walk a TuplePat in parallel with a
    // TupleType, binding each element pattern in the current scope to
    // the corresponding element's type. Reports arity / non-tuple
    // errors. Each leaf binding goes through the same IdentPat /
    // BindPat shape that LetStmt's single-name path uses.
    void bind_tuple_pattern(const ast::TuplePat& pat, TypePtr value_type, bool mutable_bindings = false);
    // §4 a write to `target` (an assignment, an `&` argument to an `inout`
    // parameter, an `inout` method's receiver) needs a mutable root.
    void check_mutable_place(const ast::Expr& target, diag::SourceRange site);
    // §19.4 a Span / MutSpan / Str, or anything holding one (a struct field,
    // an Optional, an array, a tuple), can't outlive what it views.
    [[nodiscard]] bool non_escapable(TypePtr t, int depth = 0) const;
    [[nodiscard]] bool ast_non_escapable(const ast::Type* t, int depth) const;
    // A heap or channel slot (`Box[T]`, `Channel[T]`) holding a
    // non-escapable or Future value is an error at `r`.
    void check_slot_holds(TypePtr slot, diag::SourceRange r);
    // Annex §4.5 the innermost type keeping `t` from being Trivial, or null.
    [[nodiscard]] TypePtr trivial_blocker(TypePtr t, int depth = 0);
    [[nodiscard]] static bool trivial_blocker_is_linear(TypePtr t);
    // "B why" or "H holds B, which why": the tail of a Trivial-type error.
    [[nodiscard]] std::string trivial_clause(TypePtr held, TypePtr blocker);
    // §4 `v as T` reinterprets bytes: both sides Trivial, of one size and
    // alignment, and never into an enum.
    void check_reinterpret(const ast::AsExpr& a, TypePtr from, TypePtr to);
    [[nodiscard]] ByteLayout byte_layout(TypePtr t);
    // Annex §14.11: an MMIO view's T is a silicon-bus width (a fixed-width
    // integer up to 64 bits, a float, Bool or Char).
    [[nodiscard]] static bool is_mmio_payload(TypePtr t);
    // §14.9.2 Atomic[T]'s T: a §4 primitive (integers, floats, Bool, Char).
    [[nodiscard]] static bool is_atomic_payload(TypePtr t);
    // Annex §4.5 a `@noinit static` is not in scope as a value: only `&buf`
    // names it. Cells reached only through compiler-known methods (Atomic,
    // AtomicTaggedPointer, PerCpu, Padded of those) are excepted.
    [[nodiscard]] static bool is_method_cell(TypePtr t);
    void check_noinit_value_use(const Symbol& sym, std::string_view name, diag::SourceRange r);
    [[nodiscard]] static bool owns_resources(TypePtr t);
    std::unordered_set<std::size_t> slot_reported_;

    // §5/§18.4 partition provenance — if `init` is a `split(at:)` /
    // `chunks(of:)` call on a place, or a plain alias `let x = derived` of an
    // existing sub-view, annotate the binding(s) `pat` introduces with their
    // parent-place provenance so the exclusivity checker can flag a borrow
    // that aliases the parent. No-op otherwise.
    void record_partition_provenance(const ast::Pattern* pat, const ast::Expr* init);

    // §4 Display-conformance check: is a value of this type usable in
    // a `"\(...)"` interpolation splice? Primitives (numerics, Bool,
    // Char, string-likes) are always OK; user types must derive
    // Display or Debug (both lower to a std::formatter spec). A
    // vector is OK iff its element is OK.
    [[nodiscard]] bool is_display_conformant(TypePtr t) const;

    // §12.3 derive(Default): is `t` a type with a known zero / empty
    // value? Primitives (numerics, Bool, Str) have a natural zero;
    // Optional<T> has `nil`; a struct that derives Default is itself
    // Default-conformant (the protocol composes structurally). Box[T]
    // is *not* — allocation belongs in Box.new. Bare and payloaded
    // enums are skipped in v0.5 (no obvious default case).
    [[nodiscard]] bool is_default_conformant(TypePtr t) const;

    // Unify a generic parameter type against a concrete arg type, growing the
    // bindings map. A clash (same generic implied to be two different types
    // by different args) is reported at `site`.
    void unify_generic(TypePtr ptype,
                       TypePtr atype,
                       std::unordered_map<std::string, TypePtr>& bindings,
                       diag::SourceRange site);

    // Find an enum case by name on the given enum decl.
    [[nodiscard]] const ast::EnumDecl::Case* lookup_enum_case(const ast::EnumDecl& e,
                                                              std::string_view name);

    // The constructor type for an enum case: the nominal enum for a bare
    // case, or a function (T1, T2, ...) -> Enum for a payload case.
    [[nodiscard]] TypePtr enum_case_constructor_type(TypePtr enum_type,
                                                     const ast::EnumDecl::Case& c);

    // Pattern-typing for match arms. `scrutinee` is the type the arm sees.
    // Binds any `let`-pattern names into the current scope.
    void check_pattern(const ast::Pattern& p, TypePtr scrutinee);

    // Visibility check: report if `sym` is referenced from outside its
    // declaring scope when its visibility forbids it.
    void check_visibility(const Symbol& sym, diag::SourceRange use_range);

    // §12.6: returns true if any `@when(predicate)` attribute on `decl`
    // folds to Bool false. Gated-out decls are invisible to the rest of
    // sema and never reach codegen. A non-foldable predicate is treated
    // as live (we don't want a missing fold to silently delete code).
    [[nodiscard]] bool gated_out(const ast::Decl& decl);
    // An attribute must be one the compiler knows or a declaration macro of
    // this unit (Gaps headline 3).
    void check_attribute_names();
    // §12.6 an `@when` predicate's `cfg` fields, `cfg.has` features and the
    // cases compared against `cfg.arch` / `cfg.os` / `cfg.endian`.
    void check_cfg_names(const ast::Expr& e);
    void check_repr_kind(const ast::Expr* e);
    // A generic bound must name a protocol the checker knows or one in scope.
    void check_bound_names();
    // A `derive` must name one the compiler implements (§12.3).
    void check_derive_names();

    // ---- helpers ---------------------------------------------------------
    void error_at(diag::SourceRange r, std::string msg);
    void warn_at(diag::SourceRange r, std::string msg);
    // §A4 (§14.9.4) target-feature gate for wide atomics. Returns
    // an empty string when the current target admits the use, or a
    // diagnostic message naming the missing feature otherwise. The
    // `which` argument is the type spelling that drove the check
    // (`"Atomic"` for Atomic[UInt128/Int128], `"AtomicTaggedPointer"`
    // for the lock-free pointer wrapper) so the diagnostic points
    // at the right surface.
    [[nodiscard]] std::string check_wide_atomic_feature(diag::SourceRange r,
                                                        std::string_view which) const;
    void duplicate_definition(const Symbol& existing,
                              std::string_view name,
                              diag::SourceRange new_range);

    // Map a function decl to its full function type.
    TypePtr function_type_of(const ast::FuncDecl& f);

    const ast::CompilationUnit* unit_;
    TypeArena* types_;
    diag::DiagnosticReporter* reporter_;
    ScopeStack scopes_;
    Resolution resolution_;
    // §5 imported modules' resolved exports, keyed by dotted module path, for
    // resolving qualified references (`util.math.add`). The Symbols' addresses
    // are stable (node-based map) so the Resolution may point at them.
    ModuleExports module_exports_;
    // Stack of expected return types — pushed when entering a function body so
    // a nested return expression can be checked against it. For a throws(E) →
    // T function we push the *success* type T here; the parallel throws_stack_
    // tracks E so `throw e` and `try f()` can reach it.
    std::vector<TypePtr> return_stack_;
    // §9 Stack of enclosing-function error types. Nullptr means "does not
    // throw" — `throw` is forbidden, propagating `try` is forbidden. A
    // non-null E means `throw e` requires e assignable to E, and `try f()`
    // requires f's error type assignable to E.
    std::vector<TypePtr> throws_stack_;
    // §9 bare `catch NAME`: when a do-block uses inferred-error-type
    // form, sema pushes a TypePtr* onto this stack pointing at the
    // do-catch's "discovered error" slot. A Propagating try inside
    // the body writes its callee's error type there (first try sets;
    // subsequent ones must match). Reset across function boundaries
    // so a do-catch nested inside a function-inside-a-do-catch
    // doesn't capture the outer one's inference.
    std::vector<TypePtr*> do_catch_infer_stack_;
    // §A10 (§15.5) the single @panic_handler this unit declares, if
    // any. Tracked at check_func time; the codegen reads it after
    // sema to decide whether to emit the runtime delegation block.
    const ast::FuncDecl* panic_handler_decl_ = nullptr;

    // §A4 (§14.9.3) `compareExchangeWeak` is admitted only as the CAS of a
    // recognized retry loop: the `r = x.compareExchangeWeak(…)` in the body
    // of `while !r.succeeded`, or the `let r = x.compareExchangeWeak(…)` of a
    // `while true` body that then has `if r.succeeded { break | return }`.
    // Each loop admits that one call; any other weak site is rejected.
    // `repeat { … } while !r.succeeded` admits its one too. A statement
    // carrying `@allow_weak_cas` admits every weak site in it (the
    // audit-visible escape), counted by allow_weak_cas_depth_.
    std::unordered_set<const ast::Expr*> admitted_weak_cas_;
    int allow_weak_cas_depth_ = 0;
    // Annex §14.9.3 the weak CAS sites checked so far, and those a retry-loop
    // shape admitted: a `@retry_loop` body needs exactly one, and that one
    // admitted (clauses 2 and 3).
    int weak_cas_sites_ = 0;
    int weak_cas_loop_sites_ = 0;
    void check_retry_loop(const ast::FuncDecl& f, int sites, int loop_sites);
    // §6 `deinit { … }` becomes an `inout` method with an empty `using` row
    // (so a deinit has no capabilities), checked by every pass like a method.
    void synthesize_deinits();
    static bool is_stored_capability(std::string_view name);
    // §17.2 default arguments. A default resolves where its function is
    // defined: every name in it is marked definition-site (and, for an
    // imported function, given its module), as a macro template's names are.
    static void mark_definition_site(ast::Expr& e, const std::string& module);
    void check_param_defaults(const ast::FuncDecl& f);
    // A call that leaves out trailing defaulted arguments gets a clone of
    // each default appended, so every later pass sees a complete call.
    void fill_default_arguments(const ast::CallExpr& c, const ast::FuncDecl& fn,
                                std::size_t nparams);
    bool enter_stmt_attributes(const ast::Stmt& s);
    static const ast::Expr* weak_cas_of_loop(const ast::WhileStmt& w);
    // §17.6 set while a match arm's pattern is checked: there a bare
    // identifier matches an existing value (`let x` binds), which v0.5
    // does not lower yet.
    bool in_match_pattern_ = false;
    void reject_bare_name_pattern(std::string_view name, diag::SourceRange range);
    void check_bare_name_pattern(const ast::IdentPat& ip, TypePtr scrutinee);
    void bind_pattern_name(const ast::IdentPat& ip, TypePtr type);
    // §12.4 — nesting depth of `quote { … }`. A `$`-splice is only legal
    // when this is > 0.
    int quote_depth_ = 0;
    // §12.1 > 0 while a `comptime func` body or a `comptime { }` block is
    // checked: such code is pure, so it may call only comptime functions and
    // nothing that needs a capability.
    int comptime_depth_ = 0;
    // §12.6 where collect_decl inserts: the global scope, or the overlay an
    // unselected @when group is checked in.
    Scope* collect_scope_ = nullptr;
    Scope& collect_scope() { return collect_scope_ != nullptr ? *collect_scope_ : scopes_.global(); }
    void check_unselected_branches();
    void check_comptime_call(const ast::CallExpr& c, TypePtr callee_type);
    // Comptime folder + the const environment it folds against. The env
    // accumulates name→value pairs as we successfully fold each top-level
    // const, so later consts can reference earlier ones. The folder gets
    // a pointer to the global scope so it can look comptime funcs up by
    // name when it encounters a call expression (§12.1 phase 2). The
    // EmbedReader (§12.1 phase 7) is supplied by the constructor and
    // routed straight through.
    ComptimeFolder folder_;
    ComptimeFolder::Env comptime_env_;

    // §12.2 reflection: synthetic `Type` + `Field` struct decls,
    // owned by the resolver so their lifetimes outlive every Symbol /
    // TypePtr that references them. Built once in
    // register_builtin_reflection() and never mutated thereafter.
    // Field declares fields in the order the folder expects them
    // in its ComptimeValue::elements vector ([0]=name, [1]=type).
    std::unique_ptr<ast::StructDecl> builtin_type_decl_;
    std::unique_ptr<ast::StructDecl> builtin_field_decl_;
    // §A4 (§14.9.1): Ordering carries the five memory-order cases.
    // Registered as a bare enum in global scope so `.relaxed` etc.
    // resolve through the existing leading-dot-case path.
    std::unique_ptr<ast::EnumDecl> builtin_ordering_decl_;     // MemoryOrder (atomics)
    std::unique_ptr<ast::EnumDecl> builtin_comparison_decl_;   // §18.1 Ordering
    [[nodiscard]] TypePtr comparison_type();
    // §A5 (§14.10.2): BarrierScope + BarrierKind for the CPU
    // memoryBarrier surface. Registered the same way as Ordering.
    std::unique_ptr<ast::EnumDecl> builtin_barrier_scope_decl_;
    std::unique_ptr<ast::EnumDecl> builtin_barrier_kind_decl_;
    // §A5 (§14.10.5): TlbScope for the TLB-invalidation surface.
    std::unique_ptr<ast::EnumDecl> builtin_tlb_scope_decl_;
    // §A6 (§14.11.3): Endianness for the MmioWireView constructor.
    std::unique_ptr<ast::EnumDecl> builtin_endianness_decl_;
    // §A7 (§14.14): Context — the opaque task-saving slot Scheduler
    // swaps between. Registered as a compiler-known struct with no
    // user-visible fields (the layout is the target description's
    // concern).
    std::unique_ptr<ast::StructDecl> builtin_context_decl_;
    // §A4 (§14.9.4) target-feature context — consulted at every
    // wide-atomic / AtomicTaggedPointer use site to decide whether
    // to admit the type. v0.5 hosted default is arch=host (no
    // check); a non-host target needs the matching architectural
    // feature in the features set.
    TargetContext target_;
};

// §12.4 declaration macros. Rewrites `unit.decls` in place before resolution:
// each top-level decl annotated with a declaration-macro attribute (a
// `comptime func(Decl) -> [Decl]` whose body is a `quote { … }` of decls) is
// replaced by that template's declarations, with the `$d` item splicing the
// annotated decl. The macro funcs themselves are dropped (comptime-only). The
// resulting decls are ordinary and are checked + lowered normally.
void expand_declaration_macros(ast::CompilationUnit& unit, diag::DiagnosticReporter& rep);

// §5/§17.2 extension lowering. Folds each `extension T { … }` whose target is a
// struct defined in this unit into that struct's method list, then drops the
// extension decl. After this pass an extension's instance methods are ordinary
// struct methods — resolved for `t.method()` lookup and lowered as inline C++
// member functions by the existing struct-method path. Runs before resolution,
// after declaration-macro expansion (so macro-generated extensions fold too).
void fold_extensions(ast::CompilationUnit& unit);

}  // namespace vestra::sema
