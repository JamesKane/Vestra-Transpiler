// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 James Kane

// AST + sema side tables -> mid-level IR. See llvm_backend.hpp.
//
// Evaluation order is the order instructions are appended, which is source
// order, left to right (§19.9). Integer `+ - *` and unary `-` check overflow
// unless the release profile asks them to wrap, and `/` and `%` check their
// divisor, each as an explicit branch to a block that panics with the same
// message the C++ backend's prelude prints.

#include "vestra/codegen/llvm_backend.hpp"
#include "vestra/sema/sysregs.hpp"

#include "vestra/ast/escapes.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <format>
#include <limits>
#include <map>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace vestra::codegen {

namespace {

using mir::BlockId;
using mir::Operand;
using mir::Slot;
using mir::Temp;
using mir::Ty;

std::optional<Ty> ty_of_kind(sema::TypeKind k) {
    using K = sema::TypeKind;
    switch (k) {
    case K::Int8:
        return Ty::integer(8, true);
    case K::Int16:
        return Ty::integer(16, true);
    case K::Int32:
        return Ty::integer(32, true);
    case K::Int64:
    case K::Int:
        return Ty::integer(64, true);
    case K::UInt8:
        return Ty::integer(8, false);
    case K::UInt16:
        return Ty::integer(16, false);
    case K::UInt32:
        return Ty::integer(32, false);
    case K::UInt64:
    case K::UInt:
        return Ty::integer(64, false);
    case K::Int128:
        return Ty::integer(128, true);
    case K::UInt128:
        return Ty::integer(128, false);
    case K::Float32:
        return Ty::floating(32);
    case K::Float64:
        return Ty::floating(64);
    case K::Str:
    case K::StrConst:
        return Ty::str();
    case K::String:
        return Ty::string();
    case K::Bool:
        return Ty::boolean();
    case K::Unit:
    case K::Never:  // a function that never returns: no value
        return Ty::void_();
    default:
        return std::nullopt;
    }
}

// A signature type written in the source. Only the scalar names lower.
std::optional<Ty> ty_of_ast(const ast::Type* t) {
    if (t == nullptr) {
        return Ty::void_();
    }
    if (t->kind != ast::NodeKind::NamedType) {
        return std::nullopt;
    }
    const auto& n = static_cast<const ast::NamedType&>(*t);
    if (n.path.size() != 1 || n.has_generics) {
        return std::nullopt;
    }
    using K = sema::TypeKind;
    static const std::pair<std::string_view, K> names[] = {
        {"Int8", K::Int8},
        {"Int16", K::Int16},
        {"Int32", K::Int32},
        {"Int64", K::Int64},
        {"Int", K::Int},
        {"UInt8", K::UInt8},
        {"UInt16", K::UInt16},
        {"UInt32", K::UInt32},
        {"UInt64", K::UInt64},
        {"UInt", K::UInt},
        {"Int128", K::Int128},
        {"UInt128", K::UInt128},
        {"Bool", K::Bool},
        {"Unit", K::Unit},
        {"Never", K::Never},
        {"Float32", K::Float32},
        {"Float64", K::Float64},
        {"Str", K::Str},
        {"StrConst", K::StrConst},
        {"String", K::String},
    };
    for (const auto& [name, kind] : names) {
        if (n.path[0] == name) {
            return ty_of_kind(kind);
        }
    }
    return std::nullopt;
}

std::string ty_spelling(Ty t) {
    switch (t.kind) {
    case Ty::Kind::Void:
        return "Unit";
    case Ty::Kind::Bool:
        return "Bool";
    case Ty::Kind::Int:
        return std::format("{}Int{}", t.is_signed ? "" : "U", t.bits);
    case Ty::Kind::Float:
        return std::format("Float{}", t.bits);
    case Ty::Kind::Str:
        return "Str";
    case Ty::Kind::String:
        return "String";
    case Ty::Kind::Ptr:
        return "a pointer";
    case Ty::Kind::Vec:
        return "Vec";
    case Ty::Kind::Box:
        return "Box";
    case Ty::Kind::Span:
        return "Span";
    case Ty::Kind::Chunks:
        return "chunks";
    case Ty::Kind::Array:
        return "an array";
    case Ty::Kind::Struct:
        return "a struct";
    case Ty::Kind::Enum:
        return "an enum";
    }
    return "Unit";
}

// Truncates `v` to `ty`'s width and sign-extends it back, so an immediate has
// one spelling per value.
std::int64_t normalize(std::int64_t v, Ty ty) {
    if (ty.kind != Ty::Kind::Int || ty.bits >= 64) {
        return ty.kind == Ty::Kind::Bool ? (v & 1) : v;
    }
    const auto u = static_cast<std::uint64_t>(v);
    const std::uint64_t mask = (std::uint64_t{1} << ty.bits) - 1;
    const std::uint64_t low = u & mask;
    const std::uint64_t sign = std::uint64_t{1} << (ty.bits - 1);
    return static_cast<std::int64_t>((low ^ sign) - sign);
}

std::int64_t min_of(Ty ty) {
    return ty.bits >= 64 ? std::numeric_limits<std::int64_t>::min()
                         : -(std::int64_t{1} << (ty.bits - 1));
}

// §17.1 an integer literal's value: `_` separates digits; `0x`, `0o`, `0b`
// pick the base. A value past Int64 keeps its bits (a UInt64 literal).
std::optional<std::uint64_t> parse_int_literal(std::string_view text) {
    std::string digits;
    for (char c : text) {
        if (c != '_') {
            digits += c;
        }
    }
    unsigned base = 10;
    std::string_view body = digits;
    if (body.size() > 2 && body[0] == '0') {
        const char p = body[1];
        if (p == 'x' || p == 'X') {
            base = 16;
        } else if (p == 'o' || p == 'O') {
            base = 8;
        } else if (p == 'b' || p == 'B') {
            base = 2;
        }
        if (base != 10) {
            body.remove_prefix(2);
        }
    }
    if (body.empty()) {
        return std::nullopt;
    }
    std::uint64_t v = 0;
    for (char c : body) {
        unsigned d = 0;
        if (c >= '0' && c <= '9') {
            d = static_cast<unsigned>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = static_cast<unsigned>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            d = static_cast<unsigned>(c - 'A' + 10);
        } else {
            return std::nullopt;
        }
        if (d >= base || v > (std::numeric_limits<std::uint64_t>::max() - d) / base) {
            return std::nullopt;
        }
        v = v * base + d;
    }
    return v;
}

const ast::Attribute* find_attr(const ast::FuncDecl& f, std::string_view name) {
    for (const auto& a : f.attributes) {
        if (a.name == name) {
            return &a;
        }
    }
    return nullptr;
}

std::string string_arg(const ast::Attribute* a) {
    if (a == nullptr || a->predicate == nullptr || a->predicate->kind != ast::NodeKind::StringLit) {
        return {};
    }
    return static_cast<const ast::StringLit&>(*a->predicate).text;
}

const ast::Expr& strip_parens(const ast::Expr& e) {
    const ast::Expr* p = &e;
    while (p->kind == ast::NodeKind::ParenExpr) {
        p = static_cast<const ast::ParenExpr*>(p)->inner.get();
    }
    return *p;
}

class Lowerer {
public:
    Lowerer(const ast::CompilationUnit& unit,
            const sema::Resolution& res,
            diag::DiagnosticReporter& rep,
            const LlvmOptions& opts)
        : unit_(unit), res_(res), rep_(rep), opts_(opts) {}

    std::optional<mir::Module> run() {
        if (!unit_.imports.empty()) {
            unsupported(unit_.imports.front()->range, "an import");
        }
        mod_.checked = opts_.checked;
        mod_.freestanding = opts_.no_libc;
        // §15.5 the architecture a panic parks: the target's, or the host's.
        const std::string arch = opts_.target == "host" ? std::string{} : opts_.target;
#if defined(__aarch64__)
        mod_.arch = arch.empty() ? "aarch64" : arch;
#elif defined(__x86_64__)
        mod_.arch = arch.empty() ? "x86_64" : arch;
#else
        mod_.arch = arch;
#endif
        if (opts_.no_libc && !arch.empty()) {
            mod_.triple = arch + "-none-elf";
        }
        declare_functions();
        for (const auto& [decl, index] : bodies_) {
            define(*decl, index);
        }
        define_glue();
        if (failed_) {
            return std::nullopt;
        }
        return std::move(mod_);
    }

private:
    const ast::CompilationUnit& unit_;
    const sema::Resolution& res_;
    diag::DiagnosticReporter& rep_;
    LlvmOptions opts_;
    mir::Module mod_;
    bool failed_ = false;

    std::unordered_map<const ast::FuncDecl*, std::uint32_t> func_index_;
    std::vector<std::pair<const ast::FuncDecl*, std::uint32_t>> bodies_;
    // §6 the unit's structs, by declaration and by name (a signature names
    // a struct by its name), as Module::structs indices; and each method's
    // owner.
    std::unordered_map<const ast::StructDecl*, std::uint32_t> struct_index_;
    std::unordered_map<std::string, std::uint32_t> struct_names_;
    // §6 the unit's enums, likewise, with their declarations by index.
    std::unordered_map<const ast::EnumDecl*, std::uint32_t> enum_index_;
    std::unordered_map<std::string, std::uint32_t> enum_names_;
    std::vector<const ast::EnumDecl*> enum_decls_;
    std::vector<bool> enum_bad_;
    // The methods (of a struct or an enum): they take `self` by address.
    std::unordered_set<const ast::FuncDecl*> methods_;
    // A struct whose layout was reported (it, or a field's struct, uses
    // something not lowered yet): no type maps to it, so nothing reads
    // its missing fields.
    std::vector<bool> struct_bad_;
    // A struct with a field that owns heap memory (directly or through a
    // struct field) is itself owned: dropped and copied field by field.
    std::vector<bool> struct_owns_;
    // §6 a struct with a `deinit`: its declaration, and the function its
    // drop glue calls (once, while the value is live). Such a value carries
    // a hidden last field, its live flag: set by the initializer, cleared
    // by a move or a drop, so an all-zero value is an empty one, as for
    // every other owned type.
    static constexpr std::uint32_t kNoFn = ~std::uint32_t{0};
    std::vector<const ast::StructDecl*> struct_deinit_;
    std::vector<std::uint32_t> deinit_fn_;
    bool has_deinit(Ty t) const {
        return t.kind == Ty::Kind::Struct && t.elem < struct_deinit_.size()
               && struct_deinit_[t.elem] != nullptr;
    }
    // §5 a value that can't be duplicated (a `deinit` would run twice): a
    // struct with a `deinit`, a linear struct, a Box, or anything holding
    // one. The backend never
    // copies one; a use sema doesn't count as a move is reported.
    std::vector<bool> struct_nocopy_;
    std::vector<bool> enum_nocopy_;
    std::vector<bool> struct_linear_;  // §19.6 never copied either
    bool no_copy(Ty t) const {
        if (t.kind == Ty::Kind::Box) {
            return true;  // §5 a resource-owning type is never duplicated
        }
        if (t.kind == Ty::Kind::Vec || t.kind == Ty::Kind::Array) {
            return t.elem < mod_.types.size() && no_copy(mod_.types[t.elem]);
        }
        return (t.kind == Ty::Kind::Struct && t.elem < struct_nocopy_.size()
                && struct_nocopy_[t.elem])
               || (t.kind == Ty::Kind::Enum && t.elem < enum_nocopy_.size()
                   && enum_nocopy_[t.elem]);
    }
    // The statement being lowered, for a report with no closer place.
    diag::SourceRange stmt_range_;
    // §6 where each `match` / `if let` binding's part lies in its
    // scrutinee, so a move of the binding empties the part in place.
    std::unordered_map<const sema::Symbol*, Operand> bound_at_;
    Ty struct_ty(std::uint32_t i) const {
        return Ty::structure(i, i < struct_owns_.size() && struct_owns_[i]);
    }
    // Likewise an enum with a payload that owns heap memory: its drop and
    // copy glue branch on the tag.
    std::vector<bool> enum_owns_;
    Ty enum_ty(std::uint32_t i) const {
        return Ty::enumeration(i, i < enum_owns_.size() && enum_owns_[i]);
    }

    // §9, §18.2 `T?` is `enum Optional[T] { case none; case some(T) }`, one
    // Module::enums entry per T (with no declaration), `none` first so an
    // all-zero value is `.none`. The pointer niche (§9) applies to
    // pointer-like types, which the backend doesn't lower yet.
    std::vector<std::optional<Ty>> enum_opt_;  // T, for an Optional's index
    static bool same_ty(Ty a, Ty b) {
        a.owns = b.owns;
        return a == b;
    }
    std::optional<Ty> optional_inner(Ty t) const {
        if (t.kind == Ty::Kind::Ptr && t.niche) {
            return Ty::ptr();
        }
        return t.kind == Ty::Kind::Enum && t.elem < enum_opt_.size() ? enum_opt_[t.elem]
                                                                     : std::nullopt;
    }
    std::optional<Ty> optional_of(Ty inner) {
        if (inner.is_void()) {
            return std::nullopt;
        }
        // §9 the pointer niche: `Ptr[T]?` is a pointer, `.none` null.
        if (inner.kind == Ty::Kind::Ptr && !inner.niche) {
            Ty t = Ty::ptr();
            t.niche = true;
            return t;
        }
        for (std::size_t i = 0; i < enum_opt_.size(); ++i) {
            if (enum_opt_[i] && same_ty(*enum_opt_[i], inner)) {
                return enum_ty(static_cast<std::uint32_t>(i));
            }
        }
        const auto index = synth_enum("Optional", {{}, {inner}});
        enum_opt_[index] = inner;
        return enum_ty(index);
    }
    bool owns_settled_ = false;

    // An enum the compiler makes (no declaration). Made after ownership is
    // settled (in a signature or a body), it owns what its payloads own;
    // before, the fixpoint decides.
    std::uint32_t synth_enum(std::string name, std::vector<std::vector<Ty>> cases) {
        const auto index = static_cast<std::uint32_t>(mod_.enums.size());
        const bool owns = std::ranges::any_of(
            cases, [](const auto& c) { return std::ranges::any_of(c, &Ty::is_owned); });
        mod_.enums.push_back({std::move(name), std::move(cases)});
        enum_decls_.push_back(nullptr);
        enum_bad_.push_back(false);
        if (owns_settled_) {
            enum_owns_.push_back(owns);
        }
        enum_opt_.resize(index + 1);
        enum_res_.resize(index + 1);
        return index;
    }

    // §9 a `throws(E)` function returning T returns `Result[T, E]`, an
    // enum `{ ok(T), err(E) }` (ok has no payload for a Unit T), one per
    // (T, E). `try` tests the tag.
    std::vector<std::optional<std::pair<Ty, Ty>>> enum_res_;
    std::optional<std::pair<Ty, Ty>> result_parts(Ty t) const {
        return t.kind == Ty::Kind::Enum && t.elem < enum_res_.size() ? enum_res_[t.elem]
                                                                     : std::nullopt;
    }
    Ty result_of(Ty value, Ty error) {
        for (std::size_t i = 0; i < enum_res_.size(); ++i) {
            if (enum_res_[i] && same_ty(enum_res_[i]->first, value)
                && same_ty(enum_res_[i]->second, error)) {
                return enum_ty(static_cast<std::uint32_t>(i));
            }
        }
        std::vector<Ty> ok;
        if (!value.is_void()) {
            ok.push_back(value);
        }
        const auto index = synth_enum("Result", {ok, {error}});
        enum_res_[index] = std::pair{value, error};
        return enum_ty(index);
    }

    // The function being lowered.
    mir::Function* fn_ = nullptr;
    BlockId cur_ = 0;
    bool unit_main_ = false;  // `func main()` returning Unit exits with 0
    // A method's receiver: slot 0 holds the address of `self` (§7).
    bool has_self_ = false;
    bool no_auto_barrier_ = false;  // §14.12.3 the function's @no_auto_barrier
    std::unordered_map<const sema::Symbol*, Slot> locals_;
    struct Loop {
        std::string label;
        BlockId cont;
        BlockId exit;
        std::size_t scope_depth;  // scopes_ and temp_frames_ outside the loop
        std::size_t temp_depth;
    };
    std::vector<Loop> loops_;
    // §5 ownership: the owned locals of each open scope, innermost last, and
    // the owned temporaries of each statement being lowered. Every exit from
    // a scope (its end, `return`, `break`, `continue`) drops what it owns, in
    // reverse order. A drop empties its slot, and every owned slot starts
    // empty, so a path that never filled one drops nothing.
    std::vector<std::vector<Slot>> scopes_;
    std::vector<std::vector<Slot>> temp_frames_;

    // ---------------------------------------------------------------- errors

    Operand unsupported(diag::SourceRange r, std::string_view what) {
        rep_.report(
            diag::Diagnostic::error(std::format("the LLVM backend doesn't lower {} yet", what))
                .at(r));
        failed_ = true;
        return Operand::imm_of(0, Ty::void_());
    }

    // ----------------------------------------------------------- declarations

    void declare_functions() {
        const std::string prefix = [&] {
            std::string p = "vestra.";
            if (unit_.module != nullptr) {
                for (const auto& seg : unit_.module->path) {
                    p += seg + ".";
                }
            }
            return p;
        }();
        // Every struct and enum is named before any is laid out, so a
        // field, a payload or a signature may name one declared later.
        for (const auto& d : unit_.decls) {
            if (res_.is_gated_out(d.get())) {
                continue;
            }
            if (d->kind == ast::NodeKind::Struct) {
                const auto& sd = static_cast<const ast::StructDecl&>(*d);
                const auto index = static_cast<std::uint32_t>(mod_.structs.size());
                struct_index_[&sd] = index;
                struct_names_[sd.name] = index;
                mod_.structs.push_back({sd.name, {}});
            } else if (d->kind == ast::NodeKind::Enum) {
                const auto& ed = static_cast<const ast::EnumDecl&>(*d);
                const auto index = static_cast<std::uint32_t>(mod_.enums.size());
                enum_index_[&ed] = index;
                enum_names_[ed.name] = index;
                enum_decls_.push_back(&ed);
                mod_.enums.push_back({ed.name, {}});
            }
        }
        struct_bad_.assign(mod_.structs.size(), false);
        enum_bad_.assign(mod_.enums.size(), false);
        struct_deinit_.assign(mod_.structs.size(), nullptr);
        struct_linear_.assign(mod_.structs.size(), false);
        deinit_fn_.assign(mod_.structs.size(), kNoFn);
        for (const auto& d : unit_.decls) {
            if (res_.is_gated_out(d.get())) {
                continue;
            }
            if (d->kind == ast::NodeKind::Struct) {
                const auto& sd = static_cast<const ast::StructDecl&>(*d);
                struct_bad_[struct_index_.at(&sd)] = !lay_out(sd);
            } else if (d->kind == ast::NodeKind::Enum) {
                const auto& ed = static_cast<const ast::EnumDecl&>(*d);
                enum_bad_[enum_index_.at(&ed)] = !lay_out_enum(ed);
            }
        }
        report_cycles();
        propagate_bad();
        // Ownership, through structs and enums that hold each other.
        struct_owns_.assign(mod_.structs.size(), false);
        enum_owns_.assign(mod_.enums.size(), false);
        auto owned_part = [&](Ty t) {
            // An array is owned when its element is (through nested arrays).
            while (t.kind == Ty::Kind::Array) {
                t = mod_.types[t.elem];
            }
            return t.kind == Ty::Kind::String || t.kind == Ty::Kind::Vec
                   || t.kind == Ty::Kind::Box
                   || (t.kind == Ty::Kind::Struct && struct_owns_[t.elem])
                   || (t.kind == Ty::Kind::Enum && enum_owns_[t.elem]);
        };
        struct_nocopy_.assign(mod_.structs.size(), false);
        enum_nocopy_.assign(mod_.enums.size(), false);
        for (bool changed = true; changed;) {
            changed = false;
            for (std::size_t i = 0; i < mod_.structs.size(); ++i) {
                const bool owns = struct_deinit_[i] != nullptr
                                  || std::ranges::any_of(mod_.structs[i].fields, owned_part);
                changed = changed || owns != struct_owns_[i];
                struct_owns_[i] = owns;
            }
            for (std::size_t i = 0; i < mod_.enums.size(); ++i) {
                const bool owns = std::ranges::any_of(mod_.enums[i].cases, [&](const auto& c) {
                    return std::ranges::any_of(c, owned_part);
                });
                changed = changed || owns != enum_owns_[i];
                enum_owns_[i] = owns;
            }
        }
        for (bool changed = true; changed;) {
            changed = false;
            auto part = [&](Ty t) { return no_copy(t); };
            for (std::size_t i = 0; i < mod_.structs.size(); ++i) {
                const bool nc = struct_deinit_[i] != nullptr || struct_linear_[i]
                                || std::ranges::any_of(mod_.structs[i].fields, part);
                changed = changed || nc != struct_nocopy_[i];
                struct_nocopy_[i] = nc;
            }
            for (std::size_t i = 0; i < mod_.enums.size(); ++i) {
                const bool nc = std::ranges::any_of(
                    mod_.enums[i].cases, [&](const auto& c) { return std::ranges::any_of(c, part); });
                changed = changed || nc != enum_nocopy_[i];
                enum_nocopy_[i] = nc;
            }
        }
        // A part laid out before its type's ownership was known.
        auto refresh = [&](Ty& t) {
            if (t.kind == Ty::Kind::Struct) {
                t = struct_ty(t.elem);
            } else if (t.kind == Ty::Kind::Enum) {
                t = enum_ty(t.elem);
            } else if (t.kind == Ty::Kind::Array) {
                t.owns = owned_part(t);
            }
        };
        for (auto& sdef : mod_.structs) {
            std::ranges::for_each(sdef.fields, refresh);
        }
        for (auto& edef : mod_.enums) {
            for (auto& c : edef.cases) {
                std::ranges::for_each(c, refresh);
            }
        }
        std::ranges::for_each(mod_.types, refresh);
        for (auto& o : enum_opt_) {
            if (o) {
                refresh(*o);
            }
        }
        owns_settled_ = true;
        for (const auto& d : unit_.decls) {
            if (res_.is_gated_out(d.get())) {
                continue;
            }
            switch (d->kind) {
            case ast::NodeKind::Func:
                declare(static_cast<const ast::FuncDecl&>(*d), prefix, false);
                break;
            case ast::NodeKind::Struct: {
                const auto& sd = static_cast<const ast::StructDecl&>(*d);
                declare_methods(sd.methods, prefix + sd.name + ".");
                // Sema made the `deinit` an `inout` method (is_deinit).
                const auto si = struct_index_.at(&sd);
                for (const auto& m : sd.methods) {
                    const auto& f = static_cast<const ast::FuncDecl&>(*m);
                    if (f.is_deinit) {
                        if (const auto it = func_index_.find(&f); it != func_index_.end()) {
                            deinit_fn_[si] = it->second;
                        }
                    }
                }
                break;
            }
            case ast::NodeKind::Enum: {
                const auto& ed = static_cast<const ast::EnumDecl&>(*d);
                declare_methods(ed.methods, prefix + ed.name + ".");
                break;
            }
            case ast::NodeKind::Const:
                // Uses read the folded value; nothing to emit.
                break;
            case ast::NodeKind::Static:
                declare_static(static_cast<const ast::StaticDecl&>(*d), prefix);
                break;
            default:
                unsupported(d->range, "this declaration");
                break;
            }
        }
    }

    // Sema resolves a call to the first method of its name and accepts a
    // second one (SPEC_GAPS §6), which would be a second definition of the
    // same symbol: it is reported.
    void declare_methods(const std::vector<ast::DeclPtr>& methods, const std::string& prefix) {
        std::vector<std::string_view> names;
        for (const auto& m : methods) {
            const auto& f = static_cast<const ast::FuncDecl&>(*m);
            if (res_.is_gated_out(m.get())) {
                continue;
            }
            if (std::ranges::contains(names, std::string_view{f.name})) {
                unsupported(f.range, "a second method with the same name");
                continue;
            }
            names.emplace_back(f.name);
            declare(f, prefix, true);
        }
    }

    // §6 an enum's cases and their payloads.
    bool lay_out_enum(const ast::EnumDecl& ed) {
        if (!ed.attributes.empty()) {
            unsupported(ed.attributes.front().range,
                        std::format("the attribute @{} on an enum", ed.attributes.front().name));
            return false;
        }
        if (!ed.generics.empty()) {
            unsupported(ed.range, "a generic enum");
            return false;
        }
        auto& cases = mod_.enums[enum_index_.at(&ed)].cases;
        for (const auto& c : ed.cases) {
            std::vector<Ty> payload;
            for (const auto& [label, type] : c.payload) {
                const auto t = ty_of_sig(type.get());
                if (!t || t->is_void()) {
                    unsupported(c.range, "an enum payload of this type");
                    return false;
                }
                payload.push_back(*t);
            }
            cases.push_back(std::move(payload));
        }
        return true;
    }

    // A struct or enum with a part that failed fails too.
    void propagate_bad() {
        auto bad_part = [&](Ty t) {
            if (t.kind == Ty::Kind::Vec) {
                t = mod_.types[t.elem];  // a Vec of a failed type fails
            }
            return (t.kind == Ty::Kind::Struct && struct_bad_[t.elem])
                   || (t.kind == Ty::Kind::Enum && enum_bad_[t.elem]);
        };
        for (bool changed = true; changed;) {
            changed = false;
            for (std::size_t i = 0; i < mod_.structs.size(); ++i) {
                const bool bad =
                    struct_bad_[i] || std::ranges::any_of(mod_.structs[i].fields, bad_part);
                changed = changed || bad != struct_bad_[i];
                struct_bad_[i] = bad;
            }
            for (std::size_t i = 0; i < mod_.enums.size(); ++i) {
                bool bad = enum_bad_[i];
                for (const auto& c : mod_.enums[i].cases) {
                    bad = bad || std::ranges::any_of(c, bad_part);
                }
                changed = changed || bad != enum_bad_[i];
                enum_bad_[i] = bad;
            }
        }
    }

    // A struct or enum that holds itself by value (directly or through
    // others) has no size; sema accepts it, so it is reported here. One
    // that holds itself through a Vec (`kids: Vec[Node]`) is fine: its glue
    // functions call themselves.
    void report_cycles() {
        const std::size_t ns = mod_.structs.size();
        const std::size_t n = ns + mod_.enums.size();
        std::vector<std::vector<std::size_t>> edges(n);
        auto add = [&](std::size_t from, Ty t) {
            if (t.kind == Ty::Kind::Struct) {
                edges[from].push_back(t.elem);
            } else if (t.kind == Ty::Kind::Enum) {
                edges[from].push_back(ns + t.elem);
            }
        };
        for (std::size_t i = 0; i < ns; ++i) {
            for (Ty t : mod_.structs[i].fields) {
                add(i, t);
            }
        }
        for (std::size_t i = 0; i < mod_.enums.size(); ++i) {
            for (const auto& c : mod_.enums[i].cases) {
                for (Ty t : c) {
                    add(ns + i, t);
                }
            }
        }
        for (std::size_t start = 0; start < n; ++start) {
            std::vector<bool> seen(n, false);
            std::vector<std::size_t> work = edges[start];
            bool cyclic = false;
            while (!work.empty() && !cyclic) {
                const std::size_t v = work.back();
                work.pop_back();
                cyclic = v == start;
                if (!seen[v]) {
                    seen[v] = true;
                    work.insert(work.end(), edges[v].begin(), edges[v].end());
                }
            }
            if (!cyclic) {
                continue;
            }
            const char* what = "a type that holds itself by value";
            if (start < ns) {
                for (const auto& [d, i] : struct_index_) {
                    if (i == start) {
                        unsupported(d->range, what);
                    }
                }
                struct_bad_[start] = true;
            } else {
                // An Optional's holder is reported for it.
                if (enum_decls_[start - ns] != nullptr) {
                    unsupported(enum_decls_[start - ns]->range, what);
                }
                enum_bad_[start - ns] = true;
            }
        }
    }

    // §6 a struct's fields, in declaration order. What the backend doesn't
    // lay out yet (a field that owns heap memory, `embed`, `deinit`, a
    // layout attribute) is reported, never dropped.
    bool lay_out(const ast::StructDecl& sd) {
        if (!sd.attributes.empty()) {
            unsupported(sd.attributes.front().range,
                        std::format("the attribute @{} on a struct", sd.attributes.front().name));
            return false;
        }
        if (!sd.generics.empty()) {
            unsupported(sd.range, "a generic struct");
            return false;
        }
        // §19.6 a linear struct lowers as any struct; sema has proved each
        // value consumed (its module's own `sink` consumers drop it).
        struct_linear_[struct_index_.at(&sd)] = sd.is_linear;
        auto& fields = mod_.structs[struct_index_.at(&sd)].fields;
        for (const auto& f : sd.fields) {
            if (!f.attributes.empty()) {
                unsupported(f.range, "a field attribute");
                return false;
            }
            if (f.kind == ast::StructDecl::Field::Kind::Embed) {
                unsupported(f.range, "an `embed` field");
                return false;
            }
            const auto t = ty_of_sig(f.type.get());
            if (!t || t->is_void()) {
                unsupported(f.range, "a struct field of this type");
                return false;
            }
            fields.push_back(*t);
        }
        if (sd.deinit_body != nullptr) {
            fields.push_back(Ty::boolean());  // the live flag
            struct_deinit_[struct_index_.at(&sd)] = &sd;
        }
        return true;
    }

    // A method (of a struct or an enum) takes its receiver as the address
    // of `self`.
    void declare(const ast::FuncDecl& f, const std::string& prefix, bool method) {
        if (!f.generics.empty()) {
            unsupported(f.range, "a generic function");
            return;
        }
        if (f.is_async) {
            unsupported(f.range, "an async function");
            return;
        }
        mir::Function fn;
        if (method) {
            fn.params.push_back(Ty::ptr());
        }
        for (const auto& p : f.params) {
            if (p.pattern != nullptr) {
                unsupported(p.range, "a destructuring parameter");
                return;
            }
            if (p.mode == ast::ParamMode::Inout) {
                unsupported(p.range, "an inout parameter");
                return;
            }
            auto t = ty_of_sig(p.type.get());
            // A type named outside the unit (a builtin enum, `MemoryOrder`):
            // the one sema gave the parameter.
            if (!t) {
                const auto syms = res_.param_symbols(&f);
                const auto k = fn.params.size() - (method ? 1 : 0);
                if (k < syms.size() && syms[k] != nullptr) {
                    t = ty_of_type(syms[k]->type);
                }
            }
            if (!t || t->is_void()) {
                unsupported(p.range, "a parameter of this type");
                return;
            }
            fn.params.push_back(*t);
        }
        auto r = ty_of_sig(f.result.get());
        if (!r) {
            unsupported(f.result->range, "a result of this type");
            return;
        }
        fn.result = *r;
        if (f.effects.throws_type != nullptr) {
            const auto e = ty_of_sig(f.effects.throws_type.get());
            if (!e || e->is_void()) {
                unsupported(f.effects.throws_type->range, "an error of this type");
                return;
            }
            fn.result = result_of(*r, *e);
        }
        // A string view, a struct or an enum has no C ABI form yet (an LLVM
        // aggregate isn't laid out as C passes one).
        auto no_c_form = [](Ty t) {
            return t.kind == Ty::Kind::Str || t.is_owned() || t.kind == Ty::Kind::Struct
                   || t.kind == Ty::Kind::Enum;
        };
        if ((find_attr(f, "extern") != nullptr || find_attr(f, "symbol") != nullptr)
            && (no_c_form(fn.result) || std::ranges::any_of(fn.params, no_c_form))) {
            unsupported(f.range, "a string, a struct or an enum across the C ABI");
            return;
        }

        // An attribute the backend doesn't apply would otherwise vanish
        // (`@section`, `@weak`, `@naked`, ...). `@when` was applied by sema.
        for (const auto& a : f.attributes) {
            // `@kernel_init` is sema's rule (the init regime is one-way);
            // `@stack_protector` asks for what the C++ backend gives:
            // nothing per function (`.none` is the default here: no
            // canary attribute).
            if (a.name != "extern" && a.name != "symbol" && a.name != "when"
                && a.name != "panic_handler" && a.name != "no_auto_barrier"
                && a.name != "kernel_init" && a.name != "stack_protector" && a.name != "inline"
                && a.name != "section" && a.name != "weak" && a.name != "visibility") {
                unsupported(a.range, std::format("the attribute @{}", a.name));
                return;
            }
        }
        const auto* ext = find_attr(f, "extern");
        const std::string symbol = string_arg(find_attr(f, "symbol"));
        const bool is_main = !method && unit_.module == nullptr && f.name == "main"
                             && f.params.empty() && f.body != nullptr;
        if (is_main) {
            if (f.effects.throws_type != nullptr) {
                unsupported(f.range, "a throwing `main`");
                return;
            }
            if (!fn.result.is_void() && fn.result != Ty::integer(32, true)) {
                unsupported(f.result->range, "a `main` that returns this type");
                return;
            }
            fn.symbol = "main";
            fn.external_def = true;
            fn.result = Ty::integer(32, true);
        } else if (method && (ext != nullptr || !symbol.empty())) {
            unsupported(f.range, "an @extern or @symbol method");
            return;
        } else if (ext != nullptr || !symbol.empty()) {
            if (ext != nullptr && string_arg(ext) != "C") {
                unsupported(ext->range, "a calling convention other than \"C\"");
                return;
            }
            fn.symbol = symbol.empty() ? f.name : symbol;
            fn.external_def = true;
        } else {
            fn.symbol = prefix + f.name;
            fn.external_def = f.visibility == ast::Visibility::Public;
        }
        fn.is_decl = f.body == nullptr;
        if (fn.is_decl && ext == nullptr) {
            unsupported(f.range, "a function with no body");
            return;
        }
        fn.section = string_arg(find_attr(f, "section"));
        fn.weak = find_attr(f, "weak") != nullptr;
        for (const auto& a : f.attributes) {
            if ((a.name == "inline" || a.name == "visibility") && a.predicate != nullptr
                && a.predicate->kind == ast::NodeKind::LeadingDotExpr) {
                (a.name == "inline" ? fn.inline_mode : fn.visibility) =
                    static_cast<const ast::LeadingDotExpr&>(*a.predicate).name;
            }
        }
        if (fn.weak || !fn.visibility.empty()) {
            fn.external_def = true;
        }
        const auto index = static_cast<std::uint32_t>(mod_.functions.size());
        func_index_[&f] = index;
        if (method) {
            methods_.insert(&f);
        }
        // §15.5 the unit's `@panic_handler(message, file, line) -> Never`:
        // every panic calls it first.
        if (find_attr(f, "panic_handler") != nullptr) {
            const bool shape = !method && fn.params.size() == 3
                               && fn.params[0].kind == Ty::Kind::Str
                               && fn.params[1].kind == Ty::Kind::Str
                               && fn.params[2] == Ty::integer(64, true) && fn.result.is_void();
            if (!shape) {
                unsupported(f.range, "a @panic_handler of this shape");
                return;
            }
            mod_.panic_handler = index;
        }
        if (!fn.is_decl) {
            bodies_.emplace_back(&f, index);
        }
        mod_.functions.push_back(std::move(fn));
    }

    // ------------------------------------------------------------- functions

    void define(const ast::FuncDecl& f, std::uint32_t index) {
        fn_ = &mod_.functions[index];
        const auto written = ty_of_ast(f.result.get());
        unit_main_ = fn_->symbol == "main" && written && written->is_void();
        locals_.clear();
        loops_.clear();
        scopes_.assign(1, {});
        temp_frames_.assign(1, {});
        cur_ = new_block();
        for (const auto& p : fn_->params) {
            fn_->slots.push_back(p);
        }
        has_self_ = methods_.contains(&f);
        no_auto_barrier_ = find_attr(f, "no_auto_barrier") != nullptr;
        // §9 a throwing function's body makes its T; returns wrap it.
        const auto parts =
            f.effects.throws_type != nullptr ? result_parts(fn_->result) : std::nullopt;
        throws_ = parts ? std::optional<Ty>{fn_->result} : std::nullopt;
        value_ty_ = parts ? parts->first : fn_->result;
        catches_.clear();
        const std::size_t first = has_self_ ? 1 : 0;
        const auto params = res_.param_symbols(&f);
        for (std::size_t i = 0; i < params.size() && first + i < fn_->params.size(); ++i) {
            locals_[params[i]] = static_cast<Slot>(first + i);
        }
        // A `sink` parameter is the callee's to drop; a `read` one borrows.
        for (std::size_t i = 0; i < f.params.size() && first + i < fn_->params.size(); ++i) {
            if (fn_->params[first + i].is_owned() && f.params[i].mode == ast::ParamMode::Sink) {
                scopes_[0].push_back(static_cast<Slot>(first + i));
            }
        }
        const auto& body = *f.body;
        Operand v;
        if (body.kind == ast::NodeKind::BlockExpr) {
            v = lower_block(static_cast<const ast::BlockExpr&>(body),
                            value_ty_.is_void() || unit_main_ ? std::nullopt
                                                              : std::optional<Ty>{value_ty_});
        } else {
            v = lower_as(body, value_ty_);
        }
        if (!terminated()) {
            drop_from(0, 0);
        }
        if (!terminated()) {
            if (throws_) {
                if (value_ty_.is_void() || !v.ty.is_void()) {
                    terminate(mir::Ret{ok_of(v)});
                } else {
                    terminate(mir::Unreachable{});
                }
            } else if (unit_main_) {
                terminate(mir::Ret{Operand::imm_of(0, Ty::integer(32, true))});
            } else if (fn_->result.is_void()) {
                terminate(mir::Ret{});
            } else if (!v.ty.is_void()) {
                terminate(mir::Ret{v});
            } else {
                terminate(mir::Unreachable{});
            }
        }
        // A block opened after a `return` or a panic has no predecessor.
        for (auto& b : fn_->blocks) {
            if (!b.term) {
                b.term = mir::Unreachable{};
            }
        }
        fn_ = nullptr;
    }

    // ---------------------------------------------------------------- blocks

    BlockId new_block() {
        fn_->blocks.emplace_back();
        return static_cast<BlockId>(fn_->blocks.size() - 1);
    }
    [[nodiscard]] bool terminated() const { return fn_->blocks[cur_].term.has_value(); }
    void terminate(mir::Terminator t) {
        if (!terminated()) {
            fn_->blocks[cur_].term = std::move(t);
        }
    }
    void switch_to(BlockId b) { cur_ = b; }
    // Code after a `return` or a panic still lowers (sema allows it); it
    // goes into a fresh block nothing branches to.
    void ensure_open() {
        if (terminated()) {
            cur_ = new_block();
        }
    }
    void emit(mir::Inst i) {
        ensure_open();
        fn_->blocks[cur_].insts.push_back(std::move(i));
    }
    Temp temp() { return fn_->temps++; }
    Slot new_slot(Ty t) {
        fn_->slots.push_back(t);
        return static_cast<Slot>(fn_->slots.size() - 1);
    }
    Operand load(Slot s) {
        const Temp t = temp();
        emit(mir::Load{t, s});
        return Operand::of(t, fn_->slots[s]);
    }
    void store(Slot s, Operand v) { emit(mir::Store{s, v}); }
    Operand bin(mir::BinOp op, Operand a, Operand b) {
        const Temp t = temp();
        emit(mir::Bin{t, op, a, b});
        return Operand::of(t, a.ty);
    }
    Operand cmp(mir::CmpOp op, Operand a, Operand b) {
        const Temp t = temp();
        emit(mir::Cmp{t, op, a, b});
        return Operand::of(t, Ty::boolean());
    }
    std::uint32_t message(std::string_view text) {
        for (std::size_t i = 0; i < mod_.panic_messages.size(); ++i) {
            if (mod_.panic_messages[i] == text) {
                return static_cast<std::uint32_t>(i);
            }
        }
        mod_.panic_messages.emplace_back(text);
        return static_cast<std::uint32_t>(mod_.panic_messages.size() - 1);
    }
    // Branches to a panic with `text` when `cond` holds; continues otherwise.
    void panic_if(Operand cond, std::string_view text) {
        const BlockId fail = new_block();
        const BlockId ok = new_block();
        terminate(mir::CondBr{cond, fail, ok});
        fn_->blocks[fail].term = mir::Panic{message(text)};
        switch_to(ok);
    }

    // ------------------------------------------------------------ statements

    // Lowers a block; its value is its last statement's when that is an
    // expression and `want` asks for one.
    Operand lower_block(const ast::BlockExpr& b, std::optional<Ty> want) {
        scopes_.emplace_back();
        Operand v = Operand::imm_of(0, Ty::void_());
        for (std::size_t i = 0; i < b.stmts.size(); ++i) {
            const auto& s = *b.stmts[i];
            if (want && i + 1 == b.stmts.size() && s.kind == ast::NodeKind::ExprStmt) {
                // The block's value is made (an owned one copied out of a
                // local) before the block's locals drop.
                v = lower_as(*static_cast<const ast::ExprStmt&>(s).expr, *want);
                break;
            }
            lower_stmt(s);
        }
        auto owned = std::move(scopes_.back());
        scopes_.pop_back();
        if (!terminated()) {
            for (auto it = owned.rbegin(); it != owned.rend(); ++it) {
                drop_slot(*it);
            }
        }
        return v;
    }

    void drop_slot(Slot s) { drop_at(Operand::addr_of(s), fn_->slots[s]); }

    // Drops the owned value at `at` and leaves it empty. A struct or enum
    // drops through its glue function.
    void drop_at(Operand at, Ty t) {
        if (t.kind == Ty::Kind::Array) {
            // §19 each element, last first (as a struct's fields).
            const Ty e = mod_.types[t.elem];
            for_each_array_elem(at, t, true, [&](Operand el) { drop_at(el, e); });
            return;
        }
        if (t.kind == Ty::Kind::Box) {
            // §18.3 the pointee drops, then its cell is freed.
            const Operand p = load_ptr(at, t);
            const BlockId full = new_block();
            const BlockId done = new_block();
            terminate(mir::CondBr{cmp(mir::CmpOp::Ne, p, Operand::imm_of(0, Ty::ptr())), full,
                                  done});
            switch_to(full);
            const Ty e = mod_.types[t.elem];
            if (e.is_owned()) {
                drop_at(p, e);
            }
            rt("__vstr_free", Ty::void_(), {p});
            emit(mir::StorePtr{at, Operand::imm_of(0, t)});
            terminate(mir::Br{done});
            switch_to(done);
            return;
        }
        if (t.kind == Ty::Kind::Struct || t.kind == Ty::Kind::Enum) {
            emit(mir::Call{std::nullopt, glue(t, false), {at}});
            return;
        }
        if (t.kind == Ty::Kind::Vec && mod_.types[t.elem].is_owned()
            && mod_.types[t.elem].kind != Ty::Kind::String) {
            // §6 each element that owns memory (a struct or enum), then
            // the buffer.
            const Ty e = mod_.types[t.elem];
            for_each_elem(load_ptr(at, t), e, [&](Operand el) { drop_at(el, e); });
        }
        const char* fn = t.kind == Ty::Kind::String                    ? "__vstr_string_drop"
                         : mod_.types[t.elem].kind == Ty::Kind::String ? "__vstr_vec_drop_strings"
                                                                       : "__vstr_vec_drop_plain";
        emit(mir::RtCall{std::nullopt, Ty::void_(), fn, {at}});
    }

    // A fresh owned copy of the (borrowed) owned value `v`. A struct or
    // enum copies through its glue function, which reads it in place.
    Operand copy_of(Operand v) {
        if (v.ty.kind == Ty::Kind::Array && !no_copy(v.ty)) {
            // The bits, then a copy of each element over itself.
            const Slot s = new_slot(v.ty);
            store(s, v);
            const Ty e = mod_.types[v.ty.elem];
            for_each_array_elem(Operand::addr_of(s), v.ty, false, [&](Operand el) {
                emit(mir::StorePtr{el, copy_of(load_ptr(el, e))});
            });
            return load(s);
        }
        if (no_copy(v.ty)) {
            // A use sema doesn't count as a move (SPEC_GAPS §19.2).
            return unsupported(stmt_range_, "a copy of a value that can't be copied");
        }
        if (v.ty.kind == Ty::Kind::Struct || v.ty.kind == Ty::Kind::Enum) {
            const Slot s = new_slot(v.ty);
            store(s, v);
            const Temp d = temp();
            emit(mir::Call{d, glue(v.ty, true), {Operand::addr_of(s)}});
            return Operand::of(d, v.ty);
        }
        if (v.ty.kind == Ty::Kind::String) {
            return rt("__vstr_string_copy", v.ty, {v});
        }
        const Ty e = mod_.types[v.ty.elem];
        if (e.kind == Ty::Kind::String) {
            return rt("__vstr_vec_copy_strings", v.ty, {v});
        }
        const Operand bits = rt("__vstr_vec_copy_plain", v.ty, {v, elem_size(e)});
        if (!e.is_owned()) {
            return bits;
        }
        // §6 the elements' bits, then a copy of each over itself.
        const Slot s = new_slot(v.ty);
        store(s, bits);
        for_each_elem(load(s), e, [&](Operand el) {
            emit(mir::StorePtr{el, copy_of(load_ptr(el, e))});
        });
        return load(s);
    }

    // Calls `f(case, payload index, payload type)` for each owned payload
    // of the case the enum at `at` holds: a test of the tag per case with
    // one, all rejoining after.
    template <typename F>
    void for_each_owned_case(Operand at, Ty t, F f) {
        const auto& cases = mod_.enums[t.elem].cases;
        const Operand tag = tag_of(at, t);
        const BlockId join = new_block();
        for (std::uint32_t c = 0; c < cases.size(); ++c) {
            if (!std::ranges::any_of(cases[c], &Ty::is_owned)) {
                continue;
            }
            const BlockId held = new_block();
            const BlockId next = new_block();
            terminate(mir::CondBr{cmp(mir::CmpOp::Eq, tag, Operand::imm_of(c, Ty::integer(32, true))),
                                  held, next});
            switch_to(held);
            for (std::uint32_t i = 0; i < cases[c].size(); ++i) {
                if (cases[c][i].is_owned()) {
                    f(c, i, cases[c][i]);
                }
            }
            terminate(mir::Br{join});
            switch_to(next);
        }
        terminate(mir::Br{join});
        switch_to(join);
    }

    // §6 a struct's or enum's drop and copy glue, as functions so a type
    // that holds itself through a Vec calls itself rather than unrolling:
    // `__vstr.drop.sN(ptr)` drops the value there (field by field in
    // declaration order, or the held case's payload) and
    // `__vstr.copy.sN(ptr) -> T` returns a copy (the bits, then a copy of
    // each owned part over them). Made when first used, defined after the
    // unit's functions; Module::functions gets them at the end.
    std::map<std::tuple<bool, Ty::Kind, std::uint32_t>, std::uint32_t> glue_index_;
    std::deque<mir::Function> glue_fns_;
    std::vector<std::pair<Ty, bool>> glue_todo_;
    std::uint32_t glue(Ty t, bool copy) {
        const auto key = std::tuple{copy, t.kind, t.elem};
        if (const auto it = glue_index_.find(key); it != glue_index_.end()) {
            return it->second;
        }
        const auto index = static_cast<std::uint32_t>(mod_.functions.size() + glue_fns_.size());
        mir::Function f;
        f.symbol = std::format("__vstr.{}.{}{}", copy ? "copy" : "drop",
                               t.kind == Ty::Kind::Struct ? "s" : "e", t.elem);
        f.params = {Ty::ptr()};
        f.result = copy ? t : Ty::void_();
        glue_fns_.push_back(std::move(f));
        glue_todo_.emplace_back(t, copy);
        glue_index_.emplace(key, index);
        return index;
    }

    void define_glue() {
        for (std::size_t k = 0; k < glue_todo_.size(); ++k) {
            const auto [t, copy] = glue_todo_[k];
            fn_ = &glue_fns_[k];
            locals_.clear();
            scopes_.assign(1, {});
            temp_frames_.assign(1, {});
            has_self_ = false;
            cur_ = new_block();
            fn_->slots.push_back(Ty::ptr());
            const Operand at = load(0);
            if (copy) {
                const Slot s = new_slot(t);
                store(s, load_ptr(at, t));
                const Operand base = Operand::addr_of(s);
                auto copy_over = [&](Operand part, Ty pt) {
                    emit(mir::StorePtr{part, copy_of(load_ptr(part, pt))});
                };
                if (t.kind == Ty::Kind::Struct) {
                    const auto& fields = mod_.structs[t.elem].fields;
                    for (std::uint32_t i = 0; i < fields.size(); ++i) {
                        if (fields[i].is_owned()) {
                            copy_over(field_addr(base, {t.elem, i}), fields[i]);
                        }
                    }
                } else {
                    for_each_owned_case(base, t, [&](std::uint32_t which, std::uint32_t i, Ty pt) {
                        copy_over(payload_addr(base, t, which, i), pt);
                    });
                }
                terminate(mir::Ret{load(s)});
            } else {
                if (t.kind == Ty::Kind::Struct) {
                    const auto& fields = mod_.structs[t.elem].fields;
                    // §19 a live value's `deinit` runs first, then its
                    // fields drop in reverse declaration order.
                    if (has_deinit(t)) {
                        const auto live = static_cast<std::uint32_t>(fields.size() - 1);
                        const Operand flag = field_addr(at, {t.elem, live});
                        const BlockId run = new_block();
                        const BlockId parts = new_block();
                        terminate(mir::CondBr{load_ptr(flag, Ty::boolean()), run, parts});
                        switch_to(run);
                        if (deinit_fn_[t.elem] != kNoFn) {
                            emit(mir::Call{std::nullopt, deinit_fn_[t.elem], {at}});
                        }
                        emit(mir::StorePtr{flag, Operand::imm_of(0, Ty::boolean())});
                        terminate(mir::Br{parts});
                        switch_to(parts);
                    }
                    for (auto i = static_cast<std::uint32_t>(fields.size()); i-- > 0;) {
                        if (fields[i].is_owned()) {
                            drop_at(field_addr(at, {t.elem, i}), fields[i]);
                        }
                    }
                } else {
                    for_each_owned_case(at, t, [&](std::uint32_t which, std::uint32_t i, Ty pt) {
                        drop_at(payload_addr(at, t, which, i), pt);
                    });
                }
                terminate(mir::Ret{});
            }
            fn_ = nullptr;
        }
        for (auto& f : glue_fns_) {
            mod_.functions.push_back(std::move(f));
        }
    }

    // Calls `f(address)` for each element of the array at `at`, in order or
    // (`reverse`) last first.
    template <typename F>
    void for_each_array_elem(Operand at, Ty t, bool reverse, F f) {
        const Ty u64 = Ty::integer(64, false);
        const auto n = static_cast<std::int64_t>(t.count);
        const Slot i = new_slot(u64);
        store(i, Operand::imm_of(0, u64));
        const BlockId test = new_block();
        const BlockId body = new_block();
        const BlockId done = new_block();
        terminate(mir::Br{test});
        switch_to(test);
        terminate(mir::CondBr{cmp(mir::CmpOp::Lt, load(i), Operand::imm_of(n, u64)), body, done});
        switch_to(body);
        const Operand k = reverse ? bin(mir::BinOp::Sub, Operand::imm_of(n - 1, u64), load(i))
                                  : load(i);
        const Temp a = temp();
        emit(mir::ArrayElemAddr{a, at, k, t});
        f(Operand::of(a, Ty::ptr()));
        store(i, bin(mir::BinOp::Add, load(i), Operand::imm_of(1, u64)));
        terminate(mir::Br{test});
        switch_to(done);
    }

    // Calls `f(address)` for each element of the Vec value `vec`, in order.
    template <typename F>
    void for_each_elem(Operand vec, Ty e, F f) {
        const Ty i64 = Ty::integer(64, false);
        const Operand len = rt("__vstr_vec_len", i64, {vec});
        const Slot i = new_slot(i64);
        store(i, Operand::imm_of(0, i64));
        const BlockId test = new_block();
        const BlockId body = new_block();
        const BlockId done = new_block();
        terminate(mir::Br{test});
        switch_to(test);
        terminate(mir::CondBr{cmp(mir::CmpOp::Lt, load(i), len), body, done});
        switch_to(body);
        const Temp at = temp();
        emit(mir::ElemAddr{at, vec, load(i), e});
        f(Operand::of(at, Ty::ptr()));
        store(i, bin(mir::BinOp::Add, load(i), Operand::imm_of(1, i64)));
        terminate(mir::Br{test});
        switch_to(done);
    }

    // A Vec element's size: a struct's or enum's as LLVM lays it out.
    Operand elem_size(Ty e) {
        if (e.kind == Ty::Kind::Struct || e.kind == Ty::Kind::Enum || e.kind == Ty::Kind::Array) {
            const Temp t = temp();
            emit(mir::SizeOf{t, e});
            return Operand::of(t, Ty::integer(64, true));
        }
        return Operand::imm_of(size_of(e), Ty::integer(64, true));
    }

    // A scalar's or view's size in memory, as LLVM lays it out (i1 takes a
    // byte); a struct's or enum's comes from elem_size.
    static std::int64_t size_of(Ty t) {
        switch (t.kind) {
        case Ty::Kind::Bool:
            return 1;
        case Ty::Kind::Int:
        case Ty::Kind::Float:
            return t.bits / 8;
        case Ty::Kind::Str:
        case Ty::Kind::Span:
            return 16;
        case Ty::Kind::String:
        case Ty::Kind::Vec:
        case Ty::Kind::Chunks:
            return 24;
        default:
            return 8;
        }
    }

    // §18 `Vec[T]`, with T interned in the module's type table: any element
    // (a Vec of Vecs drops and copies each inner Vec through the element
    // glue). A struct or enum interned while types are laid out may not
    // know its ownership yet (refreshed after), so that is ignored.
    std::optional<Ty> vec_of(Ty elem) {
        if (elem.is_void()) {
            return std::nullopt;
        }
        return Ty::vec(intern(elem));
    }
    // §18.3 `Box[T]`, T interned likewise (a type may hold itself through
    // a Box: it is named before it is laid out).
    std::optional<Ty> box_of(Ty elem) {
        if (elem.is_void()) {
            return std::nullopt;
        }
        return Ty::box(intern(elem));
    }
    // §18.3 `Span[T]` / `MutSpan[T]`, T interned likewise.
    std::optional<Ty> span_of(Ty elem) {
        if (elem.is_void()) {
            return std::nullopt;
        }
        return Ty::span(intern(elem));
    }
    std::uint32_t intern(Ty elem) {
        for (std::size_t i = 0; i < mod_.types.size(); ++i) {
            Ty known = mod_.types[i];
            known.owns = elem.owns;
            if (known == elem) {
                return static_cast<std::uint32_t>(i);
            }
        }
        mod_.types.push_back(elem);
        return static_cast<std::uint32_t>(mod_.types.size() - 1);
    }

    std::optional<Ty> ty_of_type(sema::TypePtr t) {
        if (t == nullptr) {
            return std::nullopt;
        }
        if (t->kind() == sema::TypeKind::Vec) {
            const auto e = ty_of_type(t->inner());
            return e ? vec_of(*e) : std::nullopt;
        }
        if (t->kind() == sema::TypeKind::Box) {
            const auto e = ty_of_type(t->inner());
            return e ? box_of(*e) : std::nullopt;
        }
        if (t->kind() == sema::TypeKind::Span || t->kind() == sema::TypeKind::MutSpan) {
            const auto e = ty_of_type(t->inner());
            return e ? span_of(*e) : std::nullopt;
        }
        // §4 `[N]T` of elements that own nothing.
        if (t->kind() == sema::TypeKind::Vector) {
            const auto e = ty_of_type(t->inner());
            if (!e || e->is_void() || t->vector_length() < 0
                || !t->vector_length_name().empty()) {
                return std::nullopt;
            }
            return Ty::array(intern(*e), static_cast<std::uint64_t>(t->vector_length()),
                             e->is_owned());
        }
        // §18.4 the chunks of a view; inner() is the chunk's view type.
        if (t->kind() == sema::TypeKind::ChunkIter && t->inner() != nullptr) {
            const auto e = ty_of_type(t->inner()->inner());
            return e ? std::optional<Ty>{Ty::chunks(intern(*e))} : std::nullopt;
        }
        if (t->kind() == sema::TypeKind::Struct) {
            const auto* d = t->nominal_decl();
            if (const auto c = builtin_context(d)) {
                return c;
            }
            auto it = d != nullptr && d->kind == ast::NodeKind::Struct && t->parts().empty()
                          ? struct_index_.find(static_cast<const ast::StructDecl*>(d))
                          : struct_index_.end();
            return it != struct_index_.end() && !struct_bad_[it->second]
                       ? std::optional<Ty>{struct_ty(it->second)}
                       : std::nullopt;
        }
        if (t->kind() == sema::TypeKind::Optional) {
            const auto e = ty_of_type(t->inner());
            return e ? optional_of(*e) : std::nullopt;
        }
        // §A3 a raw pointer is an address; `.value` reads its pointee's type
        // from the expression.
        if (t->kind() == sema::TypeKind::Ptr || t->kind() == sema::TypeKind::MutPtr) {
            return Ty::ptr();
        }
        if (t->kind() == sema::TypeKind::Enum) {
            const auto* d = t->nominal_decl();
            auto it = d != nullptr && d->kind == ast::NodeKind::Enum && t->parts().empty()
                          ? enum_index_.find(static_cast<const ast::EnumDecl*>(d))
                          : enum_index_.end();
            if (it == enum_index_.end() && d != nullptr && d->kind == ast::NodeKind::Enum
                && t->parts().empty()) {
                return builtin_enum(static_cast<const ast::EnumDecl&>(*d));
            }
            return it != enum_index_.end() && !enum_bad_[it->second]
                       ? std::optional<Ty>{enum_ty(it->second)}
                       : std::nullopt;
        }
        // §A4 `Atomic[T]` is T's storage (a Bool in a byte: LLVM's atomics
        // need a whole number of bytes); its methods are atomic operations.
        if (t->kind() == sema::TypeKind::Atomic) {
            const auto e = ty_of_type(t->inner());
            if (!e || (e->kind != Ty::Kind::Int && e->kind != Ty::Kind::Bool)) {
                return std::nullopt;
            }
            return e->kind == Ty::Kind::Bool ? Ty::integer(8, false) : *e;
        }
        // §A4 `CASResult[T]`: `{ succeeded, actual }`.
        if (t->kind() == sema::TypeKind::CasResult) {
            const auto e = ty_of_type(t->inner());
            return e ? std::optional<Ty>{cas_result_of(*e)} : std::nullopt;
        }
        return ty_of_kind(t->kind());
    }

    // A signature's written type, with `Vec[T]`.
    std::optional<Ty> ty_of_sig(const ast::Type* t) {
        if (t != nullptr && t->kind == ast::NodeKind::VectorType) {
            const auto& v = static_cast<const ast::VectorType&>(*t);
            const auto e = ty_of_sig(v.element.get());
            if (!e || e->is_void() || !v.length_ident.empty() || v.length < 0) {
                return std::nullopt;
            }
            return Ty::array(intern(*e), static_cast<std::uint64_t>(v.length), e->is_owned());
        }
        if (t != nullptr && t->kind == ast::NodeKind::OptionalType) {
            const auto e = ty_of_sig(static_cast<const ast::OptionalType&>(*t).inner.get());
            return e ? optional_of(*e) : std::nullopt;
        }
        if (t != nullptr && t->kind == ast::NodeKind::NamedType) {
            const auto& n = static_cast<const ast::NamedType&>(*t);
            if (n.path.size() == 1 && n.path[0] == "Vec" && n.type_args.size() == 1) {
                const auto e = ty_of_sig(n.type_args[0].get());
                return e ? vec_of(*e) : std::nullopt;
            }
            if (n.path.size() == 1 && n.path[0] == "Box" && n.type_args.size() == 1) {
                const auto e = ty_of_sig(n.type_args[0].get());
                return e ? box_of(*e) : std::nullopt;
            }
            // §14.14 the builtin `Context`, when the unit names none.
            if (n.path.size() == 1 && n.path[0] == "Context" && n.type_args.empty()
                && !struct_names_.contains("Context")) {
                return Ty::array(intern(Ty::integer(8, false)), 256, false);
            }
            // §A4 `Atomic[T]`, as ty_of_type maps it.
            if (n.path.size() == 1 && n.path[0] == "Atomic" && n.type_args.size() == 1) {
                const auto e = ty_of_sig(n.type_args[0].get());
                if (!e || (e->kind != Ty::Kind::Int && e->kind != Ty::Kind::Bool)) {
                    return std::nullopt;
                }
                return e->kind == Ty::Kind::Bool ? Ty::integer(8, false) : *e;
            }
            if (n.path.size() == 1 && (n.path[0] == "Span" || n.path[0] == "MutSpan")
                && n.type_args.size() == 1) {
                const auto e = ty_of_sig(n.type_args[0].get());
                return e ? span_of(*e) : std::nullopt;
            }
            if (n.path.size() == 1 && (n.path[0] == "Ptr" || n.path[0] == "MutPtr")
                && n.type_args.size() == 1) {
                return Ty::ptr();
            }
            if (auto it = n.path.size() == 1 && !n.has_generics ? struct_names_.find(n.path[0])
                                                                : struct_names_.end();
                it != struct_names_.end()) {
                // A struct is nameable while it is laid out; one that
                // failed is not.
                if (it->second < struct_bad_.size() && struct_bad_[it->second]) {
                    return std::nullopt;
                }
                return struct_ty(it->second);
            }
            if (auto it = n.path.size() == 1 && !n.has_generics ? enum_names_.find(n.path[0])
                                                                : enum_names_.end();
                it != enum_names_.end()) {
                if (it->second < enum_bad_.size() && enum_bad_[it->second]) {
                    return std::nullopt;
                }
                return enum_ty(it->second);
            }
        }
        return ty_of_ast(t);
    }

    // Drops the statement temporaries from frame `temp_depth` up and the
    // scopes from `scope_depth` up, innermost first.
    void drop_from(std::size_t scope_depth, std::size_t temp_depth) {
        for (auto f = temp_frames_.size(); f > temp_depth; --f) {
            for (auto it = temp_frames_[f - 1].rbegin(); it != temp_frames_[f - 1].rend(); ++it) {
                drop_slot(*it);
            }
        }
        for (auto d = scopes_.size(); d > scope_depth; --d) {
            for (auto it = scopes_[d - 1].rbegin(); it != scopes_[d - 1].rend(); ++it) {
                drop_slot(*it);
            }
        }
    }

    Operand rt(std::string fn, Ty result, std::vector<Operand> args) {
        mir::RtCall c{std::nullopt, result, std::move(fn), std::move(args)};
        if (!result.is_void()) {
            c.dst = temp();
        }
        const auto dst = c.dst;
        emit(std::move(c));
        return dst ? Operand::of(*dst, result) : Operand::imm_of(0, Ty::void_());
    }

    // A named local or parameter, or an element of a Vec: using it by value
    // copies (or borrows) it.
    bool is_place(const ast::Expr& e) {
        const auto& x = strip_parens(e);
        // A field is read where it lies (in a temporary, for a made
        // struct), and `self` is the caller's: both are borrowed.
        if (x.kind == ast::NodeKind::MemberExpr) {
            const auto& m = static_cast<const ast::MemberExpr&>(x);
            return field_of(m).has_value() || box_pointee(m).has_value();
        }
        if (x.kind == ast::NodeKind::SelfExpr) {
            return has_self_;
        }
        if (x.kind == ast::NodeKind::IndexExpr) {
            const auto& ix = static_cast<const ast::IndexExpr&>(x);
            const auto bt = sema_ty(*ix.base);
            return bt
                   && (bt->kind == Ty::Kind::Vec || bt->kind == Ty::Kind::Span
                       || bt->kind == Ty::Kind::Array);
        }
        if (x.kind != ast::NodeKind::IdentExpr) {
            return false;
        }
        const auto* sym = res_.symbol_of(&x);
        return sym != nullptr && locals_.contains(sym);
    }

    // Where a place this function owns lies, for a move out of it: a local
    // an open scope drops, a binding's part of its scrutinee, or a field of
    // one of those. Nothing for anything else.
    std::optional<Operand> move_addr(const ast::Expr& e) {
        const auto& x = strip_parens(e);
        if (x.kind == ast::NodeKind::IdentExpr) {
            if (const auto s = owned_slot(x)) {
                return Operand::addr_of(*s);
            }
            const auto* sym = res_.symbol_of(&x);
            if (const auto it = bound_at_.find(sym); sym != nullptr && it != bound_at_.end()) {
                return it->second;
            }
            return std::nullopt;
        }
        if (x.kind == ast::NodeKind::MemberExpr) {
            const auto& m = static_cast<const ast::MemberExpr&>(x);
            const auto f = field_of(m);
            if (!f) {
                return std::nullopt;
            }
            const auto base = move_addr(*m.base);
            return base ? std::optional<Operand>{field_addr(*base, *f)} : std::nullopt;
        }
        return std::nullopt;
    }

    // The slot of a named local that an open scope drops (a `let` / `var`,
    // a `sink` parameter), or nothing.
    std::optional<Slot> owned_slot(const ast::Expr& e) {
        const auto s = slot_of(e);
        if (!s) {
            return std::nullopt;
        }
        for (const auto& scope : scopes_) {
            if (std::ranges::find(scope, *s) != scope.end()) {
                return s;
            }
        }
        return std::nullopt;
    }

    // The slot of a named local, or nothing.
    std::optional<Slot> slot_of(const ast::Expr& e) {
        const auto& x = strip_parens(e);
        if (x.kind != ast::NodeKind::IdentExpr) {
            return std::nullopt;
        }
        const auto* sym = res_.symbol_of(&x);
        auto it = sym != nullptr ? locals_.find(sym) : locals_.end();
        return it != locals_.end() ? std::optional<Slot>{it->second} : std::nullopt;
    }

    // §6 the struct a field access reads, and the field's index; nothing
    // for any other member expression.
    std::optional<std::pair<std::uint32_t, std::uint32_t>> field_of(const ast::MemberExpr& m) {
        if (m.is_optional_chain || m.member_splice != nullptr) {
            return std::nullopt;
        }
        const auto bt = sema_ty(*m.base);
        if (!bt || bt->kind != Ty::Kind::Struct) {
            return std::nullopt;
        }
        // §A4 CASResult's two fields.
        if (const auto* st = res_.type_of(m.base.get());
            st != nullptr && st->kind() == sema::TypeKind::CasResult) {
            if (m.member == "succeeded" || m.member == "actual") {
                return std::pair{bt->elem, m.member == "succeeded" ? 0U : 1U};
            }
            return std::nullopt;
        }
        const auto* d = res_.type_of(m.base.get())->nominal_decl();
        const auto& fields = static_cast<const ast::StructDecl&>(*d).fields;
        for (std::size_t i = 0; i < fields.size(); ++i) {
            if (fields[i].name == m.member) {
                return std::pair{bt->elem, static_cast<std::uint32_t>(i)};
            }
        }
        return std::nullopt;
    }

    // The address of a place that can be written: a local, `self`, or a
    // field of one of those. Nothing for any other expression.
    std::optional<Operand> place_addr(const ast::Expr& e) {
        const auto& x = strip_parens(e);
        if (x.kind == ast::NodeKind::SelfExpr && has_self_) {
            return load(0);
        }
        if (x.kind == ast::NodeKind::IdentExpr) {
            const auto s = slot_of(x);
            if (!s) {
                // §4.5 a static lies in its global.
                if (const auto g = static_of(res_.symbol_of(&x))) {
                    return Operand::global_addr(*g);
                }
            }
            return s ? std::optional<Operand>{Operand::addr_of(*s)} : std::nullopt;
        }
        if (x.kind == ast::NodeKind::MemberExpr) {
            const auto& m = static_cast<const ast::MemberExpr&>(x);
            // §A3 a `MutPtr[T]`'s pointee is written where it points.
            if (pointee_of(m)) {
                return lower_as(*m.base, Ty::ptr());
            }
            // §18.3 a Box's cell, through the Box where it lies.
            if (const auto bt = box_pointee(m)) {
                const auto base = place_addr(*m.base);
                return base ? std::optional<Operand>{load_ptr(*base, *sema_ty(*m.base))}
                            : std::nullopt;
            }
            const auto f = field_of(m);
            if (!f) {
                return std::nullopt;
            }
            const auto base = place_addr(*m.base);
            return base ? std::optional<Operand>{field_addr(*base, *f)} : std::nullopt;
        }
        if (x.kind == ast::NodeKind::IndexExpr) {
            // §18 an element of a Vec that is itself a place (bounds-checked).
            const auto& ix = static_cast<const ast::IndexExpr&>(x);
            const auto vt = sema_ty(*ix.base);
            if (vt && vt->kind == Ty::Kind::Array && ix.indices.size() == 1) {
                const auto base = place_addr(*ix.base);
                return base ? array_elem(*base, *vt, *ix.indices[0]) : std::nullopt;
            }
            if (!vt || (vt->kind != Ty::Kind::Vec && vt->kind != Ty::Kind::Span)
                || ix.indices.size() != 1) {
                return std::nullopt;
            }
            const auto base = place_addr(*ix.base);
            return base ? std::optional<Operand>{elem_addr(load_ptr(*base, *vt), *ix.indices[0])}
                        : std::nullopt;
        }
        return std::nullopt;
    }

    // §A3 `p.value` on a `Ptr[T]` / `MutPtr[T]`: T, when it is a type the
    // backend lowers and owns nothing (a raw pointer carries no ownership).
    // §18.3 `b.value` on a `Box[T]`: T.
    std::optional<Ty> box_pointee(const ast::MemberExpr& m) {
        if (m.member != "value" || m.is_optional_chain) {
            return std::nullopt;
        }
        const auto bt = sema_ty(*m.base);
        if (!bt || bt->kind != Ty::Kind::Box) {
            return std::nullopt;
        }
        return mod_.types[bt->elem];
    }

    std::optional<Ty> pointee_of(const ast::MemberExpr& m) {
        const auto* bt = res_.type_of(m.base.get());
        if (m.member != "value" || m.is_optional_chain || bt == nullptr
            || (bt->kind() != sema::TypeKind::Ptr && bt->kind() != sema::TypeKind::MutPtr)) {
            return std::nullopt;
        }
        const auto t = ty_of_type(bt->inner());
        if (!t || t->is_void() || t->is_owned()) {
            unsupported(m.range, "a pointee of this type");
            return std::nullopt;
        }
        return t;
    }

    // Whether a place goes through a Vec's element (`v[i].x`).
    static bool through_index(const ast::Expr& e) {
        const auto& x = strip_parens(e);
        if (x.kind == ast::NodeKind::IndexExpr) {
            return true;
        }
        return x.kind == ast::NodeKind::MemberExpr
               && through_index(*static_cast<const ast::MemberExpr&>(x).base);
    }

    Operand field_addr(Operand base, std::pair<std::uint32_t, std::uint32_t> f) {
        const Temp t = temp();
        emit(mir::FieldAddr{t, base, f.first, f.second});
        return Operand::of(t, Ty::ptr());
    }

    // The address of a struct value: a place's own, or a temporary's that
    // holds a made value.
    Operand addr_of_value(const ast::Expr& e, Ty t) {
        if (auto p = place_addr(e)) {
            return *p;
        }
        // A part of a made value (`mk().m`, `mk()[0]`, `Box.new(x).value`)
        // is addressed inside the temporary that owns it, for the same
        // reason as the value itself, below.
        if (t.is_owned()) {
            if (const auto p = part_addr(e)) {
                return *p;
            }
        }
        // A made owned value is a statement temporary (dropped when the
        // statement ends), addressed where it lies: a binding moved out of
        // it empties its part there, so that drop skips the part.
        if (t.is_owned() && !is_place(e)) {
            const Operand v = lower_as(e, t);
            const Slot s = new_slot(t);
            store(s, v);
            if (v.ty.is_owned()) {
                temp_frames_.back().push_back(s);
            }
            return Operand::addr_of(s);
        }
        // An owned place is borrowed: this slot only gives it an address
        // and never drops it.
        const Operand v = t.is_owned() ? lower_borrow(e) : lower_as(e, t);
        const Slot s = new_slot(t);
        store(s, v);
        return Operand::addr_of(s);
    }

    // Where a field, a Box's pointee or an element of a value lies, the
    // value itself addressed by addr_of_value (so in the temporary that
    // owns a made one). Nothing for any other expression.
    std::optional<Operand> part_addr(const ast::Expr& e) {
        const auto& x = strip_parens(e);
        if (x.kind == ast::NodeKind::MemberExpr) {
            const auto& m = static_cast<const ast::MemberExpr&>(x);
            const auto bt = sema_ty(*m.base);
            if (!bt) {
                return std::nullopt;
            }
            if (const auto f = field_of(m)) {
                return field_addr(addr_of_value(*m.base, *bt), *f);
            }
            if (box_pointee(m)) {
                return load_ptr(addr_of_value(*m.base, *bt), *bt);
            }
            return std::nullopt;
        }
        if (x.kind == ast::NodeKind::IndexExpr) {
            const auto& ix = static_cast<const ast::IndexExpr&>(x);
            const auto vt = sema_ty(*ix.base);
            if (vt && vt->kind == Ty::Kind::Array && ix.indices.size() == 1) {
                return array_elem(addr_of_value(*ix.base, *vt), *vt, *ix.indices[0]);
            }
            if (!vt || (vt->kind != Ty::Kind::Vec && vt->kind != Ty::Kind::Span)
                || ix.indices.size() != 1) {
                return std::nullopt;
            }
            return elem_addr(load_ptr(addr_of_value(*ix.base, *vt), *vt), *ix.indices[0]);
        }
        return std::nullopt;
    }

    Operand load_ptr(Operand at, Ty t) {
        const Temp d = temp();
        emit(mir::LoadPtr{d, at, t});
        return Operand::of(d, t);
    }

    // §17.4 a Vec a `for` is iterating can't change under it (the C++
    // backend's range-for would be undefined; a borrowed element would
    // dangle): such a change is reported.
    std::vector<Slot> iterating_;
    // The local a place is part of (`self` is slot 0, its address's), or
    // nothing.
    std::optional<Slot> root_slot(const ast::Expr& e) {
        const auto& x = strip_parens(e);
        if (x.kind == ast::NodeKind::MemberExpr) {
            return root_slot(*static_cast<const ast::MemberExpr&>(x).base);
        }
        if (x.kind == ast::NodeKind::IndexExpr) {
            return root_slot(*static_cast<const ast::IndexExpr&>(x).base);
        }
        if (x.kind == ast::NodeKind::SelfExpr) {
            return has_self_ ? std::optional<Slot>{0} : std::nullopt;
        }
        return slot_of(x);
    }
    // Likewise a value a `match` arm's binding borrows part of (the C++
    // backend's reference would dangle).
    std::vector<Slot> matching_;
    bool check_not_iterating(const ast::Expr& base, diag::SourceRange r) {
        const auto s = root_slot(base);
        if (s && std::ranges::contains(iterating_, *s)) {
            unsupported(r, "changing a Vec while a `for` iterates it");
            return false;
        }
        if (s && std::ranges::contains(matching_, *s)) {
            unsupported(r, "changing a value while a `match` arm or `if let` borrows part of it");
            return false;
        }
        return true;
    }

    // §19.10 the address of element `index` of the Vec `vec`, which panics
    // ("index out of range") unless 0 <= index < its length.
    Operand elem_addr(Operand vec, const ast::Expr& index) {
        const Operand len = rt(vec.ty.kind == Ty::Kind::Span ? "__vstr_view_len" : "__vstr_vec_len",
                               Ty::integer(64, false), {vec});
        const auto iu = checked_index(index, len);
        if (!iu) {
            return Operand::imm_of(0, Ty::void_());
        }
        const Temp a = temp();
        emit(mir::ElemAddr{a, vec, *iu, mod_.types[vec.ty.elem]});
        return Operand::of(a, Ty::ptr());
    }

    // §4 where element `index` of the array of type `at` at `base` lies,
    // the index checked against its length.
    std::optional<Operand> array_elem(Operand base, Ty at, const ast::Expr& index) {
        const auto iu = checked_index(index, Operand::imm_of(static_cast<std::int64_t>(at.count),
                                                             Ty::integer(64, false)));
        if (!iu) {
            return std::nullopt;
        }
        const Temp a = temp();
        emit(mir::ArrayElemAddr{a, base, *iu, at});
        return Operand::of(a, Ty::ptr());
    }

    // An index made and checked against `len` (an unsigned i64): a
    // negative one or one past the end panics. Nothing when the index's
    // type isn't lowered (reported).
    std::optional<Operand> checked_index(const ast::Expr& index, Operand len) {
        const auto it = sema_ty(index);
        if (!it || it->kind != Ty::Kind::Int || it->bits > 64) {
            unsupported(index.range, "an index of this type");
            return std::nullopt;
        }
        Operand i = lower_as(index, *it);
        if (it->is_signed) {
            panic_if(cmp(mir::CmpOp::Lt, i, Operand::imm_of(0, *it)), "index out of range");
        }
        if (it->bits < 64) {
            const Temp w = temp();
            emit(mir::Cast{w, i, Ty::integer(64, it->is_signed)});
            i = Operand::of(w, Ty::integer(64, it->is_signed));
        }
        Operand iu = i;
        iu.ty = Ty::integer(64, false);
        panic_if(cmp(mir::CmpOp::Ge, iu, len), "index out of range");
        return iu;
    }

    // An owned value made by an expression, kept in a statement temporary
    // (dropped when the statement ends) so it can be borrowed.
    Operand materialize(Operand v) {
        const Slot s = new_slot(v.ty);
        temp_frames_.back().push_back(s);
        store(s, v);
        return v;
    }

    // An owned-type expression where it is only read: a place as it is, a
    // made value through a temporary.
    Operand lower_borrow(const ast::Expr& e) {
        const auto t = sema_ty(e);
        if (!t || !t->is_owned()) {
            return unsupported(e.range, "borrowing a value of this type");
        }
        if (is_place(e)) {
            return lower_expr(e, t);
        }
        const Operand v = lower_as(e, *t);
        return v.ty.is_owned() ? materialize(v) : v;
    }

    void lower_stmt(const ast::Stmt& s) {
        const auto outer_range = stmt_range_;
        stmt_range_ = s.range;
        temp_frames_.emplace_back();
        lower_stmt_inner(s);
        auto temps = std::move(temp_frames_.back());
        temp_frames_.pop_back();
        if (!terminated()) {
            for (auto it = temps.rbegin(); it != temps.rend(); ++it) {
                drop_slot(*it);
            }
        }
        stmt_range_ = outer_range;
    }

    void lower_stmt_inner(const ast::Stmt& s) {
        if (!s.attributes.empty()) {
            unsupported(s.range, "a statement attribute");
            return;
        }
        switch (s.kind) {
        case ast::NodeKind::LetStmt: {
            const auto& l = static_cast<const ast::LetStmt&>(s);
            lower_binding(s, l.pattern.get(), l.value.get());
            break;
        }
        case ast::NodeKind::VarStmt: {
            const auto& v = static_cast<const ast::VarStmt&>(s);
            lower_binding(s, v.pattern.get(), v.value.get());
            break;
        }
        case ast::NodeKind::ExprStmt: {
            // An owned value nothing takes is dropped with the statement.
            const auto& ex = *static_cast<const ast::ExprStmt&>(s).expr;
            const Operand v = lower_expr(ex, std::nullopt);
            // A place read here is still its owner's.
            if (v.ty.is_owned() && !terminated() && !is_place(ex)) {
                (void)materialize(v);
            }
            break;
        }
        case ast::NodeKind::ReturnStmt: {
            const auto& r = static_cast<const ast::ReturnStmt&>(s);
            // The value is made first, then everything open drops.
            if (r.value != nullptr) {
                const Operand v = lower_as(*r.value, value_ty_);
                drop_from(0, 0);
                terminate(mir::Ret{throws_ ? ok_of(v) : v});
            } else if (throws_) {
                drop_from(0, 0);
                terminate(mir::Ret{ok_of(Operand::imm_of(0, Ty::void_()))});
            } else if (unit_main_) {
                drop_from(0, 0);
                terminate(mir::Ret{Operand::imm_of(0, Ty::integer(32, true))});
            } else {
                drop_from(0, 0);
                terminate(mir::Ret{});
            }
            break;
        }
        case ast::NodeKind::AssignStmt:
            lower_assign(static_cast<const ast::AssignStmt&>(s));
            break;
        case ast::NodeKind::WhileStmt:
            lower_while(static_cast<const ast::WhileStmt&>(s));
            break;
        case ast::NodeKind::ForStmt:
            lower_for(static_cast<const ast::ForStmt&>(s));
            break;
        case ast::NodeKind::BreakStmt:
        case ast::NodeKind::ContinueStmt: {
            const bool is_break = s.kind == ast::NodeKind::BreakStmt;
            const auto& label = is_break ? static_cast<const ast::BreakStmt&>(s).label
                                         : static_cast<const ast::ContinueStmt&>(s).label;
            const Loop* target = nullptr;
            for (auto it = loops_.rbegin(); it != loops_.rend(); ++it) {
                if (label.empty() || it->label == label) {
                    target = &*it;
                    break;
                }
            }
            if (target == nullptr) {
                unsupported(s.range, "a break or continue outside a loop");
                break;
            }
            ensure_open();
            drop_from(target->scope_depth, target->temp_depth);
            terminate(mir::Br{is_break ? target->exit : target->cont});
            break;
        }
        case ast::NodeKind::WithStmt: {
            // §14 `with RawMemory { … }` discharges a capability at compile
            // time: the body is an ordinary block. A `with` that binds a
            // value isn't lowered yet.
            const auto& w = static_cast<const ast::WithStmt&>(s);
            if (w.body == nullptr || w.body->kind != ast::NodeKind::BlockExpr
                || std::ranges::any_of(w.bindings, [](const ast::WithBinding& b) {
                       return b.value != nullptr || !b.name.empty();
                   })) {
                unsupported(s.range, "a `with` that binds a value");
                break;
            }
            lower_block(static_cast<const ast::BlockExpr&>(*w.body), std::nullopt);
            break;
        }
        default:
            unsupported(s.range, "this statement");
            break;
        }
    }

    void lower_binding(const ast::Stmt& s, const ast::Pattern* pat, const ast::Expr* value) {
        if (pat != nullptr && pat->kind == ast::NodeKind::TuplePat && value != nullptr
            && lower_split(static_cast<const ast::TuplePat&>(*pat), *value)) {
            return;
        }
        if (pat == nullptr
            || (pat->kind != ast::NodeKind::BindPat && pat->kind != ast::NodeKind::IdentPat)) {
            unsupported(s.range, "a destructuring binding");
            return;
        }
        const auto* sym = res_.binding_symbol(&s);
        if (sym == nullptr || sym->type == nullptr) {
            unsupported(s.range, "a binding sema didn't type");
            return;
        }
        auto t = ty_of_type(sym->type);
        if (!t || t->is_void()) {
            unsupported(s.range, std::format("a binding of type {}", sym->type->describe()));
            return;
        }
        const Slot slot = new_slot(*t);
        if (value != nullptr) {
            const Operand v = lower_as(*value, *t);
            store(slot, v);
        }
        locals_[sym] = slot;
        if (t->is_owned()) {
            scopes_.back().push_back(slot);
        }
    }

    // §18.4 `let (lo, hi) = s.split(at: k)`: the two views, bound by
    // name. False when the binding isn't that (it is reported then).
    bool lower_split(const ast::TuplePat& tp, const ast::Expr& value) {
        const auto& x = strip_parens(value);
        if (x.kind != ast::NodeKind::CallExpr || tp.elements.size() != 2) {
            return false;
        }
        const auto& c = static_cast<const ast::CallExpr&>(x);
        if (c.callee->kind != ast::NodeKind::MemberExpr || c.args.size() != 1) {
            return false;
        }
        const auto& m = static_cast<const ast::MemberExpr&>(*c.callee);
        const auto st = sema_ty(*m.base);
        const auto kt = sema_ty(*c.args[0].value);
        if (m.member != "split" || m.is_optional_chain || !st || st->kind != Ty::Kind::Span || !kt
            || kt->kind != Ty::Kind::Int || kt->bits != 64) {
            return false;
        }
        const Operand v = lower_as(*m.base, *st);
        const Operand k = lower_as(*c.args[0].value, *kt);
        const Operand size = elem_size(mod_.types[st->elem]);
        for (std::size_t i = 0; i < 2; ++i) {
            const auto* p = tp.elements[i].get();
            const Operand part = rt("__vstr_view_split", *st,
                                    {v, k, size, Operand::imm_of(i == 1 ? 1 : 0, Ty::boolean())});
            if (p == nullptr || p->kind == ast::NodeKind::WildcardPat) {
                continue;
            }
            const auto* sym = res_.pattern_symbol(p);
            if (sym == nullptr) {
                unsupported(p->range, "this binding pattern");
                return true;
            }
            const Slot slot = new_slot(*st);
            store(slot, part);
            locals_[sym] = slot;
        }
        return true;
    }

    void lower_assign(const ast::AssignStmt& a) {
        const auto& target = strip_parens(*a.target);
        if (target.kind == ast::NodeKind::IndexExpr) {
            // §18 `v[i] = x`: x is made, then the element's old value drops.
            const auto& ix = static_cast<const ast::IndexExpr&>(target);
            const auto vt = sema_ty(*ix.base);
            const auto& base = strip_parens(*ix.base);
            if (vt && vt->kind == Ty::Kind::Array && ix.indices.size() == 1
                && a.op == ast::AssignOp::Assign) {
                const Ty et = mod_.types[vt->elem];
                const Operand v = lower_as(*a.value, et);
                const auto at = place_addr(target);
                if (!at) {
                    unsupported(a.target->range, "an assignment to this place");
                    return;
                }
                if (et.is_owned()) {
                    drop_at(*at, et);  // the new value is made first
                }
                emit(mir::StorePtr{*at, v});
                return;
            }
            if (!vt || (vt->kind != Ty::Kind::Vec && vt->kind != Ty::Kind::Span)
                || ix.indices.size() != 1 || a.op != ast::AssignOp::Assign
                || (base.kind != ast::NodeKind::IdentExpr && base.kind != ast::NodeKind::MemberExpr)
                || !is_place(base)) {
                unsupported(a.target->range, "an assignment to this place");
                return;
            }
            if (!check_not_iterating(*ix.base, a.range)) {
                return;
            }
            const Ty e = mod_.types[vt->elem];
            const Operand v = lower_as(*a.value, e);
            const auto place = place_addr(base);
            if (!place) {
                unsupported(a.target->range, "an assignment to this place");
                return;
            }
            const Operand at = elem_addr(load_ptr(*place, *vt), *ix.indices[0]);
            if (e.is_owned()) {
                drop_at(at, e);
            }
            emit(mir::StorePtr{at, v});
            return;
        }
        const sema::Symbol* sym =
            target.kind == ast::NodeKind::IdentExpr ? res_.symbol_of(&target) : nullptr;
        auto it = sym != nullptr ? locals_.find(sym) : locals_.end();
        if (it == locals_.end()) {
            // §6 a field of a local or of `self`, or `self` itself: the
            // value is made first, then stored through the place's address.
            // A compound assignment reads the place before its operand.
            const auto t = sema_ty(target);
            if (!t || t->is_void()
                || (target.kind != ast::NodeKind::MemberExpr
                    && target.kind != ast::NodeKind::SelfExpr)) {
                unsupported(a.target->range, "an assignment to this place");
                return;
            }
            // Through `v[i]`, any write changes what a `for` over `v` reads.
            if ((t->is_owned() || through_index(target)) && !check_not_iterating(target, a.range)) {
                return;
            }
            if (a.op == ast::AssignOp::Assign) {
                // The new value is made before the old one drops.
                const Operand v = lower_as(*a.value, *t);
                const auto at = place_addr(target);
                if (!at) {
                    unsupported(a.target->range, "an assignment to this place");
                    return;
                }
                if (t->is_owned()) {
                    drop_at(*at, *t);
                }
                emit(mir::StorePtr{*at, v});
                return;
            }
            if (t->is_owned()) {
                unsupported(a.range, "a compound assignment to an owned value");
                return;
            }
            const auto at = place_addr(target);
            if (!at) {
                unsupported(a.target->range, "an assignment to this place");
                return;
            }
            const Operand cur = load_ptr(*at, *t);
            const Operand rhs = lower_as(*a.value, *t);
            if (const auto r = compound(a, cur, rhs)) {
                emit(mir::StorePtr{*at, *r});
            }
            return;
        }
        const Slot slot = it->second;
        const Ty t = fn_->slots[slot];
        if (a.op == ast::AssignOp::Assign) {
            if (t.is_owned() && !check_not_iterating(target, a.range)) {
                return;
            }
            // The new value is made before the old one drops (`s = f(s)`).
            const Operand v = lower_as(*a.value, t);
            if (t.is_owned()) {
                drop_slot(slot);
            }
            store(slot, v);
            return;
        }
        if (t.is_owned()) {
            unsupported(a.range, "a compound assignment to a String");
            return;
        }
        const Operand cur = load(slot);
        const Operand rhs = lower_as(*a.value, t);
        if (const auto r = compound(a, cur, rhs)) {
            store(slot, *r);
        }
    }

    // The value `cur op= rhs` stores, or nothing (reported).
    std::optional<Operand> compound(const ast::AssignStmt& a, Operand cur, Operand rhs) {
        const Ty t = cur.ty;
        if (t.is_float()) {
            static constexpr std::pair<ast::AssignOp, ast::BinaryOp> ops[] = {
                {ast::AssignOp::AddAssign, ast::BinaryOp::Add},
                {ast::AssignOp::SubAssign, ast::BinaryOp::Sub},
                {ast::AssignOp::MulAssign, ast::BinaryOp::Mul},
                {ast::AssignOp::DivAssign, ast::BinaryOp::Div},
                {ast::AssignOp::ModAssign, ast::BinaryOp::Mod},
            };
            for (const auto& [aop, bop] : ops) {
                if (aop == a.op) {
                    return bin(*float_op(bop), cur, rhs);
                }
            }
            unsupported(a.range, "this compound assignment on a float");
            return std::nullopt;
        }
        if (t.kind != Ty::Kind::Int && t.kind != Ty::Kind::Bool) {
            unsupported(a.range, "a compound assignment of this type");
            return std::nullopt;
        }
        Operand r;
        switch (a.op) {
        case ast::AssignOp::AddAssign:
            r = arith(ast::BinaryOp::Add, cur, rhs);
            break;
        case ast::AssignOp::SubAssign:
            r = arith(ast::BinaryOp::Sub, cur, rhs);
            break;
        case ast::AssignOp::MulAssign:
            r = arith(ast::BinaryOp::Mul, cur, rhs);
            break;
        case ast::AssignOp::DivAssign:
            r = divide(cur, rhs, false);
            break;
        case ast::AssignOp::ModAssign:
            r = divide(cur, rhs, true);
            break;
        case ast::AssignOp::BitAndAssign:
            r = bin(mir::BinOp::And, cur, rhs);
            break;
        case ast::AssignOp::BitOrAssign:
            r = bin(mir::BinOp::Or, cur, rhs);
            break;
        case ast::AssignOp::BitXorAssign:
            r = bin(mir::BinOp::Xor, cur, rhs);
            break;
        case ast::AssignOp::ShlAssign:
            r = shift(true, cur, rhs);
            break;
        case ast::AssignOp::ShrAssign:
            r = shift(false, cur, rhs);
            break;
        default:
            unsupported(a.range, "this compound assignment");
            return std::nullopt;
        }
        return r;
    }

    // §17.4 `for x in lo..<hi` / `for x in lo..hi`: the bounds evaluate once,
    // left to right, and `x` is an immutable binding of the range's type.
    // `continue` goes to the step. An inclusive range tests for its last
    // value before stepping, so `lo..MAX` ends rather than overflowing.
    void lower_for(const ast::ForStmt& f) {
        const auto& iter = strip_parens(*f.iter);
        if (const auto vt = sema_ty(iter); vt && vt->kind == Ty::Kind::Vec) {
            lower_for_vec(f, *vt);
            return;
        }
        if (const auto ct = sema_ty(iter); ct && ct->kind == Ty::Kind::Chunks) {
            lower_for_chunks(f, *ct);
            return;
        }
        const auto* range = iter.kind == ast::NodeKind::BinaryExpr
                                 ? static_cast<const ast::BinaryExpr*>(&iter)
                                 : nullptr;
        if (range == nullptr
            || (range->op != ast::BinaryOp::Range && range->op != ast::BinaryOp::RangeLt)) {
            unsupported(f.iter->range, "a `for` over anything but a range");
            return;
        }
        if (f.pattern != nullptr && f.pattern->kind != ast::NodeKind::IdentPat
            && f.pattern->kind != ast::NodeKind::BindPat
            && f.pattern->kind != ast::NodeKind::WildcardPat) {
            unsupported(f.pattern->range, "a destructuring `for` binding");
            return;
        }
        const auto t = sema_ty(*range);
        if (!t || t->kind != Ty::Kind::Int) {
            unsupported(f.iter->range, "a range of this type");
            return;
        }
        const bool inclusive = range->op == ast::BinaryOp::Range;
        const Slot k = new_slot(*t);
        const Slot end = new_slot(*t);
        store(k, lower_as(*range->lhs, *t));
        store(end, lower_as(*range->rhs, *t));
        if (const auto* sym = res_.binding_symbol(&f); sym != nullptr) {
            locals_[sym] = k;
        }
        const BlockId test = new_block();
        const BlockId body = new_block();
        const BlockId step = new_block();
        const BlockId exit = new_block();
        ensure_open();
        terminate(mir::Br{test});
        switch_to(test);
        terminate(mir::CondBr{cmp(inclusive ? mir::CmpOp::Le : mir::CmpOp::Lt, load(k), load(end)),
                              body, exit});
        switch_to(body);
        loops_.push_back({f.label, step, exit, scopes_.size(), temp_frames_.size()});
        lower_body(*f.body);
        loops_.pop_back();
        terminate(mir::Br{step});
        switch_to(step);
        const Operand cur = load(k);
        if (inclusive) {
            // The last value has run: stop before stepping past it.
            const BlockId next = new_block();
            terminate(mir::CondBr{cmp(mir::CmpOp::Eq, cur, load(end)), exit, next});
            switch_to(next);
        }
        // k < end here, so the step can't overflow.
        store(k, bin(mir::BinOp::Add, cur, Operand::imm_of(1, *t)));
        terminate(mir::Br{inclusive ? body : test});
        switch_to(exit);
    }

    // §18 `for x in v` over a Vec: v is borrowed once, and x reads each
    // element in turn without owning it (as the C++ backend's `auto&&`).
    // §18.4 `for chunk in s.chunks(of: n)`: each chunk in turn, a view.
    void lower_for_chunks(const ast::ForStmt& f, Ty ct) {
        if (f.pattern != nullptr && f.pattern->kind != ast::NodeKind::IdentPat
            && f.pattern->kind != ast::NodeKind::BindPat
            && f.pattern->kind != ast::NodeKind::WildcardPat) {
            unsupported(f.pattern->range, "a destructuring `for` binding");
            return;
        }
        const Ty u64 = Ty::integer(64, false);
        const Slot cs = new_slot(ct);
        store(cs, lower_as(*f.iter, ct));
        const Operand n = rt("__vstr_chunks_count", u64, {load(cs)});
        const Operand size = elem_size(mod_.types[ct.elem]);
        const Slot i = new_slot(u64);
        const Slot x = new_slot(Ty::span(ct.elem));
        store(i, Operand::imm_of(0, u64));
        if (const auto* sym = res_.binding_symbol(&f); sym != nullptr) {
            locals_[sym] = x;
        }
        const BlockId test = new_block();
        const BlockId body = new_block();
        const BlockId step = new_block();
        const BlockId exit = new_block();
        ensure_open();
        terminate(mir::Br{test});
        switch_to(test);
        terminate(mir::CondBr{cmp(mir::CmpOp::Lt, load(i), n), body, exit});
        switch_to(body);
        store(x, rt("__vstr_chunks_at", Ty::span(ct.elem), {load(cs), load(i), size}));
        loops_.push_back({f.label, step, exit, scopes_.size(), temp_frames_.size()});
        lower_body(*f.body);
        loops_.pop_back();
        terminate(mir::Br{step});
        switch_to(step);
        store(i, bin(mir::BinOp::Add, load(i), Operand::imm_of(1, u64)));
        terminate(mir::Br{test});
        switch_to(exit);
    }

    void lower_for_vec(const ast::ForStmt& f, Ty vt) {
        if (f.pattern != nullptr && f.pattern->kind != ast::NodeKind::IdentPat
            && f.pattern->kind != ast::NodeKind::BindPat
            && f.pattern->kind != ast::NodeKind::WildcardPat) {
            unsupported(f.pattern->range, "a destructuring `for` binding");
            return;
        }
        const Ty et = mod_.types[vt.elem];
        const Operand v = lower_borrow(*f.iter);
        const Operand len = rt("__vstr_vec_len", Ty::integer(64, false), {v});
        const Slot i = new_slot(Ty::integer(64, false));
        const Slot x = new_slot(et);
        store(i, Operand::imm_of(0, Ty::integer(64, false)));
        if (const auto* sym = res_.binding_symbol(&f); sym != nullptr) {
            locals_[sym] = x;  // borrowed: not in any scope's drops
        }
        const auto it_slot = root_slot(*f.iter);
        if (it_slot) {
            iterating_.push_back(*it_slot);
        }
        const BlockId test = new_block();
        const BlockId body = new_block();
        const BlockId step = new_block();
        const BlockId exit = new_block();
        ensure_open();
        terminate(mir::Br{test});
        switch_to(test);
        const Operand cur = load(i);
        terminate(mir::CondBr{cmp(mir::CmpOp::Lt, cur, len), body, exit});
        switch_to(body);
        const Temp at = temp();
        emit(mir::ElemAddr{at, v, load(i), et});
        const Temp e = temp();
        emit(mir::LoadPtr{e, Operand::of(at, Ty::ptr()), et});
        store(x, Operand::of(e, et));
        loops_.push_back({f.label, step, exit, scopes_.size(), temp_frames_.size()});
        lower_body(*f.body);
        loops_.pop_back();
        terminate(mir::Br{step});
        switch_to(step);
        store(i, bin(mir::BinOp::Add, load(i), Operand::imm_of(1, Ty::integer(64, false))));
        terminate(mir::Br{test});
        switch_to(exit);
        if (it_slot) {
            iterating_.pop_back();
        }
    }

    void lower_while(const ast::WhileStmt& w) {
        const BlockId cond = new_block();
        const BlockId body = new_block();
        const BlockId exit = new_block();
        ensure_open();
        terminate(mir::Br{w.repeat ? body : cond});
        switch_to(cond);
        // The condition's temporaries drop each time it is tested.
        temp_frames_.emplace_back();
        const Operand c = lower_as(*w.cond, Ty::boolean());
        auto cond_temps = std::move(temp_frames_.back());
        temp_frames_.pop_back();
        for (auto it = cond_temps.rbegin(); it != cond_temps.rend(); ++it) {
            drop_slot(*it);
        }
        terminate(mir::CondBr{c, body, exit});
        switch_to(body);
        loops_.push_back({w.label, cond, exit, scopes_.size(), temp_frames_.size()});
        lower_body(*w.body);
        loops_.pop_back();
        terminate(mir::Br{cond});
        switch_to(exit);
    }

    void lower_body(const ast::Expr& e) {
        if (e.kind == ast::NodeKind::BlockExpr) {
            (void)lower_block(static_cast<const ast::BlockExpr&>(e), std::nullopt);
        } else {
            (void)lower_expr(e, std::nullopt);
        }
    }

    // ----------------------------------------------------------- expressions

    std::optional<Ty> sema_ty(const ast::Expr& e) {
        const auto t = res_.type_of(&e);
        if (t == nullptr) {
            return std::nullopt;
        }
        return ty_of_type(t);
    }

    // The immediate the comptime folder computed for `e`, if it folded to a
    // scalar. An integer takes `hint`'s type when there is one.
    std::optional<Operand> folded(const ast::Expr& e, std::optional<Ty> hint) {
        const auto* fv = res_.folded_value(&e);
        using CK = sema::ComptimeValue::Kind;
        // §12.1 a folded `[N]T`: its elements stored in place.
        if (fv != nullptr && fv->kind == CK::Vector) {
            const auto t = hint && hint->kind == Ty::Kind::Array ? hint : sema_ty(e);
            if (!t || t->kind != Ty::Kind::Array || fv->elements.size() != t->count) {
                return std::nullopt;
            }
            const Slot s = new_slot(*t);
            const Ty et = mod_.types[t->elem];
            for (std::size_t i = 0; i < fv->elements.size(); ++i) {
                const auto& x = fv->elements[i];
                Operand v;
                if (x.kind == CK::Int || x.kind == CK::UInt || x.kind == CK::Bool) {
                    v = Operand::imm_of(x.kind == CK::Int    ? x.i
                                        : x.kind == CK::UInt ? static_cast<std::int64_t>(x.u)
                                                             : (x.b ? 1 : 0),
                                        et);
                } else if (x.kind == CK::Float && et.is_float()) {
                    v = Operand::fimm_of(x.f, et);
                } else {
                    return std::nullopt;
                }
                const Temp a = temp();
                emit(mir::ArrayElemAddr{a, Operand::addr_of(s),
                                        Operand::imm_of(static_cast<std::int64_t>(i),
                                                        Ty::integer(64, false)),
                                        *t});
                emit(mir::StorePtr{Operand::of(a, Ty::ptr()), v});
            }
            return load(s);
        }
        if (fv == nullptr
            || (fv->kind != CK::Int && fv->kind != CK::UInt && fv->kind != CK::Bool
                && fv->kind != CK::Float && fv->kind != CK::String)) {
            return std::nullopt;
        }
        if (fv->kind == CK::String) {
            const auto t = ty_of_kind(fv->type);
            return t && t->kind == Ty::Kind::Str ? std::optional<Operand>{string_operand(fv->s)}
                                                 : std::nullopt;
        }
        auto t = ty_of_kind(fv->type);
        if (fv->kind == CK::Float) {
            if (t && t->is_float() && hint && hint->is_float()) {
                t = hint;
            }
            return t && t->is_float() ? std::optional<Operand>{Operand::fimm_of(fv->f, *t)}
                                      : std::nullopt;
        }
        if (t && t->kind == Ty::Kind::Int && hint && hint->kind == Ty::Kind::Int) {
            t = hint;
        }
        if (!t || t->is_void()) {
            return std::nullopt;
        }
        // An immediate holds its value sign-extended from 64 bits, so a
        // 128-bit constant from 2^63 up has no immediate (it lowers from
        // its expression instead).
        if (t->bits > 64 && fv->kind == CK::UInt
            && fv->u > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            return std::nullopt;
        }
        const std::int64_t raw = fv->kind == CK::Int    ? fv->i
                                 : fv->kind == CK::UInt ? static_cast<std::int64_t>(fv->u)
                                                        : (fv->b ? 1 : 0);
        return Operand::imm_of(normalize(raw, *t), *t);
    }

    // Lowers `e` where a value of type `want` is required. Sema can accept a
    // program whose types the backend can't pin (an unannotated `var i = 0`
    // is an Int, yet compares against an Int32); that is reported rather
    // than lowered to IR whose types disagree. An expression that diverges
    // (its block ended in a `return` or a panic) has no value to check.
    Operand lower_as(const ast::Expr& e, Ty want) {
        if (const auto inner = optional_inner(want)) {
            // §9 `nil` is `.none`; a T where a T? is wanted is `.some`.
            if (strip_parens(e).kind == ast::NodeKind::NilLit) {
                return Operand::imm_of(0, want);
            }
            if (const auto st = sema_ty(e); st && !same_ty(*st, want)) {
                const Operand v = lower_as(e, *inner);
                return v.ty.is_void() ? v : some_of(want, v);
            }
        }
        if (want.is_owned()) {
            // §18 a string view flowing into a String slot is copied in.
            // (also a view sema let through unmarked, as a `.some("x")`
            // payload of a String?).
            const auto et = sema_ty(e);
            if (res_.needs_string_coercion(&e)
                || (want.kind == Ty::Kind::String && et && et->kind == Ty::Kind::Str)) {
                const Operand view = lower_expr(e, Ty::str());
                if (view.ty.kind != Ty::Kind::Str) {
                    return unsupported(e.range, "this string coercion");
                }
                return rt("__vstr_string_from_view", Ty::string(), {view});
            }
            // §19.2 a place sema found moved, in storage this function
            // owns (a local, a `sink` parameter, a field of one, a `match`
            // / `if let` binding's part of its scrutinee), is moved out:
            // the part is left empty (all zero), so whatever drops it later
            // (its scope's end, an assignment, its owner's drop) drops
            // nothing there. Any other named value used by value is copied:
            // a read parameter, `self`, an element.
            if (is_place(e)) {
                if (res_.is_move(&strip_parens(e))) {
                    if (const auto at = move_addr(e)) {
                        const Operand v = load_ptr(*at, want);
                        emit(mir::StorePtr{*at, Operand::imm_of(0, want)});
                        return v;
                    }
                }
                return copy_of(lower_borrow(e));
            }
        }
        // §4, §18.3 an `[N]T` where a Span (or MutSpan) is wanted: a view
        // of the array where it lies.
        if (want.kind == Ty::Kind::Span) {
            if (const auto at = sema_ty(e); at && at->kind == Ty::Kind::Array) {
                if (at->elem != want.elem) {
                    return unsupported(e.range, "this array as a Span");
                }
                const Operand p = addr_of_value(e, *at);
                return rt("__vstr_view_of", want,
                          {p, Operand::imm_of(static_cast<std::int64_t>(at->count),
                                              Ty::integer(64, true))});
            }
        }
        if (want.kind == Ty::Kind::Str) {
            if (const auto t = sema_ty(e); t && t->kind == Ty::Kind::String) {
                return rt("__vstr_string_view", Ty::str(), {lower_borrow(e)});
            }
        }
        Operand v = lower_expr(e, want);
        if (v.ty == want || failed_ || (v.ty.is_void() && terminated())) {
            return v;
        }
        return unsupported(e.range,
                           std::format("a value of type {} where {} is expected",
                                       ty_spelling(v.ty),
                                       ty_spelling(want)));
    }

    // §4.5 the global a static symbol names, or nothing.
    std::optional<std::uint32_t> static_of(const sema::Symbol* sym) const {
        if (sym == nullptr || sym->kind != sema::SymbolKind::Static || sym->decl == nullptr
            || sym->decl->kind != ast::NodeKind::Static) {
            return std::nullopt;
        }
        const auto it = static_index_.find(static_cast<const ast::StaticDecl*>(sym->decl));
        return it != static_index_.end() ? std::optional<std::uint32_t>{it->second}
                                         : std::nullopt;
    }

    // §14.14 the builtin `Context` (no user struct of that name): an opaque
    // 256-byte register image, as both C++ preludes size it.
    std::optional<Ty> builtin_context(const ast::Decl* d) {
        if (d == nullptr || d->kind != ast::NodeKind::Struct
            || static_cast<const ast::StructDecl*>(d)->name != "Context"
            || struct_index_.contains(static_cast<const ast::StructDecl*>(d))) {
            return std::nullopt;
        }
        return Ty::array(intern(Ty::integer(8, false)), 256, false);
    }

    // §A4 a builtin enum with no payloads (`MemoryOrder`, `TlbScope`, ...),
    // named outside the unit: an enum of tags like any other.
    std::optional<Ty> builtin_enum(const ast::EnumDecl& d) {
        if (std::ranges::any_of(d.cases, [](const auto& c) { return !c.payload.empty(); })) {
            return std::nullopt;
        }
        std::vector<std::vector<Ty>> cases(d.cases.size());
        const auto index = synth_enum(d.name, std::move(cases));
        enum_decls_[index] = &d;
        enum_index_[&d] = index;
        if (owns_settled_ && enum_nocopy_.size() == index) {
            enum_nocopy_.push_back(false);
        }
        return enum_ty(index);
    }

    // §A4 `CASResult[T]` as a struct `{ succeeded: Bool, actual: T }`, one
    // per T.
    std::unordered_map<std::uint32_t, std::uint32_t> cas_results_;  // intern(T) -> struct
    Ty cas_result_of(Ty e) {
        const auto key = intern(e);
        if (const auto it = cas_results_.find(key); it != cas_results_.end()) {
            return struct_ty(it->second);
        }
        const auto index = static_cast<std::uint32_t>(mod_.structs.size());
        mod_.structs.push_back({"CASResult", {Ty::boolean(), e}});
        struct_bad_.push_back(false);
        struct_owns_.push_back(false);
        struct_nocopy_.push_back(false);
        struct_deinit_.push_back(nullptr);
        struct_linear_.push_back(false);
        deinit_fn_.push_back(kNoFn);
        cas_results_[key] = index;
        return struct_ty(index);
    }

    // §4.5, §A1 a static: a module global. Its initializer must have
    // folded (a constant); `@noinit` storage is zero. `@section`, `@align`
    // and `@symbol` place it.
    std::unordered_map<const ast::StaticDecl*, std::uint32_t> static_index_;
    void declare_static(const ast::StaticDecl& sd, const std::string& prefix) {
        for (const auto& a : sd.attributes) {
            if (a.name != "noinit" && a.name != "section" && a.name != "align"
                && a.name != "symbol" && a.name != "when") {
                unsupported(a.range, std::format("the attribute @{} on a static", a.name));
                return;
            }
        }
        const auto t = ty_of_sig(sd.type.get());
        if (!t || t->is_void() || t->is_owned()) {
            unsupported(sd.range, "a static of this type");
            return;
        }
        mir::Global g;
        g.ty = *t;
        const std::string symbol = string_arg(find_static_attr(sd, "symbol"));
        g.symbol = symbol.empty() ? prefix + sd.name : symbol;
        g.external = !symbol.empty() || sd.visibility == ast::Visibility::Public;
        g.section = string_arg(find_static_attr(sd, "section"));
        if (const auto* al = find_static_attr(sd, "align"); al != nullptr) {
            const auto n = al->predicate != nullptr && al->predicate->kind == ast::NodeKind::IntLit
                               ? parse_int_literal(static_cast<const ast::IntLit&>(*al->predicate).text)
                               : std::nullopt;
            if (!n) {
                unsupported(al->range, "an @align of this shape");
                return;
            }
            g.align = static_cast<std::uint32_t>(*n);
        }
        // §14.14 a Context slot is 16-aligned (its saved stack pointer).
        if (sd.type != nullptr && sd.type->kind == ast::NodeKind::NamedType
            && static_cast<const ast::NamedType&>(*sd.type).path.size() == 1
            && static_cast<const ast::NamedType&>(*sd.type).path[0] == "Context"
            && !struct_names_.contains("Context")) {
            g.align = std::max<std::uint32_t>(g.align, 16);
        }
        if (!sd.noinit && sd.value != nullptr) {
            const auto init = static_init(*sd.value, *t);
            if (!init) {
                unsupported(sd.value->range, "a static whose initializer isn't a constant");
                return;
            }
            g.init = *init;
        }
        static_index_[&sd] = static_cast<std::uint32_t>(mod_.globals.size());
        mod_.globals.push_back(std::move(g));
    }
    static const ast::Attribute* find_static_attr(const ast::StaticDecl& sd, std::string_view n) {
        for (const auto& a : sd.attributes) {
            if (a.name == n) {
                return &a;
            }
        }
        return nullptr;
    }
    // A folded initializer as constant operands (one, or an array's).
    std::optional<std::vector<Operand>> static_init(const ast::Expr& e, Ty t) {
        const auto* fv = res_.folded_value(&e);
        using CK = sema::ComptimeValue::Kind;
        auto scalar = [&](const sema::ComptimeValue& x, Ty et) -> std::optional<Operand> {
            if (et.kind == Ty::Kind::Float && x.kind == CK::Float) {
                return Operand::fimm_of(x.f, et);
            }
            if (et.kind != Ty::Kind::Int && et.kind != Ty::Kind::Bool) {
                return std::nullopt;
            }
            if (x.kind == CK::Int) {
                return Operand::imm_of(x.i, et);
            }
            if (x.kind == CK::UInt) {
                return Operand::imm_of(static_cast<std::int64_t>(x.u), et);
            }
            if (x.kind == CK::Bool) {
                return Operand::imm_of(x.b ? 1 : 0, et);
            }
            return std::nullopt;
        };
        if (fv == nullptr) {
            // A literal the folder left alone: `false`, `0`, `[1, 2]`.
            const auto& x = strip_parens(e);
            if (x.kind == ast::NodeKind::VectorLitExpr && t.kind == Ty::Kind::Array) {
                const auto& v = static_cast<const ast::VectorLitExpr&>(x);
                if (v.elements.size() != t.count) {
                    return std::nullopt;
                }
                std::vector<Operand> out;
                for (const auto& el : v.elements) {
                    const auto one = static_init(*el, mod_.types[t.elem]);
                    if (!one || one->size() != 1 || mod_.types[t.elem].kind == Ty::Kind::Array) {
                        return std::nullopt;
                    }
                    out.push_back((*one)[0]);
                }
                return out;
            }
            if (x.kind == ast::NodeKind::BoolLit && (t.kind == Ty::Kind::Bool || t.kind == Ty::Kind::Int)) {
                return std::vector<Operand>{
                    Operand::imm_of(static_cast<const ast::BoolLit&>(x).value ? 1 : 0, t)};
            }
            if (x.kind == ast::NodeKind::IntLit && t.kind == Ty::Kind::Int) {
                if (const auto v = parse_int_literal(static_cast<const ast::IntLit&>(x).text)) {
                    return std::vector<Operand>{Operand::imm_of(static_cast<std::int64_t>(*v), t)};
                }
            }
            return std::nullopt;
        }
        if (fv->kind == CK::Vector) {
            if (t.kind != Ty::Kind::Array || fv->elements.size() != t.count) {
                return std::nullopt;
            }
            std::vector<Operand> out;
            for (const auto& x : fv->elements) {
                const auto v = scalar(x, mod_.types[t.elem]);
                if (!v) {
                    return std::nullopt;
                }
                out.push_back(*v);
            }
            return out;
        }
        if (const auto v = scalar(*fv, t)) {
            return std::vector<Operand>{*v};
        }
        return std::nullopt;
    }

    // The value of a named local, parameter or `const`.
    Operand lower_name(const sema::Symbol* sym, diag::SourceRange r) {
        if (auto it = sym != nullptr ? locals_.find(sym) : locals_.end(); it != locals_.end()) {
            return load(it->second);
        }
        // §4.5 a static's value, read from its storage.
        if (const auto g = static_of(sym)) {
            return load_ptr(Operand::global_addr(*g), mod_.globals[*g].ty);
        }
        // A `const` lowers to the value the folder computed for its
        // initializer.
        if (sym != nullptr && sym->kind == sema::SymbolKind::Const && sym->decl != nullptr
            && sym->decl->kind == ast::NodeKind::Const) {
            const auto& cd = static_cast<const ast::ConstDecl&>(*sym->decl);
            auto ct = sym->type != nullptr ? ty_of_kind(sym->type->kind()) : std::nullopt;
            if (!ct && sym->type != nullptr && sym->type->kind() == sema::TypeKind::Vector) {
                ct = ty_of_type(sym->type);  // §12.1 a folded `[N]T`
            }
            if (cd.value != nullptr && ct && !ct->is_void()) {
                if (auto v = folded(*cd.value, *ct)) {
                    return *v;
                }
                // A string literal is its own constant.
                if (strip_parens(*cd.value).kind == ast::NodeKind::StringLit) {
                    return lower_expr(*cd.value, ct);
                }
            }
        }
        return unsupported(r, "a reference to this name");
    }

    Operand lower_expr(const ast::Expr& e, std::optional<Ty> hint) {
        // A constant expression lowers to its immediate.
        if (auto v = folded(e, hint)) {
            return *v;
        }
        switch (e.kind) {
        case ast::NodeKind::ParenExpr:
            return lower_expr(*static_cast<const ast::ParenExpr&>(e).inner, hint);
        case ast::NodeKind::IntLit:
            return lower_int_lit(static_cast<const ast::IntLit&>(e), hint, false);
        case ast::NodeKind::StringLit: {
            const auto bytes = ast::decode_escapes(static_cast<const ast::StringLit&>(e).text);
            if (!bytes) {
                return unsupported(e.range, "this string literal's escapes");
            }
            return string_operand(*bytes);
        }
        case ast::NodeKind::FloatLit:
            return lower_float_lit(static_cast<const ast::FloatLit&>(e), hint, false);
        case ast::NodeKind::IndexExpr: {
            const auto& ix = static_cast<const ast::IndexExpr&>(e);
            const auto vt = sema_ty(*ix.base);
            // §4 element i of an array, read where the array lies.
            if (vt && vt->kind == Ty::Kind::Array && ix.indices.size() == 1) {
                const auto at = array_elem(addr_of_value(*ix.base, *vt), *vt, *ix.indices[0]);
                if (!at) {
                    return Operand::imm_of(0, Ty::void_());
                }
                return load_ptr(*at, mod_.types[vt->elem]);
            }
            // §18.4 chunk i of a chunks value: checked against the count.
            if (vt && vt->kind == Ty::Kind::Chunks && ix.indices.size() == 1) {
                const Operand cs = lower_as(*ix.base, *vt);
                const Operand n = rt("__vstr_chunks_count", Ty::integer(64, false), {cs});
                const auto i = checked_index(*ix.indices[0], n);
                if (!i) {
                    return Operand::imm_of(0, Ty::void_());
                }
                const Ty et = mod_.types[vt->elem];
                return rt("__vstr_chunks_at", Ty::span(vt->elem), {cs, *i, elem_size(et)});
            }
            if (!vt || (vt->kind != Ty::Kind::Vec && vt->kind != Ty::Kind::Span)
                || ix.indices.size() != 1) {
                return unsupported(e.range, "this index expression");
            }
            const Operand at = elem_addr(
                vt->kind == Ty::Kind::Span ? lower_as(*ix.base, *vt) : lower_borrow(*ix.base),
                *ix.indices[0]);
            const Temp t = temp();
            const Ty et = mod_.types[vt->elem];
            emit(mir::LoadPtr{t, at, et});
            return Operand::of(t, et);
        }
        case ast::NodeKind::CopyExpr: {
            // §5 `copy x`: an owned value is duplicated; a scalar is itself.
            const auto& inner = *static_cast<const ast::CopyExpr&>(e).inner;
            const auto t = sema_ty(inner);
            if (t && t->is_owned()) {
                return copy_of(lower_borrow(inner));
            }
            return lower_expr(inner, hint);
        }
        case ast::NodeKind::InterpStringExpr:
            return build_interp(static_cast<const ast::InterpStringExpr&>(e));
        case ast::NodeKind::BoolLit:
            return Operand::imm_of(static_cast<const ast::BoolLit&>(e).value ? 1 : 0,
                                   Ty::boolean());
        case ast::NodeKind::IdentExpr:
            {
                // §7 a function used as a value: its address.
                const auto* sym = res_.symbol_of(&e);
                if (sym != nullptr && sym->kind == sema::SymbolKind::Func && sym->decl != nullptr
                    && sym->decl->kind == ast::NodeKind::Func) {
                    if (const auto it = func_index_.find(static_cast<const ast::FuncDecl*>(sym->decl));
                        it != func_index_.end()) {
                        return Operand::func_addr(it->second);
                    }
                }
            }
            return lower_name(res_.symbol_of(&e), e.range);
        case ast::NodeKind::SelfExpr: {
            const auto t = sema_ty(e);
            if (!has_self_ || !t) {
                return unsupported(e.range, "this use of `self`");
            }
            return load_ptr(load(0), *t);
        }
        case ast::NodeKind::NilLit: {
            const auto t = hint && optional_inner(*hint) ? hint : sema_ty(e);
            if (!t || !optional_inner(*t)) {
                return unsupported(e.range, "this `nil`");
            }
            return Operand::imm_of(0, *t);
        }
        case ast::NodeKind::VectorLitExpr: {
            // §4 `[a, b, c]`: each element made in order, in place.
            const auto t = sema_ty(e);
            const auto& v = static_cast<const ast::VectorLitExpr&>(e);
            if (!t || t->kind != Ty::Kind::Array || v.elements.size() != t->count) {
                return unsupported(e.range, "this vector literal");
            }
            const Slot s = new_slot(*t);
            const Ty et = mod_.types[t->elem];
            // Owned elements made so far drop if a later one leaves.
            if (t->is_owned()) {
                store(s, Operand::imm_of(0, *t));
                temp_frames_.back().push_back(s);
            }
            for (std::size_t i = 0; i < v.elements.size(); ++i) {
                const Operand x = lower_as(*v.elements[i], et);
                const Temp a = temp();
                emit(mir::ArrayElemAddr{a, Operand::addr_of(s),
                                        Operand::imm_of(static_cast<std::int64_t>(i),
                                                        Ty::integer(64, false)),
                                        *t});
                emit(mir::StorePtr{Operand::of(a, Ty::ptr()), x});
            }
            return t->is_owned() ? take(s) : load(s);
        }
        case ast::NodeKind::LeadingDotExpr: {
            const auto t = sema_ty(e);
            // §4 `.zero` for an array: every element zero.
            if (t && t->kind == Ty::Kind::Array
                && static_cast<const ast::LeadingDotExpr&>(e).name == "zero") {
                return Operand::imm_of(0, *t);
            }
            if (!t || (t->kind != Ty::Kind::Enum && !t->niche)) {
                return unsupported(e.range, "this expression");
            }
            return construct_case(*t, static_cast<const ast::LeadingDotExpr&>(e).name, {}, e.range);
        }
        case ast::NodeKind::MatchExpr:
            return lower_match(static_cast<const ast::MatchExpr&>(e), hint);
        case ast::NodeKind::ThrowExpr:
            return lower_throw(static_cast<const ast::ThrowExpr&>(e));
        case ast::NodeKind::TryExpr:
            return lower_try(static_cast<const ast::TryExpr&>(e));
        case ast::NodeKind::DoCatchExpr:
            return lower_do(static_cast<const ast::DoCatchExpr&>(e), hint);
        case ast::NodeKind::MemberExpr: {
            if (auto name = case_name(e)) {
                const auto t = sema_ty(e);
                if (t && (t->kind == Ty::Kind::Enum || t->niche)) {
                    return construct_case(*t, *name, {}, e.range);
                }
            }
            // §6 a field: read through its struct's address (a temporary's,
            // when the struct is a made value).
            const auto& m = static_cast<const ast::MemberExpr&>(e);
            if (m.is_optional_chain) {
                return optional_field(m);
            }
            if (const auto pt = pointee_of(m)) {
                return load_ptr(lower_as(*m.base, Ty::ptr()), *pt);
            }
            // §A3 a raw pointer's address, as an integer.
            if (const auto* pt = res_.type_of(m.base.get());
                pt != nullptr && m.member == "address" && !m.is_optional_chain
                && (pt->kind() == sema::TypeKind::Ptr || pt->kind() == sema::TypeKind::MutPtr)) {
                const auto it = sema_ty(e);
                if (!it || it->kind != Ty::Kind::Int) {
                    return unsupported(e.range, "this address");
                }
                const Temp d = temp();
                emit(mir::Cast{d, lower_as(*m.base, Ty::ptr()), *it});
                return Operand::of(d, *it);
            }
            // §18.4 how many chunks there are.
            if (const auto ct = sema_ty(*m.base);
                ct && ct->kind == Ty::Kind::Chunks && m.member == "count" && !m.is_optional_chain) {
                return rt("__vstr_chunks_count", Ty::integer(64, true), {lower_as(*m.base, *ct)});
            }
            // §18.3 a Span's `count` and `isEmpty`.
            if (const auto st = sema_ty(*m.base);
                st && st->kind == Ty::Kind::Span && !m.is_optional_chain
                && (m.member == "count" || m.member == "isEmpty")) {
                const Operand n = rt("__vstr_view_len", Ty::integer(64, true),
                                     {lower_as(*m.base, *st)});
                return m.member == "count"
                           ? n
                           : cmp(mir::CmpOp::Eq, n, Operand::imm_of(0, Ty::integer(64, true)));
            }
            // §18.3 read in its cell (a made Box is a statement temporary).
            if (const auto pt = box_pointee(m)) {
                const Ty bt = *sema_ty(*m.base);
                return load_ptr(load_ptr(addr_of_value(*m.base, bt), bt), *pt);
            }
            const auto f = field_of(m);
            const auto t = sema_ty(e);
            if (!f || !t) {
                return unsupported(e.range, "this member expression");
            }
            const Operand base = addr_of_value(*m.base, struct_ty(f->first));
            return load_ptr(field_addr(base, *f), *t);
        }
        case ast::NodeKind::AddressOfExpr: {
            // §A3 `&place` as a value: a `Ptr[T]` / `MutPtr[T]` to it.
            const auto t = sema_ty(e);
            const auto at = t && t->kind == Ty::Kind::Ptr
                                ? place_addr(*static_cast<const ast::AddressOfExpr&>(e).inner)
                                : std::nullopt;
            if (!at) {
                return unsupported(e.range, "the address of this");
            }
            return Operand{at->kind, at->temp, at->imm, Ty::ptr()};
        }
        case ast::NodeKind::UnaryExpr:
            return lower_unary(static_cast<const ast::UnaryExpr&>(e), hint);
        case ast::NodeKind::BinaryExpr:
            return lower_binary(static_cast<const ast::BinaryExpr&>(e), hint);
        case ast::NodeKind::CallExpr:
            return lower_call(static_cast<const ast::CallExpr&>(e));
        case ast::NodeKind::IfExpr:
            return lower_if(static_cast<const ast::IfExpr&>(e), hint);
        case ast::NodeKind::BlockExpr: {
            const auto t = sema_ty(e);
            const bool value = hint && t && !t->is_void();
            return lower_block(static_cast<const ast::BlockExpr&>(e), value ? hint : std::nullopt);
        }
        default:
            return unsupported(e.range, "this expression");
        }
    }

    // §13 a float literal is the nearest value of its type (a Float32 one
    // rounds through the double, as the C++ backend's `float x = 0.1` does).
    Operand lower_float_lit(const ast::FloatLit& lit, std::optional<Ty> hint, bool negate) {
        const std::optional<Ty> t = hint && hint->is_float() ? hint : sema_ty(lit);
        if (!t || !t->is_float()) {
            return unsupported(lit.range, "a float literal of this type");
        }
        std::string text;
        for (char c : lit.text) {
            if (c != '_') {
                text += c;
            }
        }
        char* end = nullptr;
        const double v = std::strtod(text.c_str(), &end);
        if (end == nullptr || *end != '\0') {
            return unsupported(lit.range, "this float literal");
        }
        return Operand::fimm_of(negate ? -v : v, *t);
    }

    Operand lower_int_lit(const ast::IntLit& lit, std::optional<Ty> hint, bool negate) {
        if (hint && hint->is_float()) {
            // An integer literal where a float is expected is that float.
            const auto v = parse_int_literal(lit.text);
            if (!v) {
                return unsupported(lit.range, "this integer literal");
            }
            const double d = static_cast<double>(*v);
            return Operand::fimm_of(negate ? -d : d, *hint);
        }
        std::optional<Ty> t = hint && hint->kind == Ty::Kind::Int ? hint : sema_ty(lit);
        if (!t || t->kind != Ty::Kind::Int) {
            return unsupported(lit.range, "an integer literal of this type");
        }
        const auto v = lit.byte_char ? parse_int_literal(lit.text) : parse_int_literal(lit.text);
        if (!v) {
            return unsupported(lit.range, "this integer literal");
        }
        // A 128-bit immediate holds its value sign-extended from 64 bits.
        constexpr auto top = std::uint64_t{1} << 63;
        if (t->bits > 64 && (negate ? *v > top : *v >= top)) {
            return unsupported(lit.range, "a 128-bit literal past the Int64 range");
        }
        auto raw = static_cast<std::int64_t>(*v);
        if (negate) {
            raw = static_cast<std::int64_t>(std::uint64_t{0} - *v);
        }
        return Operand::imm_of(normalize(raw, *t), *t);
    }

    // The type both operands of a comparison share: a literal takes the
    // other side's.
    std::optional<Ty> operand_ty(const ast::BinaryExpr& b) {
        const auto& l = strip_parens(*b.lhs);
        const bool lhs_lit = l.kind == ast::NodeKind::IntLit || l.kind == ast::NodeKind::FloatLit
                             || res_.folded_value(&l) != nullptr;
        const auto lt = sema_ty(l);
        const auto rt = sema_ty(*b.rhs);
        if (lhs_lit && rt) {
            return rt;
        }
        return lt ? lt : rt;
    }

    // §9 `a ?? b`: a's value if it holds one, else b, which is evaluated
    // only then. An owned value is copied out of a (which keeps it).
    Operand coalesce(const ast::BinaryExpr& b) {
        const auto ot = sema_ty(*b.lhs);
        const auto inner = ot ? optional_inner(*ot) : std::nullopt;
        const auto rt = sema_ty(b);
        if (!inner || !rt || !same_ty(*rt, *inner)) {
            return unsupported(b.range, "this `??`");
        }
        const Operand at = addr_of_value(*b.lhs, *ot);
        const Slot out = new_slot(*inner);
        const BlockId some = new_block();
        const BlockId none = new_block();
        const BlockId join = new_block();
        terminate(mir::CondBr{is_some(at, *ot), some, none});
        switch_to(some);
        const Operand v = load_ptr(payload_addr(at, *ot, 1, 0), *inner);
        store(out, inner->is_owned() ? copy_of(v) : v);
        terminate(mir::Br{join});
        switch_to(none);
        const Operand d = lower_as(*b.rhs, *inner);
        if (!terminated() && !d.ty.is_void()) {
            store(out, d);
        }
        terminate(mir::Br{join});
        switch_to(join);
        return load(out);
    }

    // §9 `a?.f`: `.none` when a holds none, else a's field f (copied out
    // when it owns memory), as an Optional; a field that is itself
    // optional isn't wrapped again.
    Operand optional_field(const ast::MemberExpr& m) {
        const auto ot = sema_ty(*m.base);
        const auto inner = ot ? optional_inner(*ot) : std::nullopt;
        const auto rt = sema_ty(m);
        const auto* st = res_.type_of(m.base.get());
        const auto* nd = st != nullptr && st->kind() == sema::TypeKind::Optional && st->inner() != nullptr
                             ? st->inner()->nominal_decl()
                             : nullptr;
        if (!inner || inner->kind != Ty::Kind::Struct || !rt || !optional_inner(*rt) || nd == nullptr
            || nd->kind != ast::NodeKind::Struct || m.member_splice != nullptr) {
            return unsupported(m.range, "this optional chain");
        }
        const auto& fields = static_cast<const ast::StructDecl&>(*nd).fields;
        std::optional<std::uint32_t> f;
        for (std::uint32_t i = 0; i < fields.size(); ++i) {
            if (fields[i].name == m.member) {
                f = i;
            }
        }
        if (!f) {
            return unsupported(m.range, "this optional chain");
        }
        const Ty ft = mod_.structs[inner->elem].fields[*f];
        const bool flat = same_ty(ft, *rt);
        if (!flat && !same_ty(*optional_inner(*rt), ft)) {
            return unsupported(m.range, "this optional chain");
        }
        const Operand at = addr_of_value(*m.base, *ot);
        const Slot out = new_slot(*rt);
        store(out, Operand::imm_of(0, *rt));
        const BlockId some = new_block();
        const BlockId join = new_block();
        terminate(mir::CondBr{is_some(at, *ot), some, join});
        switch_to(some);
        const Operand fv = load_ptr(field_addr(payload_addr(at, *ot, 1, 0), {inner->elem, *f}), ft);
        const Operand own = ft.is_owned() ? copy_of(fv) : fv;
        store(out, flat ? own : some_of(*rt, own));
        terminate(mir::Br{join});
        switch_to(join);
        return load(out);
    }

    // §4 `E.from(raw)`: `.some` of the case whose declaration index is raw,
    // or `.none` (for an enum whose cases carry no payload). Nothing when
    // `from` names one of E's cases.
    std::optional<Operand> enum_from(const ast::CallExpr& c) {
        const auto ot = sema_ty(c);
        const auto et = ot ? optional_inner(*ot) : std::nullopt;
        const auto rt = sema_ty(*c.args[0].value);
        if (!et || et->kind != Ty::Kind::Enum || case_index(*et, "from") || !rt
            || rt->kind != Ty::Kind::Int || rt->bits > 64) {
            return std::nullopt;
        }
        const auto& cases = mod_.enums[et->elem].cases;
        if (!std::ranges::all_of(cases, [](const auto& k) { return k.empty(); })) {
            return std::nullopt;
        }
        const Operand raw = lower_as(*c.args[0].value, *rt);
        const Slot out = new_slot(*ot);
        store(out, Operand::imm_of(0, *ot));
        const BlockId low = new_block();
        const BlockId in = new_block();
        const BlockId join = new_block();
        terminate(mir::CondBr{cmp(mir::CmpOp::Ge, raw, Operand::imm_of(0, *rt)), low, join});
        switch_to(low);
        terminate(mir::CondBr{
            cmp(mir::CmpOp::Lt, raw, Operand::imm_of(static_cast<std::int64_t>(cases.size()), *rt)),
            in, join});
        switch_to(in);
        // The tag is an i32; raw is in range, so narrowing keeps it.
        Operand tag = raw;
        if (rt->bits != 32) {
            const Temp t = temp();
            emit(mir::Cast{t, raw, Ty::integer(32, true)});
            tag = Operand::of(t, Ty::integer(32, true));
        }
        const Slot e = new_slot(*et);
        store(e, Operand::imm_of(0, *et));
        const Temp at = temp();
        emit(mir::TagAddr{at, Operand::addr_of(e), et->elem});
        emit(mir::StorePtr{Operand::of(at, Ty::ptr()), tag});
        store(out, some_of(*ot, load(e)));
        terminate(mir::Br{join});
        switch_to(join);
        return load(out);
    }

    // §9 `a!`: a's value, or a panic when it holds none. An owned value is
    // copied out of a (which keeps it).
    Operand unwrap(const ast::Expr& e) {
        const auto ot = sema_ty(e);
        const auto inner = ot ? optional_inner(*ot) : std::nullopt;
        if (!inner) {
            return unsupported(e.range, "this force-unwrap");
        }
        const Operand at = addr_of_value(e, *ot);
        const BlockId some = new_block();
        const BlockId none = new_block();
        terminate(mir::CondBr{is_some(at, *ot), some, none});
        switch_to(none);
        terminate(mir::Panic{message("force-unwrap of nil Optional")});
        switch_to(some);
        const Operand v = load_ptr(payload_addr(at, *ot, 1, 0), *inner);
        return inner->is_owned() ? copy_of(v) : v;
    }

    Operand lower_unary(const ast::UnaryExpr& u, std::optional<Ty> hint) {
        switch (u.op) {
        case ast::UnaryOp::Unwrap:
            return unwrap(*u.operand);
        case ast::UnaryOp::Neg: {
            const auto& inner = strip_parens(*u.operand);
            if (inner.kind == ast::NodeKind::IntLit) {
                const auto t = hint && hint->kind != Ty::Kind::Bool ? hint : sema_ty(u);
                return lower_int_lit(static_cast<const ast::IntLit&>(inner), t, true);
            }
            if (inner.kind == ast::NodeKind::FloatLit) {
                return lower_float_lit(static_cast<const ast::FloatLit&>(inner),
                                       hint && hint->is_float() ? hint : sema_ty(u),
                                       true);
            }
            const auto t = sema_ty(u);
            if (t && t->is_float()) {
                const Operand x = lower_as(*u.operand, *t);
                const Temp r = temp();
                emit(mir::FNeg{r, x});
                return Operand::of(r, *t);
            }
            if (!t || t->kind != Ty::Kind::Int) {
                return unsupported(u.range, "a negation of this type");
            }
            const Operand x = lower_as(*u.operand, *t);
            return arith(ast::BinaryOp::Sub, Operand::imm_of(0, *t), x);
        }
        case ast::UnaryOp::Not: {
            const Operand x = lower_as(*u.operand, Ty::boolean());
            return bin(mir::BinOp::Xor, x, Operand::imm_of(1, Ty::boolean()));
        }
        case ast::UnaryOp::BitNot: {
            const auto t = sema_ty(u);
            if (!t || t->kind != Ty::Kind::Int) {
                return unsupported(u.range, "a bitwise not of this type");
            }
            const Operand x = lower_as(*u.operand, *t);
            return bin(mir::BinOp::Xor, x, Operand::imm_of(-1, *t));
        }
        default:
            return unsupported(u.range, "this unary operator");
        }
    }

    Operand lower_binary(const ast::BinaryExpr& b, std::optional<Ty> hint) {
        using Op = ast::BinaryOp;
        switch (b.op) {
        case Op::And:
        case Op::Or:
            return short_circuit(b);
        case Op::Coalesce:
            return coalesce(b);
        case Op::Eq:
        case Op::Ne:
        case Op::Lt:
        case Op::Le:
        case Op::Gt:
        case Op::Ge: {
            // §9 `x == nil` / `x != nil` test whether x holds a value.
            const bool lnil = strip_parens(*b.lhs).kind == ast::NodeKind::NilLit;
            const bool rnil = strip_parens(*b.rhs).kind == ast::NodeKind::NilLit;
            if ((lnil || rnil) && (b.op == Op::Eq || b.op == Op::Ne)) {
                const auto& x = lnil ? *b.rhs : *b.lhs;
                const auto ot = sema_ty(x);
                if (!ot || !optional_inner(*ot)) {
                    return unsupported(b.range, "a comparison with `nil` of this type");
                }
                const Operand some = is_some(addr_of_value(x, *ot), *ot);
                return b.op == Op::Ne ? some
                                      : bin(mir::BinOp::Xor, some, Operand::imm_of(1, Ty::boolean()));
            }
            const auto t = operand_ty(b);
            if (t && (t->kind == Ty::Kind::Str || t->kind == Ty::Kind::String)
                && (b.op == Op::Eq || b.op == Op::Ne)) {
                // §18 strings compare by their bytes, through views.
                const Operand l = lower_as(*b.lhs, Ty::str());
                const Operand r = lower_as(*b.rhs, Ty::str());
                const Temp eq = temp();
                emit(mir::StrEq{eq, l, r});
                const Operand v = Operand::of(eq, Ty::boolean());
                return b.op == Op::Eq ? v
                                      : bin(mir::BinOp::Xor, v, Operand::imm_of(1, Ty::boolean()));
            }
            if (t && t->kind == Ty::Kind::Enum && (b.op == Op::Eq || b.op == Op::Ne)
                && !optional_inner(*t)
                && std::ranges::all_of(mod_.enums[t->elem].cases,
                                       [](const auto& c) { return c.empty(); })) {
                // §6 an enum without payloads compares by its case.
                const Operand l = tag_of(addr_of_value(*b.lhs, *t), *t);
                const Operand r = tag_of(addr_of_value(*b.rhs, *t), *t);
                return cmp(b.op == Op::Eq ? mir::CmpOp::Eq : mir::CmpOp::Ne, l, r);
            }
            if (!t
                || (t->kind != Ty::Kind::Int && t->kind != Ty::Kind::Float
                    && t->kind != Ty::Kind::Bool)) {
                return unsupported(b.range, "a comparison of this type");
            }
            if (t->kind == Ty::Kind::Bool && b.op != Op::Eq && b.op != Op::Ne) {
                return unsupported(b.range, "an ordering comparison of Bool");
            }
            const Operand l = lower_as(*b.lhs, *t);
            const Operand r = lower_as(*b.rhs, *t);
            static constexpr mir::CmpOp ops[] = {mir::CmpOp::Eq,
                                                 mir::CmpOp::Ne,
                                                 mir::CmpOp::Lt,
                                                 mir::CmpOp::Le,
                                                 mir::CmpOp::Gt,
                                                 mir::CmpOp::Ge};
            return cmp(ops[static_cast<int>(b.op) - static_cast<int>(Op::Eq)], l, r);
        }
        default:
            break;
        }
        auto t = sema_ty(b);
        if (t && t->kind == Ty::Kind::Int && hint && hint->kind == Ty::Kind::Int
            && strip_parens(*b.lhs).kind == ast::NodeKind::IntLit
            && strip_parens(*b.rhs).kind == ast::NodeKind::IntLit) {
            t = hint;
        }
        if (t && t->is_float()) {
            const auto fop = float_op(b.op);
            if (!fop) {
                return unsupported(b.range, "this operator on a float");
            }
            const Operand l = lower_as(*b.lhs, *t);
            const Operand r = lower_as(*b.rhs, *t);
            return bin(*fop, l, r);
        }
        if (!t || t->kind != Ty::Kind::Int) {
            return unsupported(b.range, "this operator on this type");
        }
        switch (b.op) {
        case Op::Add:
        case Op::Sub:
        case Op::Mul:
        case Op::Div:
        case Op::Mod:
        case Op::WrappingAdd:
        case Op::WrappingSub:
        case Op::WrappingMul:
        case Op::BitAnd:
        case Op::BitOr:
        case Op::BitXor:
        case Op::Shl:
        case Op::Shr:
            break;
        default:
            return unsupported(b.range, "this binary operator");
        }
        const Operand l = lower_as(*b.lhs, *t);
        const Operand r = lower_as(*b.rhs, *t);
        switch (b.op) {
        case Op::Add:
        case Op::Sub:
        case Op::Mul:
            return arith(b.op, l, r);
        case Op::Div:
            return divide(l, r, false);
        case Op::Mod:
            return divide(l, r, true);
        case Op::WrappingAdd:
            return bin(mir::BinOp::Add, l, r);
        case Op::WrappingSub:
            return bin(mir::BinOp::Sub, l, r);
        case Op::WrappingMul:
            return bin(mir::BinOp::Mul, l, r);
        case Op::BitAnd:
            return bin(mir::BinOp::And, l, r);
        case Op::BitOr:
            return bin(mir::BinOp::Or, l, r);
        case Op::Shl:
            return shift(true, l, r);
        case Op::Shr:
            return shift(false, l, r);
        default:
            return bin(mir::BinOp::Xor, l, r);
        }
    }

    // §4 `+ - *` panic on overflow, or wrap under the release profile.
    Operand arith(ast::BinaryOp op, Operand a, Operand b) {
        const auto [bop, oop, text] =
            op == ast::BinaryOp::Add
                ? std::tuple{mir::BinOp::Add, mir::OvOp::Add, "integer overflow in +"}
            : op == ast::BinaryOp::Sub
                ? std::tuple{mir::BinOp::Sub, mir::OvOp::Sub, "integer overflow in -"}
                : std::tuple{mir::BinOp::Mul, mir::OvOp::Mul, "integer overflow in *"};
        if (opts_.release) {
            return bin(bop, a, b);
        }
        const Temp v = temp();
        const Temp flag = temp();
        emit(mir::Overflow{v, flag, oop, a, b});
        panic_if(Operand::of(flag, Ty::boolean()), text);
        return Operand::of(v, a.ty);
    }

    // The signed type's minimum. Int128's has no 64-bit immediate, so it is
    // built as `1 << 127` (which LLVM folds).
    Operand min_operand(Ty t) {
        if (t.bits <= 64) {
            return Operand::imm_of(min_of(t), t);
        }
        return bin(mir::BinOp::Shl, Operand::imm_of(1, t), Operand::imm_of(t.bits - 1, t));
    }

    // §4 `/` and `%`: a zero divisor panics; `MIN / -1` overflows (a panic,
    // or MIN under release) and `MIN % -1` is 0, as in the C++ prelude's
    // idiv / irem. A literal divisor drops the checks it can't fail.
    Operand divide(Operand a, Operand b, bool rem) {
        const Ty t = a.ty;
        const bool imm = b.kind == Operand::Kind::Imm;
        if (!imm || b.imm == 0) {
            panic_if(cmp(mir::CmpOp::Eq, b, Operand::imm_of(0, t)),
                     rem ? "remainder by zero" : "division by zero");
        }
        const mir::BinOp op = rem ? (t.is_signed ? mir::BinOp::SRem : mir::BinOp::URem)
                                  : (t.is_signed ? mir::BinOp::SDiv : mir::BinOp::UDiv);
        if (!t.is_signed || (imm && b.imm != -1)) {
            return bin(op, a, b);
        }
        const Slot out = new_slot(t);
        const BlockId minus_one = new_block();
        const BlockId plain = new_block();
        const BlockId join = new_block();
        terminate(mir::CondBr{cmp(mir::CmpOp::Eq, b, Operand::imm_of(-1, t)), minus_one, plain});
        switch_to(minus_one);
        if (rem) {
            store(out, Operand::imm_of(0, t));
        } else {
            if (!opts_.release) {
                panic_if(cmp(mir::CmpOp::Eq, a, min_operand(t)), "integer overflow in /");
            }
            store(out, bin(mir::BinOp::Sub, Operand::imm_of(0, t), a));
        }
        terminate(mir::Br{join});
        switch_to(plain);
        store(out, bin(op, a, b));
        terminate(mir::Br{join});
        switch_to(join);
        return load(out);
    }

    // §4 a shift amount outside [0, width) panics, or is taken mod the
    // width under the release profile. Comparing it unsigned catches a
    // negative amount too. `>>` is arithmetic on a signed type.
    Operand shift(bool left, Operand a, Operand n) {
        const Ty t = a.ty;
        const std::int64_t width = t.bits;
        const bool in_range = n.kind == Operand::Kind::Imm && n.imm >= 0 && n.imm < width;
        if (!in_range) {
            if (opts_.release) {
                n = bin(mir::BinOp::And, n, Operand::imm_of(width - 1, t));
            } else {
                Ty u = t;
                u.is_signed = false;
                Operand nu = n;
                nu.ty = u;
                panic_if(cmp(mir::CmpOp::Ge, nu, Operand::imm_of(normalize(width, u), u)),
                         "shift amount out of range");
            }
        }
        const mir::BinOp op = left          ? mir::BinOp::Shl
                              : t.is_signed ? mir::BinOp::AShr
                                            : mir::BinOp::LShr;
        return bin(op, a, n);
    }

    static std::optional<mir::BinOp> float_op(ast::BinaryOp op) {
        switch (op) {
        case ast::BinaryOp::Add:
            return mir::BinOp::FAdd;
        case ast::BinaryOp::Sub:
            return mir::BinOp::FSub;
        case ast::BinaryOp::Mul:
            return mir::BinOp::FMul;
        case ast::BinaryOp::Div:
            return mir::BinOp::FDiv;
        case ast::BinaryOp::Mod:
            return mir::BinOp::FRem;
        default:
            return std::nullopt;
        }
    }

    // A conversion with a float on either side. Float to integer is checked
    // as the C++ prelude's num_to checks it: the value's truncation toward
    // zero must fit the target (NaN never does), or it panics in every
    // profile.
    Operand convert_float(Operand a, Ty to) {
        if (a.ty == to) {
            return a;
        }
        if (a.ty.is_float() && to.kind == Ty::Kind::Int) {
            const Ty f = a.ty;
            const int bits = to.bits - (to.is_signed ? 1 : 0);
            const double hi = std::ldexp(1.0, bits);
            const double lo = to.is_signed ? -hi : 0.0;
            // ok = v < hi && (v >= lo || lo - v < 1)
            const Operand below_hi = cmp(mir::CmpOp::Lt, a, Operand::fimm_of(hi, f));
            const Operand above_lo = cmp(mir::CmpOp::Ge, a, Operand::fimm_of(lo, f));
            const Operand gap = bin(mir::BinOp::FSub, Operand::fimm_of(lo, f), a);
            const Operand near_lo = cmp(mir::CmpOp::Lt, gap, Operand::fimm_of(1.0, f));
            const Operand ok =
                bin(mir::BinOp::And, below_hi, bin(mir::BinOp::Or, above_lo, near_lo));
            panic_if(bin(mir::BinOp::Xor, ok, Operand::imm_of(1, Ty::boolean())),
                     "a checked conversion's value doesn't fit the target type");
        }
        const Temp t = temp();
        emit(mir::Cast{t, a, to});
        return Operand::of(t, to);
    }

    Operand short_circuit(const ast::BinaryExpr& b) {
        const bool is_and = b.op == ast::BinaryOp::And;
        const Slot out = new_slot(Ty::boolean());
        const Operand l = lower_as(*b.lhs, Ty::boolean());
        store(out, l);
        const BlockId rhs = new_block();
        const BlockId join = new_block();
        terminate(is_and ? mir::CondBr{l, rhs, join} : mir::CondBr{l, join, rhs});
        switch_to(rhs);
        const Operand r = lower_as(*b.rhs, Ty::boolean());
        store(out, r);
        terminate(mir::Br{join});
        switch_to(join);
        return load(out);
    }

    // A string literal's bytes, once per distinct text, in first-use order.
    Operand string_operand(const std::string& bytes) {
        std::uint32_t index = 0;
        while (index < mod_.strings.size() && mod_.strings[index] != bytes) {
            ++index;
        }
        if (index == mod_.strings.size()) {
            mod_.strings.push_back(bytes);
        }
        return Operand::str_of(index, bytes.size());
    }

    // §18 the builtin `print`, `println`, `eprint` and `eprintln` of one
    // string view (`println()` alone prints the newline). Nothing when the
    // callee isn't one of them.
    std::optional<Operand> lower_print(const ast::CallExpr& c, const ast::Expr& callee) {
        if (callee.kind != ast::NodeKind::IdentExpr) {
            return std::nullopt;
        }
        const auto& name = static_cast<const ast::IdentExpr&>(callee).name;
        const auto* sym = res_.symbol_of(&callee);
        const bool builtin = sym == nullptr || (sym->kind == sema::SymbolKind::Func && sym->decl == nullptr);
        if (builtin && name == "args" && c.args.empty()) {
            const auto t = sema_ty(c);
            if (!t || t->kind != Ty::Kind::Vec) {
                return unsupported(c.range, "this `args()`");
            }
            return rt("__vstr_args", *t, {});
        }
        if (builtin) {
            if (auto r = machine_call(c, name)) {
                return *r;
            }
        }
        // §9 `abort()`: the process ends (hosted), or the CPU parks
        // (freestanding); it never returns.
        if (builtin && name == "abort" && c.args.empty()) {
            ensure_open();
            rt("__vstr_abort", Ty::void_(), {});
            terminate(mir::Unreachable{});
            return Operand::imm_of(0, Ty::void_());
        }
        if (builtin && name == "panic" && c.args.size() == 1 && c.args[0].label.empty()) {
            // §9 `panic(msg)` ends the path: what follows lowers into a
            // block nothing reaches.
            const Operand text = lower_as(*c.args[0].value, Ty::str());
            ensure_open();
            terminate(mir::PanicStr{text});
            return Operand::imm_of(0, Ty::void_());
        }
        const bool to_stderr = name == "eprint" || name == "eprintln";
        const bool newline = name == "println" || name == "eprintln";
        if (!builtin || (!to_stderr && !newline && name != "print")) {
            return std::nullopt;
        }
        mir::Print p;
        p.newline = newline;
        p.to_stderr = to_stderr;
        if (c.args.empty() && newline) {
            p.text = string_operand("");
        } else if (c.args.size() == 1 && c.args[0].label.empty()
                   && strip_parens(*c.args[0].value).kind == ast::NodeKind::InterpStringExpr) {
            print_interp(static_cast<const ast::InterpStringExpr&>(strip_parens(*c.args[0].value)),
                         newline, to_stderr);
            return Operand::imm_of(0, Ty::void_());
        } else if (c.args.size() == 1 && c.args[0].label.empty()) {
            const auto t = sema_ty(*c.args[0].value);
            if (!t || (t->kind != Ty::Kind::Str && t->kind != Ty::Kind::String)) {
                return unsupported(c.args[0].value->range, "printing a value of this type");
            }
            p.text = lower_as(*c.args[0].value, Ty::str());
        } else {
            return unsupported(c.range, "this call to a print builtin");
        }
        emit(p);
        return Operand::imm_of(0, Ty::void_());
    }

    // §18 a printed interpolation, piece by piece, with no String built:
    // every splice is evaluated first, left to right (as std::format's
    // arguments are, before anything prints), then the pieces print. An
    // integer prints in decimal, a Bool as `true` / `false`, a string view
    // as its bytes. A float splice is reported: printf can't reproduce
    // std::format's shortest round-trip form.
    void print_interp(const ast::InterpStringExpr& s, bool newline, bool to_stderr) {
        std::vector<std::optional<Operand>> values;
        for (const auto& seg : s.segments) {
            if (seg.expr == nullptr) {
                values.emplace_back();
                continue;
            }
            const auto t = sema_ty(*seg.expr);
            const bool ok = t && (t->kind == Ty::Kind::Str || t->kind == Ty::Kind::Bool
                                  || (t->kind == Ty::Kind::Int && t->bits <= 64) || t->kind == Ty::Kind::String);
            if (!ok) {
                unsupported(seg.expr->range, "interpolating a value of this type");
                return;
            }
            values.emplace_back(t->kind == Ty::Kind::String ? lower_borrow(*seg.expr) : lower_as(*seg.expr, *t));
        }
        for (std::size_t i = 0; i < s.segments.size(); ++i) {
            const auto& seg = s.segments[i];
            if (seg.expr == nullptr) {
                const auto bytes = ast::decode_escapes(seg.literal);
                if (!bytes) {
                    unsupported(s.range, "this string literal's escapes");
                    return;
                }
                if (!bytes->empty()) {
                    emit(mir::Print{string_operand(*bytes), false, to_stderr});
                }
                continue;
            }
            const Operand v = *values[i];
            if (v.ty.kind == Ty::Kind::String) {
                emit(mir::Print{rt("__vstr_string_view", Ty::str(), {v}), false, to_stderr});
            } else if (v.ty.kind == Ty::Kind::Str) {
                emit(mir::Print{v, false, to_stderr});
            } else if (v.ty.kind == Ty::Kind::Int) {
                emit(mir::PrintInt{v, to_stderr});
            } else {
                const BlockId yes = new_block();
                const BlockId no = new_block();
                const BlockId join = new_block();
                terminate(mir::CondBr{v, yes, no});
                switch_to(yes);
                emit(mir::Print{string_operand("true"), false, to_stderr});
                terminate(mir::Br{join});
                switch_to(no);
                emit(mir::Print{string_operand("false"), false, to_stderr});
                terminate(mir::Br{join});
                switch_to(join);
            }
        }
        if (newline) {
            emit(mir::Print{string_operand(""), true, to_stderr});
        }
    }

    // §18 an interpolation as a value: a String built piece by piece. Every
    // splice is evaluated first, left to right, as std::format's arguments
    // are; pieces format as a printed interpolation's do.
    Operand build_interp(const ast::InterpStringExpr& s) {
        const auto st = sema_ty(s);
        if (!st || st->kind != Ty::Kind::String) {
            return unsupported(s.range, "an interpolation of this type");
        }
        std::vector<std::optional<Operand>> values;
        for (const auto& seg : s.segments) {
            if (seg.expr == nullptr) {
                values.emplace_back();
                continue;
            }
            const auto t = sema_ty(*seg.expr);
            const bool ok = t && (t->kind == Ty::Kind::Str || t->kind == Ty::Kind::Bool
                                  || (t->kind == Ty::Kind::Int && t->bits <= 64) || t->kind == Ty::Kind::String);
            if (!ok) {
                return unsupported(seg.expr->range, "interpolating a value of this type");
            }
            values.emplace_back(t->kind == Ty::Kind::String ? lower_borrow(*seg.expr) : lower_as(*seg.expr, *t));
        }
        // The builder starts empty each time (a loop reuses its slot); what
        // it holds passes to whoever takes the value.
        const Slot out = new_slot(Ty::string());
        store(out, Operand::imm_of(0, Ty::string()));
        const Operand at = Operand::addr_of(out);
        for (std::size_t i = 0; i < s.segments.size(); ++i) {
            const auto& seg = s.segments[i];
            if (seg.expr == nullptr) {
                const auto bytes = ast::decode_escapes(seg.literal);
                if (!bytes) {
                    return unsupported(s.range, "this string literal's escapes");
                }
                if (!bytes->empty()) {
                    rt("__vstr_string_push_view", Ty::void_(), {at, string_operand(*bytes)});
                }
                continue;
            }
            const Operand v = *values[i];
            if (v.ty.kind == Ty::Kind::String) {
                rt("__vstr_string_push_view", Ty::void_(),
                   {at, rt("__vstr_string_view", Ty::str(), {v})});
            } else if (v.ty.kind == Ty::Kind::Str) {
                rt("__vstr_string_push_view", Ty::void_(), {at, v});
            } else if (v.ty.kind == Ty::Kind::Int) {
                Operand w = v;
                if (v.ty.bits < 64) {
                    const Temp t = temp();
                    emit(mir::Cast{t, v, Ty::integer(64, v.ty.is_signed)});
                    w = Operand::of(t, Ty::integer(64, v.ty.is_signed));
                }
                rt("__vstr_string_push_int", Ty::void_(),
                   {at, w, Operand::imm_of(v.ty.is_signed ? 1 : 0, Ty::boolean())});
            } else {
                const BlockId yes = new_block();
                const BlockId no = new_block();
                const BlockId join = new_block();
                terminate(mir::CondBr{v, yes, no});
                switch_to(yes);
                rt("__vstr_string_push_view", Ty::void_(), {at, string_operand("true")});
                terminate(mir::Br{join});
                switch_to(no);
                rt("__vstr_string_push_view", Ty::void_(), {at, string_operand("false")});
                terminate(mir::Br{join});
                switch_to(join);
            }
        }
        return load(out);
    }

    Operand lower_call(const ast::CallExpr& c) {
        const auto& callee = strip_parens(*c.callee);
        if (auto p = lower_print(c, callee)) {
            return *p;
        }
        // §18 `s.len()` on a String (its byte count) or a Vec (its element
        // count), `Vec.new()`, and `v.push(x)`.
        if (callee.kind == ast::NodeKind::MemberExpr) {
            const auto& m = static_cast<const ast::MemberExpr&>(callee);
            const auto bt = m.base->kind == ast::NodeKind::IdentExpr
                                    && static_cast<const ast::IdentExpr&>(*m.base).name == "Vec"
                                    && res_.symbol_of(m.base.get()) == nullptr
                                ? std::nullopt
                                : sema_ty(*m.base);
            if (bt && (bt->kind == Ty::Kind::String || bt->kind == Ty::Kind::Vec)
                && m.member == "len" && c.args.empty()
                && !m.is_optional_chain) {
                return rt(bt->kind == Ty::Kind::String ? "__vstr_string_len" : "__vstr_vec_len",
                          Ty::integer(64, true), {lower_borrow(*m.base)});
            }
            // §18.4 `s.chunks(of: n)` on a Span or MutSpan.
            if (bt && bt->kind == Ty::Kind::Span && m.member == "chunks" && c.args.size() == 1
                && !m.is_optional_chain) {
                const auto ct = sema_ty(c);
                const auto nt = sema_ty(*c.args[0].value);
                if (!ct || ct->kind != Ty::Kind::Chunks || !nt || nt->kind != Ty::Kind::Int
                    || nt->bits != 64) {
                    return unsupported(c.range, "these chunks");
                }
                const Operand v = lower_as(*m.base, *bt);
                return rt("__vstr_chunks_of", *ct, {v, lower_as(*c.args[0].value, *nt)});
            }
            if (bt && bt->kind == Ty::Kind::Str && m.member == "len" && c.args.empty()
                && !m.is_optional_chain) {
                return rt("__vstr_view_len", Ty::integer(64, true), {lower_as(*m.base, Ty::str())});
            }
            if (!bt && m.member == "new" && c.args.empty()
                && m.base->kind == ast::NodeKind::IdentExpr
                && static_cast<const ast::IdentExpr&>(*m.base).name == "Vec") {
                const auto vt = sema_ty(c);
                if (!vt || vt->kind != Ty::Kind::Vec) {
                    return unsupported(c.range, "a Vec of this element type");
                }
                return Operand::imm_of(0, *vt);  // empty: no buffer yet
            }
            // §18.2 `o.take()` moves o's value out, leaving `.none`;
            // `o.put(v)` stores v into an empty o (panicking when it isn't).
            if (bt && optional_inner(*bt) && !m.is_optional_chain
                && ((m.member == "take" && c.args.empty())
                    || (m.member == "put" && c.args.size() == 1))) {
                if (!check_not_iterating(*m.base, c.range)) {
                    return Operand::imm_of(0, Ty::void_());
                }
                const Ty inner = *optional_inner(*bt);
                std::optional<Operand> v;
                if (m.member == "put") {
                    v = lower_as(*c.args[0].value, inner);
                }
                const auto place = place_addr(*m.base);
                if (!place) {
                    return unsupported(m.base->range, "this Optional's place");
                }
                if (m.member == "take") {
                    const Operand out = load_ptr(*place, *bt);
                    emit(mir::StorePtr{*place, Operand::imm_of(0, *bt)});
                    return out;
                }
                const BlockId full = new_block();
                const BlockId empty = new_block();
                terminate(mir::CondBr{is_some(*place, *bt), full, empty});
                switch_to(full);
                terminate(mir::Panic{message("put into an Optional that already holds a value")});
                switch_to(empty);
                emit(mir::StorePtr{*place, some_of(*bt, *v)});
                return Operand::imm_of(0, Ty::void_());
            }
            if (bt && bt->kind == Ty::Kind::Vec && m.member == "push" && c.args.size() == 1) {
                if (!is_place(*m.base) || m.base->kind == ast::NodeKind::IndexExpr) {
                    return unsupported(m.base->range, "a push to this Vec");
                }
                if (!check_not_iterating(*m.base, c.range)) {
                    return Operand::imm_of(0, Ty::void_());
                }
                // §11 push takes its value by `sink`: made (or copied) first.
                const Ty e = mod_.types[bt->elem];
                const Operand v = lower_as(*c.args[0].value, e);
                const auto place = place_addr(*m.base);
                if (!place) {
                    return unsupported(m.base->range, "a push to this Vec");
                }
                const Operand at = rt("__vstr_vec_push_slot", Ty::ptr(), {*place, elem_size(e)});
                emit(mir::StorePtr{at, v});
                return Operand::imm_of(0, Ty::void_());
            }
        }
        // §17 `Int32(x)` converts like the C++ backend's static_cast: it
        // truncates, or extends by the source's sign.
        if (callee.kind == ast::NodeKind::IdentExpr && c.args.size() == 1
            && res_.symbol_of(&callee) == nullptr) {
            const auto kind = sema::TypeArena::primitive_kind_by_name(
                static_cast<const ast::IdentExpr&>(callee).name);
            if (const auto to = ty_of_kind(kind);
                to && (to->kind == Ty::Kind::Int || to->is_float())) {
                const auto& arg = *c.args[0].value;
                const auto from = sema_ty(arg);
                if (!from || (from->kind != Ty::Kind::Int && !from->is_float())) {
                    return unsupported(c.range, "a conversion from this type");
                }
                if (from->is_float() || to->is_float()) {
                    return convert_float(lower_as(arg, *from), *to);
                }
                const Operand a = lower_expr(arg, from);
                if (a.kind == Operand::Kind::Imm && from->bits <= 64 && to->bits <= 64) {
                    // Extend by the source's sign, then wrap to the target.
                    std::int64_t v = a.imm;
                    if (!from->is_signed && from->bits < 64) {
                        v = static_cast<std::int64_t>(static_cast<std::uint64_t>(v)
                                                      & ((std::uint64_t{1} << from->bits) - 1));
                    }
                    return Operand::imm_of(normalize(v, *to), *to);
                }
                const Temp t = temp();
                emit(mir::Cast{t, a, *to});
                return Operand::of(t, *to);
            }
        }
        const sema::Symbol* sym =
            callee.kind == ast::NodeKind::IdentExpr ? res_.symbol_of(&callee) : nullptr;
        if (sym != nullptr && sym->kind == sema::SymbolKind::Struct) {
            return construct(c, *sym);
        }
        // §A3 `Ptr.unchecked(fromAddress: a)`: the integer address as a
        // pointer (RawMemory was discharged by sema's check).
        if (callee.kind == ast::NodeKind::MemberExpr && c.args.size() == 1) {
            const auto& m = static_cast<const ast::MemberExpr&>(callee);
            if (m.member == "unchecked" && m.base->kind == ast::NodeKind::IdentExpr
                && res_.symbol_of(m.base.get()) == nullptr
                && (static_cast<const ast::IdentExpr&>(*m.base).name == "Ptr"
                    || static_cast<const ast::IdentExpr&>(*m.base).name == "MutPtr")) {
                const auto at = sema_ty(*c.args[0].value);
                if (!at || at->kind != Ty::Kind::Int || at->bits > 64) {
                    return unsupported(c.range, "this pointer mint");
                }
                const Operand a = lower_as(*c.args[0].value, *at);
                const Temp t = temp();
                emit(mir::Cast{t, a, Ty::ptr()});
                return Operand::of(t, Ty::ptr());
            }
        }
        if (auto name = case_name(callee); name && *name == "from" && c.args.size() == 1) {
            if (auto r = enum_from(c)) {
                return *r;
            }
        }
        if (auto name = case_name(callee)) {
            const auto t = sema_ty(c);
            if (t && (t->kind == Ty::Kind::Enum || t->niche)) {
                std::vector<const ast::Expr*> args;
                for (const auto& a : c.args) {
                    if (a.is_inout) {
                        return unsupported(a.value->range, "this payload argument");
                    }
                    args.push_back(a.value.get());
                }
                return construct_case(*t, *name, args, c.range);
            }
        }
        if (callee.kind == ast::NodeKind::MemberExpr) {
            if (auto r = atomic_call(c, static_cast<const ast::MemberExpr&>(callee))) {
                return *r;
            }
            if (auto r = sysreg_call(c, static_cast<const ast::MemberExpr&>(callee))) {
                return *r;
            }
            if (auto r = context_call(c, static_cast<const ast::MemberExpr&>(callee))) {
                return *r;
            }
            if (auto r = box_new(c, static_cast<const ast::MemberExpr&>(callee))) {
                return *r;
            }
            if (auto r = span_raw(c, static_cast<const ast::MemberExpr&>(callee))) {
                return *r;
            }
            if (auto r = method_call(c, static_cast<const ast::MemberExpr&>(callee))) {
                return *r;
            }
        }
        const ast::FuncDecl* decl = sym != nullptr && sym->kind == sema::SymbolKind::Func
                                            && sym->decl != nullptr
                                            && sym->decl->kind == ast::NodeKind::Func
                                        ? static_cast<const ast::FuncDecl*>(sym->decl)
                                        : nullptr;
        auto it = decl != nullptr ? func_index_.find(decl) : func_index_.end();
        if (it == func_index_.end() || !c.type_args.empty()) {
            return unsupported(c.range, "a call to this function");
        }
        return call_fn(c, it->second, *decl, std::nullopt);
    }

    // A call of function `index` (declared by `decl`), its arguments
    // evaluated left to right after `self`'s address when it is a method.
    Operand call_fn(const ast::CallExpr& c, std::uint32_t index, const ast::FuncDecl& decl,
                    std::optional<Operand> self) {
        const auto params = mod_.functions[index].params;
        const std::size_t first = self ? 1 : 0;
        if (c.args.size() + first != params.size()) {
            return unsupported(c.range, "a call that leaves out an argument");
        }
        mir::Call call;
        call.callee = index;
        if (self) {
            call.args.push_back(*self);
        }
        std::vector<std::pair<std::size_t, Slot>> held;
        for (std::size_t i = 0; i < c.args.size(); ++i) {
            if (c.args[i].is_inout) {
                return unsupported(c.args[i].value->range, "an inout argument");
            }
            // §5 an owned argument to a `read` parameter is borrowed; to a
            // `sink` one, the callee gets its own (and drops it).
            const Ty pt = params[first + i];
            const auto& arg = *c.args[i].value;
            const bool borrow = pt.is_owned() && i < decl.params.size()
                                && decl.params[i].mode == ast::ParamMode::Read;
            // A value converted to the parameter's type (a view lent as a
            // String, a T as a T?) is made first, dropped when the statement
            // ends.
            const auto at = sema_ty(arg);
            const bool converted = res_.needs_string_coercion(&arg) || !at || !same_ty(*at, pt);
            call.args.push_back(!borrow     ? lower_as(arg, pt)
                                : converted ? materialize(lower_as(arg, pt))
                                            : lower_borrow(arg));
            // An owned argument made before a later one is held, so a later
            // one that leaves (`try`, `return`) drops it.
            if (!borrow && pt.is_owned() && i + 1 < c.args.size()
                && call.args.back().ty.is_owned()) {
                held.emplace_back(call.args.size() - 1, hold(call.args.back()));
            }
        }
        for (const auto& [k, slot] : held) {
            call.args[k] = take(slot);
        }
        const Ty result = mod_.functions[index].result;
        if (!result.is_void()) {
            call.dst = temp();
        }
        const auto dst = call.dst;
        emit(std::move(call));
        return dst ? Operand::of(*dst, result) : Operand::imm_of(0, Ty::void_());
    }

    // §6 the memberwise initializer: each argument is evaluated in the
    // order written (§19.9) and stored in the field its label names.
    Operand construct(const ast::CallExpr& c, const sema::Symbol& sym) {
        const auto t = sema_ty(c);
        if (!t || t->kind != Ty::Kind::Struct || sym.decl == nullptr
            || sym.decl->kind != ast::NodeKind::Struct || !c.type_args.empty()) {
            return unsupported(c.range, "constructing this type");
        }
        const auto& fields = static_cast<const ast::StructDecl&>(*sym.decl).fields;
        const Slot s = new_slot(*t);
        // Owned fields stored so far drop if a later argument leaves.
        if (t->is_owned()) {
            store(s, Operand::imm_of(0, *t));
            temp_frames_.back().push_back(s);
        }
        for (const auto& a : c.args) {
            const auto f = std::ranges::find(fields, a.label, &ast::StructDecl::Field::name);
            if (f == fields.end() || a.is_inout) {
                return unsupported(a.value->range, "this constructor argument");
            }
            const auto i = static_cast<std::uint32_t>(f - fields.begin());
            const Operand v = lower_as(*a.value, mod_.structs[t->elem].fields[i]);
            emit(mir::StorePtr{field_addr(Operand::addr_of(s), {t->elem, i}), v});
        }
        // Live only once every field is in: an argument that leaves before
        // drops the fields stored so far, with no `deinit`.
        if (has_deinit(*t)) {
            const auto live = static_cast<std::uint32_t>(mod_.structs[t->elem].fields.size() - 1);
            emit(mir::StorePtr{field_addr(Operand::addr_of(s), {t->elem, live}),
                               Operand::imm_of(1, Ty::boolean())});
        }
        return t->is_owned() ? take(s) : load(s);
    }

    // §A4 (§14.9) an operation on an `Atomic[T]` place: load, store,
    // exchange, the fetch operations, and strong or weak compareExchange.
    // A literal ordering is the LLVM one; one held in a variable is checked
    // where it runs, as the C++ backend's load_order / store_order /
    // cas_failure_order do (the same panics), and the operation then runs
    // seq_cst, which is always at least as strong. Nothing when the call
    // isn't on an atomic.
    std::optional<Operand> atomic_call(const ast::CallExpr& c, const ast::MemberExpr& m) {
        const auto* st = res_.type_of(m.base.get());
        if (st == nullptr || st->kind() != sema::TypeKind::Atomic || m.is_optional_chain) {
            return std::nullopt;
        }
        const auto vt = ty_of_type(st->inner());  // T: Bool or an integer
        const auto store_t = sema_ty(*m.base);   // its storage
        if (!vt || !store_t) {
            return unsupported(c.range, "this atomic");
        }
        const auto at = place_addr(*m.base);
        if (!at) {
            return unsupported(m.base->range, "an atomic that isn't a place");
        }
        const bool is_bool = vt->kind == Ty::Kind::Bool;
        auto arg = [&](std::size_t i) -> const ast::Expr& { return *c.args[i].value; };
        // A T as stored (a Bool widened to its byte) and back.
        auto to_store = [&](Operand v) {
            if (!is_bool) {
                return v;
            }
            const Temp d = temp();
            emit(mir::Cast{d, v, *store_t});
            return Operand::of(d, *store_t);
        };
        auto from_store = [&](Operand v) {
            if (!is_bool) {
                return v;
            }
            return cmp(mir::CmpOp::Ne, v, Operand::imm_of(0, *store_t));
        };
        const auto& name = m.member;
        const std::size_t n = c.args.size();
        if (name == "load" && n == 1) {
            const auto o = ordering(arg(0), OrderUse::Load);
            const Temp d = temp();
            emit(mir::AtomicLoad{d, *at, *store_t, o});
            return from_store(Operand::of(d, *store_t));
        }
        if (name == "store" && n == 2) {
            const Operand v = to_store(lower_as(arg(0), *vt));
            emit(mir::AtomicStore{*at, v, ordering(arg(1), OrderUse::Store)});
            return Operand::imm_of(0, Ty::void_());
        }
        static constexpr std::pair<std::string_view, std::string_view> rmw[] = {
            {"exchange", "xchg"}, {"swap", "xchg"}, {"fetchAdd", "add"}, {"fetchSub", "sub"},
            {"fetchAnd", "and"},  {"fetchOr", "or"},  {"fetchXor", "xor"}};
        for (const auto& [vn, op] : rmw) {
            if (name == vn && n == 2) {
                if (is_bool && op != "xchg" && op != "and" && op != "or" && op != "xor") {
                    return unsupported(c.range, "this operation on an Atomic[Bool]");
                }
                const Operand v = to_store(lower_as(arg(0), *vt));
                const auto o = ordering(arg(1), OrderUse::Any);
                const Temp d = temp();
                emit(mir::AtomicRmw{d, std::string{op}, *at, v, o});
                return from_store(Operand::of(d, *store_t));
            }
        }
        if ((name == "compareExchange" || name == "compareExchangeWeak") && n == 4) {
            const auto rt_ty = sema_ty(c);  // CASResult[T]
            if (!rt_ty || rt_ty->kind != Ty::Kind::Struct) {
                return unsupported(c.range, "this compareExchange");
            }
            const Operand expected = to_store(lower_as(arg(0), *vt));
            const Operand desired = to_store(lower_as(arg(1), *vt));
            auto success = ordering(arg(2), OrderUse::Any);
            auto failure = ordering(arg(3), OrderUse::Failure, &arg(2));
            if (success == "seq_cst" || failure == "seq_cst") {
                // A variable ordering on either side: both seq_cst.
                if (!literal_order(arg(2)) || !literal_order(arg(3))) {
                    success = failure = "seq_cst";
                }
            }
            const Temp found = temp();
            const Temp ok = temp();
            emit(mir::CmpXchg{found, ok, *at, expected, desired, success, failure,
                              name == "compareExchangeWeak"});
            const Slot r = new_slot(*rt_ty);
            emit(mir::StorePtr{field_addr(Operand::addr_of(r), {rt_ty->elem, 0}),
                               Operand::of(ok, Ty::boolean())});
            emit(mir::StorePtr{field_addr(Operand::addr_of(r), {rt_ty->elem, 1}),
                               from_store(Operand::of(found, *store_t))});
            return load(r);
        }
        return unsupported(c.range, std::format("the atomic operation `{}`", name));
    }

    // §14.14 `Context.start(entry: f, stack: top)` and
    // `Scheduler.swapContext(saving: s, loading: l)`: calls to the module
    // functions the emitter defines for the build. Nothing otherwise.
    std::optional<Operand> context_call(const ast::CallExpr& c, const ast::MemberExpr& m) {
        if (m.base->kind != ast::NodeKind::IdentExpr) {
            return std::nullopt;
        }
        const auto& base = static_cast<const ast::IdentExpr&>(*m.base);
        if (base.name == "Context" && m.member == "start" && c.args.size() == 2
            && !struct_names_.contains("Context")) {
            const Operand entry = lower_expr(*c.args[0].value, std::nullopt);
            if (entry.kind != Operand::Kind::FuncAddr) {
                return unsupported(c.args[0].value->range, "a task entry that isn't a function");
            }
            const Operand stack = lower_as(*c.args[1].value, Ty::integer(64, false));
            return rt("__vstr_context_start", Ty::array(intern(Ty::integer(8, false)), 256, false),
                      {entry, stack});
        }
        if (base.name == "Scheduler" && m.member == "swapContext" && c.args.size() == 2) {
            const Operand save = lower_as(*c.args[0].value, Ty::ptr());
            const Operand load = lower_as(*c.args[1].value, Ty::ptr());
            if (mod_.freestanding && mod_.arch != "aarch64" && mod_.arch != "x86_64"
                && mod_.arch != "riscv64") {
                return unsupported(c.range, "swapContext for this target");
            }
            rt("__vstr_swap_context", Ty::void_(), {save, load});
            return Operand::imm_of(0, Ty::void_());
        }
        return std::nullopt;
    }

    // §14.12 `Sysreg.X.read()` / `Sysreg.X.write(v)`: a call to the
    // register's accessor the emitter defines (hosted a cell, freestanding
    // the target's instruction). A write to a register whose new value
    // changes translation, exception or interrupt routing is followed by
    // the post-write barrier unless the function is @no_auto_barrier
    // (§14.12.3). A register of another architecture, or read where it is
    // write-only, has no lowering, as in the C++ backend's build.
    std::optional<Operand> sysreg_call(const ast::CallExpr& c, const ast::MemberExpr& m) {
        if (m.base->kind != ast::NodeKind::MemberExpr || (m.member != "read" && m.member != "write")) {
            return std::nullopt;
        }
        const auto& reg = static_cast<const ast::MemberExpr&>(*m.base);
        if (reg.base->kind != ast::NodeKind::IdentExpr
            || static_cast<const ast::IdentExpr&>(*reg.base).name != "Sysreg") {
            return std::nullopt;
        }
        const auto* info = sema::find_sysreg(reg.member);
        if (info == nullptr) {
            return unsupported(reg.range, "this system register");
        }
        const bool read = m.member == "read";
        if (mod_.freestanding && info->arch != mod_.arch) {
            return unsupported(c.range, std::format("{}, an {} register, on {}", reg.member,
                                                    info->arch, mod_.arch));
        }
        if (mod_.freestanding && read && info->access == sema::SysregAccess::WriteOnly) {
            return unsupported(c.range, std::format("reading {}, which is write-only", reg.member));
        }
        const Ty u64 = Ty::integer(64, false);
        if (read) {
            if (!c.args.empty()) {
                return unsupported(c.range, "this register read");
            }
            const auto t = sema_ty(c);
            Operand v = rt(std::format("__vstr_sysreg_read.{}", reg.member), u64, {});
            if (t && *t != u64) {
                if (t->kind != Ty::Kind::Int) {
                    return unsupported(c.range, "a register read as this type");
                }
                const Temp d = temp();
                emit(mir::Cast{d, v, *t});
                v = Operand::of(d, *t);
            }
            return v;
        }
        if (c.args.size() != 1) {
            return unsupported(c.range, "this register write");
        }
        const auto at = sema_ty(*c.args[0].value);
        if (!at || at->kind != Ty::Kind::Int) {
            return unsupported(c.args[0].value->range, "a register value of this type");
        }
        Operand v = lower_as(*c.args[0].value, *at);
        if (*at != u64) {
            const Temp d = temp();
            emit(mir::Cast{d, v, u64});
            v = Operand::of(d, u64);
        }
        rt(std::format("__vstr_sysreg_write.{}", reg.member), Ty::void_(), {v});
        if (info->sync_after_write && !no_auto_barrier_) {
            rt("__vstr_post_write_barrier", Ty::void_(), {});
        }
        return Operand::imm_of(0, Ty::void_());
    }

    // §A5 (§14.10) a barrier, pipeline hint, cache or TLB operation, or a
    // memory intrinsic: a call to the module function the emitter defines
    // for the build (hosted, or the freestanding target's instructions),
    // enum arguments passed as their tags. Nothing when `name` isn't one.
    std::optional<Operand> machine_call(const ast::CallExpr& c, std::string_view name) {
        struct Op {
            std::string_view vestra, fn;
            std::size_t args;
        };
        static constexpr Op ops[] = {
            {"memoryBarrier", "__vstr_mbar", 2},
            {"syncBarrier", "__vstr_sbar", 1},
            {"instructionBarrier", "__vstr_ibar", 0},
            {"waitForInterrupt", "__vstr_wfi", 0},
            {"waitForEvent", "__vstr_wfe", 0},
            {"signalEvent", "__vstr_sev", 0},
            {"relax", "__vstr_relax", 0},
            {"nop", "__vstr_nop", 0},
            {"compilerFence", "__vstr_cfence", 1},
            {"cleanData", "__vstr_dc_clean", 1},
            {"invalidateData", "__vstr_dc_inval", 1},
            {"cleanInvalidateData", "__vstr_dc_civac", 1},
            {"zeroData", "__vstr_dc_zero", 1},
            {"publishInstructions", "__vstr_ic_publish", 1},
            {"invalidateAllInstructions", "__vstr_ic_inval_all", 0},
            {"tlbInvalidateAll", "__vstr_tlb_all", 1},
            {"tlbInvalidatePage", "__vstr_tlb_page", 3},
            {"tlbInvalidateAsid", "__vstr_tlb_asid", 2},
        };
        const Op* op = nullptr;
        for (const auto& o : ops) {
            if (o.vestra == name && c.args.size() == o.args) {
                op = &o;
            }
        }
        if (op == nullptr) {
            return mem_call(c, name);
        }
        // What the C++ backend can't build for this target is an error there
        // (VESTRA_UNLOWERED); here too.
        if (mod_.freestanding && mod_.arch != "aarch64"
            && (name == "waitForEvent" || name == "signalEvent")) {
            return unsupported(c.range, std::format("`{}` on {}", name, mod_.arch));
        }
        if (mod_.freestanding && mod_.arch != "aarch64" && mod_.arch != "x86_64"
            && mod_.arch != "riscv64") {
            return unsupported(c.range, std::format("`{}` for this target", name));
        }
        std::vector<Operand> args;
        for (std::size_t i = 0; i < c.args.size(); ++i) {
            const auto& a = *c.args[i].value;
            if (name == "compilerFence") {
                (void)lower_expr(a, std::nullopt);  // a full compiler barrier, any ordering
                continue;
            }
            const auto t = sema_ty(a);
            if (!t) {
                return unsupported(a.range, "this argument");
            }
            const Operand v = lower_as(a, *t);
            args.push_back(t->kind == Ty::Kind::Enum ? enum_tag(v) : v);
        }
        rt(std::string{op->fn}, Ty::void_(), std::move(args));
        return Operand::imm_of(0, Ty::void_());
    }

    // §15.4 `memcpy` / `memset` / `memmove` over raw pointers: LLVM's own.
    std::optional<Operand> mem_call(const ast::CallExpr& c, std::string_view name) {
        if ((name != "memcpy" && name != "memset" && name != "memmove") || c.args.size() != 3) {
            return std::nullopt;
        }
        const Operand dst = lower_as(*c.args[0].value, Ty::ptr());
        const Operand src = name == "memset" ? lower_as(*c.args[1].value, Ty::integer(8, false))
                                             : lower_as(*c.args[1].value, Ty::ptr());
        const Operand n = lower_as(*c.args[2].value, Ty::integer(64, true));
        rt(std::format("__vstr_{}", name), Ty::void_(), {dst, src, n});
        return Operand::imm_of(0, Ty::void_());
    }

    // An enum value's tag (an i32).
    Operand enum_tag(Operand v) {
        const Slot s = new_slot(v.ty);
        store(s, v);
        const Temp t = temp();
        emit(mir::TagAddr{t, Operand::addr_of(s), v.ty.elem});
        return load_ptr(Operand::of(t, Ty::ptr()), Ty::integer(32, true));
    }

    // §A4 an ordering argument: the LLVM ordering a literal names, or (held
    // in a variable) "seq_cst" after the run-time check its use needs.
    enum class OrderUse : std::uint8_t { Load, Store, Failure, Any };
    static std::optional<std::string> literal_order_name(std::string_view n) {
        if (n == "relaxed") { return "monotonic"; }
        if (n == "acquire") { return "acquire"; }
        if (n == "release") { return "release"; }
        if (n == "acqRel") { return "acq_rel"; }
        if (n == "seqCst") { return "seq_cst"; }
        return std::nullopt;
    }
    std::optional<std::string> literal_order(const ast::Expr& e) {
        const auto& x = strip_parens(e);
        if (x.kind == ast::NodeKind::LeadingDotExpr) {
            return literal_order_name(static_cast<const ast::LeadingDotExpr&>(x).name);
        }
        if (x.kind == ast::NodeKind::MemberExpr) {
            const auto& mm = static_cast<const ast::MemberExpr&>(x);
            if (mm.base->kind == ast::NodeKind::IdentExpr
                && static_cast<const ast::IdentExpr&>(*mm.base).name == "MemoryOrder") {
                return literal_order_name(mm.member);
            }
        }
        return std::nullopt;
    }
    std::string ordering(const ast::Expr& e, OrderUse use, const ast::Expr* success = nullptr) {
        if (const auto o = literal_order(e)) {
            return *o;
        }
        // Held in a variable: MemoryOrder's tag (relaxed 0, acquire 1,
        // release 2, acqRel 3, seqCst 4), checked as the C++ backend does.
        const Operand v = lower_expr(e, std::nullopt);
        const auto tag_of = [&](Operand ord) {
            const Slot s = new_slot(ord.ty);
            store(s, ord);
            const Temp t = temp();
            emit(mir::TagAddr{t, Operand::addr_of(s), ord.ty.elem});
            return load_ptr(Operand::of(t, Ty::ptr()), Ty::integer(32, true));
        };
        if (v.ty.kind != Ty::Kind::Enum) {
            unsupported(e.range, "an ordering of this kind");
            return "seq_cst";
        }
        const Operand tag = tag_of(v);
        auto is = [&](std::int64_t k) {
            return cmp(mir::CmpOp::Eq, tag, Operand::imm_of(k, Ty::integer(32, true)));
        };
        if (use == OrderUse::Load) {
            panic_if(is(2), "an atomic load can't carry the ordering '.release'");
            panic_if(is(3), "an atomic load can't carry the ordering '.acqRel'");
        } else if (use == OrderUse::Store) {
            panic_if(is(1), "an atomic store can't carry the ordering '.acquire'");
            panic_if(is(3), "an atomic store can't carry the ordering '.acqRel'");
        } else if (use == OrderUse::Failure) {
            panic_if(is(2), "a CAS failure ordering can't be '.release'");
            panic_if(is(3), "a CAS failure ordering can't be '.acqRel'");
            if (success != nullptr) {
                // Stronger than its success ordering: seqCst without a
                // seqCst success, or acquire without an acquiring one.
                Operand stag;
                if (const auto so = literal_order(*success)) {
                    const std::int64_t k = *so == "monotonic" ? 0 : *so == "acquire" ? 1
                                           : *so == "release"   ? 2 : *so == "acq_rel" ? 3 : 4;
                    stag = Operand::imm_of(k, Ty::integer(32, true));
                } else {
                    stag = tag_of(lower_expr(*success, std::nullopt));
                }
                auto s_is = [&](std::int64_t k) {
                    return cmp(mir::CmpOp::Eq, stag, Operand::imm_of(k, Ty::integer(32, true)));
                };
                const Operand s_acq = bin(mir::BinOp::Or, s_is(1), bin(mir::BinOp::Or, s_is(3), s_is(4)));
                const Operand bad1 = bin(mir::BinOp::And, is(4),
                                         cmp(mir::CmpOp::Eq, s_is(4), Operand::imm_of(0, Ty::boolean())));
                const Operand bad2 = bin(mir::BinOp::And, is(1),
                                         cmp(mir::CmpOp::Eq, s_acq, Operand::imm_of(0, Ty::boolean())));
                panic_if(bin(mir::BinOp::Or, bad1, bad2),
                         "the CAS failure ordering is stronger than its success ordering");
            }
        }
        return "seq_cst";
    }

    // §A3 `Span.raw(at: p, count: n)` / `MutSpan.raw(...)`: a view of n
    // elements from p, as the program asserts (under RawMemory). Nothing
    // when the call isn't that.
    std::optional<Operand> span_raw(const ast::CallExpr& c, const ast::MemberExpr& m) {
        const auto t = sema_ty(c);
        if (m.member != "raw" || !t || t->kind != Ty::Kind::Span
            || m.base->kind != ast::NodeKind::IdentExpr) {
            return std::nullopt;
        }
        const auto& name = static_cast<const ast::IdentExpr&>(*m.base).name;
        if ((name != "Span" && name != "MutSpan") || c.args.size() != 2
            || c.args[0].label != "at" || c.args[1].label != "count") {
            return std::nullopt;
        }
        const Operand p = lower_as(*c.args[0].value, Ty::ptr());
        const auto nt = sema_ty(*c.args[1].value);
        if (!nt || nt->kind != Ty::Kind::Int || nt->bits != 64) {
            return unsupported(c.args[1].value->range, "a count of this type");
        }
        Operand n = lower_as(*c.args[1].value, *nt);
        return rt("__vstr_view_of", *t, {p, n});
    }

    // §18.3 `Box.new(v)`: v is made, then a cell sized for it is allocated
    // and v moved in. Nothing when the call isn't that.
    std::optional<Operand> box_new(const ast::CallExpr& c, const ast::MemberExpr& m) {
        const auto t = sema_ty(c);
        if (m.member != "new" || !t || t->kind != Ty::Kind::Box || m.base->kind != ast::NodeKind::IdentExpr
            || static_cast<const ast::IdentExpr&>(*m.base).name != "Box") {
            return std::nullopt;
        }
        if (c.args.size() != 1 || c.args[0].is_inout) {
            return unsupported(c.range, "this `Box.new`");
        }
        const Ty e = mod_.types[t->elem];
        const Operand v = lower_as(*c.args[0].value, e);
        if (terminated()) {
            return v;
        }
        const Operand size = e.kind == Ty::Kind::Struct || e.kind == Ty::Kind::Enum
                                 ? elem_size(e)
                                 : Operand::imm_of(size_of(e), Ty::integer(64, true));
        const Operand p = rt("__vstr_alloc", Ty::ptr(), {size});
        emit(mir::StorePtr{p, v});
        return Operand{p.kind, p.temp, p.imm, *t};
    }

    // An owned value made for a consumer that a later operand may leave
    // before reaching (`try`, `return`, `break` in a block): held in a
    // statement temporary, which such an exit drops; take() moves it out
    // to the consumer, leaving the temporary empty.
    Slot hold(Operand v) {
        const Slot s = new_slot(v.ty);
        store(s, v);
        temp_frames_.back().push_back(s);
        return s;
    }
    Operand take(Slot s) {
        const Operand v = load(s);
        store(s, Operand::imm_of(0, fn_->slots[s]));
        return v;
    }

    // §7 `x.m(args)` on a struct: `self` is passed by address. An `inout`
    // method needs a place; a `sink` one gets its own copy; a read one
    // reads the receiver where it is (a made value from a temporary).
    // Nothing when `m` isn't one of the struct's methods.
    std::optional<Operand> method_call(const ast::CallExpr& c, const ast::MemberExpr& m) {
        if (m.is_optional_chain) {
            return std::nullopt;
        }
        const auto bt = sema_ty(*m.base);
        if (!bt || (bt->kind != Ty::Kind::Struct && bt->kind != Ty::Kind::Enum)) {
            return std::nullopt;
        }
        const auto* nd = res_.type_of(m.base.get())->nominal_decl();
        const auto& methods = bt->kind == Ty::Kind::Struct
                                  ? static_cast<const ast::StructDecl*>(nd)->methods
                                  : static_cast<const ast::EnumDecl*>(nd)->methods;
        const ast::FuncDecl* decl = nullptr;
        for (const auto& d : methods) {
            const auto& f = static_cast<const ast::FuncDecl&>(*d);
            if (f.name == m.member && func_index_.contains(&f)) {
                decl = &f;
                break;
            }
        }
        auto it = decl != nullptr ? func_index_.find(decl) : func_index_.end();
        if (it == func_index_.end() || !c.type_args.empty()) {
            return unsupported(c.range, "a call to this method");
        }
        Operand self;
        switch (decl->recv_mode) {
        case ast::FuncDecl::RecvMode::Inout: {
            // It may replace what a `for` is iterating.
            if ((bt->is_owned() || through_index(*m.base))
                && !check_not_iterating(*m.base, c.range)) {
                return Operand::imm_of(0, Ty::void_());
            }
            const auto at = place_addr(*m.base);
            if (!at) {
                return unsupported(m.base->range, "an `inout` receiver that isn't a place");
            }
            self = *at;
            break;
        }
        case ast::FuncDecl::RecvMode::Sink: {
            // The callee reads its own copy (as a borrow); the caller
            // drops it when the statement ends.
            const Slot s = new_slot(*bt);
            store(s, lower_as(*m.base, *bt));
            if (bt->is_owned()) {
                temp_frames_.back().push_back(s);
            }
            self = Operand::addr_of(s);
            break;
        }
        case ast::FuncDecl::RecvMode::None:
            self = addr_of_value(*m.base, *bt);
            break;
        }
        return call_fn(c, it->second, *decl, self);
    }

    // The case an enum construction names: `.c` / `.c(...)`, or
    // `E.c` / `E.c(...)` where `E` names the enum. Nothing otherwise.
    std::optional<std::string> case_name(const ast::Expr& e) {
        const auto& x = strip_parens(e);
        if (x.kind == ast::NodeKind::LeadingDotExpr) {
            return static_cast<const ast::LeadingDotExpr&>(x).name;
        }
        if (x.kind != ast::NodeKind::MemberExpr) {
            return std::nullopt;
        }
        const auto& m = static_cast<const ast::MemberExpr&>(x);
        const auto* sym =
            m.base->kind == ast::NodeKind::IdentExpr ? res_.symbol_of(m.base.get()) : nullptr;
        if (sym == nullptr || sym->kind != sema::SymbolKind::Enum || m.is_optional_chain) {
            return std::nullopt;
        }
        return m.member;
    }

    std::optional<std::uint32_t> case_index(Ty t, std::string_view name) {
        if (optional_inner(t)) {
            return name == "none"   ? std::optional<std::uint32_t>{0}
                   : name == "some" ? std::optional<std::uint32_t>{1}
                                    : std::nullopt;
        }
        if (result_parts(t)) {
            return name == "ok"    ? std::optional<std::uint32_t>{0}
                   : name == "err" ? std::optional<std::uint32_t>{1}
                                   : std::nullopt;
        }
        const auto& cases = enum_decls_[t.elem]->cases;
        for (std::size_t i = 0; i < cases.size(); ++i) {
            if (cases[i].name == name) {
                return static_cast<std::uint32_t>(i);
            }
        }
        return std::nullopt;
    }

    // §6 a case of enum `t`: the value starts all zero (so its other
    // payloads are), then the tag, then each payload argument in order.
    Operand construct_case(Ty t, std::string_view name, const std::vector<const ast::Expr*>& args,
                           diag::SourceRange r) {
        if (t.niche) {
            // `.none` is null; `.some(p)` is p.
            const auto which = case_index(t, name);
            if (!which || case_payload(t, *which).size() != args.size()) {
                return unsupported(r, "constructing this enum case");
            }
            return *which == 0 ? Operand::imm_of(0, t) : some_of(t, lower_as(*args[0], Ty::ptr()));
        }
        const auto which = case_index(t, name);
        if (!which || mod_.enums[t.elem].cases[*which].size() != args.size()) {
            return unsupported(r, "constructing this enum case");
        }
        const auto& payload = mod_.enums[t.elem].cases[*which];
        const Slot s = new_slot(t);
        store(s, Operand::imm_of(0, t));
        const Temp tag = temp();
        emit(mir::TagAddr{tag, Operand::addr_of(s), t.elem});
        emit(mir::StorePtr{Operand::of(tag, Ty::ptr()), Operand::imm_of(*which, Ty::integer(32, true))});
        // Owned payloads stored so far drop if a later argument leaves.
        if (t.is_owned() && args.size() > 1) {
            temp_frames_.back().push_back(s);
        }
        for (std::uint32_t i = 0; i < args.size(); ++i) {
            const Operand v = lower_as(*args[i], payload[i]);
            emit(mir::StorePtr{payload_addr(Operand::addr_of(s), t, *which, i), v});
        }
        return t.is_owned() && args.size() > 1 ? take(s) : load(s);
    }

    // Case `which` of enum `t` holding `payload` (the rest zero).
    Operand case_value(Ty t, std::uint32_t which, const std::vector<Operand>& payload) {
        const Slot s = new_slot(t);
        store(s, Operand::imm_of(0, t));
        const Temp tag = temp();
        emit(mir::TagAddr{tag, Operand::addr_of(s), t.elem});
        emit(mir::StorePtr{Operand::of(tag, Ty::ptr()), Operand::imm_of(which, Ty::integer(32, true))});
        for (std::uint32_t i = 0; i < payload.size(); ++i) {
            emit(mir::StorePtr{payload_addr(Operand::addr_of(s), t, which, i), payload[i]});
        }
        return load(s);
    }

    // `.some(v)` of the Optional type `opt` (a niche one is v itself).
    Operand some_of(Ty opt, Operand v) {
        if (opt.niche) {
            v.ty = opt;
            return v;
        }
        return case_value(opt, 1, {v});
    }

    // §9 the throwing function's result: `.ok(v)` (v Unit: no payload) or
    // `.err(e)`.
    Operand ok_of(Operand v) {
        return case_value(*throws_, 0, v.ty.is_void() ? std::vector<Operand>{} : std::vector{v});
    }

    // §9 where an error goes: the innermost `do`'s handler (its slot, and
    // the scopes and temporaries open when it began), else out of the
    // function as `.err(e)` after everything open drops.
    struct Catch {
        Slot error;
        BlockId handler;
        std::size_t scopes;
        std::size_t temps;
        Ty type;
    };
    std::vector<Catch> catches_;
    std::optional<Ty> throws_;  // the throwing function's Result type
    Ty value_ty_;               // what its body makes (its result otherwise)

    std::optional<Ty> error_ty() const {
        if (!catches_.empty()) {
            return catches_.back().type;
        }
        return throws_ ? std::optional<Ty>{result_parts(*throws_)->second} : std::nullopt;
    }

    void raise(Operand e) {
        if (!catches_.empty()) {
            const Catch& c = catches_.back();
            store(c.error, e);
            drop_from(c.scopes, c.temps);
            terminate(mir::Br{c.handler});
            return;
        }
        drop_from(0, 0);
        terminate(mir::Ret{case_value(*throws_, 1, {e})});
    }

    // §9 `throw e`.
    Operand lower_throw(const ast::ThrowExpr& t) {
        const auto et = error_ty();
        if (!et || t.inner == nullptr) {
            return unsupported(t.range, "this `throw`");
        }
        const Operand e = lower_as(*t.inner, *et);
        if (!terminated() && !e.ty.is_void()) {
            raise(e);
        }
        return Operand::imm_of(0, Ty::void_());
    }

    // §9 `try e` takes e's value, or passes its error on (to the innermost
    // `do`, or out of the function); `try?` makes it an Optional (dropping
    // the error); `try!` panics on an error. e's Result is consumed: its
    // value or error moves out.
    Operand lower_try(const ast::TryExpr& t) {
        const Operand r = lower_expr(*t.inner, std::nullopt);
        if (terminated() && r.ty.is_void()) {
            return r;
        }
        const auto parts = result_parts(r.ty);
        if (!parts) {
            return unsupported(t.range, "this `try`");
        }
        const auto [vt, et] = *parts;
        using F = ast::TryExpr::Form;
        if (t.form == F::Propagating && (!error_ty() || !same_ty(*error_ty(), et))) {
            return unsupported(t.range, "this `try`");
        }
        std::optional<Ty> ot;
        if (t.form == F::Optional) {
            ot = optional_of(vt);
            if (!ot) {
                return unsupported(t.range, "a `try?` of this type");
            }
        }
        const Slot rs = new_slot(r.ty);
        store(rs, r);
        const Operand at = Operand::addr_of(rs);
        const BlockId ok = new_block();
        const BlockId bad = new_block();
        terminate(mir::CondBr{cmp(mir::CmpOp::Eq, tag_of(at, r.ty),
                                  Operand::imm_of(0, Ty::integer(32, true))),
                              ok, bad});
        switch_to(bad);
        const Operand eat = payload_addr(at, r.ty, 1, 0);
        std::optional<Slot> out;
        if (ot) {
            out = new_slot(*ot);
        }
        BlockId join = 0;
        switch (t.form) {
        case F::Propagating:
            raise(load_ptr(eat, et));
            break;
        case F::Optional:
            if (et.is_owned()) {
                drop_at(eat, et);
            }
            store(*out, Operand::imm_of(0, *ot));
            join = new_block();
            terminate(mir::Br{join});
            break;
        case F::Forced:
            terminate(mir::Panic{message("force-unwrap of Result error")});
            break;
        }
        switch_to(ok);
        const Operand v =
            vt.is_void() ? Operand::imm_of(0, Ty::void_()) : load_ptr(payload_addr(at, r.ty, 0, 0), vt);
        if (!ot) {
            return v;
        }
        store(*out, some_of(*ot, v));
        terminate(mir::Br{join});
        switch_to(join);
        return load(*out);
    }

    // §9 `do { … } catch e { … }`: an error the body throws or passes on
    // (outside a nested `do`) drops what the body opened and runs the
    // handler with e bound to it (owned by the handler, dropped at its
    // end). A `where` guard that fails passes e on. Its value is the
    // body's, or the handler's.
    Operand lower_do(const ast::DoCatchExpr& dc, std::optional<Ty> hint) {
        // The type a bare `catch e` inferred, or the one `catch (e: E)` wrote.
        auto et = ty_of_type(res_.do_catch_error_type(&dc));
        if (!et && dc.error_type != nullptr) {
            et = ty_of_sig(dc.error_type.get());
        }
        const auto* sym = res_.catch_symbol(&dc);
        if (!et || et->is_void() || sym == nullptr || dc.do_body == nullptr
            || dc.catch_body == nullptr) {
            return unsupported(dc.range, "this `do`/`catch`");
        }
        auto t = sema_ty(dc);
        const bool value = t && !t->is_void() && hint.has_value();
        if (value && t->kind == Ty::Kind::Int && hint->kind == Ty::Kind::Int) {
            t = hint;
        }
        const std::optional<Slot> out = value ? std::optional<Slot>{new_slot(*t)} : std::nullopt;
        const Slot err = new_slot(*et);
        const BlockId handler = new_block();
        const BlockId join = new_block();
        auto part = [&](const ast::Expr& body) {
            Operand v;
            if (body.kind == ast::NodeKind::BlockExpr) {
                v = lower_block(static_cast<const ast::BlockExpr&>(body), out ? t : std::nullopt);
            } else {
                v = out ? lower_as(body, *t) : lower_expr(body, std::nullopt);
            }
            if (out && !terminated() && !v.ty.is_void()) {
                store(*out, v);
            }
            terminate(mir::Br{join});
        };
        catches_.push_back({err, handler, scopes_.size(), temp_frames_.size(), *et});
        part(*dc.do_body);
        catches_.pop_back();
        switch_to(handler);
        scopes_.emplace_back();
        if (et->is_owned()) {
            scopes_.back().push_back(err);
        }
        locals_[sym] = err;
        if (dc.guard != nullptr) {
            const Operand g = lower_as(*dc.guard, Ty::boolean());
            const BlockId run = new_block();
            const BlockId pass = new_block();
            terminate(mir::CondBr{g, run, pass});
            switch_to(pass);
            // Passed on: moved out of the handler's slot, which then drops
            // nothing.
            const Operand e = load(err);
            store(err, Operand::imm_of(0, *et));
            raise(e);
            switch_to(run);
        }
        Operand v;
        const auto& body = *dc.catch_body;
        if (body.kind == ast::NodeKind::BlockExpr) {
            v = lower_block(static_cast<const ast::BlockExpr&>(body), out ? t : std::nullopt);
        } else {
            v = out ? lower_as(body, *t) : lower_expr(body, std::nullopt);
        }
        if (out && !terminated() && !v.ty.is_void()) {
            store(*out, v);
        }
        auto owned = std::move(scopes_.back());
        scopes_.pop_back();
        if (!terminated()) {
            for (auto it = owned.rbegin(); it != owned.rend(); ++it) {
                drop_slot(*it);
            }
        }
        terminate(mir::Br{join});
        switch_to(join);
        return out ? load(*out) : Operand::imm_of(0, Ty::void_());
    }

    // Whether the Optional at `at` holds a value (a niche one: isn't null).
    Operand is_some(Operand at, Ty opt) {
        if (opt.niche) {
            return cmp(mir::CmpOp::Ne, load_ptr(at, opt), Operand::imm_of(0, opt));
        }
        return cmp(mir::CmpOp::Eq, tag_of(at, opt), Operand::imm_of(1, Ty::integer(32, true)));
    }

    // The payload types of case `which` of enum `t` (a niche Optional's
    // `some` holds its pointer).
    std::vector<Ty> case_payload(Ty t, std::uint32_t which) const {
        if (t.niche) {
            return which == 1 ? std::vector{Ty::ptr()} : std::vector<Ty>{};
        }
        return mod_.enums[t.elem].cases[which];
    }

    // Whether the enum at `at` holds case `which`.
    Operand holds_case(Operand at, Ty t, std::uint32_t which) {
        if (t.niche) {
            const Operand some = is_some(at, t);
            return which == 1 ? some : bin(mir::BinOp::Xor, some, Operand::imm_of(1, Ty::boolean()));
        }
        return cmp(mir::CmpOp::Eq, tag_of(at, t), Operand::imm_of(which, Ty::integer(32, true)));
    }

    // A niche Optional's value is where the Optional is.
    Operand payload_addr(Operand base, Ty t, std::uint32_t which, std::uint32_t field) {
        if (t.niche) {
            return base;
        }
        const Temp a = temp();
        emit(mir::PayloadAddr{a, base, t.elem, which, field});
        return Operand::of(a, Ty::ptr());
    }

    Operand tag_of(Operand base, Ty t) {
        const Temp a = temp();
        emit(mir::TagAddr{a, base, t.elem});
        return load_ptr(Operand::of(a, Ty::ptr()), Ty::integer(32, true));
    }

    // §6 `match`: the scrutinee is read where it is (a made one from a
    // temporary); each arm's pattern, then its guard, is tested in order,
    // and a failed test goes on to the next arm. Sema checks an enum match
    // is exhaustive (a guarded arm doesn't count), so falling past the last
    // arm is unreachable; it panics rather than being undefined.
    Operand lower_match(const ast::MatchExpr& m, std::optional<Ty> hint) {
        // §6 an enum, or a value compared against literals, ranges and
        // names: an integer, a Bool or a string.
        const auto st = sema_ty(*m.scrutinee);
        if (!st
            || (st->kind != Ty::Kind::Enum && !st->niche && st->kind != Ty::Kind::Int
                && st->kind != Ty::Kind::Bool && st->kind != Ty::Kind::Str
                && st->kind != Ty::Kind::String)) {
            return unsupported(m.scrutinee->range, "a match on a value of this type");
        }
        auto t = sema_ty(m);
        const bool value = t && !t->is_void() && hint.has_value();
        if (value && t->kind == Ty::Kind::Int && hint->kind == Ty::Kind::Int) {
            t = hint;
        }
        const Operand at = addr_of_value(*m.scrutinee, *st);
        // An arm that binds part of an owned scrutinee borrows it.
        const auto root = st->is_owned() ? root_slot(*m.scrutinee) : std::nullopt;
        const std::optional<Slot> out = value ? std::optional<Slot>{new_slot(*t)} : std::nullopt;
        const BlockId join = new_block();
        bool reached = false;  // whether any arm's body falls through to `join`
        for (const auto& arm : m.arms) {
            const BlockId next = new_block();
            const bool borrows = root && arm.pattern != nullptr && binds(*arm.pattern);
            if (borrows) {
                matching_.push_back(*root);
            }
            // A guarded or-pattern tests its guard per alternative.
            const auto* guarded_or = arm.guard != nullptr && arm.pattern != nullptr
                                             && arm.pattern->kind == ast::NodeKind::OrPat
                                         ? static_cast<const ast::OrPat*>(arm.pattern.get())
                                         : nullptr;
            // Whether a false guard retries a nested or-pattern's next
            // alternative isn't settled (the C++ backend doesn't bind a
            // nested one's names at all): reported.
            if (arm.guard != nullptr && arm.pattern != nullptr
                && (guarded_or != nullptr
                        ? std::ranges::any_of(guarded_or->alternatives,
                                              [&](const auto& a) { return binding_or(*a); })
                        : binding_or(*arm.pattern))) {
                unsupported(arm.guard->range, "a guard on an or-pattern nested in a payload that binds a name");
                if (borrows) {
                    matching_.pop_back();
                }
                return Operand::imm_of(0, Ty::void_());
            }
            if (guarded_or != nullptr
                && !test_alternatives(*guarded_or, at, *st, next, arm.guard.get())) {
                if (borrows) {
                    matching_.pop_back();
                }
                return Operand::imm_of(0, Ty::void_());
            }
            if (guarded_or == nullptr && !arm.is_default && arm.pattern != nullptr
                && !test_pattern(*arm.pattern, at, *st, next)) {
                if (borrows) {
                    matching_.pop_back();
                }
                return Operand::imm_of(0, Ty::void_());
            }
            if (arm.guard != nullptr && guarded_or == nullptr) {
                const Operand g = lower_as(*arm.guard, Ty::boolean());
                const BlockId body = new_block();
                terminate(mir::CondBr{g, body, next});
                switch_to(body);
            }
            const auto& b = *arm.body;
            Operand v;
            if (b.kind == ast::NodeKind::BlockExpr) {
                v = lower_block(static_cast<const ast::BlockExpr&>(b), out ? t : std::nullopt);
            } else {
                v = out ? lower_as(b, *t) : lower_expr(b, std::nullopt);
            }
            if (out && !terminated() && !v.ty.is_void()) {
                store(*out, v);
            }
            if (borrows) {
                matching_.pop_back();
            }
            reached = reached || !terminated();
            terminate(mir::Br{join});
            switch_to(next);
        }
        terminate(mir::Panic{message("no match arm matched")});
        // When every arm leaves (`return`, a panic), so does the match.
        if (!reached) {
            return Operand::imm_of(0, Ty::void_());
        }
        switch_to(join);
        return out ? load(*out) : Operand::imm_of(0, Ty::void_());
    }

    // Tests pattern `p` against the value of type `t` at `at`: on a
    // mismatch it branches to `fail`, and otherwise continues (in a new
    // block) with the pattern's bindings made. A binding holds the bits of
    // the part it names: an owned part is borrowed (not dropped; a use by
    // value copies it, as for any place). False when the pattern isn't
    // lowered (reported).
    bool test_pattern(const ast::Pattern& p, Operand at, Ty t, BlockId fail) {
        switch (p.kind) {
        case ast::NodeKind::WildcardPat:
            return true;
        case ast::NodeKind::BindPat: {
            // In an or-pattern, every alternative fills the name's one slot.
            const auto& name = static_cast<const ast::BindPat&>(p).name;
            if (const auto it = or_slots_.find(name); it != or_slots_.end()) {
                store(it->second, load_ptr(at, t));
                return true;
            }
            const auto* sym = res_.pattern_symbol(&p);
            if (sym == nullptr) {
                unsupported(p.range, "this binding pattern");
                return false;
            }
            const Slot s = new_slot(t);
            store(s, load_ptr(at, t));
            locals_[sym] = s;
            bound_at_[sym] = at;
            return true;
        }
        case ast::NodeKind::LiteralPat: {
            const auto& lit = *static_cast<const ast::LiteralPat&>(p).literal;
            if (t.kind == Ty::Kind::Str || t.kind == Ty::Kind::String) {
                branch_unless(str_eq(view_at(at, t), lower_as(lit, Ty::str())), fail);
                return true;
            }
            if (t.kind != Ty::Kind::Int && t.kind != Ty::Kind::Bool) {
                unsupported(p.range, "a literal pattern of this type");
                return false;
            }
            branch_unless(cmp(mir::CmpOp::Eq, load_ptr(at, t), lower_as(lit, t)), fail);
            return true;
        }
        case ast::NodeKind::RangePat: {
            // `low..high` holds both bounds, `low..<high` not the high one;
            // each compares as the scrutinee's type does (signed or not).
            const auto& rp = static_cast<const ast::RangePat&>(p);
            if (t.kind != Ty::Kind::Int || rp.low == nullptr || rp.high == nullptr) {
                unsupported(p.range, "a range pattern of this type");
                return false;
            }
            const Operand v = load_ptr(at, t);
            branch_unless(cmp(mir::CmpOp::Ge, v, lower_as(*rp.low, t)), fail);
            branch_unless(cmp(rp.inclusive ? mir::CmpOp::Le : mir::CmpOp::Lt, v, lower_as(*rp.high, t)),
                          fail);
            return true;
        }
        case ast::NodeKind::IdentPat: {
            // §17.6 a bare name compares against the value it names.
            const auto* sym = res_.is_value_pattern(&p) ? res_.pattern_symbol(&p) : nullptr;
            if (sym == nullptr
                || (t.kind != Ty::Kind::Int && t.kind != Ty::Kind::Bool && t.kind != Ty::Kind::Str
                    && t.kind != Ty::Kind::String)) {
                unsupported(p.range, "this name pattern");
                return false;
            }
            const auto it = locals_.find(sym);
            const Operand want = it != locals_.end() && t.kind == Ty::Kind::String
                                     ? view_at(Operand::addr_of(it->second), t)
                                     : lower_name(sym, p.range);
            if (t.kind == Ty::Kind::Str || t.kind == Ty::Kind::String) {
                if (want.ty.kind != Ty::Kind::Str) {
                    unsupported(p.range, "this name pattern");
                    return false;
                }
                branch_unless(str_eq(view_at(at, t), want), fail);
                return true;
            }
            if (want.ty != t) {
                unsupported(p.range, "this name pattern");
                return false;
            }
            branch_unless(cmp(mir::CmpOp::Eq, load_ptr(at, t), want), fail);
            return true;
        }
        case ast::NodeKind::EnumPat: {
            const auto& ep = static_cast<const ast::EnumPat&>(p);
            const auto which = t.kind == Ty::Kind::Enum || t.niche ? case_index(t, ep.case_name)
                                                                   : std::nullopt;
            if (!which) {
                unsupported(p.range, "this enum pattern");
                return false;
            }
            const auto payload = case_payload(t, *which);
            if (!ep.children.empty() && ep.children.size() != payload.size()) {
                unsupported(p.range, "this enum pattern");
                return false;
            }
            branch_unless(holds_case(at, t, *which), fail);
            for (std::uint32_t i = 0; i < ep.children.size(); ++i) {
                if (!test_pattern(*ep.children[i], payload_addr(at, t, *which, i), payload[i], fail)) {
                    return false;
                }
            }
            return true;
        }
        case ast::NodeKind::OrPat:
            return test_alternatives(static_cast<const ast::OrPat&>(p), at, t, fail, nullptr);
        default:
            unsupported(p.range, "this pattern");
            return false;
        }
    }

    // An or-pattern's alternatives in order. Names they bind get one slot
    // each, which the alternative that matches fills; sema checks neither
    // that each binds the same names nor at the same types (SPEC_GAPS §6),
    // so a difference is reported. With an arm's `guard`, it is tested
    // after each alternative that matches, and a false one goes on to the
    // next alternative (as the C++ backend's per-case arms do).
    bool test_alternatives(const ast::OrPat& op, Operand at, Ty t, BlockId fail,
                           const ast::Expr* guard) {
        // The names this or-pattern adds stop being shared after it.
        const auto outer = or_slots_;
        const auto restore = [&](bool r) {
            or_slots_ = outer;
            return r;
        };
        if (binds(op) && !or_bindings(op, t)) {
            return restore(false);
        }
        const auto shared = or_slots_;
        const BlockId ok = new_block();
        for (std::size_t i = 0; i < op.alternatives.size(); ++i) {
            const bool last = i + 1 == op.alternatives.size();
            const BlockId miss = last ? fail : new_block();
            if (!test_pattern(*op.alternatives[i], at, t, miss)) {
                return restore(false);
            }
            if (guard != nullptr) {
                or_slots_ = outer;  // a pattern in the guard has its own names
                const Operand g = lower_as(*guard, Ty::boolean());
                or_slots_ = shared;
                terminate(mir::CondBr{g, ok, miss});
            } else {
                terminate(mir::Br{ok});
            }
            if (!last) {
                switch_to(miss);
            }
        }
        switch_to(ok);
        return restore(true);
    }

    // The names an or-pattern's alternatives bind, given their slots (and
    // their symbols, the first alternative's); false (reported) when two
    // alternatives bind differently.
    std::unordered_map<std::string, Slot> or_slots_;
    bool or_bindings(const ast::OrPat& op, Ty t) {
        using Binds = std::map<std::string, std::pair<Ty, const ast::Pattern*>>;
        std::optional<Binds> first;
        for (const auto& alt : op.alternatives) {
            Binds b;
            if (!collect_binds(*alt, t, b)) {
                unsupported(alt->range, "this binding pattern");
                return false;
            }
            const auto same = [&](const Binds& x, const Binds& y) {
                return std::ranges::equal(x, y, [](const auto& l, const auto& r) {
                    return l.first == r.first && l.second.first == r.second.first;
                });
            };
            if (first && !same(*first, b)) {
                unsupported(alt->range, "an or-pattern whose alternatives bind different names or types");
                return false;
            }
            if (!first) {
                first = std::move(b);
            }
        }
        for (const auto& [name, tp] : *first) {
            if (or_slots_.contains(name)) {
                continue;  // a nested or-pattern's, made by the outer one
            }
            const auto* sym = res_.pattern_symbol(tp.second);
            if (sym == nullptr) {
                unsupported(tp.second->range, "this binding pattern");
                return false;
            }
            const Slot s = new_slot(tp.first);
            locals_[sym] = s;
            or_slots_.emplace(name, s);
        }
        return true;
    }

    // The names pattern `p` (of type `t`) binds, with their types and
    // first binding patterns; false when it holds a pattern test_pattern
    // doesn't lower (or a name bound twice).
    bool collect_binds(const ast::Pattern& p, Ty t,
                       std::map<std::string, std::pair<Ty, const ast::Pattern*>>& out) {
        switch (p.kind) {
        case ast::NodeKind::WildcardPat:
        case ast::NodeKind::LiteralPat:
        case ast::NodeKind::RangePat:
            return true;
        case ast::NodeKind::IdentPat:
            return res_.is_value_pattern(&p);
        case ast::NodeKind::BindPat:
            return out.emplace(static_cast<const ast::BindPat&>(p).name, std::pair{t, &p}).second;
        case ast::NodeKind::EnumPat: {
            const auto& ep = static_cast<const ast::EnumPat&>(p);
            const auto which = t.kind == Ty::Kind::Enum || t.niche ? case_index(t, ep.case_name)
                                                                   : std::nullopt;
            if (!which) {
                return false;
            }
            const auto payload = case_payload(t, *which);
            if (!ep.children.empty() && ep.children.size() != payload.size()) {
                return false;
            }
            for (std::size_t i = 0; i < ep.children.size(); ++i) {
                if (!collect_binds(*ep.children[i], payload[i], out)) {
                    return false;
                }
            }
            return true;
        }
        case ast::NodeKind::OrPat: {
            // A nested one binds what its first alternative does (or_bindings
            // checks the rest when it is lowered).
            const auto& alts = static_cast<const ast::OrPat&>(p).alternatives;
            return alts.empty() || collect_binds(*alts.front(), t, out);
        }
        default:
            return false;
        }
    }

    // A view of the Str or String at `at`.
    Operand view_at(Operand at, Ty t) {
        const Operand v = load_ptr(at, t);
        return t.kind == Ty::Kind::String ? rt("__vstr_string_view", Ty::str(), {v}) : v;
    }
    Operand str_eq(Operand a, Operand b) {
        const Temp eq = temp();
        emit(mir::StrEq{eq, a, b});
        return Operand::of(eq, Ty::boolean());
    }

    // Continues in a new block when `cond` holds; branches to `fail` when
    // it doesn't.
    void branch_unless(Operand cond, BlockId fail) {
        const BlockId ok = new_block();
        terminate(mir::CondBr{cond, ok, fail});
        switch_to(ok);
    }

    // Whether `p` holds an or-pattern that binds a name.
    bool binding_or(const ast::Pattern& p) const {
        switch (p.kind) {
        case ast::NodeKind::OrPat:
            return binds(p);
        case ast::NodeKind::EnumPat:
            return std::ranges::any_of(static_cast<const ast::EnumPat&>(p).children,
                                       [&](const auto& c) { return binding_or(*c); });
        case ast::NodeKind::TuplePat:
            return std::ranges::any_of(static_cast<const ast::TuplePat&>(p).elements,
                                       [&](const auto& c) { return binding_or(*c); });
        default:
            return false;
        }
    }

    bool binds(const ast::Pattern& p) const {
        switch (p.kind) {
        case ast::NodeKind::BindPat:
            return true;
        case ast::NodeKind::IdentPat:
            return !res_.is_value_pattern(&p);
        case ast::NodeKind::EnumPat:
            return std::ranges::any_of(static_cast<const ast::EnumPat&>(p).children,
                                       [&](const auto& c) { return binds(*c); });
        case ast::NodeKind::OrPat:
            return std::ranges::any_of(static_cast<const ast::OrPat&>(p).alternatives,
                                       [&](const auto& c) { return binds(*c); });
        case ast::NodeKind::TuplePat:
            return std::ranges::any_of(static_cast<const ast::TuplePat&>(p).elements,
                                       [&](const auto& c) { return binds(*c); });
        default:
            return false;
        }
    }

    Operand lower_if(const ast::IfExpr& i, std::optional<Ty> hint) {
        // §9 `if let x = opt`: the branch runs when opt holds a value, with
        // x bound to it (borrowed where it lies, as a `match` binding is).
        const bool let = !i.let_name.empty();
        const auto ot = let && i.let_init != nullptr ? sema_ty(*i.let_init) : std::nullopt;
        const auto inner = ot ? optional_inner(*ot) : std::nullopt;
        const auto* let_sym = let ? res_.let_symbol(&i) : nullptr;
        if (let ? (!inner || let_sym == nullptr) : i.cond == nullptr) {
            return unsupported(i.range, "this `if let`");
        }
        auto t = sema_ty(i);
        const bool value = i.else_branch != nullptr && t && !t->is_void() && hint.has_value();
        if (value && t->kind == Ty::Kind::Int && hint->kind == Ty::Kind::Int) {
            t = hint;
        }
        std::optional<Operand> opt_at;
        if (let) {
            opt_at = addr_of_value(*i.let_init, *ot);
        }
        const Operand c = let ? is_some(*opt_at, *ot) : lower_as(*i.cond, Ty::boolean());
        const auto root = let && inner->is_owned() ? root_slot(*i.let_init) : std::nullopt;
        const BlockId then_b = new_block();
        const BlockId else_b = i.else_branch != nullptr ? new_block() : 0;
        const BlockId join = new_block();
        const std::optional<Slot> out = value ? std::optional<Slot>{new_slot(*t)} : std::nullopt;
        terminate(mir::CondBr{c, then_b, i.else_branch != nullptr ? else_b : join});
        auto arm = [&](const ast::Expr& body, BlockId b) {
            switch_to(b);
            Operand v;
            if (body.kind == ast::NodeKind::BlockExpr) {
                v = lower_block(static_cast<const ast::BlockExpr&>(body), out ? t : std::nullopt);
            } else {
                v = out ? lower_as(body, *t) : lower_expr(body, std::nullopt);
            }
            if (out && !terminated() && !v.ty.is_void()) {
                store(*out, v);
            }
            terminate(mir::Br{join});
        };
        if (let) {
            switch_to(then_b);
            const Slot x = new_slot(*inner);
            const Operand part = payload_addr(*opt_at, *ot, 1, 0);
            store(x, load_ptr(part, *inner));
            locals_[let_sym] = x;  // borrowed: not in any scope's drops
            bound_at_[let_sym] = part;
            if (root) {
                matching_.push_back(*root);
            }
        }
        arm(*i.then_branch, then_b);
        if (root) {
            matching_.pop_back();
        }
        if (i.else_branch != nullptr) {
            arm(*i.else_branch, else_b);
        }
        switch_to(join);
        return out ? load(*out) : Operand::imm_of(0, Ty::void_());
    }
};

}  // namespace

std::optional<mir::Module> lower_to_mir(const ast::CompilationUnit& unit,
                                        const sema::Resolution& resolution,
                                        diag::DiagnosticReporter& rep,
                                        const LlvmOptions& opts) {
    return Lowerer(unit, resolution, rep, opts).run();
}

}  // namespace vestra::codegen
