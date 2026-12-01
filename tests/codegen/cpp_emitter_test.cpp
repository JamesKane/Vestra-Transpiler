// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 James Kane

#include "vestra/codegen/cpp_emitter.hpp"
#include "vestra/diag/diagnostic.hpp"
#include "vestra/diag/source_manager.hpp"
#include "vestra/lex/lexer.hpp"
#include "vestra/parse/parser.hpp"
#include "vestra/sema/resolver.hpp"

#include <doctest/doctest.h>

#include <string>

namespace {

vestra::codegen::EmittedUnit emit(std::string text) {
    vestra::diag::SourceManager sm;
    vestra::diag::DiagnosticReporter rep(sm);
    auto fid = sm.add_in_memory("<test>", std::move(text));
    vestra::lex::Lexer lex(sm, fid, rep);
    auto tokens = lex.tokenize();
    vestra::parse::Parser p(tokens, rep);
    auto unit = p.parse_unit();
    REQUIRE_FALSE(rep.has_errors());
    vestra::codegen::CppEmitter em(rep);
    return em.emit(unit, "test");
}

// Fixture for tests that need sema's Resolution side tables (match
// dispatch, sum-type enum construction, …). Holds the source/diag
// state alongside the parsed unit + resolver so the EmittedUnit
// (which only references std::string content) can be safely returned.
struct SemaEmitFixture {
    vestra::diag::SourceManager sm;
    vestra::diag::DiagnosticReporter rep{sm};
    vestra::sema::TypeArena arena;
    std::unique_ptr<vestra::ast::CompilationUnit> unit;
    std::unique_ptr<vestra::sema::Resolver> resolver;
    vestra::codegen::EmittedUnit out;

    explicit SemaEmitFixture(std::string text) {
        auto fid = sm.add_in_memory("<test>", std::move(text));
        vestra::lex::Lexer lex(sm, fid, rep);
        auto tokens = lex.tokenize();
        vestra::parse::Parser p(tokens, rep);
        unit = std::make_unique<vestra::ast::CompilationUnit>(p.parse_unit());
        REQUIRE_FALSE(rep.has_errors());
        vestra::sema::expand_declaration_macros(*unit, rep);  // §12.4
        vestra::sema::fold_extensions(*unit);                 // §5
        resolver = std::make_unique<vestra::sema::Resolver>(*unit, arena, rep);
        resolver->resolve();
        REQUIRE_FALSE(rep.has_errors());
        vestra::codegen::CppEmitter em(rep, &resolver->resolution());
        out = em.emit(*unit, "test");
    }
};

}  // namespace

TEST_CASE("emitter maps primitives to <cstdint> aliases") {
    auto out = emit("func id(_ x: Int32) -> Int32 { return x }\n");
    CHECK(out.header.find("std::int32_t id(const std::int32_t&") != std::string::npos);
    CHECK(out.source.find("return x;") != std::string::npos);
}

TEST_CASE("emitter wraps the module path in a namespace") {
    auto out = emit("module core.math\nconst zero: Int32 = 0\n");
    CHECK(out.header.find("namespace core::math {") != std::string::npos);
    CHECK(out.header.find("inline constexpr") != std::string::npos);
}

TEST_CASE("match over a bare enum lowers to a switch-case IIFE") {
    // §17.7 extends this shape to stack labels for or-patterns; the
    // `case Color::X:` line now sits on its own row (so it can stack
    // with siblings under one return statement when the user writes
    // `case .red | .green:`). The single-case form still works.
    SemaEmitFixture f("enum Color { case red\n    case green\n    case blue\n}\n"
                      "func ch(_ c: Color) -> Int32 {\n"
                      "    return match c {\n"
                      "        case .red:   1\n"
                      "        case .green: 2\n"
                      "        case .blue:  3\n"
                      "    }\n"
                      "}\n");
    CHECK(f.out.source.find("switch (c)") != std::string::npos);
    CHECK(f.out.source.find("case Color::red:") != std::string::npos);
    CHECK(f.out.source.find("case Color::blue:") != std::string::npos);
    CHECK(f.out.source.find("return 1;") != std::string::npos);
    CHECK(f.out.source.find("return 3;") != std::string::npos);
}

TEST_CASE("match over a payloaded enum lowers to std::visit") {
    SemaEmitFixture f("enum Shape {\n"
                      "    case circle(radius: Float64)\n"
                      "    case rect(width: Float64, height: Float64)\n"
                      "    case point\n"
                      "}\n"
                      "func area(_ s: Shape) -> Float64 {\n"
                      "    return match s {\n"
                      "        case .circle(let r):       r * r\n"
                      "        case .rect(let w, let h):  w * h\n"
                      "        case .point:               0.0\n"
                      "    }\n"
                      "}\n");
    CHECK(f.out.source.find("std::visit") != std::string::npos);
    CHECK(f.out.source.find("std::is_same_v<__vstr_alt_t, Shape::circle_t>") != std::string::npos);
    CHECK(f.out.source.find("auto&& r = __vstr_alt.radius") != std::string::npos);
    CHECK(f.out.source.find("auto&& w = __vstr_alt.width") != std::string::npos);
    CHECK(f.out.source.find("std::unreachable()") != std::string::npos);
}

TEST_CASE("an or-pattern over payloaded-enum cases expands to one branch per case") {
    SemaEmitFixture f("enum E { case a(Int32); case b(Int32); case c }\n"
                      "func f(_ e: E) -> Int32 {\n"
                      "    return match e {\n"
                      "        case .a(let x) | .b(let x): x\n"
                      "        case .c: 0\n"
                      "    }\n"
                      "}\n");
    // Each alternative becomes its own constexpr-if branch, and each binds its
    // own payload to the shared name `x`.
    CHECK(f.out.source.find("std::is_same_v<__vstr_alt_t, E::a_t>") != std::string::npos);
    CHECK(f.out.source.find("std::is_same_v<__vstr_alt_t, E::b_t>") != std::string::npos);
    // The body `return x;` appears for both alternatives.
    CHECK(f.out.source.find("auto&& x = __vstr_alt._0") != std::string::npos);
    // No unsupported marker leaked into the output.
    CHECK(f.out.source.find("does not yet support") == std::string::npos);
}

TEST_CASE("where-guard on a payloaded enum arm wraps the body in a runtime if") {
    SemaEmitFixture f("enum Shape {\n"
                      "    case circle(radius: Int32)\n"
                      "    case square(side: Int32)\n"
                      "}\n"
                      "func dispatch(_ s: Shape) -> Int32 {\n"
                      "    return match s {\n"
                      "        case .circle(let r) where r > 0: r\n"
                      "        case .circle(_):                 -1\n"
                      "        case .square(let s):             s\n"
                      "    }\n"
                      "}\n");
    // Multiple arms for one case fold into a single constexpr-if
    // branch. The guarded arm wraps its return in `if (guard) { ...
    // }`; the unguarded arm runs unconditionally after it.
    CHECK(f.out.source.find("if (r > 0) {") != std::string::npos);
    CHECK(f.out.source.find("return r;") != std::string::npos);
    // Only ONE constexpr-if branch for circle_t — the second arm
    // doesn't open a new one.
    auto src = f.out.source;
    std::size_t first = src.find("std::is_same_v<__vstr_alt_t, Shape::circle_t>");
    REQUIRE(first != std::string::npos);
    CHECK(src.find("std::is_same_v<__vstr_alt_t, Shape::circle_t>", first + 1)
          == std::string::npos);
}

TEST_CASE("where-guard on a bare enum arm forces the if-chain lowering") {
    SemaEmitFixture f("enum Tag {\n"
                      "    case a\n"
                      "    case b\n"
                      "    case c\n"
                      "}\n"
                      "func tag_with_guard(_ t: Tag, _ flag: Bool) -> Int32 {\n"
                      "    return match t {\n"
                      "        case .a where flag: 1\n"
                      "        case .a:            10\n"
                      "        case .b:            2\n"
                      "        case .c:            3\n"
                      "    }\n"
                      "}\n");
    // A guarded arm (or duplicate case label) flips the lowering
    // from `switch` to an if-chain so the guard can run.
    CHECK(f.out.source.find("switch (") == std::string::npos);
    CHECK(f.out.source.find("__vstr_m == Tag::a && (flag)") != std::string::npos);
    CHECK(f.out.source.find("__vstr_m == Tag::a)") != std::string::npos);
}

TEST_CASE("sum-type enum case construction wraps in the variant brace shape") {
    SemaEmitFixture f("enum Shape {\n"
                      "    case circle(radius: Float64)\n"
                      "    case point\n"
                      "}\n"
                      "func mk() -> Shape {\n"
                      "    return Shape.circle(radius: 1.0)\n"
                      "}\n"
                      "func mk2() -> Shape {\n"
                      "    return Shape.point\n"
                      "}\n");
    CHECK(f.out.source.find("Shape{Shape::circle_t{1") != std::string::npos);
    CHECK(f.out.source.find("Shape{Shape::point_t{}}") != std::string::npos);
}

TEST_CASE("bare enums keep their `enum class Name::case` lowering") {
    // No payloaded case → still lowers as enum class, so a case access
    // is plain `Color::red`, not the variant brace wrapper.
    SemaEmitFixture f("enum Color { case red\n    case green\n}\n"
                      "func pick() -> Color {\n"
                      "    return Color.red\n"
                      "}\n");
    CHECK(f.out.source.find("return Color::red;") != std::string::npos);
    CHECK(f.out.source.find("Color{Color::red_t") == std::string::npos);
}

TEST_CASE("derive(Eq) for a struct emits a defaulted operator==") {
    SemaEmitFixture f("struct Point {\n"
                      "    var x: Int32\n"
                      "    var y: Int32\n"
                      "}\n"
                      "derive(Eq) for Point\n");
    CHECK(f.out.header.find("struct Point {") != std::string::npos);
    CHECK(f.out.header.find("bool operator==(const Point&) const noexcept = default;")
          != std::string::npos);
}

TEST_CASE("derive(Eq) for a payloaded enum emits operator== on the wrapper") {
    SemaEmitFixture f("enum Shape {\n"
                      "    case circle(radius: Float64)\n"
                      "    case point\n"
                      "}\n"
                      "derive(Eq) for Shape\n");
    CHECK(f.out.header.find("std::variant<circle_t, point_t> value") != std::string::npos);
    CHECK(f.out.header.find("bool operator==(const Shape&) const noexcept = default;")
          != std::string::npos);
}

TEST_CASE("a struct without derive(Eq) gets no operator==") {
    SemaEmitFixture f("struct Bare {\n"
                      "    var x: Int32\n"
                      "}\n");
    CHECK(f.out.header.find("struct Bare {") != std::string::npos);
    CHECK(f.out.header.find("operator==") == std::string::npos);
}

TEST_CASE("derive(Eq, Hash) emits both operator== and std::hash spec") {
    SemaEmitFixture f("module example.hashed\n"
                      "struct Q {\n"
                      "    var n: Int32\n"
                      "    var m: Int32\n"
                      "}\n"
                      "derive(Eq, Hash) for Q\n");
    // Eq stays inside the namespace as a defaulted operator==.
    CHECK(f.out.header.find("bool operator==(const Q&) const noexcept = default;")
          != std::string::npos);
    // Hash is at global scope, fully-qualified, with the boost-combine
    // body. Position-wise it lands after the namespace close.
    const auto eq_pos = f.out.header.find("operator==(const Q&)");
    const auto ns_close = f.out.header.find("}  // namespace example::hashed");
    const auto hash_pos = f.out.header.find("struct std::hash<example::hashed::Q>");
    REQUIRE(eq_pos != std::string::npos);
    REQUIRE(ns_close != std::string::npos);
    REQUIRE(hash_pos != std::string::npos);
    CHECK(eq_pos < ns_close);
    CHECK(ns_close < hash_pos);
    CHECK(f.out.header.find("__h ^= std::hash<std::int32_t>{}(v.n)") != std::string::npos);
    CHECK(f.out.header.find("__h ^= std::hash<std::int32_t>{}(v.m)") != std::string::npos);
}

TEST_CASE("derive(Hash) on a payloaded enum emits a visit-based std::hash spec") {
    SemaEmitFixture f("enum Shape {\n"
                      "    case circle(radius: Float64)\n"
                      "    case rect(width: Float64, height: Float64)\n"
                      "    case point\n"
                      "}\n"
                      "derive(Eq, Hash) for Shape\n");
    // Wrapper-level hash spec.
    CHECK(f.out.header.find("struct std::hash<Shape>") != std::string::npos);
    // Seed includes the alt index so different cases never collide
    // even when their payload bytes are equal.
    CHECK(f.out.header.find("std::size_t __h = v.value.index();") != std::string::npos);
    CHECK(f.out.header.find("std::is_same_v<__T, Shape::circle_t>") != std::string::npos);
    CHECK(f.out.header.find("__h ^= std::hash<double>{}(__alt.radius)") != std::string::npos);
    CHECK(f.out.header.find("__h ^= std::hash<double>{}(__alt.width)") != std::string::npos);
    CHECK(f.out.header.find("__h ^= std::hash<double>{}(__alt.height)") != std::string::npos);
    // point has no payload — the constexpr-if arm is empty (no
    // per-field combine), and the seeded `__h` carries through.
    CHECK(f.out.header.find("std::is_same_v<__T, Shape::point_t>") != std::string::npos);
}

TEST_CASE("derive(Hash) on a bare enum emits no spec (std::hash<E> is built in)") {
    SemaEmitFixture f("enum Color { case red\n    case green\n}\n"
                      "derive(Hash) for Color\n");
    CHECK(f.out.header.find("struct std::hash<Color>") == std::string::npos);
}

TEST_CASE("derive(Hash) alone (no Eq) still emits std::hash spec") {
    SemaEmitFixture f("struct K { var n: Int32 }\n"
                      "derive(Hash) for K\n");
    CHECK(f.out.header.find("struct std::hash<K>") != std::string::npos);
    CHECK(f.out.header.find("operator==") == std::string::npos);
}

TEST_CASE("a struct without derive(Hash) gets no std::hash spec") {
    SemaEmitFixture f("struct Bare { var n: Int32 }\n");
    CHECK(f.out.header.find("std::hash") == std::string::npos);
}

TEST_CASE("derive(Debug) for a struct emits a std::formatter spec") {
    SemaEmitFixture f("struct Point {\n"
                      "    var x: Int32\n"
                      "    var y: Int32\n"
                      "}\n"
                      "derive(Debug) for Point\n");
    CHECK(f.out.header.find("struct std::formatter<Point>") != std::string::npos);
    CHECK(f.out.header.find("\"Point{{x: {}, y: {}}}\"") != std::string::npos);
}

TEST_CASE("derive(Debug) for a bare enum emits a switch-based formatter") {
    SemaEmitFixture f("enum Color { case red\n    case green\n    case blue\n}\n"
                      "derive(Debug) for Color\n");
    CHECK(f.out.header.find("struct std::formatter<Color>") != std::string::npos);
    CHECK(f.out.header.find("case Color::red: return std::format_to(__ctx.out(), \"Color.red\")")
          != std::string::npos);
}

TEST_CASE("derive(Debug) for a payloaded enum uses std::visit + constexpr-if") {
    SemaEmitFixture f("enum Shape {\n"
                      "    case circle(radius: Float64)\n"
                      "    case point\n"
                      "}\n"
                      "derive(Debug) for Shape\n");
    CHECK(f.out.header.find("struct std::formatter<Shape>") != std::string::npos);
    CHECK(f.out.header.find("std::visit") != std::string::npos);
    CHECK(f.out.header.find("std::is_same_v<__T, Shape::circle_t>") != std::string::npos);
    CHECK(f.out.header.find("\"Shape::circle{{radius: {}}}\"") != std::string::npos);
    CHECK(f.out.header.find("\"Shape::point\"") != std::string::npos);
}

TEST_CASE("a struct without derive(Debug) gets no formatter spec") {
    // The runtime preamble emits a `std::formatter<std::optional<T>>`
    // for the §4 Optional-in-Display story, so a bare `std::formatter`
    // grep no longer works as a proxy. Check that *no struct-targeted*
    // formatter is emitted instead.
    SemaEmitFixture f("struct Bare { var n: Int32 }\n");
    CHECK(f.out.header.find("std::formatter<Bare>") == std::string::npos);
}

// ---- §9 Optional ----------------------------------------------------------

TEST_CASE("nil lowers to std::nullopt") {
    auto out = emit("func mk() -> Int32? { return nil }\n");
    CHECK(out.header.find("std::optional<std::int32_t> mk(") != std::string::npos);
    CHECK(out.source.find("return std::nullopt;") != std::string::npos);
}

TEST_CASE("?? lowers to std::optional::value_or") {
    auto out = emit("func use(_ o: Int32?) -> Int32 { return o ?? 0 }\n");
    CHECK(out.source.find("(o).value_or(0)") != std::string::npos);
}

TEST_CASE("postfix ! lowers to __vstr::unwrap_opt") {
    // §10 force-unwrap routes through the named panic primitive
    // (`__vstr::unwrap_opt` panics via `__vstr::panic` on .none)
    // instead of relying on the std::bad_optional_access exception.
    auto out = emit("func use(_ o: Int32?) -> Int32 { return o! }\n");
    CHECK(out.source.find("__vstr::unwrap_opt(o)") != std::string::npos);
}

TEST_CASE("if let lowers to a C++23 if-with-initializer over std::optional") {
    SemaEmitFixture f("func use(_ o: Int32?) -> Int32 {\n"
                      "    return if let v = o { v } else { 0 }\n"
                      "}\n");
    CHECK(f.out.source.find("if (auto __vstr_opt = o; __vstr_opt.has_value())")
          != std::string::npos);
    CHECK(f.out.source.find("auto&& v = *__vstr_opt") != std::string::npos);
    CHECK(f.out.source.find("return v;") != std::string::npos);
    CHECK(f.out.source.find("return 0;") != std::string::npos);
}

// ---- §9 Result / throws / try / throw -------------------------------------

TEST_CASE("a throws(E) function emits std::expected<T, E> as its return type") {
    auto out = emit("enum E { case bad }\n"
                    "func f() throws(E) -> Int32 { return 7 }\n");
    CHECK(out.header.find("std::expected<std::int32_t, E> f(") != std::string::npos);
    CHECK(out.header.find("#include <expected>") != std::string::npos);
}

TEST_CASE("throw at top of a throws fn lowers to return std::unexpected") {
    SemaEmitFixture f("enum E { case bad }\n"
                      "func bad() throws(E) -> Int32 { throw E.bad }\n");
    CHECK(f.out.source.find("return std::unexpected{E::bad};") != std::string::npos);
}

TEST_CASE("return try propagates via the canonical 3-line escape") {
    auto out = emit("enum E { case bad }\n"
                    "func f() throws(E) -> Int32 { return 7 }\n"
                    "func g() throws(E) -> Int32 { return try f() }\n");
    // The hoist pass pre-emits the canonical 3-line escape with a
    // generated `__vstr_tN` binding name, then the statement itself
    // emits `return <name>;`.
    CHECK(out.source.find("__vstr_t0_r = f();") != std::string::npos);
    CHECK(out.source.find("return std::unexpected{__vstr_t0_r.error()};") != std::string::npos);
    CHECK(out.source.find("auto __vstr_t0 = *__vstr_t0_r;") != std::string::npos);
    CHECK(out.source.find("return __vstr_t0;") != std::string::npos);
}

TEST_CASE("try? lowers to a Result→Optional conversion IIFE") {
    auto out = emit("enum E { case bad }\n"
                    "func f() throws(E) -> Int32 { return 7 }\n"
                    "func g() -> Int32? { return try? f() }\n");
    CHECK(out.source.find("__vstr_r.has_value() ? std::optional{*__vstr_r} : std::nullopt")
          != std::string::npos);
}

TEST_CASE("try! lowers to __vstr::unwrap_exp") {
    // §10 try! routes through the named panic primitive (same shape
    // as the postfix `!` Optional unwrap above).
    auto out = emit("enum E { case bad }\n"
                    "func f() throws(E) -> Int32 { return 7 }\n"
                    "func g() -> Int32 { return try! f() }\n");
    CHECK(out.source.find("__vstr::unwrap_exp(f())") != std::string::npos);
}

// ---- §4 layout attributes (@repr / @align / @bits) -----------------------

TEST_CASE("@repr(packed) appends __attribute__((packed)) to the struct") {
    auto out = emit("@repr(packed)\nstruct W { var v: UInt8 }\n");
    CHECK(out.header.find("struct W {") != std::string::npos);
    CHECK(out.header.find("} __attribute__((packed));") != std::string::npos);
}

TEST_CASE("@repr(align(N)) emits alignas(N) on the struct") {
    auto out = emit("@repr(align(64))\nstruct C { var v: UInt64 }\n");
    CHECK(out.header.find("struct alignas(64) C") != std::string::npos);
}

TEST_CASE("@align(N) is shorthand for @repr(align(N))") {
    auto out = emit("@align(32)\nstruct C { var v: UInt32 }\n");
    CHECK(out.header.find("struct alignas(32) C") != std::string::npos);
}

TEST_CASE("@bits(N) on a field emits a C++ bit-field") {
    auto out = emit("struct F {\n"
                    "    @bits(4) var lo: UInt8\n"
                    "    @bits(4) var hi: UInt8\n"
                    "}\n");
    CHECK(out.header.find("std::uint8_t lo : 4;") != std::string::npos);
    CHECK(out.header.find("std::uint8_t hi : 4;") != std::string::npos);
}

TEST_CASE("a bit-field has no brace-init (would fail to compile)") {
    auto out = emit("struct F { @bits(3) var v: UInt8 }\n");
    CHECK(out.header.find("v : 3;") != std::string::npos);
    CHECK(out.header.find("v : 3{}") == std::string::npos);
}

TEST_CASE("@repr(union) emits a C++ union with no default member initializers") {
    auto out = emit("@repr(packed)\n"
                    "struct Bits {\n"
                    "    @bits(1) var rxReady: UInt32\n"
                    "    @bits(31) var rest:   UInt32\n"
                    "}\n"
                    "@repr(union)\n"
                    "struct Status {\n"
                    "    var raw:    UInt32\n"
                    "    var fields: Bits\n"
                    "}\n");
    // The struct keyword in source becomes `union` in C++.
    CHECK(out.header.find("union Status {") != std::string::npos);
    CHECK(out.header.find("struct Status {") == std::string::npos);
    // Union members lose the `{}` brace-init the struct path adds —
    // C++ forbids more than one default member initializer in a union.
    CHECK(out.header.find("std::uint32_t raw;") != std::string::npos);
    CHECK(out.header.find("Bits fields;") != std::string::npos);
    CHECK(out.header.find("std::uint32_t raw{};") == std::string::npos);
}

TEST_CASE("function-pointer let-binding lowers to R(*name)(T1) and call-through works") {
    // §A12 follow-up (§14.6.3) — `(Int32) -> Int32` lowers to a C++
    // function-pointer spelling with the variable name embedded in
    // the parens. The param-mode lowering mirrors Vestra's default
    // read-mode (`const T&`) so `&helper` is ABI-compatible with the
    // slot. Calls through the slot stay as ordinary call expressions.
    auto out = emit("func helper(_ x: Int32) -> Int32 { return x + 1 }\n"
                    "func wire() -> Int32 {\n"
                    "    let f: (Int32) -> Int32 = &helper\n"
                    "    return f(7)\n"
                    "}\n");
    CHECK(out.source.find("std::int32_t(*f)(const std::int32_t&) = &helper") != std::string::npos);
    CHECK(out.source.find("return f(7);") != std::string::npos);
}

TEST_CASE("vector-table static lowers to std::array<void(*)(T&), N> with brace-init") {
    // §A8 (§14.5.3) — `[N]@interrupt(T)` is a typed vector table.
    // Codegen emits the array type with a `void(*)(T&)` slot and a
    // brace-init list of bare function names; the names decay to
    // function pointers at the C++ layer.
    auto out = emit("struct TrapFrame { var x: UInt64 }\n"
                    "@interrupt\n"
                    "func a(_ f: inout TrapFrame) { f.x = 1 }\n"
                    "@interrupt\n"
                    "func b(_ f: inout TrapFrame) { f.x = 2 }\n"
                    "static vt: [2]@interrupt(TrapFrame) = [a, b]\n");
    CHECK(out.header.find("std::array<void(*)(TrapFrame&), 2> vt = {a, b};") != std::string::npos);
}

TEST_CASE("vector-table @section + @align attributes attach to the static") {
    auto out = emit("struct TrapFrame { var x: UInt64 }\n"
                    "@interrupt\n"
                    "func a(_ f: inout TrapFrame) { f.x = 1 }\n"
                    "@section(\"__TEXT,__vt\") @align(128)\n"
                    "static vt: [1]@interrupt(TrapFrame) = [a]\n");
    // The link-time attributes ride alongside the static; the slot
    // shape stays the same.
    CHECK(out.header.find("gnu::section(\"__TEXT,__vt\")") != std::string::npos);
    CHECK(out.header.find("std::array<void(*)(TrapFrame&), 1> vt") != std::string::npos);
}

TEST_CASE("function-pointer parameter type lowers to R(*name)(T1) on the parameter slot") {
    auto out = emit("func helper(_ x: Int32) -> Int32 { return x + 1 }\n"
                    "func apply(_ f: (Int32) -> Int32, _ v: Int32) -> Int32 { return f(v) }\n"
                    "func wire() -> Int32 { return apply(helper, 41) }\n");
    // The parameter signature lands as `std::int32_t(*f)(const std::int32_t&)`
    // — the name embeds inside the parens so the declarator is
    // well-formed, and the param-mode lowering matches helper's.
    CHECK(out.source.find("std::int32_t(*f)(const std::int32_t&)") != std::string::npos);
    // `helper` decays to its function pointer at the C++ layer; no
    // explicit `&` is needed (and the parser would read `&` in a
    // call-arg position as the inout marker instead).
    CHECK(out.source.find("apply(helper, 41)") != std::string::npos);
}

TEST_CASE("@repr(union) composes with @repr(packed) sub-struct bit-fields") {
    auto out = emit("@repr(packed)\n"
                    "struct Bits {\n"
                    "    @bits(4) var lo: UInt8\n"
                    "    @bits(4) var hi: UInt8\n"
                    "}\n"
                    "@repr(union)\n"
                    "struct Cell {\n"
                    "    var raw:    UInt8\n"
                    "    var nibbles: Bits\n"
                    "}\n");
    // The packed sub-struct still carries its packed attribute and
    // bit-field syntax; the union overlay sits on top.
    CHECK(out.header.find("struct Bits {") != std::string::npos);
    CHECK(out.header.find("std::uint8_t lo : 4;") != std::string::npos);
    CHECK(out.header.find("} __attribute__((packed));") != std::string::npos);
    CHECK(out.header.find("union Cell {") != std::string::npos);
}

// ---- §6 tuple destructuring + literals -----------------------------------

TEST_CASE("tuple literal lowers to std::tuple{...}") {
    auto out = emit("func mk() -> (Int32, Int32) { return (1, 2) }\n");
    CHECK(out.source.find("return std::tuple{1, 2};") != std::string::npos);
}

TEST_CASE("let-tuple destructuring lowers to a structured binding") {
    auto out = emit("func mk() -> (Int32, Int32) { return (1, 2) }\n"
                    "func sum() -> Int32 {\n"
                    "    let (a, b) = mk()\n"
                    "    return a + b\n"
                    "}\n");
    CHECK(out.source.find("auto [a, b] = mk();") != std::string::npos);
}

TEST_CASE("tuple type lowers to std::tuple<...>") {
    auto out = emit("func mk() -> (Int32, Int32) { return (1, 2) }\n");
    CHECK(out.header.find("std::tuple<std::int32_t, std::int32_t>") != std::string::npos);
}

TEST_CASE("nested tuple pattern hoists inner unpacks into sibling stmts") {
    auto out = emit("func mk() -> ((Int32, Int32), Int32) { return ((1, 2), 3) }\n"
                    "func sum() -> Int32 {\n"
                    "    let ((a, b), c) = mk()\n"
                    "    return a + b + c\n"
                    "}\n");
    // The outer level binds a placeholder for the inner tuple plus the
    // leaf `c`; a follow-on statement then unpacks the placeholder.
    CHECK(out.source.find("auto [__vstr_tp0, c] = mk();") != std::string::npos);
    CHECK(out.source.find("auto [a, b] = __vstr_tp0;") != std::string::npos);
}

TEST_CASE("three-deep tuple pattern emits one unpack per level") {
    auto out = emit("func mk() -> (((Int32, Int32), Int32), Int32) {\n"
                    "    return (((1, 2), 3), 4)\n"
                    "}\n"
                    "func sum() -> Int32 {\n"
                    "    let (((x, y), z), w) = mk()\n"
                    "    return x + y + z + w\n"
                    "}\n");
    CHECK(out.source.find("auto [__vstr_tp0, w] = mk();") != std::string::npos);
    CHECK(out.source.find("auto [__vstr_tp1, z] = __vstr_tp0;") != std::string::npos);
    CHECK(out.source.find("auto [x, y] = __vstr_tp1;") != std::string::npos);
}

TEST_CASE("nested tuple pattern in var destructures the same way") {
    auto out = emit("func mk() -> ((Int32, Int32), Int32) { return ((1, 2), 3) }\n"
                    "func bump() -> Int32 {\n"
                    "    var ((a, b), c) = mk()\n"
                    "    a = a + 1\n"
                    "    return a + b + c\n"
                    "}\n");
    CHECK(out.source.find("auto [__vstr_tp0, c] = mk();") != std::string::npos);
    CHECK(out.source.find("auto [a, b] = __vstr_tp0;") != std::string::npos);
}

TEST_CASE("nested tuple pattern with wildcard sub-element drops the slot") {
    auto out = emit("func mk() -> ((Int32, Int32), Int32) { return ((1, 2), 3) }\n"
                    "func pick() -> Int32 {\n"
                    "    let ((a, _), c) = mk()\n"
                    "    return a + c\n"
                    "}\n");
    CHECK(out.source.find("auto [__vstr_tp0, c] = mk();") != std::string::npos);
    // The wildcard slot is given a generated name so the sibling unpack
    // still binds something for `a`.
    CHECK(out.source.find("auto [a, __vstr_tp_unused_") != std::string::npos);
}

TEST_CASE("tuple-pattern param emits a synthetic arg + prologue binding") {
    auto out = emit("func add_pair((a, b): (Int32, Int32)) -> Int32 {\n"
                    "    return a + b\n"
                    "}\n");
    // The C++ signature loses the user's leaf names — the param is a
    // synthetic `__vstr_arg0` of the tuple type.
    CHECK(out.header.find("add_pair(const std::tuple<std::int32_t, std::int32_t>& __vstr_arg0)")
          != std::string::npos);
    // The body opens with the structured-binding unpack so the leaves
    // are in scope for the rest of the function.
    CHECK(out.source.find("auto [a, b] = __vstr_arg0;") != std::string::npos);
}

TEST_CASE("nested tuple-pattern param threads through the prologue") {
    auto out = emit("func sum3(((p, q), r): ((Int32, Int32), Int32)) -> Int32 {\n"
                    "    return p + q + r\n"
                    "}\n");
    CHECK(out.source.find("auto [__vstr_tp0, r] = __vstr_arg0;") != std::string::npos);
    CHECK(out.source.find("auto [p, q] = __vstr_tp0;") != std::string::npos);
}

TEST_CASE("match-arm tuple sub-pattern destructures the enum payload field") {
    SemaEmitFixture f("enum Action {\n"
                      "    case quit\n"
                      "    case point(p: (Int32, Int32))\n"
                      "}\n"
                      "func score(_ a: Action) -> Int32 {\n"
                      "    return match a {\n"
                      "        case .quit: 0\n"
                      "        case .point((let x, let y)): x + y\n"
                      "    }\n"
                      "}\n");
    // The point-case arm binds the payload's tuple field by reference
    // via a structured binding off the variant alternative's `.p`.
    CHECK(f.out.source.find("auto&& [x, y] = __vstr_alt.p;") != std::string::npos);
}

// ---- §10 Box[T] -----------------------------------------------------------

TEST_CASE("Box[T] type lowers to std::unique_ptr<T>") {
    auto out = emit("func id(_ b: Box[Int32]) -> Box[Int32] { return b }\n");
    CHECK(out.header.find("std::unique_ptr<std::int32_t>") != std::string::npos);
}

TEST_CASE("Box.new(v) lowers to std::make_unique<T>(std::move(v))") {
    SemaEmitFixture f("func mk(_ x: Int32) using Alloc -> Box[Int32] {\n"
                      "    return Box.new(x)\n"
                      "}\n");
    // The box takes ownership, so the argument is moved in — required for a
    // move-only T, harmless for a trivially-copyable one like Int32.
    CHECK(f.out.source.find("std::make_unique<std::int32_t>(std::move(x))") != std::string::npos);
}

TEST_CASE("a recursive Box-payload enum builds and walks (move-only AST node)") {
    // The materialized-AST shape: an enum whose payload Boxes itself is
    // move-only, so building it relies on Box.new moving its argument and the
    // local node being moved on return. Exercises the codegen end to end.
    SemaEmitFixture f("enum Ast { case num(Int)\n"
                      "    case bin(Box[Ast], Box[Ast]) }\n"
                      "func leaf(_ n: Int) -> Ast { return Ast.num(n) }\n"
                      "func join(_ a: Ast, _ b: Ast) using Alloc -> Ast {\n"
                      "    return Ast.bin(Box.new(a), Box.new(b))\n"
                      "}\n"
                      "func size(_ e: Ast) -> Int {\n"
                      "    return match e {\n"
                      "        case .num(let n): 1\n"
                      "        case .bin(let l, let r): size(l.value) + size(r.value)\n"
                      "    }\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    // The Box-payload children move in (required — Ast is move-only).
    CHECK(f.out.source.find("std::make_unique<Ast>(std::move(a))") != std::string::npos);
    // Children are read through a borrow (no move): (*l) / (*r).
    CHECK(f.out.source.find("(*l)") != std::string::npos);
}

TEST_CASE("§10 move-on-consume moves move-only lvalues, leaves copyable ones") {
    // A let/var initializer or tuple element that is a move-only-typed lvalue is
    // std::move'd (a copy would be a hard error); a copyable owned type (Vec) is
    // left as a copy, and a non-lvalue (a call result) is never wrapped.
    SemaEmitFixture f("func mk() using Alloc -> (Box[Int], Int) {\n"
                      "    var v: Vec[Int] = Vec.new()\n"
                      "    let a: Box[Int] = Box.new(5)\n"
                      "    var b: Box[Int] = a\n"
                      "    var w: Vec[Int] = v\n"
                      "    return (b, w.len())\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    // The move-only Box binding moves its lvalue initializer.
    CHECK(f.out.source.find("= std::move(a)") != std::string::npos);
    // The copyable Vec binding is left as a copy — NOT moved.
    CHECK(f.out.source.find("std::move(v)") == std::string::npos);
    // In the tuple, the Box element moves; the Int (a call result) does not.
    CHECK(f.out.source.find("std::tuple{std::move(b),") != std::string::npos);
}

TEST_CASE("§10 move-on-consume also covers struct / enum construction args") {
    // A move-only lvalue passed into an enum-case payload or a struct field is a
    // by-value aggregate position, so it must move too (a copy would be a hard
    // error). Construction from a prvalue (Box.new(...)) already moves.
    SemaEmitFixture f("enum Ast { case num(Int)\n"
                      "    case bin(Box[Ast], Box[Ast]) }\n"
                      "struct Pair { let lo: Box[Ast]\n"
                      "    let hi: Box[Ast] }\n"
                      "func f() using Alloc -> Int {\n"
                      "    let a: Box[Ast] = Box.new(Ast.num(1))\n"
                      "    let b: Box[Ast] = Box.new(Ast.num(2))\n"
                      "    let n = Ast.bin(a, b)\n"
                      "    return 0\n"
                      "}\n"
                      "func g() using Alloc -> Int {\n"
                      "    let x: Box[Ast] = Box.new(Ast.num(3))\n"
                      "    let y: Box[Ast] = Box.new(Ast.num(4))\n"
                      "    let p = Pair(lo: x, hi: y)\n"
                      "    return 0\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    // Enum payload: the move-only Box lvalues move into the variant aggregate.
    CHECK(f.out.source.find("Ast::bin_t{std::move(a), std::move(b)}") != std::string::npos);
    // Struct field: same, in the designated initializer.
    CHECK(f.out.source.find(".lo = std::move(x)") != std::string::npos);
    CHECK(f.out.source.find(".hi = std::move(y)") != std::string::npos);
}

TEST_CASE("§9 try over a move-only result moves; a Unit cond-hoist returns success") {
    SemaEmitFixture f("enum E { case bad }\n"
                      "enum Ast { case lit(Int)\n"
                      "    case bin(Box[Ast], Box[Ast]) }\n"
                      "func leaf(_ n: Int) throws(E) -> Ast { return Ast.lit(n) }\n"
                      "func build(_ a: Int) using Alloc throws(E) -> Ast {\n"
                      "    var acc: Ast = try leaf(a)\n"
                      "    var more: Bool = true\n"
                      "    while more {\n"
                      "        if a > 0 {\n"
                      "            let y = try leaf(a)\n"
                      "            acc = Ast.bin(Box.new(acc), Box.new(y))\n"
                      "        } else {\n"
                      "            more = false\n"
                      "        }\n"
                      "    }\n"
                      "    return acc\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    // The try-unwrap moves the move-only Ast out of the std::expected.
    CHECK(f.out.source.find("= std::move(*") != std::string::npos);
    // The Unit cond-hoist (the if-with-try inside the loop) lowers to an
    // expected<void> lambda that returns a success value on the fall-through.
    CHECK(f.out.source.find("return {};") != std::string::npos);
}

TEST_CASE("§8 a payloaded-enum match emits its result type so mixed-typed arms unify") {
    SemaEmitFixture f("enum E { case a\n"
                      "    case b(Int) }\n"
                      "func f(_ e: E) -> Int {\n"
                      "    return match e {\n"
                      "        case .a: 0\n"
                      "        case .b(let n): n + 1\n"
                      "    }\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    // The visitor lambda carries an explicit result type, so the `0` (int) arm
    // and the `n + 1` (intptr_t) arm both convert to it — std::visit requires a
    // single return type, which a deduced `-> auto` would not give here.
    CHECK(f.out.source.find("auto&& __vstr_alt) -> std::intptr_t") != std::string::npos);
}

TEST_CASE("box.value lowers to (*box)") {
    SemaEmitFixture f("func deref(_ b: Box[Int32]) -> Int32 { return b.value }\n");
    CHECK(f.out.source.find("(*b)") != std::string::npos);
}

// ---- §3 opaque type -------------------------------------------------------

TEST_CASE("opaque type lowers to enum class with the underlying as base") {
    auto out = emit("opaque type UserId = Int64\n");
    CHECK(out.header.find("enum class UserId : std::int64_t {}") != std::string::npos);
}

TEST_CASE("opaque constructor lowers to static_cast<Q>(t)") {
    SemaEmitFixture f("opaque type UserId = Int64\n"
                      "func mk(_ x: Int64) -> UserId { return UserId(x) }\n");
    CHECK(f.out.source.find("return static_cast<UserId>(x);") != std::string::npos);
}

TEST_CASE("opaque .value lowers to static_cast<UnderlyingT>(q)") {
    SemaEmitFixture f("opaque type UserId = Int64\n"
                      "func raw(_ id: UserId) -> Int64 { return id.value }\n");
    CHECK(f.out.source.find("return static_cast<std::int64_t>(id);") != std::string::npos);
}

// ---- §4 derive(Display) ---------------------------------------------------

TEST_CASE("derive(Display) on a struct emits a std::formatter spec") {
    SemaEmitFixture f("struct Point { var x: Int32 }\n"
                      "derive(Display) for Point\n");
    CHECK(f.out.header.find("struct std::formatter<Point>") != std::string::npos);
    CHECK(f.out.header.find("\"Point{{x: {}}}\"") != std::string::npos);
}

TEST_CASE("derive(Display) and derive(Debug) on the same type emit one formatter") {
    SemaEmitFixture f("struct Point { var x: Int32 }\n"
                      "derive(Display, Debug) for Point\n");
    // ODR: only one specialization, not two.
    auto first = f.out.header.find("struct std::formatter<Point>");
    REQUIRE(first != std::string::npos);
    auto second = f.out.header.find("struct std::formatter<Point>", first + 1);
    CHECK(second == std::string::npos);
}

// ---- §5 for-in over Iterator ---------------------------------------------

TEST_CASE("for-in over a Range lowers to a C++ counted for-loop") {
    auto out = emit("func sum() -> Int32 {\n"
                    "    var total: Int32 = 0\n"
                    "    for i in Int32(0)..Int32(9) { total = total + i }\n"
                    "    return total\n"
                    "}\n");
    CHECK(out.source.find("for (auto i = static_cast<std::int32_t>(0), __vstr_end = "
                          "static_cast<std::int32_t>(9); i <= __vstr_end; ++i)")
          != std::string::npos);
}

TEST_CASE("for-in over a Range with `..<` uses strict-less-than") {
    auto out = emit("func sum() -> Int32 {\n"
                    "    var total: Int32 = 0\n"
                    "    for i in Int32(0)..<Int32(10) { total = total + i }\n"
                    "    return total\n"
                    "}\n");
    CHECK(out.source.find("i < __vstr_end") != std::string::npos);
}

TEST_CASE("for-in over an iterator value lowers to a while/next/break loop") {
    SemaEmitFixture f("struct Counter {\n"
                      "    var n: Int32\n"
                      "    inout func next() -> Int32? { return nil }\n"
                      "}\n"
                      "func use() -> Int32 {\n"
                      "    var c = Counter(n: 0)\n"
                      "    var t: Int32 = 0\n"
                      "    for v in c { t = t + v }\n"
                      "    return t\n"
                      "}\n");
    CHECK(f.out.source.find("auto __vstr_iter = c;") != std::string::npos);
    CHECK(f.out.source.find("auto __vstr_o = __vstr_iter.next();") != std::string::npos);
    CHECK(f.out.source.find("if (!__vstr_o.has_value()) { break; }") != std::string::npos);
    CHECK(f.out.source.find("auto v = std::move(*__vstr_o);") != std::string::npos);
}

// ---- §12.3 derive(Clone) --------------------------------------------------

TEST_CASE("derive(Clone) on a struct emits an explicit clone() method") {
    SemaEmitFixture f("struct Point { var x: Int32 }\n"
                      "derive(Clone) for Point\n");
    CHECK(f.out.header.find("[[nodiscard]] Point clone() const { return *this; }")
          != std::string::npos);
}

TEST_CASE("derive(Clone) on a payloaded enum emits a clone() on the wrapper") {
    SemaEmitFixture f("enum Shape { case circle(r: Float64); case point }\n"
                      "derive(Clone) for Shape\n");
    CHECK(f.out.header.find("[[nodiscard]] Shape clone() const { return *this; }")
          != std::string::npos);
}

TEST_CASE("a method returning a struct stays a real call, not a fresh struct literal") {
    // Regression: the CallExpr emitter used to lower `p.clone()` to
    // `Point{}` because its check was result-type-driven. Now it's
    // gated on the callee being an IdentExpr resolving to a Struct
    // symbol — so `.clone()` lowers correctly as a method call.
    SemaEmitFixture f("struct Point { var x: Int32 }\n"
                      "derive(Clone) for Point\n"
                      "func dup(_ p: Point) -> Point { return p.clone() }\n");
    CHECK(f.out.source.find("return p.clone();") != std::string::npos);
    CHECK(f.out.source.find("return Point{};") == std::string::npos);
}

// ---- §9 do/catch where guard ---------------------------------------------

TEST_CASE("do/catch where-guard lowers to a cond-hoist with error propagation") {
    SemaEmitFixture f("enum E { case bad }\n"
                      "func f() throws(E) -> Int32 { return 1 }\n"
                      "func isBad(_ e: E) -> Bool { return true }\n"
                      "func go() throws(E) -> Int32 {\n"
                      "    return do { try f() } catch (e: E) where isBad(e) { -1 }\n"
                      "}\n");
    // The do-catch gets lifted to a cond-hoist lambda returning
    // std::expected<T, E>, named __vstr_c…
    CHECK(f.out.source.find("auto __vstr_c0 = [&]() -> std::expected<") != std::string::npos);
    // The handler runs only if the guard says so.
    CHECK(f.out.source.find("if (isBad(e))") != std::string::npos);
    // Guard fall-through propagates the bound error to the enclosing
    // throws context via std::unexpected — no more panic.
    CHECK(f.out.source.find("return std::unexpected{e};") != std::string::npos);
    CHECK(f.out.source.find("__vstr::panic(\"do/catch where-guard fell through")
          == std::string::npos);
    // The outer cond-hoist lambda is unwrapped via the canonical
    // 3-line escape at the use site.
    CHECK(f.out.source.find("if (!__vstr_c0.has_value()) { return std::unexpected{")
          != std::string::npos);
}

// ---- §9 iterator combinators (zip / take) --------------------------------

TEST_CASE("zip(a, b) lowers via CTAD on __vstr::Zip and binds tuples in the for-loop") {
    SemaEmitFixture f("struct It {\n"
                      "    var n: Int32\n"
                      "    inout func next() -> Int32? {\n"
                      "        if self.n <= 0 { return nil }\n"
                      "        let v = self.n\n"
                      "        self.n = self.n - 1\n"
                      "        return v\n"
                      "    }\n"
                      "}\n"
                      "func use() -> Int32 {\n"
                      "    var t: Int32 = 0\n"
                      "    var a = It(n: 3)\n"
                      "    var b = It(n: 5)\n"
                      "    for (x, y) in zip(a, b) { t = t + x + y }\n"
                      "    return t\n"
                      "}\n");
    // The header-local Zip template lands once in the preamble.
    CHECK(f.out.header.find("struct Zip {") != std::string::npos);
    CHECK(f.out.header.find("Zip(A, B) -> Zip<A, B>") != std::string::npos);
    // The call lowers to a CTAD instantiation.
    CHECK(f.out.source.find("__vstr::Zip{a, b}") != std::string::npos);
    // The TuplePat in the for-loop lowers to a structured binding
    // over the yielded std::tuple.
    CHECK(f.out.source.find("auto [x, y] = std::move(*__vstr_o);") != std::string::npos);
}

// ---- §A4 Atomic[T] (§14.9) -----------------------------------------------

// ---- §A10 @panic_handler (§15.5) -----------------------------------------

TEST_CASE("@panic_handler emits a static-init block that registers the handler") {
    SemaEmitFixture f("@panic_handler\n"
                      "func myPanic(_ msg: Str, _ file: StrConst, _ line: Int) -> Never {\n"
                      "    abort()\n"
                      "}\n");
    // The runtime preamble declares the slot.
    CHECK(f.out.header.find("inline PanicHandlerFn panic_handler = nullptr;") != std::string::npos);
    // The panic shim delegates through the slot when non-null.
    CHECK(f.out.header.find("if (panic_handler != nullptr)") != std::string::npos);
    // The static-init block ends up in the source file inside the
    // user's namespace.
    CHECK(f.out.source.find("__vstr::panic_handler = &myPanic;") != std::string::npos);
    // The handler's signature lowers with `__vstr::Never` return.
    CHECK(f.out.source.find("__vstr::Never myPanic(") != std::string::npos);
}

// ---- §A8 @interrupt handlers (§14.5.2) -----------------------------------

TEST_CASE("@interrupt emits [[gnu::used]] on the declaration") {
    SemaEmitFixture f("struct TrapFrame { var x0: UInt64 }\n"
                      "@interrupt(0) @symbol(\"isr_sym\")\n"
                      "func isr(_ frame: inout TrapFrame) {\n"
                      "    frame.x0 = frame.x0 + 1\n"
                      "}\n");
    // [[gnu::used]] keeps the symbol alive across dead-code
    // elimination — required for an ISR whose only references are
    // in a hand-written vector table or linker script.
    CHECK(f.out.header.find("[[gnu::used]]") != std::string::npos);
    // Pairing with @symbol still renames the asm label.
    CHECK(f.out.header.find("isr(TrapFrame& frame) asm(\"isr_sym\")") != std::string::npos);
}

// ---- §A12 &decl (§14.6.3) ------------------------------------------------

TEST_CASE("&static lowers to a plain `&ident` in C++") {
    SemaEmitFixture f("static n: Int32 = 42\n"
                      "func get_addr() -> Ptr[Int32] { return &n }\n");
    // The function returns `const std::int32_t*` (the Ptr[Int32]
    // lowering) and the body is `return &n;`.
    CHECK(f.out.header.find("const std::int32_t* get_addr();") != std::string::npos);
    CHECK(f.out.source.find("return &n;") != std::string::npos);
}

// ---- §A11 PerCpu (§14.8) -------------------------------------------------

TEST_CASE("PerCpu[T] lowers to __vstr::PerCpu<T> with .mine() accessor") {
    SemaEmitFixture f("@noinit static c: PerCpu[Atomic[UInt32]]\n"
                      "func bump() -> UInt32 {\n"
                      "    return c.mine().fetchAdd(1, .seqCst)\n"
                      "}\n");
    // The runtime preamble defines the 64-byte-aligned template.
    CHECK(f.out.header.find("struct alignas(64) PerCpu {") != std::string::npos);
    CHECK(f.out.header.find("inline __vstr::PerCpu<std::atomic<std::uint32_t>> c;")
          != std::string::npos);
    // The call chain `c.mine().fetchAdd` lowers naturally — the
    // .mine() is a plain method call and fetch_add picks up the
    // Atomic rename.
    CHECK(f.out.source.find("c.mine().fetch_add(1, std::memory_order_seq_cst)")
          != std::string::npos);
}

TEST_CASE("--no-libc emits the freestanding profile marker in both files") {
    vestra::diag::SourceManager sm;
    vestra::diag::DiagnosticReporter rep(sm);
    auto fid = sm.add_in_memory("<test>", "func id(_ x: Int32) -> Int32 { return x }\n");
    vestra::lex::Lexer lex(sm, fid, rep);
    auto tokens = lex.tokenize();
    vestra::parse::Parser p(tokens, rep);
    auto unit = p.parse_unit();
    REQUIRE_FALSE(rep.has_errors());
    vestra::codegen::CppEmitter em(rep);
    em.set_no_libc(true);
    auto out = em.emit(unit, "test");
    // The marker rides at the top of both header and source so link
    // tooling and `vestra audit --no-libc` can see the contract on
    // either artifact alone.
    CHECK(out.header.find("// vestra: no_libc = true") != std::string::npos);
    CHECK(out.source.find("// vestra: no_libc = true") != std::string::npos);
}

TEST_CASE("Sysreg.<name> lowers to __vstr::sysreg::<name>") {
    SemaEmitFixture f("@kernel_init\n"
                      "@no_auto_barrier\n"
                      "func init_mmu(_ ttbr0: UInt64) using Asm {\n"
                      "    Sysreg.ttbr0_el1.write(ttbr0)\n"
                      "}\n"
                      "func cpu_id() using Asm -> UInt64 {\n"
                      "    return Sysreg.midr_el1.read()\n"
                      "}\n");
    // Runtime preamble defines the typed handle + per-name
    // singletons in `__vstr::sysreg`.
    CHECK(f.out.header.find("namespace sysreg {") != std::string::npos);
    CHECK(f.out.header.find("inline Handle<std::uint64_t> ttbr0_el1;") != std::string::npos);
    CHECK(f.out.header.find("inline Handle<std::uint64_t> midr_el1;") != std::string::npos);
    // User-facing Sysreg.<name> lowers to the namespaced singleton.
    // The init_mmu function carries @no_auto_barrier so the write
    // stays raw; without that attribute it'd route through
    // write_ttbr0_el1 — the dispatch is covered by a sibling test.
    CHECK(f.out.source.find("__vstr::sysreg::ttbr0_el1.write(ttbr0)") != std::string::npos);
    CHECK(f.out.source.find("return __vstr::sysreg::midr_el1.read();") != std::string::npos);
}

TEST_CASE("extended aarch64 EL1 MMU sysregs gate barriers on write") {
    // §14.12.3 — ttbr1_el1 / tcr_el1 / mair_el1 join the gated set
    // because they all change the MMU's view of mappings or memory
    // attributes; the runtime must drain the pipeline so subsequent
    // fetches see the new state.
    SemaEmitFixture f("func wire(_ v: UInt64) using Asm {\n"
                      "    Sysreg.tcr_el1.write(v)\n"
                      "    Sysreg.mair_el1.write(v)\n"
                      "    Sysreg.ttbr1_el1.write(v)\n"
                      "}\n");
    CHECK(f.out.header.find("inline void write_tcr_el1(") != std::string::npos);
    CHECK(f.out.header.find("inline void write_mair_el1(") != std::string::npos);
    CHECK(f.out.header.find("inline void write_ttbr1_el1(") != std::string::npos);
    CHECK(f.out.source.find("__vstr::sysreg::write_tcr_el1(v)") != std::string::npos);
    CHECK(f.out.source.find("__vstr::sysreg::write_mair_el1(v)") != std::string::npos);
    CHECK(f.out.source.find("__vstr::sysreg::write_ttbr1_el1(v)") != std::string::npos);
}

TEST_CASE("x86_64 MSRs and RISC-V CSRs emit Handle instances, and satp is gated") {
    SemaEmitFixture f("func wire(_ v: UInt64) using Asm {\n"
                      "    Sysreg.ia32_efer.write(v)\n"
                      "    Sysreg.satp.write(v)\n"
                      "}\n");
    // Each canonical name has a static Handle backing it.
    CHECK(f.out.header.find("inline Handle<std::uint64_t> ia32_efer;") != std::string::npos);
    CHECK(f.out.header.find("inline Handle<std::uint64_t> satp;") != std::string::npos);
    // ia32_efer isn't in the gated set, so its .write stays raw; satp's
    // goes through the wrapper that adds the barrier (§14.12.3).
    CHECK(f.out.source.find("__vstr::sysreg::ia32_efer.write(v)") != std::string::npos);
    CHECK(f.out.source.find("__vstr::sysreg::write_satp(v)") != std::string::npos);
    CHECK(f.out.source.find("write_ia32_efer") == std::string::npos);
}

TEST_CASE("gated Sysreg write routes through the barrier-bearing wrapper") {
    // §14.12.3 — sctlr_el1 / vbar_el1 / ttbr0_el1 require an ISB on
    // the trailing edge. Without @no_auto_barrier, the write
    // dispatches to __vstr::sysreg::write_<name>, which pairs the
    // cell update with post_write_barrier().
    SemaEmitFixture f("func wire(_ v: UInt64) using Asm {\n"
                      "    Sysreg.sctlr_el1.write(v)\n"
                      "    Sysreg.vbar_el1.write(v)\n"
                      "}\n");
    CHECK(f.out.header.find("inline void post_write_barrier()") != std::string::npos);
    CHECK(f.out.header.find("inline void write_sctlr_el1(") != std::string::npos);
    CHECK(f.out.header.find("inline void write_vbar_el1(") != std::string::npos);
    CHECK(f.out.source.find("__vstr::sysreg::write_sctlr_el1(v)") != std::string::npos);
    CHECK(f.out.source.find("__vstr::sysreg::write_vbar_el1(v)") != std::string::npos);
    // The raw `.write` form should NOT appear for gated registers
    // in the ordinary-function path.
    CHECK(f.out.source.find("__vstr::sysreg::sctlr_el1.write(v)") == std::string::npos);
}

TEST_CASE("@no_auto_barrier on the enclosing function suppresses the wrapper") {
    // §14.11.5 / §14.12.3 — `@no_auto_barrier` opts the function
    // out of the auto-barrier policy. The gated writes go through
    // the raw .write form instead of write_<name>.
    SemaEmitFixture f("@kernel_init\n"
                      "@no_auto_barrier\n"
                      "func mmu_bringup(_ ttbr0: UInt64, _ sctlr: UInt64) using Asm {\n"
                      "    Sysreg.ttbr0_el1.write(ttbr0)\n"
                      "    Sysreg.sctlr_el1.write(sctlr)\n"
                      "}\n");
    CHECK(f.out.source.find("__vstr::sysreg::ttbr0_el1.write(ttbr0)") != std::string::npos);
    CHECK(f.out.source.find("__vstr::sysreg::sctlr_el1.write(sctlr)") != std::string::npos);
    CHECK(f.out.source.find("write_ttbr0_el1") == std::string::npos);
}

TEST_CASE("non-gated Sysreg write stays raw even outside @no_auto_barrier") {
    // DAIF is intentionally outside the gated set — the mask is a
    // synchronously-checked bit, not a control register that
    // changes fetch / decode state.
    SemaEmitFixture f("func mask() using Asm {\n"
                      "    Sysreg.daif.write(15)\n"
                      "}\n");
    CHECK(f.out.source.find("__vstr::sysreg::daif.write(15)") != std::string::npos);
    CHECK(f.out.source.find("write_daif") == std::string::npos);
}

TEST_CASE("@stack_protector(.none) emits [[gnu::no_stack_protector]]") {
    auto out = emit("@stack_protector(.none)\n"
                    "func crit() -> Int32 { return 42 }\n"
                    "@stack_protector(.strong)\n"
                    "func careful() -> Int32 { return 100 }\n");
    // .none suppresses canary instrumentation on this function.
    CHECK(out.source.find("[[gnu::no_stack_protector]] std::int32_t crit()") != std::string::npos);
    // .strong / .all map to compiler default (no per-function attr).
    CHECK(out.source.find("std::int32_t careful()") != std::string::npos);
    CHECK(out.source.find("no_stack_protector]] std::int32_t careful") == std::string::npos);
}

TEST_CASE("cfg.option(\"cache_line_bytes\") lowers to the folded integer literal") {
    // §14.8 / §12.6 — the option name pins a single integer value
    // (64 in v0.5); sema stashes the fold via Resolution::set_folded_
    // _value, and the existing codegen consults that side table so
    // the call site emits the literal directly instead of a runtime
    // function call. This is the v0.5 path that lets `Padded[T]`
    // and adjacent code drop the magic-number 64 in favor of a
    // named comptime constant. SemaEmitFixture runs the resolver so
    // the folded side table is populated; emit() alone doesn't.
    SemaEmitFixture f("const lineBytes: Int = cfg.option(\"cache_line_bytes\")\n"
                      "func get_it() -> Int { return cfg.option(\"cache_line_bytes\") }\n");
    CHECK(f.out.header.find("inline constexpr std::intptr_t lineBytes = 64;") != std::string::npos);
    CHECK(f.out.source.find("return 64;") != std::string::npos);
    // The runtime callee is never spelled — the fold replaces it
    // with a literal at the call site.
    CHECK(f.out.source.find("cfg.option") == std::string::npos);
}

TEST_CASE("Padded[T] lowers to __vstr::Padded<T> with cache-line alignment") {
    auto out = emit("@noinit static slot: Padded[UInt64]\n"
                    "func read_it() -> UInt64 { return slot.value }\n");
    // §14.8 / §12.6 — the preamble defines a single comptime-known
    // cache_line_bytes constant; the Padded template and its tail-
    // pad expression both reference it, so one source of truth
    // drives the alignas + sizeof rounding. v0.5 hardcodes 64; the
    // build-time override hook lives in the cfg dispatch table.
    CHECK(out.header.find("inline constexpr std::size_t cache_line_bytes = 64;")
          != std::string::npos);
    CHECK(out.header.find("struct alignas(cache_line_bytes) Padded {") != std::string::npos);
    CHECK(out.header.find("std::uint8_t _pad[(cache_line_bytes - sizeof(T) % cache_line_bytes) "
                          "% cache_line_bytes];")
          != std::string::npos);
    // The static decl uses the template at the Vestra-side type.
    CHECK(out.header.find("inline __vstr::Padded<std::uint64_t> slot") != std::string::npos);
    // `.value` reads the inner value through the wrapper.
    CHECK(out.source.find("return slot.value;") != std::string::npos);
}

TEST_CASE("@boot emits [[gnu::naked]]; @kernel_init emits a plain function") {
    auto out = emit("@boot\nfunc _start() {}\n"
                    "@kernel_init\nfunc kinit() {}\n");
    // The naked attribute lands on both the declaration and the
    // definition so the C++ compiler skips the prologue/epilogue.
    CHECK(out.header.find("[[gnu::naked]] void _start();") != std::string::npos);
    CHECK(out.source.find("[[gnu::naked]] void _start()") != std::string::npos);
    // @kernel_init has no codegen artifact — it's a runtime regime,
    // not a layout / link-attribute concern.
    CHECK(out.header.find("void kinit();") != std::string::npos);
    CHECK(out.header.find("[[gnu::naked]] void kinit") == std::string::npos);
}

TEST_CASE("Ptr[T].value lowers to (*p) for read; MutPtr[T].value admits write-through") {
    SemaEmitFixture f("func get_val(_ addr: UInt64) -> UInt32 {\n"
                      "    with RawMemory {\n"
                      "        let p: Ptr[UInt32] = Ptr.unchecked(fromAddress: addr)\n"
                      "        return p.value\n"
                      "    }\n"
                      "}\n"
                      "func set_val(_ addr: UInt64, _ v: UInt32) {\n"
                      "    with RawMemory {\n"
                      "        let p: MutPtr[UInt32] = MutPtr.unchecked(fromAddress: addr)\n"
                      "        p.value = v\n"
                      "    }\n"
                      "}\n");
    CHECK(f.out.source.find("return (*p);") != std::string::npos);
    CHECK(f.out.source.find("(*p) = v;") != std::string::npos);
}

TEST_CASE("PerCpu.new lowers to make_unique<__vstr::PerCpu<T>>") {
    SemaEmitFixture f("func make(_ v: UInt32) -> UInt32 {\n"
                      "    with Alloc {\n"
                      "        let pc = PerCpu.new(v)\n"
                      "        return pc.value.mine()\n"
                      "    }\n"
                      "}\n");
    CHECK(f.out.source.find("std::make_unique<__vstr::PerCpu<std::uint32_t>>(__vstr::PerCpu"
                            "<std::uint32_t>{v})")
          != std::string::npos);
}

TEST_CASE("PerCpu.slot(hartId) lowers to the runtime slot accessor") {
    SemaEmitFixture f("@noinit static c: PerCpu[UInt32]\n"
                      "func at(_ h: UInt16) -> UInt32 {\n"
                      "    with RawMemory {\n"
                      "        let p: Ptr[UInt32] = c.slot(h)\n"
                      "    }\n"
                      "    return 0\n"
                      "}\n");
    // The runtime preamble grows the slot accessor next to mine().
    CHECK(f.out.header.find("T* slot(std::uint16_t hartId)") != std::string::npos);
    CHECK(f.out.source.find("c.slot(h)") != std::string::npos);
}

// ---- §A7 InterruptsOff + Scheduler.swapContext (§14.13, §14.14) ----------

TEST_CASE("InterruptsOff lowers to a brace block; swapContext wraps args in `&`") {
    SemaEmitFixture f("@noinit static a: Context\n"
                      "@noinit static b: Context\n"
                      "static counter: Atomic[UInt32] = 0\n"
                      "func bump() {\n"
                      "    with InterruptsOff {\n"
                      "        counter.store(1, .seqCst)\n"
                      "    }\n"
                      "    Scheduler.swapContext(a, b)\n"
                      "}\n");
    // Context lowers to the opaque __vstr struct.
    CHECK(f.out.header.find("inline __vstr::Context a;") != std::string::npos);
    // swapContext takes addresses of both args.
    CHECK(f.out.source.find("__vstr::scheduler_swap_context(&a, &b)") != std::string::npos);
    // The runtime preamble declares the opaque Context + shim.
    CHECK(f.out.header.find("struct alignas(16) Context {") != std::string::npos);
    CHECK(f.out.header.find("inline void scheduler_swap_context(") != std::string::npos);
}

// ---- §A6 MMIO views (§14.11) ---------------------------------------------

TEST_CASE("MmioView.at + read/write lower through __vstr::MmioView with a volatile cast") {
    SemaEmitFixture f("func touch(_ addr: UInt64) -> UInt32 {\n"
                      "    var observed: UInt32 = 0\n"
                      "    with RawMemory {\n"
                      "        with Mmio {\n"
                      "            let p: MutPtr[UInt32] = MutPtr.unchecked(fromAddress: addr)\n"
                      "            let v = MmioView.at(p)\n"
                      "            v.write(42)\n"
                      "            observed = v.read()\n"
                      "        }\n"
                      "    }\n"
                      "    return observed\n"
                      "}\n");
    CHECK(f.out.header.find("struct MmioView {") != std::string::npos);
    // The constructor wraps the MutPtr with a volatile-cast.
    CHECK(f.out.source.find("__vstr::MmioView<std::uint32_t>{reinterpret_cast<std::uint32_t "
                            "volatile*>(p)}")
          != std::string::npos);
    CHECK(f.out.source.find("v.write(42)") != std::string::npos);
    CHECK(f.out.source.find("v.read()") != std::string::npos);
}

TEST_CASE("MmioRegion.at + .index / .count lower through __vstr::MmioRegion") {
    SemaEmitFixture f("func sum(_ addr: UInt64) -> UInt32 {\n"
                      "    var total: UInt32 = 0\n"
                      "    with RawMemory {\n"
                      "        with Mmio {\n"
                      "            let p: MutPtr[UInt32] = MutPtr.unchecked(fromAddress: addr)\n"
                      "            let r = MmioRegion.at(p, 4)\n"
                      "            r.index(0).write(7)\n"
                      "            total = r.index(0).read()\n"
                      "        }\n"
                      "    }\n"
                      "    return total\n"
                      "}\n");
    CHECK(f.out.header.find("struct MmioRegion {") != std::string::npos);
    CHECK(f.out.source.find(
              "__vstr::MmioRegion<std::uint32_t>{reinterpret_cast<std::uint32_t volatile*>(p), "
              "static_cast<std::intptr_t>(4)}")
          != std::string::npos);
    CHECK(f.out.source.find("r.index(0).write(7)") != std::string::npos);
}

TEST_CASE("MmioWireView.at + read/write lower through __vstr::MmioWireView with endianness") {
    SemaEmitFixture f("func talk(_ addr: UInt64) -> UInt32 {\n"
                      "    var observed: UInt32 = 0\n"
                      "    with RawMemory {\n"
                      "        with Mmio {\n"
                      "            let p: MutPtr[UInt32] = MutPtr.unchecked(fromAddress: addr)\n"
                      "            let w = MmioWireView.at(p, .big)\n"
                      "            w.write(42)\n"
                      "            observed = w.read()\n"
                      "        }\n"
                      "    }\n"
                      "    return observed\n"
                      "}\n");
    CHECK(f.out.header.find("enum class Endianness { little, big, native };") != std::string::npos);
    CHECK(f.out.header.find("struct MmioWireView {") != std::string::npos);
    CHECK(f.out.header.find("std::byteswap") != std::string::npos);
    CHECK(f.out.source.find("__vstr::MmioWireView<std::uint32_t>{reinterpret_cast<std::uint32_t "
                            "volatile*>(p), Endianness::big}")
          != std::string::npos);
    CHECK(f.out.source.find("w.write(42)") != std::string::npos);
    CHECK(f.out.source.find("w.read()") != std::string::npos);
}

// ---- §A10 follow-up: memcpy / memset / memmove (§15.4) -------------------

TEST_CASE("memcpy / memset / memmove lower to __builtin_mem* with size_t cast") {
    SemaEmitFixture f("func go(_ d_addr: UInt64, _ s_addr: UInt64) {\n"
                      "    with RawMemory {\n"
                      "        let d: MutPtr[UInt8] = MutPtr.unchecked(fromAddress: d_addr)\n"
                      "        let s: Ptr[UInt8]    = Ptr.unchecked(fromAddress: s_addr)\n"
                      "        memcpy(d, s, 16)\n"
                      "        memset(d, 0xAB, 4)\n"
                      "        memmove(d, s, 16)\n"
                      "    }\n"
                      "}\n");
    // Each intrinsic routes to its __builtin_* form. The trailing
    // length argument widens to std::size_t so size_t-typed slots
    // accept the Vestra-side Int (intptr_t).
    CHECK(f.out.source.find("__builtin_memcpy(d, s, static_cast<std::size_t>(16))")
          != std::string::npos);
    CHECK(f.out.source.find("__builtin_memset(d, 0xAB, static_cast<std::size_t>(4))")
          != std::string::npos);
    CHECK(f.out.source.find("__builtin_memmove(d, s, static_cast<std::size_t>(16))")
          != std::string::npos);
}

// ---- §A5 cache + TLB management (§14.10.3, §14.10.4, §14.10.5) -----------

TEST_CASE("cache + TLB builtins lower to __vstr runtime shims") {
    SemaEmitFixture f("func use(_ addr: UInt64, _ n: Int) {\n"
                      "    with RawMemory {\n"
                      "        let mp: MutPtr[UInt8] = MutPtr.unchecked(fromAddress: addr)\n"
                      "        let m = MutSpan.raw(at: mp, count: n)\n"
                      "        zeroData(m)\n"
                      "        let p: Ptr[UInt8] = Ptr.unchecked(fromAddress: addr)\n"
                      "        let s = Span.raw(at: p, count: n)\n"
                      "        cleanData(s)\n"
                      "        publishInstructions(s)\n"
                      "    }\n"
                      "    invalidateAllInstructions()\n"
                      "    tlbInvalidateAll(.innerShareable)\n"
                      "    tlbInvalidatePage(0x1000, false, .currentEL)\n"
                      "    tlbInvalidateAsid(7, .innerShareable)\n"
                      "}\n");
    // Preamble lands TlbScope at file scope so leading-dot lowering
    // works without a namespace prefix.
    CHECK(f.out.header.find("enum class TlbScope {") != std::string::npos);
    // Each builtin dispatches to its matching shim.
    CHECK(f.out.source.find("__vstr::zeroData(m)") != std::string::npos);
    CHECK(f.out.source.find("__vstr::cleanData(s)") != std::string::npos);
    CHECK(f.out.source.find("__vstr::publishInstructions(s)") != std::string::npos);
    CHECK(f.out.source.find("__vstr::invalidateAllInstructions()") != std::string::npos);
    CHECK(f.out.source.find("__vstr::tlbInvalidateAll(TlbScope::innerShareable)")
          != std::string::npos);
    CHECK(f.out.source.find("__vstr::tlbInvalidatePage(0x1000, false, TlbScope::currentEL)")
          != std::string::npos);
    CHECK(f.out.source.find("__vstr::tlbInvalidateAsid(7, TlbScope::innerShareable)")
          != std::string::npos);
}

// ---- §A3 raw-mint primitives (§10.5) -------------------------------------

TEST_CASE("MutPtr.unchecked + MutSpan.raw lower to reinterpret_cast + std::span") {
    SemaEmitFixture f("func touch(_ addr: UInt64) {\n"
                      "    with RawMemory {\n"
                      "        let p: MutPtr[UInt32] = MutPtr.unchecked(fromAddress: addr)\n"
                      "        let s = MutSpan.raw(at: p, count: 4)\n"
                      "        s[0] = 42\n"
                      "    }\n"
                      "}\n");
    // MutPtr[UInt32] lowers to UInt32*; the mint is a reinterpret_cast.
    CHECK(f.out.source.find("std::uint32_t* p = reinterpret_cast<std::uint32_t*>(addr)")
          != std::string::npos);
    // MutSpan.raw → std::span<UInt32>(ptr, static_cast<size_t>(count)).
    CHECK(f.out.source.find("std::span<std::uint32_t>(p, static_cast<std::size_t>(4))")
          != std::string::npos);
}

TEST_CASE("Ptr.unchecked + Span.raw lower to a const-pointer / const-span pair") {
    // `read` is reserved (ParamMode::Read keyword); name the func
    // something else so the parser doesn't take the keyword path.
    SemaEmitFixture f("func read_back(_ addr: UInt64) -> UInt32 {\n"
                      "    var out: UInt32 = 0\n"
                      "    with RawMemory {\n"
                      "        let p: Ptr[UInt32] = Ptr.unchecked(fromAddress: addr)\n"
                      "        let s = Span.raw(at: p, count: 4)\n"
                      "        out = s[0]\n"
                      "    }\n"
                      "    return out\n"
                      "}\n");
    CHECK(f.out.source.find("reinterpret_cast<const std::uint32_t*>(addr)") != std::string::npos);
    CHECK(f.out.source.find("std::span<const std::uint32_t>(p,") != std::string::npos);
}

// ---- §A5 sync intrinsics (§14.10) ----------------------------------------

TEST_CASE("sync-intrinsic builtins lower to __vstr runtime shims") {
    SemaEmitFixture f("func use() {\n"
                      "    compilerFence(.acquire)\n"
                      "    memoryBarrier(.full, .storeStore)\n"
                      "    syncBarrier(.inner)\n"
                      "    instructionBarrier()\n"
                      "    relax()\n"
                      "    nop()\n"
                      "}\n");
    // Enum decls land at file scope so leading-dot lowering works.
    CHECK(f.out.header.find("enum class BarrierScope {") != std::string::npos);
    CHECK(f.out.header.find("enum class BarrierKind {") != std::string::npos);
    // Each builtin call routes to its matching __vstr shim.
    CHECK(f.out.source.find("__vstr::compilerFence(std::memory_order_acquire)")
          != std::string::npos);
    CHECK(f.out.source.find("__vstr::memoryBarrier(BarrierScope::full, BarrierKind::storeStore)")
          != std::string::npos);
    CHECK(f.out.source.find("__vstr::syncBarrier(BarrierScope::inner)") != std::string::npos);
    CHECK(f.out.source.find("__vstr::instructionBarrier()") != std::string::npos);
    CHECK(f.out.source.find("__vstr::relax()") != std::string::npos);
    // `nop` renames to cpu_nop so it doesn't collide with common C++
    // identifiers like preprocessor NaN-handling helpers.
    CHECK(f.out.source.find("__vstr::cpu_nop()") != std::string::npos);
}

TEST_CASE("compareExchangeWeak lowers to compare_exchange_weak inside a retry loop") {
    SemaEmitFixture f("static c: Atomic[UInt32] = 0\n"
                      "func use(_ desired: UInt32) -> UInt32 {\n"
                      "    while true {\n"
                      "        let r = c.compareExchangeWeak(0, desired, .seqCst, .acquire)\n"
                      "        if r.succeeded { return r.actual }\n"
                      "    }\n"
                      "    return 0\n"
                      "}\n");
    CHECK(f.out.source.find("c.compare_exchange_weak(__vstr_e, desired") != std::string::npos);
    // The strong-form name shouldn't appear in this function.
    CHECK(f.out.source.find("c.compare_exchange_strong") == std::string::npos);
}

TEST_CASE("Atomic[T] bitwise fetch ops rename to snake_case and CAS bundles its result") {
    SemaEmitFixture f("static c: Atomic[UInt32] = 0\n"
                      "func use() -> UInt32 {\n"
                      "    let a = c.fetchAnd(0xFF, .relaxed)\n"
                      "    let b = c.fetchOr(0x100, .relaxed)\n"
                      "    let d = c.fetchXor(0xAA, .relaxed)\n"
                      "    let r = c.compareExchange(0, 7, .seqCst, .acquire)\n"
                      "    if r.succeeded { return r.actual }\n"
                      "    return a + b + d + r.actual\n"
                      "}\n");
    CHECK(f.out.header.find("struct CASResult {") != std::string::npos);
    CHECK(f.out.source.find("c.fetch_and(0xFF, std::memory_order_relaxed)") != std::string::npos);
    CHECK(f.out.source.find("c.fetch_or(0x100, std::memory_order_relaxed)") != std::string::npos);
    CHECK(f.out.source.find("c.fetch_xor(0xAA, std::memory_order_relaxed)") != std::string::npos);
    // The CAS IIFE: mutable expected local, compare_exchange_strong,
    // wrap in __vstr::CASResult.
    CHECK(f.out.source.find("c.compare_exchange_strong(__vstr_e, 7") != std::string::npos);
    CHECK(f.out.source.find("__vstr::CASResult<std::uint32_t>{__vstr_ok, __vstr_e}")
          != std::string::npos);
}

TEST_CASE("Atomic[T] type lowers to std::atomic<T> and ops dispatch correctly") {
    SemaEmitFixture f("static c: Atomic[UInt32] = 0\n"
                      "func use() -> UInt32 {\n"
                      "    c.store(1, .release)\n"
                      "    let a = c.fetchAdd(2, .acqRel)\n"
                      "    let b = c.fetchSub(1, .seqCst)\n"
                      "    let e = c.exchange(7, .seqCst)\n"
                      "    return c.load(.acquire) + a + b + e\n"
                      "}\n");
    CHECK(f.out.header.find("inline std::atomic<std::uint32_t> c = 0;") != std::string::npos);
    CHECK(f.out.source.find("c.store(1, std::memory_order_release);") != std::string::npos);
    CHECK(f.out.source.find("c.fetch_add(2, std::memory_order_acq_rel)") != std::string::npos);
    CHECK(f.out.source.find("c.fetch_sub(1, std::memory_order_seq_cst)") != std::string::npos);
    CHECK(f.out.source.find("c.exchange(7, std::memory_order_seq_cst)") != std::string::npos);
    CHECK(f.out.source.find("c.load(std::memory_order_acquire)") != std::string::npos);
}

TEST_CASE("Atomic[UInt128] / Atomic[Int128] lower to std::atomic over __*int128_t") {
    // §A4 (§14.9.4) wide-atomic codegen. The Vestra-level UInt128 /
    // Int128 primitives lower to the GCC / Clang `__uint128_t` /
    // `__int128_t` intrinsics; wrapping them in std::atomic gives the
    // 128-bit atomic surface the kernel needs for tagged-pointer
    // and seqlock patterns. The synthesized method names follow the
    // same .load / .fetch_add / .compare_exchange lowering as the
    // 32-bit case below.
    SemaEmitFixture f("static p: Atomic[UInt128] = 0\n"
                      "static q: Atomic[Int128] = 0\n"
                      "func use() -> UInt128 {\n"
                      "    p.store(0, .release)\n"
                      "    let _e = p.exchange(7, .seqCst)\n"
                      "    let _a = p.fetchAdd(1, .acqRel)\n"
                      "    return p.load(.acquire)\n"
                      "}\n"
                      "func cas() -> Bool {\n"
                      "    let r = q.compareExchange(0, 1, .seqCst, .acquire)\n"
                      "    return r.succeeded\n"
                      "}\n");
    CHECK(f.out.header.find("inline std::atomic<__uint128_t> p = 0;") != std::string::npos);
    CHECK(f.out.header.find("inline std::atomic<__int128_t> q = 0;") != std::string::npos);
    CHECK(f.out.source.find("p.fetch_add(1, std::memory_order_acq_rel)") != std::string::npos);
    CHECK(f.out.source.find("p.exchange(7, std::memory_order_seq_cst)") != std::string::npos);
    CHECK(f.out.source.find("p.load(std::memory_order_acquire)") != std::string::npos);
    CHECK(f.out.source.find("q.compare_exchange_strong") != std::string::npos);
}

TEST_CASE("UInt128 / Int128 conversion calls lower to static_cast") {
    SemaEmitFixture f("func widen(_ x: UInt64) -> UInt128 {\n"
                      "    return UInt128(x)\n"
                      "}\n"
                      "func narrow(_ y: UInt128) -> UInt64 {\n"
                      "    return UInt64(y)\n"
                      "}\n");
    CHECK(f.out.source.find("static_cast<__uint128_t>(x)") != std::string::npos);
    CHECK(f.out.source.find("static_cast<std::uint64_t>(y)") != std::string::npos);
}

TEST_CASE("AtomicTaggedPointer[T] lowers to __vstr template + dispatches the typed ops") {
    // §A4 (§14.9.5) — the lock-free wide-atomic wrapper lowers to a
    // __vstr template that internally holds a std::atomic<__uint128_t>;
    // load returns the (T*, uint64_t) snapshot, compareExchange
    // dispatches to the template's compare_exchange_strong member
    // (the auto-tag-bump lives in the template, not the call site).
    SemaEmitFixture f("struct Node { var next: UInt64 }\n"
                      "@noinit static head: AtomicTaggedPointer[Node]\n"
                      "func peek_tag() -> UInt64 {\n"
                      "    let (_, t) = head.load(.acquire)\n"
                      "    return t\n"
                      "}\n"
                      "func push(_ exp: MutPtr[Node], _ exp_tag: UInt64, _ des: MutPtr[Node]) "
                      "-> Bool {\n"
                      "    let r = head.compareExchange(exp, exp_tag, des, .seqCst, .acquire)\n"
                      "    return r.succeeded\n"
                      "}\n");
    // Type lowering — the head static decl uses the wrapped template.
    CHECK(f.out.header.find("__vstr::AtomicTaggedPointer<Node>") != std::string::npos);
    // Method dispatch — load goes through `.load(...)` on the template;
    // compareExchange routes to compare_exchange_strong with the five
    // positional args.
    CHECK(f.out.source.find("head.load(std::memory_order_acquire)") != std::string::npos);
    CHECK(f.out.source.find("head.compare_exchange_strong(exp, exp_tag, des,")
          != std::string::npos);
    // The preamble carries the template definition.
    CHECK(f.out.header.find("struct AtomicTaggedPointer {") != std::string::npos);
    CHECK(f.out.header.find("std::atomic<__uint128_t> raw_") != std::string::npos);
}

// ---- §A2 @inline + layout reflection (§6.8 + §7.8) -----------------------

TEST_CASE("@inline(.always) lowers to [[gnu::always_inline]] + inline") {
    SemaEmitFixture f("@inline(.always)\n"
                      "func one() -> Int32 { return 1 }\n");
    CHECK(f.out.header.find("[[gnu::always_inline]] [[nodiscard]] inline std::int32_t one()")
          != std::string::npos);
}

TEST_CASE("@inline(.never) lowers to [[gnu::noinline]] without inline keyword") {
    SemaEmitFixture f("@inline(.never)\n"
                      "func slow() -> Int32 { return -1 }\n");
    CHECK(f.out.header.find("[[gnu::noinline]] [[nodiscard]] std::int32_t slow();")
          != std::string::npos);
    // .never doesn't add the `inline` decl-specifier — the attribute
    // alone is enough to forbid inlining.
    CHECK(f.out.header.find("[[gnu::noinline]] [[nodiscard]] inline") == std::string::npos);
}

TEST_CASE("@inline(.hint) emits a plain inline (no gnu attribute)") {
    SemaEmitFixture f("@inline(.hint)\n"
                      "func maybe() -> Int32 { return 7 }\n");
    CHECK(f.out.header.find("[[nodiscard]] inline std::int32_t maybe();") != std::string::npos);
    CHECK(f.out.header.find("[[gnu::") == std::string::npos);
}

TEST_CASE("T.fields[i].offset / .size / .alignment fold to literals") {
    SemaEmitFixture f("struct S {\n"
                      "    var id: UInt64\n"
                      "    var flag: UInt8\n"
                      "    var ext: UInt32\n"
                      "}\n"
                      "func at_off() -> Int { return S.fields[2].offset }\n"
                      "func at_size() -> Int { return S.fields[2].size }\n"
                      "func at_align() -> Int { return S.fields[2].alignment }\n");
    // id (8,8) → offset 0. flag (1,1) → offset 8. ext (4,4) → next
    // aligned-up from 9 is 12 → offset 12, size 4, align 4.
    CHECK(f.out.source.find("return 12;") != std::string::npos);
    CHECK(f.out.source.find("return 4;") != std::string::npos);
    // No raw spelling leaks through.
    CHECK(f.out.source.find("S.fields") == std::string::npos);
}

TEST_CASE("T.size and T.alignment fold to integer literals at the use site") {
    SemaEmitFixture f("struct S {\n"
                      "    var id: UInt64\n"
                      "    var flag: UInt8\n"
                      "}\n"
                      "func size() -> Int { return S.size }\n"
                      "func align() -> Int { return S.alignment }\n");
    // id (8,8) + flag (1,1) → offsets 0, 8. Total running 9, struct
    // align 8, padded-up to 16.
    CHECK(f.out.source.find("return 16;") != std::string::npos);
    CHECK(f.out.source.find("return 8;") != std::string::npos);
    // The Vestra-side spelling shouldn't leak into the C++ source —
    // verifies the fold actually fired.
    CHECK(f.out.source.find("S.size") == std::string::npos);
    CHECK(f.out.source.find("S.alignment") == std::string::npos);
}

// ---- §A1 link attributes (§4.5 + §6.7) -----------------------------------

TEST_CASE("@noinit static emits as `inline T name;` with no initializer") {
    SemaEmitFixture f("@noinit @section(\"__DATA,__buf\")\n"
                      "static buf: [8]UInt8\n");
    CHECK(f.out.header.find("[[gnu::section(\"__DATA,__buf\")]] inline std::array<std::uint8_t, "
                            "8> buf;")
          != std::string::npos);
    // No `= ...` follows the name on this declaration.
    CHECK(f.out.header.find("buf =") == std::string::npos);
}

TEST_CASE("static with @section + initializer emits both") {
    SemaEmitFixture f("@section(\"__DATA,__count\")\n"
                      "static count: UInt32 = 16\n");
    CHECK(f.out.header.find("[[gnu::section(\"__DATA,__count\")]] inline std::uint32_t count = 16;")
          != std::string::npos);
}

TEST_CASE("@weak func emits [[gnu::weak]]") {
    SemaEmitFixture f("@weak\n"
                      "func default_trap() -> Int32 { return -1 }\n");
    CHECK(f.out.header.find("[[gnu::weak]]") != std::string::npos);
}

TEST_CASE("@symbol renames the func at the asm-label, on declaration only") {
    SemaEmitFixture f("@symbol(\"real_entry\")\n"
                      "func entry() -> Int32 { return 0 }\n");
    // Declaration in the header carries the asm-label.
    CHECK(f.out.header.find("entry() asm(\"real_entry\");") != std::string::npos);
    // The source-side definition omits it — C++ rejects asm-label on
    // a function definition.
    CHECK(f.out.source.find("entry() {") != std::string::npos);
    CHECK(f.out.source.find("asm(\"real_entry\")") == std::string::npos);
}

TEST_CASE("@visibility lowers to the matching gnu::visibility string") {
    SemaEmitFixture f("@visibility(.hidden)\n"
                      "func tucked_away() -> Int32 { return 0 }\n");
    CHECK(f.out.header.find("[[gnu::visibility(\"hidden\")]]") != std::string::npos);
}

TEST_CASE("map(xs, closure) lowers to __vstr::Map{xs, [&](T x){ return ... }}") {
    SemaEmitFixture f("struct It {\n"
                      "    var n: Int32\n"
                      "    inout func next() -> Int32? {\n"
                      "        if self.n <= 0 { return nil }\n"
                      "        let v = self.n\n"
                      "        self.n = self.n - 1\n"
                      "        return v\n"
                      "    }\n"
                      "}\n"
                      "func use() -> Int32 {\n"
                      "    var t: Int32 = 0\n"
                      "    var a = It(n: 5)\n"
                      "    for v in map(a, { x => x * 2 }) { t = t + v }\n"
                      "    return t\n"
                      "}\n");
    CHECK(f.out.header.find("struct Map {") != std::string::npos);
    CHECK(f.out.header.find("Map(A, F) -> Map<A, F>") != std::string::npos);
    // Closure lowers with the param typed from sema and `[&]` capture.
    CHECK(f.out.source.find("__vstr::Map{a, [&](std::int32_t x) { return __vstr::mul(x, __vstr::wlit(2)); }}")
          != std::string::npos);
}

TEST_CASE("filter(xs, predicate) lowers to __vstr::Filter and demands a Bool return") {
    SemaEmitFixture f("struct It {\n"
                      "    var n: Int32\n"
                      "    inout func next() -> Int32? {\n"
                      "        if self.n <= 0 { return nil }\n"
                      "        let v = self.n\n"
                      "        self.n = self.n - 1\n"
                      "        return v\n"
                      "    }\n"
                      "}\n"
                      "func use() -> Int32 {\n"
                      "    var t: Int32 = 0\n"
                      "    var a = It(n: 10)\n"
                      "    for v in filter(a, { x => (x % 2) == 0 }) { t = t + v }\n"
                      "    return t\n"
                      "}\n");
    CHECK(f.out.header.find("struct Filter {") != std::string::npos);
    CHECK(f.out.source.find("__vstr::Filter{a, [&](std::int32_t x)") != std::string::npos);
}

TEST_CASE("take(xs, n) lowers via CTAD and casts the count to std::int64_t") {
    SemaEmitFixture f("struct It {\n"
                      "    var n: Int32\n"
                      "    inout func next() -> Int32? {\n"
                      "        if self.n <= 0 { return nil }\n"
                      "        let v = self.n\n"
                      "        self.n = self.n - 1\n"
                      "        return v\n"
                      "    }\n"
                      "}\n"
                      "func use() -> Int32 {\n"
                      "    var t: Int32 = 0\n"
                      "    var a = It(n: 10)\n"
                      "    for v in take(a, 3) { t = t + v }\n"
                      "    return t\n"
                      "}\n");
    CHECK(f.out.header.find("struct Take {") != std::string::npos);
    CHECK(f.out.source.find("__vstr::Take{a, static_cast<std::int64_t>(3)}") != std::string::npos);
}

// ---- §17.4 with name = expr { ... } binding ------------------------------

TEST_CASE("with-binding annotation emits the declared type instead of auto&&") {
    SemaEmitFixture f("func mk() -> Int32 { return 7 }\n"
                      "func wire() -> Int32 {\n"
                      "    with x: Int32 = mk() {\n"
                      "        return x * 2\n"
                      "    }\n"
                      "}\n");
    CHECK(f.out.source.find("std::int32_t x = mk();") != std::string::npos);
    CHECK(f.out.source.find("auto&& x =") == std::string::npos);
}

TEST_CASE("with-binding emits a sub-scope with `auto&& NAME = EXPR;`") {
    SemaEmitFixture f("struct R { var x: Int32 }\n"
                      "func mk() -> R { return R(x: 42) }\n"
                      "func use() -> Int32 {\n"
                      "    var total: Int32 = 0\n"
                      "    with r = mk() {\n"
                      "        total = r.x\n"
                      "    }\n"
                      "    return total\n"
                      "}\n");
    CHECK(f.out.source.find("auto&& r = mk();") != std::string::npos);
    // The binding lives inside a `{ ... }` sub-scope.
    auto auto_pos = f.out.source.find("auto&& r =");
    auto open = f.out.source.rfind("{", auto_pos);
    auto close = f.out.source.find("}", auto_pos);
    REQUIRE(open != std::string::npos);
    REQUIRE(close != std::string::npos);
    CHECK(open < auto_pos);
    CHECK(close > auto_pos);
}

// ---- §9 .mapError(_ f) on Result -----------------------------------------

TEST_CASE("mapError lowers to std::expected::transform_error") {
    SemaEmitFixture f("enum A { case bad }\n"
                      "enum B { case bad }\n"
                      "func source(_ x: Int32) throws(A) -> Int32 { return x }\n"
                      "func toB(_ e: A) -> B { return B.bad }\n"
                      "func wrap(_ x: Int32) throws(B) -> Int32 {\n"
                      "    return try source(x).mapError(toB)\n"
                      "}\n");
    // The mapError call lowers as `(base).transform_error(arg)`, and
    // the surrounding `try` carries the new error type through the
    // canonical 3-line escape.
    CHECK(f.out.source.find("(source(x)).transform_error(toB)") != std::string::npos);
    CHECK(f.out.source.find("std::expected<std::int32_t, B>") != std::string::npos);
}

// ---- §3 opaque newtype follow-ons ----------------------------------------

TEST_CASE("derive(Hash) for an opaque newtype emits a delegating std::hash") {
    SemaEmitFixture f("module example.id\n"
                      "opaque type UserId = UInt32\n"
                      "derive(Hash) for UserId\n");
    CHECK(f.out.header.find("struct std::hash<example::id::UserId>") != std::string::npos);
    CHECK(f.out.header.find("std::hash<std::uint32_t>{}(static_cast<std::uint32_t>(v))")
          != std::string::npos);
}

TEST_CASE("derive(Debug) for an opaque newtype renders `Q(value)`") {
    SemaEmitFixture f("module example.id\n"
                      "opaque type UserId = UInt32\n"
                      "derive(Debug) for UserId\n");
    CHECK(f.out.header.find("struct std::formatter<example::id::UserId>") != std::string::npos);
    CHECK(f.out.header.find("\"UserId({})\", static_cast<std::uint32_t>(v)") != std::string::npos);
}

TEST_CASE("inverse conversion T(q) lowers to static_cast over the opaque value") {
    SemaEmitFixture f("opaque type UserId = UInt32\n"
                      "func unwrap(_ u: UserId) -> UInt32 { return UInt32(u) }\n");
    CHECK(f.out.source.find("static_cast<std::uint32_t>(u)") != std::string::npos);
}

// ---- §17.7 pattern matching enhancements ---------------------------------

TEST_CASE("integer-scrutinee match lowers to an if-else-if chain") {
    SemaEmitFixture f("func bucket(_ n: Int32) -> Int32 {\n"
                      "    return match n {\n"
                      "        case 0: 100\n"
                      "        case 1 | 2 | 3: 200\n"
                      "        case 10..<20: 300\n"
                      "        default: 0\n"
                      "    }\n"
                      "}\n");
    // No switch — non-enum scrutinees take the value-scrutinee path.
    CHECK(f.out.source.find("switch (n)") == std::string::npos);
    // The IIFE binds the scrutinee, then runs the if-chain.
    CHECK(f.out.source.find("auto&& __vstr_m = n;") != std::string::npos);
    // Literal predicate.
    CHECK(f.out.source.find("(__vstr_m == 0)") != std::string::npos);
    // Or-pattern combines per-alt predicates with `||`.
    CHECK(f.out.source.find("((__vstr_m == 1) || (__vstr_m == 2) || (__vstr_m == 3))")
          != std::string::npos);
    // Exclusive range uses `<`.
    CHECK(f.out.source.find("(10 <= __vstr_m && __vstr_m < 20)") != std::string::npos);
}

TEST_CASE("inclusive range pattern uses `<=` on the upper bound") {
    SemaEmitFixture f("func grade(_ n: Int32) -> Int32 {\n"
                      "    return match n {\n"
                      "        case 90..100: 4\n"
                      "        default: 0\n"
                      "    }\n"
                      "}\n");
    CHECK(f.out.source.find("(90 <= __vstr_m && __vstr_m <= 100)") != std::string::npos);
}

TEST_CASE("bare-enum or-pattern stacks case labels above one return") {
    SemaEmitFixture f("enum Color { case red\n    case green\n    case blue\n}\n"
                      "func warm(_ c: Color) -> Int32 {\n"
                      "    return match c {\n"
                      "        case .red | .green: 1\n"
                      "        case .blue: 0\n"
                      "    }\n"
                      "}\n");
    // The switch path emits stacked labels (newline-separated), then
    // the body return on the next line.
    CHECK(f.out.source.find("case Color::red:") != std::string::npos);
    CHECK(f.out.source.find("case Color::green:") != std::string::npos);
    // Only one `return 1;` (the bodies don't duplicate).
    auto first = f.out.source.find("return 1;");
    auto second =
        first != std::string::npos ? f.out.source.find("return 1;", first + 1) : std::string::npos;
    CHECK(first != std::string::npos);
    CHECK(second == std::string::npos);
}

TEST_CASE("tuple-scrutinee match uses std::get<i> in each predicate") {
    SemaEmitFixture f("func classify(_ p: (Int32, Int32)) -> Int32 {\n"
                      "    return match p {\n"
                      "        case (0, 0): 1\n"
                      "        case (0, _): 2\n"
                      "        default: 4\n"
                      "    }\n"
                      "}\n");
    CHECK(f.out.source.find("std::get<0>(__vstr_m)") != std::string::npos);
    CHECK(f.out.source.find("std::get<1>(__vstr_m)") != std::string::npos);
    CHECK(f.out.source.find("(std::get<0>(__vstr_m) == 0) && (std::get<1>(__vstr_m) == 0)")
          != std::string::npos);
}

// ---- §4 Optional in a Display splice -------------------------------------

TEST_CASE("runtime preamble emits std::formatter<std::optional<T>> spec") {
    auto out = emit("func id(_ x: Int32) -> Int32 { return x }\n");
    CHECK(out.header.find("struct formatter<std::optional<T>, char>") != std::string::npos);
    CHECK(out.header.find("requires std::formattable<T, char>") != std::string::npos);
    CHECK(out.header.find("std::format_to(ctx.out(), \"nil\")") != std::string::npos);
}

TEST_CASE("interpolation accepts an Optional splice and emits std::format normally") {
    auto out = emit("func render(_ a: Int32?) -> String { return \"a=\\(a)\" }\n");
    // The splice goes through std::format with no special-casing at
    // the splice site; the preamble formatter handles `.none → nil`
    // and `.some(v)` → T's formatter.
    CHECK(out.source.find("std::format(\"a={}\", a)") != std::string::npos);
}

// ---- §10 Span[T] / MutSpan[T] --------------------------------------------

TEST_CASE("Span[T] lowers to std::span<const T>") {
    auto out = emit("func sum(_ s: Span[Int32]) -> Int32 { return 0 }\n");
    CHECK(out.header.find("std::span<const std::int32_t>") != std::string::npos);
}

TEST_CASE("MutSpan[T] lowers to std::span<T> (no const)") {
    auto out = emit("func mutate(_ s: MutSpan[Int32]) -> Int32 { return 0 }\n");
    CHECK(out.header.find("std::span<std::int32_t>") != std::string::npos);
    CHECK(out.header.find("std::span<const std::int32_t>") == std::string::npos);
}

TEST_CASE("Span runtime preamble includes <span>") {
    auto out = emit("func id(_ x: Int32) -> Int32 { return x }\n");
    CHECK(out.header.find("#include <span>") != std::string::npos);
}

TEST_CASE("Span .count emits a signed-width cast over std::span::size") {
    SemaEmitFixture f("func len(_ s: Span[Int32]) -> Int {\n"
                      "    return s.count\n"
                      "}\n");
    CHECK(f.out.source.find("static_cast<std::intptr_t>(s.size())") != std::string::npos);
}

TEST_CASE("Span .isEmpty emits std::span::empty") {
    SemaEmitFixture f("func empty(_ s: Span[Int32]) -> Bool {\n"
                      "    return s.isEmpty\n"
                      "}\n");
    CHECK(f.out.source.find("s.empty()") != std::string::npos);
}

TEST_CASE("Span indexing is bounds-checked through __vstr::at") {
    SemaEmitFixture f("func first(_ s: Span[Int32]) -> Int32 {\n"
                      "    return s[0]\n"
                      "}\n");
    CHECK(f.out.source.find("__vstr::at(s, 0)") != std::string::npos);
}

// ---- §10 panic / abort / unreachable -------------------------------------

TEST_CASE("panic(msg) lowers to __vstr::panic(...)") {
    auto out = emit("func bad() -> Int32 { panic(\"out of range\") }\n");
    CHECK(out.source.find("__vstr::panic(") != std::string::npos);
    CHECK(out.source.find("\"out of range\"") != std::string::npos);
}

TEST_CASE("abort() and unreachable() lower to the named __vstr shims") {
    auto out = emit("func a() -> Int32 { abort() }\n"
                    "func u() -> Int32 { unreachable() }\n");
    CHECK(out.source.find("__vstr::abort_fn()") != std::string::npos);
    CHECK(out.source.find("__vstr::unreachable_fn()") != std::string::npos);
}

TEST_CASE("runtime preamble emits the __vstr::Never bottom type + shims") {
    // The preamble lives at global scope before the user's namespace,
    // and `inline` keeps the definitions safe across multi-header TUs.
    auto out = emit("func id(_ x: Int32) -> Int32 { return x }\n");
    CHECK(out.header.find("namespace __vstr {") != std::string::npos);
    CHECK(out.header.find("struct Never {") != std::string::npos);
    CHECK(out.header.find("[[noreturn]] inline Never panic(") != std::string::npos);
    CHECK(out.header.find("[[noreturn]] inline Never abort_fn()") != std::string::npos);
    CHECK(out.header.find("[[noreturn]] inline Never unreachable_fn()") != std::string::npos);
    CHECK(out.header.find("inline auto unwrap_opt(Opt&& o)") != std::string::npos);
    CHECK(out.header.find("inline auto unwrap_exp(Exp&& r)") != std::string::npos);
}

TEST_CASE("void-returning function does not carry [[nodiscard]]") {
    // The attribute is invalid on void return; emit_func gates it on
    // `f.result != nullptr || f.effects.throws_type != nullptr`.
    auto out = emit("func bail() { abort() }\n");
    CHECK(out.header.find("[[nodiscard]] void") == std::string::npos);
    CHECK(out.header.find("void bail()") != std::string::npos);
}

// ---- §12.3 derive(Default) -----------------------------------------------

TEST_CASE("derive(Default) lowers T.default() to value-init T{}") {
    // The codegen intercepts the `MemberExpr(<struct symbol>, "default")`
    // call shape and emits `T{}` — C++ value-init zeroes every field via
    // the per-field `{}` brace-init that emit_struct already writes.
    SemaEmitFixture f("struct Point { var x: Int32\n    var y: Int32 }\n"
                      "derive(Default) for Point\n"
                      "func zero() -> Point { return Point.default() }\n");
    CHECK(f.out.source.find("return Point{};") != std::string::npos);
}

TEST_CASE("derive(Default) composes for a struct holding a derived inner") {
    SemaEmitFixture f("struct Inner { var n: Int32 }\n"
                      "derive(Default) for Inner\n"
                      "struct Outer { var a: Int32\n    var b: Inner }\n"
                      "derive(Default) for Outer\n"
                      "func z() -> Outer { return Outer.default() }\n");
    CHECK(f.out.source.find("return Outer{};") != std::string::npos);
}

// ---- §9 do / catch inline error handling ---------------------------------

TEST_CASE("do/catch lowers to nested IIFEs over std::expected") {
    SemaEmitFixture f("enum E { case bad }\n"
                      "func parse(_ x: Int32) throws(E) -> Int32 {\n"
                      "    if x < 0 { throw E.bad }\n"
                      "    return x\n"
                      "}\n"
                      "func safe(_ x: Int32) -> Int32 {\n"
                      "    return do { try parse(x) } catch (e: E) { -1 }\n"
                      "}\n");
    // Inner lambda returns std::expected<T, E>; success T is the
    // do-catch's result type, which is the resolver-inferred Int32.
    CHECK(f.out.source.find("std::expected<std::int32_t, E>") != std::string::npos);
    CHECK(f.out.source.find("if (__vstr_do.has_value())") != std::string::npos);
    CHECK(f.out.source.find("[[maybe_unused]] auto e = __vstr_do.error();") != std::string::npos);
}

// ---- §9 Optional chaining (`?.`) ------------------------------------------

TEST_CASE("?. on a member returning T lowers to std::optional::transform") {
    SemaEmitFixture f("struct S { var x: Int32 }\n"
                      "func use(_ s: S?) -> Int32? { return s?.x }\n");
    CHECK(f.out.source.find("s.transform([](auto&& __vstr_o) { return __vstr_o.x; })")
          != std::string::npos);
}

TEST_CASE("?. on a member already returning Optional lowers to and_then (flatten)") {
    SemaEmitFixture f("struct Profile { var name: Str }\n"
                      "struct User { var profile: Profile? }\n"
                      "func use(_ u: User?) -> Profile? { return u?.profile }\n");
    CHECK(f.out.source.find("u.and_then([](auto&& __vstr_o) { return __vstr_o.profile; })")
          != std::string::npos);
}

TEST_CASE("?. chains compose by stacking transform / and_then") {
    SemaEmitFixture f("struct Profile { var name: Str }\n"
                      "struct User { var profile: Profile? }\n"
                      "func use(_ u: User?) -> Str? { return u?.profile?.name }\n");
    // First link flattens (Profile?), second wraps (Str → Str?).
    CHECK(f.out.source.find(".and_then([](auto&& __vstr_o) { return __vstr_o.profile; })")
          != std::string::npos);
    CHECK(f.out.source.find(".transform([](auto&& __vstr_o) { return __vstr_o.name; })")
          != std::string::npos);
}

TEST_CASE("mid-expression try hoists to a stmt-position let-binding") {
    // `try` in a binary-expression operand should NOT fall through to
    // .value(); the hoist pass pre-emits the escape and the binary
    // expression references the hoisted name.
    auto out = emit("enum E { case bad }\n"
                    "func f(_ x: Int32) throws(E) -> Int32 { return x }\n"
                    "func g(_ a: Int32, _ b: Int32) throws(E) -> Int32 {\n"
                    "    return (try f(a)) + (try f(b))\n"
                    "}\n");
    CHECK(out.source.find("auto __vstr_t0_r = f(a);") != std::string::npos);
    CHECK(out.source.find("auto __vstr_t0 = *__vstr_t0_r;") != std::string::npos);
    CHECK(out.source.find("auto __vstr_t1_r = f(b);") != std::string::npos);
    CHECK(out.source.find("auto __vstr_t1 = *__vstr_t1_r;") != std::string::npos);
    CHECK(out.source.find("__vstr::lr{[&](auto&&... __a) -> decltype(auto) { return __vstr::add(static_cast<decltype(__a)&&>(__a)...); }, (__vstr_t0), (__vstr_t1)}.r()") != std::string::npos);
    // No panic fallback.
    CHECK(out.source.find("f(a).value()") == std::string::npos);
    CHECK(out.source.find("f(b).value()") == std::string::npos);
}

TEST_CASE("if-expr with try-in-branches hoists to a lambda returning expected") {
    // An IfExpr whose branches contain a propagating try lifts to a
    // conditional hoist: a `[&]() -> std::expected<T, E>` lambda whose
    // body emits the if-else in stmt form, then an outer propagation
    // check that re-emits the error to the enclosing function.
    SemaEmitFixture f("enum E { case bad }\n"
                      "func g(_ x: Int32) throws(E) -> Int32 { return x }\n"
                      "func h(_ a: Int32, _ b: Int32) throws(E) -> Int32 {\n"
                      "    return if a > 0 { try g(a) } else { try g(b) }\n"
                      "}\n");
    CHECK(f.out.source.find("auto __vstr_c0 = [&]() -> std::expected<std::int32_t, E>")
          != std::string::npos);
    // Each branch carries its own canonical escape — the `return
    // std::unexpected{...}` returns from the lambda, not the function.
    CHECK(f.out.source.find(
              "if (!__vstr_r.has_value()) { return std::unexpected{__vstr_r.error()}; }")
          != std::string::npos);
    // Outer propagation re-emits the error from the function.
    CHECK(f.out.source.find(
              "if (!__vstr_c0.has_value()) { return std::unexpected{__vstr_c0.error()};")
          != std::string::npos);
    // The if-expr's use-site substitutes the unwrapped value.
    CHECK(f.out.source.find("return (*__vstr_c0);") != std::string::npos);
}

TEST_CASE("let x = if c { try f() } else { try g() } hoists the same way") {
    // Statement-value position (LetStmt) used to fall back to .value()
    // because emit_expr(IfExpr) is the IIFE-returning-T form. The
    // conditional hoist now fires here too.
    SemaEmitFixture f("enum E { case bad }\n"
                      "func g() throws(E) -> Int32 { return 1 }\n"
                      "func h() throws(E) -> Int32 { return 2 }\n"
                      "func pick(_ c: Bool) throws(E) -> Int32 {\n"
                      "    let x = if c { try g() } else { try h() }\n"
                      "    return x\n"
                      "}\n");
    CHECK(f.out.source.find("auto __vstr_c0 = [&]() -> std::expected<std::int32_t, E>")
          != std::string::npos);
    CHECK(f.out.source.find("auto x = (*__vstr_c0);") != std::string::npos);
    // No .value() panic fallback anywhere.
    CHECK(f.out.source.find("g().value()") == std::string::npos);
    CHECK(f.out.source.find("h().value()") == std::string::npos);
}

TEST_CASE("if-expr as a sub-expression of a larger expr hoists") {
    SemaEmitFixture f("enum E { case bad }\n"
                      "func g() throws(E) -> Int32 { return 1 }\n"
                      "func h() throws(E) -> Int32 { return 2 }\n"
                      "func plus_one(_ c: Bool) throws(E) -> Int32 {\n"
                      "    return (if c { try g() } else { try h() }) + 1\n"
                      "}\n");
    CHECK(f.out.source.find("auto __vstr_c0 = [&]() -> std::expected<std::int32_t, E>")
          != std::string::npos);
    // The substituted IfExpr appears inside the outer BinaryExpr.
    CHECK(f.out.source.find("__vstr::add(((*__vstr_c0)), __vstr::wlit(1))") != std::string::npos);
}

TEST_CASE("match-expr with try-in-arms hoists like an if-expr does") {
    // Symmetric with the IfExpr cond-hoist: a MatchExpr whose arm
    // bodies contain a propagating try lifts to a lambda returning
    // std::expected<T, E>, emitted as a statement-form switch (bare
    // enum) so each arm's `return` returns from the lambda directly.
    SemaEmitFixture f("enum E { case bad }\n"
                      "enum Cmd { case noop\n    case takeFirst\n    case takeSecond\n}\n"
                      "func tryFirst() throws(E) -> Int32 { return 1 }\n"
                      "func trySecond() throws(E) -> Int32 { return 2 }\n"
                      "func defaultVal() -> Int32 { return 10 }\n"
                      "func dispatch(_ c: Cmd) throws(E) -> Int32 {\n"
                      "    return match c {\n"
                      "        case .noop:        defaultVal()\n"
                      "        case .takeFirst:   try tryFirst()\n"
                      "        case .takeSecond:  try trySecond()\n"
                      "    }\n"
                      "}\n");
    // The MatchExpr is hoisted as a lambda returning expected<T, E>.
    CHECK(f.out.source.find("auto __vstr_c0 = [&]() -> std::expected<std::int32_t, E>")
          != std::string::npos);
    // The lambda body uses a statement-form switch (not a nested IIFE),
    // so each arm's `return` returns from the cond-hoist lambda
    // directly — which is what makes propagation work.
    CHECK(f.out.source.find("switch (c) {") != std::string::npos);
    CHECK(f.out.source.find("case Cmd::noop:") != std::string::npos);
    // Each arm with a try carries the canonical 3-line escape.
    CHECK(f.out.source.find(
              "if (!__vstr_r.has_value()) { return std::unexpected{__vstr_r.error()}; }")
          != std::string::npos);
    // Outer propagation re-emits the error from the function.
    CHECK(f.out.source.find(
              "if (!__vstr_c0.has_value()) { return std::unexpected{__vstr_c0.error()};")
          != std::string::npos);
    // The use-site substitutes the unwrapped value.
    CHECK(f.out.source.find("return (*__vstr_c0);") != std::string::npos);
}

TEST_CASE("let x = match { ... try ... } hoists to a sibling lambda") {
    SemaEmitFixture f("enum E { case bad }\n"
                      "enum Cmd { case noop\n    case fetch\n}\n"
                      "func tryFetch() throws(E) -> Int32 { return 7 }\n"
                      "func defaultVal() -> Int32 { return 0 }\n"
                      "func dispatch(_ c: Cmd) throws(E) -> Int32 {\n"
                      "    let x = match c {\n"
                      "        case .noop:  defaultVal()\n"
                      "        case .fetch: try tryFetch()\n"
                      "    }\n"
                      "    return x + 1\n"
                      "}\n");
    CHECK(f.out.source.find("auto __vstr_c0 = [&]() -> std::expected<std::int32_t, E>")
          != std::string::npos);
    CHECK(f.out.source.find("auto x = (*__vstr_c0);") != std::string::npos);
}

TEST_CASE("payloaded match with try-in-arms uses std::holds_alternative chain") {
    // The payloaded path can't reuse emit_match's std::visit lambda
    // because a `return std::unexpected{...}` inside that lambda would
    // return from the visit's lambda rather than the outer cond-hoist
    // lambda. emit_match_in_lambda switches to an if-chain over
    // std::holds_alternative so every `return` is rooted in the
    // cond-hoist scope.
    SemaEmitFixture f("enum E { case bad }\n"
                      "enum Shape {\n"
                      "    case circle(radius: Int32)\n"
                      "    case rect(width: Int32, height: Int32)\n"
                      "    case empty\n"
                      "}\n"
                      "func tryDouble(_ x: Int32) throws(E) -> Int32 { return x * 2 }\n"
                      "func area(_ s: Shape) throws(E) -> Int32 {\n"
                      "    return match s {\n"
                      "        case .circle(let r):       try tryDouble(r)\n"
                      "        case .rect(let w, let h):  try tryDouble(w * h)\n"
                      "        case .empty:               0\n"
                      "    }\n"
                      "}\n");
    CHECK(f.out.source.find("auto __vstr_c0 = [&]() -> std::expected<std::int32_t, E>")
          != std::string::npos);
    // No std::visit on the cond-hoist path.
    CHECK(f.out.source.find("std::visit([&](auto&& __vstr_alt)") == std::string::npos);
    // Instead: if-chain over std::holds_alternative.
    CHECK(f.out.source.find("std::holds_alternative<Shape::circle_t>(__vstr_alt_ref)")
          != std::string::npos);
    CHECK(f.out.source.find("auto&& r = __vstr_alt.radius;") != std::string::npos);
    // Empty-payload arm doesn't mint the unused alt handle.
    auto pos_empty = f.out.source.find("std::holds_alternative<Shape::empty_t>");
    REQUIRE(pos_empty != std::string::npos);
    auto pos_unreach = f.out.source.find("std::unreachable()", pos_empty);
    REQUIRE(pos_unreach != std::string::npos);
    CHECK(f.out.source.find("std::get<Shape::empty_t>", pos_empty) > pos_unreach);
}

TEST_CASE("value-scrutinee match with try-in-arms hoists via an if-else-if chain") {
    // A non-enum (integer) scrutinee in a cond-hoist context: the std::visit
    // and switch forms don't apply, so emit_match_in_lambda lowers to an
    // if-else-if chain over the per-arm predicates, with each arm body
    // return_value'd so a `try` propagates from the cond-hoist lambda.
    SemaEmitFixture f("enum E { case bad }\n"
                      "func parse(_ x: Int32) throws(E) -> Int32 { return x }\n"
                      "func via(_ n: Int32, _ a: Int32) throws(E) -> Int32 {\n"
                      "    return match n {\n"
                      "        case 0: try parse(a)\n"
                      "        default: 0\n"
                      "    }\n"
                      "}\n");
    // Lifted into a cond-hoist lambda returning expected<T,E>.
    CHECK(f.out.source.find("[&]() -> std::expected<std::int32_t, E>") != std::string::npos);
    // If-chain over the scrutinee bound to the cond-hoist-local name.
    CHECK(f.out.source.find("auto&& __vstr_mh = n;") != std::string::npos);
    CHECK(f.out.source.find("if ((__vstr_mh == 0))") != std::string::npos);
    // The try arm propagates from the cond-hoist lambda, not a nested one.
    CHECK(f.out.source.find("return std::unexpected{__vstr_r.error()};") != std::string::npos);
    // No std::visit on this path.
    CHECK(f.out.source.find("std::visit([&](auto&& __vstr_alt)") == std::string::npos);
    // No unsupported marker leaked.
    CHECK(f.out.source.find("does not yet support") == std::string::npos);
}

TEST_CASE("try inside a sub-expression of an if branch fires the branch-local hoist") {
    // The branch body `(try f()) + 1` is a BinaryExpr — emit_stmt_expr's
    // generic tail now collects local try-hoists and pre-emits them
    // inside the branch's brace, so the try actually escapes the
    // enclosing lambda via `return std::unexpected{...}`.
    SemaEmitFixture f("enum E { case bad }\n"
                      "func g() throws(E) -> Int32 { return 1 }\n"
                      "func with_bump(_ c: Bool, _ fallback: Int32) throws(E) -> Int32 {\n"
                      "    return if c { (try g()) + 1 } else { fallback }\n"
                      "}\n");
    // The conditional hoist still fires.
    CHECK(f.out.source.find("auto __vstr_c0 = [&]() -> std::expected<std::int32_t, E>")
          != std::string::npos);
    // Inside the then-branch, the BinaryExpr's try gets its own
    // local hoist via the canonical 3-line escape.
    CHECK(f.out.source.find("auto __vstr_t1 = *__vstr_t1_r;") != std::string::npos);
    // The trailing expression substitutes the hoisted name.
    CHECK(f.out.source.find("return __vstr::add((__vstr_t1), __vstr::wlit(1));") != std::string::npos);
    // No .value() panic fallback.
    CHECK(f.out.source.find("g().value()") == std::string::npos);
}

TEST_CASE("throw inside an if branch lowers as a real return-of-unexpected") {
    SemaEmitFixture f("enum E { case bad }\n"
                      "func d(_ a: Int32, _ b: Int32) throws(E) -> Int32 {\n"
                      "    if b == 0 { throw E.bad }\n"
                      "    return a / b\n"
                      "}\n");
    // No `std::unreachable()` IIFE escape — the throw should sit in a
    // direct `if (...) { return std::unexpected{...}; }` form.
    CHECK(f.out.source.find("if (b == 0) { return std::unexpected{E::bad};") != std::string::npos);
    CHECK(f.out.source.find("std::unreachable") == std::string::npos);
}

// ---- §7 generics phase 2: user-defined generic structs --------------------

TEST_CASE("generic struct lowers to a C++ class template") {
    SemaEmitFixture f("struct Pair[T] { var first: T  var second: T }\n"
                      "func sum(_ p: Pair[Int32]) -> Int32 { return p.first + p.second }\n");
    // Decl emits a class template; the field types are the bare param T.
    CHECK(f.out.header.find("template <class T>") != std::string::npos);
    CHECK(f.out.header.find("struct Pair {") != std::string::npos);
    CHECK(f.out.header.find("T first") != std::string::npos);
    CHECK(f.out.header.find("T second") != std::string::npos);
    // A parameter typed Pair[Int32] lowers to the specialization name.
    CHECK(f.out.source.find("Pair<std::int32_t>") != std::string::npos);
}

TEST_CASE("generic struct construction emits the inferred specialization") {
    SemaEmitFixture f("struct Pair[T] { var first: T  var second: T }\n"
                      "func make(_ a: Int32, _ b: Int32) -> Pair[Int32] {\n"
                      "    return Pair(first: a, second: b)\n"
                      "}\n");
    CHECK(f.out.source.find("Pair<std::int32_t>{.first = a, .second = b}") != std::string::npos);
}

TEST_CASE("explicit type-args at a construction site emit the named specialization") {
    // §7: `Pair[Int32](...)` parses as a call of an index expr; sema reinterprets
    // the bracket as explicit type arguments and types the call as Pair[Int32],
    // so codegen emits the same designated-init brace as the inferred form.
    SemaEmitFixture f("struct Pair[T] { var first: T  var second: T }\n"
                      "func make() -> Pair[Int32] {\n"
                      "    return Pair[Int32](first: 1, second: 2)\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    CHECK(f.out.source.find("Pair<std::int32_t>{.first = 1, .second = 2}") != std::string::npos);
    // The bracket must not leak through as a C++ subscript.
    CHECK(f.out.source.find("Pair[Int32]") == std::string::npos);
}

TEST_CASE("two-parameter generic struct emits a two-parameter template") {
    SemaEmitFixture f("struct KeyValue[K, V] { var key: K  var value: V }\n"
                      "func mk(_ k: Int32, _ v: Bool) -> KeyValue[Int32, Bool] {\n"
                      "    return KeyValue(key: k, value: v)\n"
                      "}\n");
    CHECK(f.out.header.find("template <class K, class V>") != std::string::npos);
    CHECK(f.out.header.find("struct KeyValue {") != std::string::npos);
    CHECK(f.out.source.find("KeyValue<std::int32_t, bool>{.key = k, .value = v}")
          != std::string::npos);
}

// ---- §7 generics phase 2: user-defined generic enums ----------------------

TEST_CASE("generic enum lowers to a C++ class template over the variant shape") {
    SemaEmitFixture f("enum Maybe[T] { case just(T)  case nothing }\n"
                      "func unwrap(_ m: Maybe[Int32], _ d: Int32) -> Int32 {\n"
                      "    return match m {\n"
                      "        case .just(let x): x\n"
                      "        case .nothing:     d\n"
                      "    }\n"
                      "}\n");
    CHECK(f.out.header.find("template <class T>") != std::string::npos);
    CHECK(f.out.header.find("struct Maybe {") != std::string::npos);
    CHECK(f.out.header.find("struct just_t {T _0{}; }") != std::string::npos);
    CHECK(f.out.header.find("std::variant<just_t, nothing_t>") != std::string::npos);
    // The match dispatch qualifies the case_t with the instance args.
    CHECK(f.out.source.find("std::is_same_v<__vstr_alt_t, Maybe<std::int32_t>::just_t>")
          != std::string::npos);
}

TEST_CASE("generic enum case construction emits the inferred specialization") {
    SemaEmitFixture f("enum Maybe[T] { case just(T)  case nothing }\n"
                      "func mk(_ v: Int32) -> Maybe[Int32] { return Maybe.just(v) }\n"
                      "func none() -> Maybe[Int32] { return Maybe.nothing }\n");
    CHECK(f.out.source.find("Maybe<std::int32_t>{Maybe<std::int32_t>::just_t{v}}")
          != std::string::npos);
    CHECK(f.out.source.find("Maybe<std::int32_t>{Maybe<std::int32_t>::nothing_t{}}")
          != std::string::npos);
}

TEST_CASE("two-parameter generic enum emits a two-parameter template") {
    SemaEmitFixture f("enum Either[L, R] { case left(L)  case right(R) }\n"
                      "func mk(_ n: Int32) -> Either[Int32, Bool] { return Either.left(n) }\n");
    CHECK(f.out.header.find("template <class L, class R>") != std::string::npos);
    CHECK(f.out.header.find("struct Either {") != std::string::npos);
    CHECK(f.out.source.find("Either<std::int32_t, bool>{Either<std::int32_t, bool>::left_t{n}}")
          != std::string::npos);
}

// ---- §7 generics phase 2: const generics ----------------------------------

TEST_CASE("const generic struct lowers to a class template with std::size_t N") {
    SemaEmitFixture f("struct Buffer[T, const N: Int] { var data: [N]T }\n"
                      "func first(_ b: Buffer[Int32, 4]) -> Int32 { return b.data[0] }\n");
    CHECK(f.out.header.find("template <class T, std::size_t N>") != std::string::npos);
    CHECK(f.out.header.find("struct Buffer {") != std::string::npos);
    // The [N]T field emits the symbolic length name inside the template.
    CHECK(f.out.header.find("std::array<T, N> data") != std::string::npos);
    // A parameter typed Buffer[Int32, 4] lowers to the specialization.
    CHECK(f.out.source.find("Buffer<std::int32_t, 4>") != std::string::npos);
}

TEST_CASE("const generic construction emits the inferred specialization") {
    SemaEmitFixture f("struct Buffer[T, const N: Int] { var data: [N]T }\n"
                      "func make() -> Buffer[Int32, 4] {\n"
                      "    return Buffer(data: [10, 20, 30, 40])\n"
                      "}\n");
    CHECK(f.out.source.find(
              "Buffer<std::int32_t, 4>{.data = std::array<std::int32_t, 4>{10, 20, 30, 40}}")
          != std::string::npos);
}

// ---- §7 generics phase 2: protocol bounds (requires-clauses) --------------

TEST_CASE("an Eq bound lowers to a std::equality_comparable requires clause") {
    SemaEmitFixture f("func eq[T: Eq](_ a: T, _ b: T) -> Bool { return a == b }\n");
    CHECK(f.out.header.find("template <class T>") != std::string::npos);
    CHECK(f.out.header.find("requires (std::equality_comparable<T>)") != std::string::npos);
}

TEST_CASE("a where Comparable bound lowers to std::totally_ordered") {
    SemaEmitFixture f("func mx[T](_ a: T, _ b: T) -> T where T: Comparable {\n"
                      "    return if a > b { a } else { b }\n"
                      "}\n");
    CHECK(f.out.header.find("requires (std::totally_ordered<T>)") != std::string::npos);
}

TEST_CASE("a bound without a standard concept emits no requires clause") {
    // Hash has no clean C++20 concept, so the template is emitted
    // unconstrained (the Vestra call site still enforces conformance).
    SemaEmitFixture f("func h[T: Hash](_ a: T) -> Bool { return true }\n");
    CHECK(f.out.header.find("template <class T>") != std::string::npos);
    CHECK(f.out.header.find("requires (") == std::string::npos);
}

// ---- §8 leading-dot construction of a payloaded enum ----------------------

TEST_CASE("leading-dot construction of a payloaded enum emits the variant wrap") {
    SemaEmitFixture f("enum Shape { case circle(r: Float64)  case point }\n"
                      "func a() -> Shape { return .point }\n"
                      "func b() -> Shape { return .circle(r: 1.0) }\n");
    // No-payload case via leading dot wraps the variant, not `Shape::point`.
    CHECK(f.out.source.find("Shape{Shape::point_t{}}") != std::string::npos);
    // Payloaded case via leading dot slots the argument into the case_t.
    CHECK(f.out.source.find("Shape{Shape::circle_t{1.0}}") != std::string::npos);
}

TEST_CASE("leading-dot construction of a generic enum qualifies with the instance args") {
    SemaEmitFixture f("enum Maybe[T] { case just(T)  case nothing }\n"
                      "func n() -> Maybe[Int32] { return .nothing }\n"
                      "func j(_ v: Int32) -> Maybe[Int32] { return .just(v) }\n");
    CHECK(f.out.source.find("Maybe<std::int32_t>{Maybe<std::int32_t>::nothing_t{}}")
          != std::string::npos);
    CHECK(f.out.source.find("Maybe<std::int32_t>{Maybe<std::int32_t>::just_t{v}}")
          != std::string::npos);
}

// ---- §7 generics phase 2: const generics on functions ---------------------

TEST_CASE("a const-generic function lowers to template <class T, std::size_t N>") {
    SemaEmitFixture f("func first[T, const N: Int](_ a: [N]T) -> T { return a[0] }\n");
    CHECK(f.out.header.find("template <class T, std::size_t N>") != std::string::npos);
    CHECK(f.out.header.find("std::array<T, N>") != std::string::npos);
}

TEST_CASE("an array literal self-describes its std::array type for deduction") {
    SemaEmitFixture f("func first[T, const N: Int](_ a: [N]T) -> T { return a[0] }\n"
                      "func u() -> Int { return first([10, 20, 30]) }\n");
    // The literal argument carries its type so the generic call deduces N.
    CHECK(f.out.source.find("first(std::array<std::intptr_t, 3>{10, 20, 30})")
          != std::string::npos);
}

// ---- §12.3 derives on generic types ---------------------------------------

TEST_CASE("derive(Hash, Debug) on a generic struct emits partial specializations") {
    SemaEmitFixture f("struct Pair[T] { var first: T  var second: T }\n"
                      "derive(Eq, Hash, Debug) for Pair\n");
    // operator== lives inside the class template.
    CHECK(f.out.header.find("[[nodiscard]] bool operator==(const Pair&) const noexcept = default;")
          != std::string::npos);
    // std::hash / std::formatter become partial specializations over T.
    CHECK(f.out.header.find("template <class T>\nstruct std::hash<Pair<T>>") != std::string::npos);
    CHECK(f.out.header.find("template <class T>\nstruct std::formatter<Pair<T>>")
          != std::string::npos);
}

TEST_CASE("derive(Hash, Debug) on a generic enum qualifies dependent case types") {
    SemaEmitFixture f("enum Maybe[T] { case just(T)  case nothing }\n"
                      "derive(Hash, Debug) for Maybe\n");
    CHECK(f.out.header.find("template <class T>\nstruct std::hash<Maybe<T>>") != std::string::npos);
    // A `X<T>::case_t` reference inside the partial spec needs `typename`.
    CHECK(f.out.header.find("std::is_same_v<__T, typename Maybe<T>::just_t>") != std::string::npos);
}

// ---- §11 async func + await ------------------------------------------------

TEST_CASE("async func lowers to a Task<T> coroutine with co_return / co_await") {
    SemaEmitFixture f("async func leaf(_ x: Int32) -> Int32 { return x + 1 }\n"
                      "async func use() -> Int32 { return await leaf(1) }\n");
    CHECK(f.out.header.find("struct Task {") != std::string::npos);  // runtime shim present
    // §11 — an async func takes its read params *by value* (not const T&): a
    // coroutine doesn't copy reference params into its frame, so a const& bound
    // to a caller temporary would dangle across a suspension.
    CHECK(f.out.source.find("__vstr::Task<std::int32_t> leaf(std::int32_t x)")
          != std::string::npos);
    CHECK(f.out.source.find("co_return __vstr::add(x, __vstr::wlit(1));") != std::string::npos);
    CHECK(f.out.source.find("co_return co_await (leaf(1));") != std::string::npos);
}

TEST_CASE("the async runtime ships a cooperative scheduler with lazy tasks") {
    // §11 scheduler: Task is lazy (initial_suspend == suspend_always) and the
    // preamble carries a single-threaded ready-queue Scheduler; completion
    // uses symmetric transfer through a `continuation` handle. (Earlier the
    // model was eager / suspend_never with no scheduler.)
    SemaEmitFixture f("async func leaf(_ x: Int32) -> Int32 { return x + 1 }\n");
    CHECK(f.out.header.find("struct Scheduler {") != std::string::npos);
    CHECK(f.out.header.find("std::deque<std::coroutine_handle<>> ready;") != std::string::npos);
    CHECK(f.out.header.find("std::suspend_always initial_suspend()") != std::string::npos);
    CHECK(f.out.header.find("std::coroutine_handle<> continuation") != std::string::npos);
    // The eager spelling is gone.
    CHECK(f.out.header.find("std::suspend_never initial_suspend()") == std::string::npos);
}

TEST_CASE("a void async func lowers to Task<void> with a trailing co_return") {
    SemaEmitFixture f("async func leaf() -> Int32 { return 1 }\n"
                      "async func touch() { await leaf() }\n");
    CHECK(f.out.source.find("__vstr::Task<void> touch()") != std::string::npos);
    CHECK(f.out.source.find("co_await (leaf());") != std::string::npos);
    CHECK(f.out.source.find("co_return;") != std::string::npos);
}

TEST_CASE("an async throws func lowers to Task<expected<T, E>> with co_return escapes") {
    SemaEmitFixture f("enum E { case bad }\n"
                      "async func f(_ x: Int32) throws(E) -> Int32 {\n"
                      "    if x < 0 { throw E.bad }\n"
                      "    return x + 1\n"
                      "}\n"
                      "async func g(_ x: Int32) throws(E) -> Int32 {\n"
                      "    let a = try await f(x)\n"
                      "    return a + 1\n"
                      "}\n");
    // Combined return type: Task wrapping expected.
    CHECK(f.out.source.find("__vstr::Task<std::expected<std::int32_t, E>> f(")
          != std::string::npos);
    // throw is a coroutine return, not a plain return.
    CHECK(f.out.source.find("co_return std::unexpected{E::bad}") != std::string::npos);
    // return v co_returns through the expected converting ctor.
    CHECK(f.out.source.find("co_return __vstr::add(x, __vstr::wlit(1));") != std::string::npos);
    // A propagating `try await` co_awaits the call and co_returns the error.
    CHECK(f.out.source.find("co_await (f(x))") != std::string::npos);
    CHECK(f.out.source.find("co_return std::unexpected{") != std::string::npos);
}

// ---- §11 spawn → Future[T] -------------------------------------------------

TEST_CASE("spawn lowers to __vstr::spawn_future and await consumes the future") {
    SemaEmitFixture f("async func leaf(_ x: Int32) -> Int32 { return x + 1 }\n"
                      "async func use() -> Int32 {\n"
                      "    let fut = spawn leaf(10)\n"
                      "    return await fut\n"
                      "}\n");
    CHECK(f.out.header.find("struct Future {") != std::string::npos);  // runtime shim present
    CHECK(f.out.source.find("auto fut = __vstr::spawn_future(leaf(10));") != std::string::npos);
    CHECK(f.out.source.find("co_return co_await (fut);") != std::string::npos);
}

TEST_CASE("spawn of a void async fn yields Future<void>") {
    SemaEmitFixture f("async func poke(_ x: Int32) { let y = x }\n"
                      "async func run(_ x: Int32) -> Int32 {\n"
                      "    let f = spawn poke(x)\n"
                      "    await f\n"
                      "    return x + 1\n"
                      "}\n");
    CHECK(f.out.source.find("auto f = __vstr::spawn_future(poke(x));") != std::string::npos);
    CHECK(f.out.source.find("co_await (f);") != std::string::npos);
    // The runtime ships a Future<void> specialization, and Task<void> is now a
    // spawnable Task (advertises __vstr_task_value).
    CHECK(f.out.header.find("struct Future<void> {") != std::string::npos);
    CHECK(f.out.header.find("using __vstr_task_value = void;") != std::string::npos);
}

TEST_CASE("a Future[T] type annotation lowers to __vstr::Future<T>") {
    SemaEmitFixture f("async func leaf() -> Int32 { return 1 }\n"
                      "async func use() -> Int32 {\n"
                      "    let fut: Future[Int32] = spawn leaf()\n"
                      "    return await fut\n"
                      "}\n");
    CHECK(f.out.source.find("__vstr::Future<std::int32_t> fut") != std::string::npos);
}

// ---- §11 select over futures ----------------------------------------------

TEST_CASE("select lowers to an ordered await_ready IIFE binding the future value") {
    SemaEmitFixture f("async func leaf(_ x: Int32) -> Int32 { return x + 1 }\n"
                      "async func pick() -> Int32 {\n"
                      "    let a = spawn leaf(1)\n"
                      "    let b = spawn leaf(2)\n"
                      "    return select {\n"
                      "        on let x = a: x\n"
                      "        on let y = b: y\n"
                      "        default:      0\n"
                      "    }\n"
                      "}\n");
    CHECK(f.out.source.find("if (__vstr_sel0.await_ready())") != std::string::npos);
    CHECK(f.out.source.find("auto&& x = __vstr_selv;") != std::string::npos);
    CHECK(f.out.source.find("if (__vstr_sel1.await_ready())") != std::string::npos);
    // The select sits inside the coroutine's co_return; its own arm returns
    // are plain lambda returns, and the default is the fallthrough.
    CHECK(f.out.source.find("co_return [&]() -> std::int32_t {") != std::string::npos);
    CHECK(f.out.source.find("return 0;") != std::string::npos);
}

TEST_CASE("a no-default channel select blocks: co_awaits a SelectAwaiter parking on every arm") {
    SemaEmitFixture f("async func pick(_ a: Channel[Int32], _ b: Channel[Int32]) -> Int32 {\n"
                      "    return select {\n"
                      "        on let av = a.receive(): av ?? -1\n"
                      "        on let bv = b.receive(): bv ?? -2\n"
                      "    }\n"
                      "}\n");
    // Blocking lowering: a nested Task<RT> coroutine co_awaited by the caller,
    // parking one SelectAwaiter on each arm's channel state.
    CHECK(f.out.source.find("co_return co_await [&]() -> __vstr::Task<std::int32_t> {")
          != std::string::npos);
    CHECK(
        f.out.source.find("co_await __vstr::SelectAwaiter{{a.sel_state(), b.sel_state()}, nullptr}")
        != std::string::npos);
    // Each arm dispatches on the winning index, taking that channel's value.
    CHECK(f.out.source.find("if (__vstr_selw == 0) {") != std::string::npos);
    CHECK(f.out.source.find("auto&& __vstr_selv = a.sel_take();") != std::string::npos);
    CHECK(f.out.source.find("auto&& av = __vstr_selv;") != std::string::npos);
    // No default arm → std::unreachable closes the dispatch.
    CHECK(f.out.source.find("std::unreachable();") != std::string::npos);
    // The runtime shim grows the select machinery.
    CHECK(f.out.header.find("struct SelectAwaiter {") != std::string::npos);
    CHECK(f.out.header.find("struct SelectableState : Selectable {") != std::string::npos);
}

TEST_CASE("a channel select with a timeout arm registers a wall-clock timer") {
    SemaEmitFixture f("async func pick(_ a: Channel[Int32], _ b: Channel[Int32]) -> Int32 {\n"
                      "    return select {\n"
                      "        on let av = a.receive(): av ?? -1\n"
                      "        on let bv = b.receive(): bv ?? -2\n"
                      "        timeout .milliseconds(100): -9\n"
                      "    }\n"
                      "}\n");
    // The SelectAwaiter is built with the timeout fields: has_timeout=true, the
    // Duration's whole-ms count, and timeout_index == the channel-arm count (2).
    CHECK(f.out.source.find("__vstr::SelectAwaiter{{a.sel_state(), b.sel_state()}, nullptr, "
                            "true, (__vstr::Duration::milliseconds(100)).in_milliseconds(), 2}")
          != std::string::npos);
    // The timeout body dispatches on the index past the last channel arm.
    CHECK(f.out.source.find("if (__vstr_selw == 2) {") != std::string::npos);
    CHECK(f.out.source.find("co_return -9;") != std::string::npos);
    // The scheduler shim grows a timer queue + deadline sleep.
    CHECK(f.out.header.find("std::vector<Timer> timers;") != std::string::npos);
    CHECK(f.out.header.find("std::this_thread::sleep_until") != std::string::npos);
}

TEST_CASE("an arm-less timeout select still blocks on the timer") {
    SemaEmitFixture f("async func wait() -> Int32 {\n"
                      "    return select {\n"
                      "        timeout .milliseconds(5): 7\n"
                      "    }\n"
                      "}\n");
    // No channel states; the awaiter is pure-timeout (timeout_index 0).
    CHECK(f.out.source.find("__vstr::SelectAwaiter{{}, nullptr, true, "
                            "(__vstr::Duration::milliseconds(5)).in_milliseconds(), 0}")
          != std::string::npos);
    CHECK(f.out.source.find("if (__vstr_selw == 0) {") != std::string::npos);
    CHECK(f.out.source.find("co_return 7;") != std::string::npos);
}

TEST_CASE("Duration factories lower to __vstr::Duration static constructors") {
    SemaEmitFixture f("func mk() -> Float64 {\n"
                      "    let a: Duration = .seconds(10)\n"
                      "    let b = Duration.milliseconds(500)\n"
                      "    return a / b\n"
                      "}\n");
    // Leading-dot factory in a Duration context, and the explicit form.
    CHECK(f.out.source.find("__vstr::Duration a = __vstr::Duration::seconds(10)")
          != std::string::npos);
    CHECK(f.out.source.find("__vstr::Duration::milliseconds(500)") != std::string::npos);
    // Duration / Duration goes through __vstr::idiv, which passes a
    // non-integer operand to the runtime overload (yielding a double), and
    // the runtime shim carries the value type.
    CHECK(f.out.source.find("return __vstr::idiv(a, b);") != std::string::npos);
    CHECK(f.out.header.find("struct Duration {") != std::string::npos);
    CHECK(f.out.header.find("in_milliseconds()") != std::string::npos);
}

TEST_CASE("Duration scalar scaling lowers through the arithmetic helpers") {
    SemaEmitFixture f("func s() -> Float64 {\n"
                      "    let q: Duration = .milliseconds(250)\n"
                      "    let up = q * 4\n"
                      "    let up2 = 2 * up\n"
                      "    let down = up2 / 8\n"
                      "    return up2 / down\n"
                      "}\n");
    // Scalar ops are emitted as straight C++ — the runtime operator overloads
    // do the work (Duration*Int, Int*Duration, Duration/Int → Duration). A
    // divisor that isn't a nonzero literal goes through __vstr::idiv (§4).
    CHECK(f.out.source.find("__vstr::mul(q, __vstr::wlit(4))") != std::string::npos);
    CHECK(f.out.source.find("__vstr::mul(__vstr::wlit(2), up)") != std::string::npos);
    CHECK(f.out.source.find("up2 / 8") != std::string::npos);
    CHECK(f.out.source.find("__vstr::idiv(up2, down)") != std::string::npos);
    CHECK(f.out.header.find("Duration{idiv(nanos_, ") != std::string::npos);
    // The runtime shim carries the constrained scalar overloads (templated on
    // std::integral / std::floating_point so an integer literal stays
    // unambiguous against the floating overload).
    CHECK(f.out.header.find("template <std::integral I>") != std::string::npos);
    CHECK(f.out.header.find("template <std::floating_point F>") != std::string::npos);
    CHECK(f.out.header.find("friend constexpr Duration operator*(I k, Duration d)")
          != std::string::npos);
}

TEST_CASE("Duration fractional scaling lowers through the arithmetic helpers") {
    SemaEmitFixture f("func s() -> Int {\n"
                      "    let one: Duration = .seconds(1)\n"
                      "    let up = one * 1.5\n"
                      "    let up2 = 2.0 * up\n"
                      "    let down = up2 / 1.5\n"
                      "    return down.milliseconds\n"
                      "}\n");
    // Float scaling is also a straight `a <op> b`; the floating_point operator
    // overloads resolve it.
    CHECK(f.out.source.find("__vstr::mul(one, 1.5)") != std::string::npos);
    CHECK(f.out.source.find("__vstr::mul(2.0, up)") != std::string::npos);
    CHECK(f.out.source.find("up2 / 1.5") != std::string::npos);
    CHECK(f.out.header.find("friend constexpr Duration operator*(F f, Duration d)")
          != std::string::npos);
}

TEST_CASE("Duration accessors lower to in_<unit>() casts") {
    SemaEmitFixture f("func a() -> Int {\n"
                      "    let d: Duration = .seconds(2)\n"
                      "    return d.nanoseconds + d.microseconds + d.milliseconds + d.seconds\n"
                      "}\n");
    // Each property reads the runtime in_<unit>(), cast to the signed Int type.
    CHECK(f.out.source.find("static_cast<std::intptr_t>((d).in_nanoseconds())")
          != std::string::npos);
    CHECK(f.out.source.find("static_cast<std::intptr_t>((d).in_microseconds())")
          != std::string::npos);
    CHECK(f.out.source.find("static_cast<std::intptr_t>((d).in_milliseconds())")
          != std::string::npos);
    CHECK(f.out.source.find("static_cast<std::intptr_t>((d).in_seconds())") != std::string::npos);
    // The runtime shim carries the matching accessors.
    CHECK(f.out.header.find("in_seconds()") != std::string::npos);
}

TEST_CASE("a channel select with a default polls once via sel_state()->ready()") {
    SemaEmitFixture f("func poll(_ a: Channel[Int32]) -> Int32 {\n"
                      "    return select {\n"
                      "        on let av = a.receive(): av ?? -1\n"
                      "        default:                 0\n"
                      "    }\n"
                      "}\n");
    // With a default the select is non-blocking: a plain IIFE that polls
    // readiness and falls through to the default — no co_await.
    CHECK(f.out.source.find("[&]() -> std::int32_t {") != std::string::npos);
    CHECK(f.out.source.find(".sel_state()->ready()") != std::string::npos);
    CHECK(f.out.source.find("auto&& __vstr_selv = __vstr_sel0.sel_take();") != std::string::npos);
    CHECK(f.out.source.find("return 0;") != std::string::npos);
    CHECK(f.out.source.find("co_await") == std::string::npos);
}

TEST_CASE("a mixed channel/future select blocks via a SelectAwaiter over both arms") {
    SemaEmitFixture f("async func leaf(_ x: Int32) -> Int32 { return x + 1 }\n"
                      "async func pick(_ ch: Channel[Int32]) -> Int32 {\n"
                      "    let fut = spawn leaf(10)\n"
                      "    return select {\n"
                      "        on let v = ch.receive(): v ?? -1\n"
                      "        on let r = fut: r\n"
                      "    }\n"
                      "}\n");
    // A no-default mixed select blocks: the nested Task<RT> coroutine arms the
    // channel state and a FutureSelectable over the materialized future local.
    CHECK(f.out.source.find("co_await [&]() -> __vstr::Task<std::int32_t> {") != std::string::npos);
    CHECK(f.out.source.find("auto&& __vstr_fut1 = fut;") != std::string::npos);
    CHECK(
        f.out.source.find("co_await __vstr::SelectAwaiter{{ch.sel_state(), "
                          "std::make_shared<__vstr::FutureSelectable<std::int32_t>>(&__vstr_fut1)}")
        != std::string::npos);
    // Dispatch: channel arm via sel_take(), future arm via .get().
    CHECK(f.out.source.find("auto&& __vstr_selv = ch.sel_take();") != std::string::npos);
    CHECK(f.out.source.find("auto&& __vstr_selv = __vstr_fut1.get();") != std::string::npos);
    // The runtime shim carries the future-arm machinery.
    CHECK(f.out.header.find("struct FutureSelectable") != std::string::npos);
    CHECK(f.out.header.find("std::shared_ptr<Waiter> select_waiter") != std::string::npos);
}

// ---- §11.2 parallel -------------------------------------------------------

TEST_CASE("parallel lowers to __vstr::parallel over a worker closure") {
    SemaEmitFixture f("func bump(_ data: MutSpan[Int32], _ n: Int) using Async {\n"
                      "    parallel(data, n, { slice =>\n"
                      "        var i = 0\n"
                      "        while i < slice.count {\n"
                      "            slice[i] = slice[i] + 1\n"
                      "            i = i + 1\n"
                      "        }\n"
                      "    })\n"
                      "}\n");
    CHECK(f.out.header.find("void parallel(std::span<T> data") != std::string::npos);  // shim
    CHECK(f.out.source.find("__vstr::parallel(data, static_cast<std::intptr_t>(n),")
          != std::string::npos);
    CHECK(f.out.source.find("[&](std::span<std::int32_t> slice)") != std::string::npos);
}

// ---- §11 Channel[T] -------------------------------------------------------

TEST_CASE("Channel.new mints a __vstr::Channel and send/recv pass through") {
    SemaEmitFixture f("func rt() -> Int32 {\n"
                      "    let ch: Channel[Int32] = Channel.new()\n"
                      "    ch.send(10)\n"
                      "    return ch.recv() ?? 0\n"
                      "}\n");
    CHECK(f.out.header.find("struct Channel {") != std::string::npos);  // runtime shim
    CHECK(f.out.source.find("__vstr::Channel<std::int32_t> ch = __vstr::Channel<std::int32_t>{}")
          != std::string::npos);
    CHECK(f.out.source.find("ch.send(10);") != std::string::npos);
    CHECK(f.out.source.find("ch.recv()") != std::string::npos);
}

// ---- §12.4 quote / splice (expression context) ----------------------------

TEST_CASE("an expression-context quote materializes its body with splices substituted") {
    SemaEmitFixture f("func square(_ x: Int32) -> Int32 { return quote { $(x) * $(x) } }\n"
                      "func axpy(_ a: Int32, _ x: Int32, _ y: Int32) -> Int32 {\n"
                      "    return quote { $a * $x + $y }\n"
                      "}\n");
    CHECK(f.out.source.find("return __vstr::mul((x), (x));") != std::string::npos);
    CHECK(f.out.source.find("return __vstr::add(__vstr::mul((a), (x)), (y));") != std::string::npos);
}

TEST_CASE("an expression macro expands to its quote template with args substituted") {
    SemaEmitFixture f("comptime func twice(_ x: Expr) -> Expr { return quote { $x + $x } }\n"
                      "comptime func sb(_ x: Expr, _ b: Expr) -> Expr {\n"
                      "    return quote { $x * $x + $b }\n"
                      "}\n"
                      "func useT(_ n: Int32) -> Int32 { return @twice(n) }\n"
                      "func useSb(_ p: Int32, _ k: Int32) -> Int32 { return @sb(p + 1, k) }\n");
    // @twice(n) -> (n + n); the call lowers to its expansion (parenthesized).
    CHECK(f.out.source.find("return (__vstr::add((n), (n)));") != std::string::npos);
    // spliced compound arg keeps grouping: @sb(p+1, k) -> (p+1)*(p+1) + k.
    CHECK(f.out.source.find("return (__vstr::add(__vstr::mul((__vstr::add(p, __vstr::wlit(1))), (__vstr::add(p, __vstr::wlit(1)))), (k)));") != std::string::npos);
    // The comptime macro funcs are not emitted.
    CHECK(f.out.source.find("twice(") == std::string::npos);
    CHECK(f.out.source.find(" sb(") == std::string::npos);
}

TEST_CASE("a declaration macro replaces the decl with its quoted template") {
    SemaEmitFixture f("comptime func addC(_ d: Decl) -> [Decl] {\n"
                      "    return quote { $d  func companion() -> Int32 { return 0 } }\n"
                      "}\n"
                      "@addC\n"
                      "struct Point { var x: Int32 }\n");
    // The annotated struct is kept ($d) and the companion decl is generated.
    CHECK(f.out.header.find("struct Point {") != std::string::npos);
    CHECK(f.out.source.find("companion()") != std::string::npos);
    // The comptime macro func itself is not emitted.
    CHECK(f.out.source.find("addC(") == std::string::npos);
}

TEST_CASE("a declaration macro reflects the annotated decl's name via $(d.name)") {
    SemaEmitFixture f("comptime func named(_ d: Decl) -> [Decl] {\n"
                      "    return quote { $d  func typeName() -> StrConst { return $(d.name) } }\n"
                      "}\n"
                      "@named\n"
                      "struct Widget { var n: Int32 }\n");
    CHECK(f.out.header.find("struct Widget {") != std::string::npos);
    // `$(d.name)` became the struct's name as a string literal.
    CHECK(f.out.source.find("std::string_view(\"Widget\")") != std::string::npos);
}

TEST_CASE("a declaration macro reads multi-arg attributes via d.attribute(name, i)") {
    // §12.6: an attribute can carry more than one argument; the i-th is read
    // with a two-arg `d.attribute("name", i)` (0 = the first).
    SemaEmitFixture f("comptime func mapped(_ d: Decl) -> [Decl] {\n"
                      "    return quote { $d\n"
                      "        func base() -> Int32 { return $(d.attribute(\"mapped\", 0)) }\n"
                      "        func width() -> Int32 { return $(d.attribute(\"mapped\", 1)) }\n"
                      "    }\n"
                      "}\n"
                      "@mapped(64, 16)\n"
                      "struct Bank { var v: Int32 }\n");
    CHECK_FALSE(f.rep.has_errors());
    CHECK(f.out.source.find("return 64;") != std::string::npos);  // arg 0
    CHECK(f.out.source.find("return 16;") != std::string::npos);  // arg 1
    CHECK(f.out.source.find("mapped(") == std::string::npos);     // macro not emitted
}

TEST_CASE("a declaration macro folds a computed value and splices it via $(k)") {
    SemaEmitFixture f("comptime func bump(_ d: Decl) -> [Decl] {\n"
                      "    let k: Int32 = 40 + 2\n"
                      "    return quote { $d  func answer() -> Int32 { return $(k) } }\n"
                      "}\n"
                      "@bump\n"
                      "struct Counter { var n: Int32 }\n");
    // `k` was folded to 42 during expansion, so the computed `$(k)` splice
    // materializes the constant literal into the generated function's body.
    CHECK(f.out.header.find("struct Counter {") != std::string::npos);
    CHECK(f.out.source.find("answer()") != std::string::npos);
    CHECK(f.out.source.find("return 42;") != std::string::npos);
}

TEST_CASE("a declaration macro iterates d.fields in a comptime loop") {
    SemaEmitFixture f("comptime func described(_ d: Decl) -> [Decl] {\n"
                      "    var total: Int32 = 0\n"
                      "    var wide: Int32 = 0\n"
                      "    for fld in d.fields {\n"
                      "        total += 1\n"
                      "        if fld.type.name == \"Int64\" { wide += 1 }\n"
                      "    }\n"
                      "    return quote { $d\n"
                      "        func fieldCount() -> Int32 { return $(total) }\n"
                      "        func wideFieldCount() -> Int32 { return $(wide) }\n"
                      "    }\n"
                      "}\n"
                      "@described\n"
                      "struct Vec3 { var x: Int32  var y: Int64  var z: Int64 }\n");
    // The loop ran over the three fields at fold time: total folded to 3 and the
    // Int64-typed fields (matched via fld.type.name) folded to 2.
    CHECK(f.out.header.find("struct Vec3 {") != std::string::npos);
    CHECK(f.out.source.find("return 3;") != std::string::npos);
    CHECK(f.out.source.find("return 2;") != std::string::npos);
}

TEST_CASE("a declaration macro generates one typed accessor per field") {
    SemaEmitFixture f(
        "comptime func getters(_ d: Decl) -> [Decl] {\n"
        "    var out: [Decl] = quote { $d }\n"
        "    for fld in d.fields {\n"
        "        out += quote {\n"
        "            func $(fld.name + \"_of\")(_ v: $(d.name)) -> $(fld.type) { return "
        "v.$(fld.name) }\n"
        "        }\n"
        "    }\n"
        "    return out\n"
        "}\n"
        "@getters\n"
        "struct Pair { var first: Int32  var second: Int64 }\n");
    // $d kept the struct; the loop appended one reader per field via [Decl] +=,
    // each with a composed name ($(fld.name + "_of")), the struct as a typed
    // parameter ($(d.name)), the field's own return type ($(fld.type)), and a
    // member-name splice in the body (v.$(fld.name)).
    CHECK(f.out.header.find("struct Pair {") != std::string::npos);
    CHECK(f.out.source.find("std::int32_t first_of(const Pair& v)") != std::string::npos);
    CHECK(f.out.source.find("std::int64_t second_of(const Pair& v)") != std::string::npos);
    CHECK(f.out.source.find("return v.first;") != std::string::npos);
    CHECK(f.out.source.find("return v.second;") != std::string::npos);
}

TEST_CASE("gensym names a hygienic helper and an identifier-position splice calls it") {
    SemaEmitFixture f("comptime func seeded(_ d: Decl) -> [Decl] {\n"
                      "    let h = gensym(\"helper\")\n"
                      "    return quote {\n"
                      "        $d\n"
                      "        func $(h)() -> Int32 { return 7 }\n"
                      "        func $(d.name + \"_seed\")() -> Int32 { return $(h)() }\n"
                      "    }\n"
                      "}\n"
                      "@seeded\n"
                      "struct S1 { var a: Int32 }\n"
                      "@seeded\n"
                      "struct S2 { var b: Int32 }\n");
    // Each application names a private helper with a gensym (distinct, no
    // collision) and the public wrapper calls it via `$(h)()` — a String splice
    // in callee position materialized as an identifier reference, not a literal.
    CHECK_FALSE(f.rep.has_errors());
    CHECK(f.out.source.find("std::int32_t __vstr_helper_h0()") != std::string::npos);
    CHECK(f.out.source.find("std::int32_t __vstr_helper_h1()") != std::string::npos);
    CHECK(f.out.source.find("S1_seed()") != std::string::npos);
    CHECK(f.out.source.find("return __vstr_helper_h0();") != std::string::npos);
    CHECK(f.out.source.find("return __vstr_helper_h1();") != std::string::npos);
}

TEST_CASE("a declaration macro reflects on its own attribute's argument") {
    SemaEmitFixture f(
        "comptime func reg(_ d: Decl) -> [Decl] {\n"
        "    let addr: Int32 = if d.hasAttribute(\"reg\") { d.attribute(\"reg\") } else { 0 }\n"
        "    return quote {\n"
        "        $d\n"
        "        func $(d.name + \"_addr\")() -> Int32 { return $(addr) }\n"
        "    }\n"
        "}\n"
        "@reg(0x40)\n"
        "struct Dev { var v: Int32 }\n");
    // At comptime: d.hasAttribute("reg") folded to true, so `addr` took the
    // then-branch and d.attribute("reg") folded the @reg(0x40) argument to 64;
    // `$(addr)` then baked the literal into the generated accessor. The @reg
    // attribute was stripped from the spliced struct (no unknown-attribute
    // error), so the struct still emits cleanly.
    CHECK_FALSE(f.rep.has_errors());
    CHECK(f.out.header.find("struct Dev {") != std::string::npos);
    CHECK(f.out.source.find("Dev_addr()") != std::string::npos);
    CHECK(f.out.source.find("return 64;") != std::string::npos);
}

TEST_CASE("a hand-written extension lowers its methods into the target struct") {
    SemaEmitFixture f("struct Point { var x: Int32 }\n"
                      "extension Point {\n"
                      "    func getX() -> Int32 { return self.x }\n"
                      "}\n"
                      "func use(_ p: Point) -> Int32 { return p.getX() }\n");
    // The extension method is folded into Point and emitted as a member fn
    // (self -> (*this)); the call site resolves and lowers as a member call.
    CHECK_FALSE(f.rep.has_errors());
    CHECK(f.out.header.find("std::int32_t getX()") != std::string::npos);
    CHECK(f.out.header.find("return (*this).x;") != std::string::npos);  // inline method body
    CHECK(f.out.source.find("return p.getX();") != std::string::npos);
}

TEST_CASE("a declaration macro generates self methods via an extension") {
    SemaEmitFixture f(
        "comptime func props(_ d: Decl) -> [Decl] {\n"
        "    var out: [Decl] = quote { $d }\n"
        "    for fld in d.fields {\n"
        "        out += quote {\n"
        "            extension $(d.name) {\n"
        "                func $(fld.name + \"Prop\")() -> $(fld.type) { return self.$(fld.name) }\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    return out\n"
        "}\n"
        "@props\n"
        "struct Vec2 { var dx: Int32  var dy: Int32 }\n");
    // Each generated `extension Vec2 { func <field>Prop() … }` is lowered into
    // Vec2 as a member method reading the field through self.
    CHECK_FALSE(f.rep.has_errors());
    CHECK(f.out.header.find("std::int32_t dxProp()") != std::string::npos);
    CHECK(f.out.header.find("std::int32_t dyProp()") != std::string::npos);
    CHECK(f.out.header.find("return (*this).dx;") != std::string::npos);  // inline method bodies
    CHECK(f.out.header.find("return (*this).dy;") != std::string::npos);
}

TEST_CASE("Vec[T] lowers to std::vector with push / len / index") {
    SemaEmitFixture f("func f() using Alloc -> Int32 {\n"
                      "    var xs: Vec[Int32] = Vec.new()\n"
                      "    xs.push(7)\n"
                      "    return xs[0] + xs.len()\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    CHECK(f.out.source.find("std::vector<std::int32_t> xs = std::vector<std::int32_t>{}")
          != std::string::npos);
    CHECK(f.out.source.find("xs.push_back(7)") != std::string::npos);
    CHECK(f.out.source.find("__vstr::at(xs, 0)") != std::string::npos);
    CHECK(f.out.source.find("static_cast<std::intptr_t>(xs.size())") != std::string::npos);
}

TEST_CASE("a module-less main captures argv and args() reads it") {
    SemaEmitFixture f("func main() -> Int32 {\n"
                      "    with Alloc {\n"
                      "        return args().len()\n"
                      "    }\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    // The entry main takes argc/argv and seeds the runtime; args() reads it.
    CHECK(f.out.source.find("main(int argc, char** argv)") != std::string::npos);
    CHECK(f.out.source.find("__vstr::args_init(argc, argv)") != std::string::npos);
    CHECK(f.out.source.find("__vstr::args()") != std::string::npos);
}

TEST_CASE("readFile / writeFile lower to __vstr file helpers") {
    SemaEmitFixture f("func rt(_ p: Str, _ b: Str) using Fs -> Int {\n"
                      "    if writeFile(p, b) {\n"
                      "        if let s = readFile(p) { return s.len() }\n"
                      "    }\n"
                      "    return -1\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    CHECK(f.out.source.find("__vstr::write_file(p, b)") != std::string::npos);
    CHECK(f.out.source.find("__vstr::read_file(p)") != std::string::npos);
    CHECK(f.out.header.find("std::optional<std::string> read_file(") != std::string::npos);
    CHECK(f.out.header.find("bool write_file(") != std::string::npos);
}

TEST_CASE("print / println lower to std::print / std::println") {
    SemaEmitFixture f("func f(_ s: Str) using Log {\n"
                      "    print(\"hi \")\n"
                      "    println(s)\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    // The argument is a formatting argument, not the format string.
    CHECK(f.out.source.find("std::print(\"{}\", std::string_view(\"hi \"))") != std::string::npos);
    CHECK(f.out.source.find("std::println(\"{}\", s)") != std::string::npos);
}

TEST_CASE("eprint / eprintln lower to std::print / std::println on stderr") {
    SemaEmitFixture f("func f(_ s: Str) using Log {\n"
                      "    eprint(\"err: \")\n"
                      "    eprintln(s)\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    // The stderr pair adds a leading `stderr` stream argument; the text stays a
    // formatting argument.
    CHECK(f.out.source.find("std::print(stderr, \"{}\", std::string_view(\"err: \"))")
          != std::string::npos);
    CHECK(f.out.source.find("std::println(stderr, \"{}\", s)") != std::string::npos);
}

TEST_CASE("Soa[T] lowers to a tuple-of-vectors with scatter push / gather get") {
    SemaEmitFixture f("struct Point { var x: Int32  var y: Int32 }\n"
                      "func build() using Alloc -> Int32 {\n"
                      "    var s: Soa[Point] = Soa.new()\n"
                      "    s.push(Point(x: 1, y: 2))\n"
                      "    return s.get(0).x + s.len()\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    // One column vector per field.
    CHECK(f.out.source.find("std::tuple<std::vector<std::int32_t>, std::vector<std::int32_t>>")
          != std::string::npos);
    // push scatters each field into its column; get gathers a Point back.
    CHECK(f.out.source.find("std::get<0>(__s).push_back(__v.x)") != std::string::npos);
    CHECK(f.out.source.find("std::get<1>(__s).push_back(__v.y)") != std::string::npos);
    CHECK(f.out.source.find(".x = std::get<0>(__s)[__i]") != std::string::npos);
    CHECK(f.out.source.find("static_cast<std::intptr_t>(std::get<0>(s).size())")
          != std::string::npos);
}

TEST_CASE("Soa[T] column(.field) lowers to a std::span over that column, iterable") {
    SemaEmitFixture f("struct Point { var x: Int32  var y: Int32 }\n"
                      "func sumY() using Alloc -> Int32 {\n"
                      "    var s: Soa[Point] = Soa.new()\n"
                      "    s.push(Point(x: 1, y: 2))\n"
                      "    var t: Int32 = 0\n"
                      "    for v in s.column(.y) {\n"
                      "        t = t + v\n"
                      "    }\n"
                      "    return t\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    // .y is column 1; the view is a std::span over that column, iterated by a
    // C++ range-based for.
    CHECK(f.out.source.find("for (auto&& v : std::span{std::get<1>(s)})") != std::string::npos);
}

TEST_CASE("elementwise [N]T arithmetic lowers to __vstr::vec_* helpers") {
    SemaEmitFixture f("func axpy(_ a: [4]Int32, _ x: [4]Int32, _ y: [4]Int32) -> [4]Int32 {\n"
                      "    return a * x + y\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    // a * x + y composes the helpers; each operand stays a std::array<…, 4>.
    CHECK(f.out.source.find("__vstr::vec_add(__vstr::vec_mul(a, x), y)") != std::string::npos);
    CHECK(f.out.header.find("std::array<T, N> vec_mul(") != std::string::npos);
    CHECK(f.out.header.find("std::array<T, N> vec_add(") != std::string::npos);
}

TEST_CASE("Vec[T] get / pop lower to __vstr optional helpers") {
    SemaEmitFixture f("func f() using Alloc -> Int32 {\n"
                      "    var xs: Vec[Int32] = Vec.new()\n"
                      "    xs.push(7)\n"
                      "    let a = xs.get(0) ?? 0\n"
                      "    let b = xs.pop() ?? 0\n"
                      "    return a + b\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    CHECK(f.out.source.find("__vstr::vec_get(xs, 0)") != std::string::npos);
    CHECK(f.out.source.find("__vstr::vec_pop(xs)") != std::string::npos);
    // Both optional-returning helpers are emitted into the prelude.
    CHECK(f.out.header.find("std::optional<typename V::value_type> vec_get(") != std::string::npos);
    CHECK(f.out.header.find("std::optional<typename V::value_type> vec_pop(") != std::string::npos);
}

TEST_CASE("Vec[T] set / clear / for-in lower to index-assign, .clear, range-for") {
    SemaEmitFixture f("func f() using Alloc -> Int32 {\n"
                      "    var xs: Vec[Int32] = Vec.new()\n"
                      "    xs.push(1)\n"
                      "    xs.set(0, 9)\n"
                      "    var total: Int32 = 0\n"
                      "    for x in xs {\n"
                      "        total = total + x\n"
                      "    }\n"
                      "    xs.clear()\n"
                      "    return total\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    CHECK(f.out.source.find("xs[static_cast<std::size_t>(0)] = 9") != std::string::npos);
    CHECK(f.out.source.find("for (auto&& x : xs)") != std::string::npos);
    CHECK(f.out.source.find("xs.clear()") != std::string::npos);
}

TEST_CASE("String lowers to std::string with new / append / len") {
    SemaEmitFixture f("func f(_ who: Str) using Alloc -> Int32 {\n"
                      "    var s: String = String.new()\n"
                      "    s.append(\"hi \")\n"
                      "    s.append(who)\n"
                      "    return s.len()\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    CHECK(f.out.source.find("std::string s = std::string{}") != std::string::npos);
    CHECK(f.out.source.find("s.append(std::string_view(\"hi \"))") != std::string::npos);
    CHECK(f.out.source.find("s.append(who)") != std::string::npos);
    CHECK(f.out.source.find("static_cast<std::intptr_t>(s.size())") != std::string::npos);
}

TEST_CASE("String/Str read-only queries lower to string_view members + str_* helpers") {
    SemaEmitFixture f("func q(_ s: Str) -> Int {\n"
                      "    let n: Int = s.len()\n"
                      "    let e: Bool = s.isEmpty()\n"
                      "    let sub: Str = s.slice(1, n)\n"
                      "    let b: UInt8? = s.byteAt(0)\n"
                      "    let p: Int? = s.find(\".\")\n"
                      "    let c: Bool = s.contains(\"x\")\n"
                      "    let pre: Bool = s.startsWith(\"a\")\n"
                      "    let suf: Bool = s.endsWith(\"z\")\n"
                      "    return n\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    CHECK(f.out.source.find("static_cast<std::intptr_t>(s.size())") != std::string::npos);
    CHECK(f.out.source.find("s.empty()") != std::string::npos);
    CHECK(f.out.source.find("__vstr::str_slice(s, static_cast<std::intptr_t>(1)")
          != std::string::npos);
    CHECK(f.out.source.find("__vstr::str_byte_at(s, static_cast<std::intptr_t>(0))")
          != std::string::npos);
    CHECK(f.out.source.find("__vstr::str_find(s, std::string_view(\".\"))") != std::string::npos);
    CHECK(f.out.source.find("s.contains(std::string_view(\"x\"))") != std::string::npos);
    CHECK(f.out.source.find("s.starts_with(std::string_view(\"a\"))") != std::string::npos);
    CHECK(f.out.source.find("s.ends_with(std::string_view(\"z\"))") != std::string::npos);
}

TEST_CASE("number<->string conversion lowers to __vstr::to_string / parse_int") {
    SemaEmitFixture f("func c(_ n: Int, _ s: Str) using Alloc -> Int {\n"
                      "    let t: String = n.toString()\n"
                      "    return s.toInt() ?? -1\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    CHECK(f.out.source.find("__vstr::to_string(n)") != std::string::npos);
    CHECK(f.out.source.find("(__vstr::parse_int(s)).value_or(-1)") != std::string::npos);
}

TEST_CASE("split lowers to __vstr::split and drives the Vec surface") {
    SemaEmitFixture f("func c(_ s: Str) using Alloc -> Int {\n"
                      "    var t: Int = 0\n"
                      "    for p in s.split(\",\") {\n"
                      "        t = t + p.len()\n"
                      "    }\n"
                      "    return t + s.split(\",\").len()\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    CHECK(f.out.source.find("__vstr::split(s, std::string_view(\",\"))") != std::string::npos);
    // The result is a Vec[Str] (std::vector<std::string_view>): the for-in
    // iterates it and .len() reads .size().
    CHECK(f.out.source.find("for (auto&& p : __vstr::split(s, std::string_view(\",\")))")
          != std::string::npos);
    CHECK(f.out.source.find(
              "static_cast<std::intptr_t>(__vstr::split(s, std::string_view(\",\")).size())")
          != std::string::npos);
}

TEST_CASE("byte/char access lowers to __vstr::char_at / chars / is_* and Char compares") {
    SemaEmitFixture f("func c(_ s: Str) using Alloc -> Int {\n"
                      "    let first: Char = s.charAt(0) ?? ' '\n"
                      "    let isd: Bool = first.isDigit()\n"
                      "    let hit: Bool = first == 'x'\n"
                      "    var n: Int = 0\n"
                      "    for ch in s.chars() {\n"
                      "        if ch.isAlpha() {\n"
                      "            n = n + 1\n"
                      "        }\n"
                      "    }\n"
                      "    return n\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    CHECK(f.out.source.find("__vstr::char_at(s, static_cast<std::intptr_t>(0))")
          != std::string::npos);
    CHECK(f.out.source.find("__vstr::is_digit(first)") != std::string::npos);
    CHECK(f.out.source.find("first == U'x'") != std::string::npos);
    CHECK(f.out.source.find("for (auto&& ch : __vstr::chars(s))") != std::string::npos);
    CHECK(f.out.source.find("__vstr::is_alpha(ch)") != std::string::npos);
}

TEST_CASE("HashMap iteration lowers to __vstr::map_* and for-(k,v) structured binding") {
    SemaEmitFixture f("func it(_ m: HashMap[Str, Int]) using Alloc -> Int {\n"
                      "    var s: Int = 0\n"
                      "    for (k, v) in m.entries() {\n"
                      "        s = s + k.len() + v\n"
                      "    }\n"
                      "    for x in m.values() {\n"
                      "        s = s + x\n"
                      "    }\n"
                      "    return s + m.keys().len()\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    // entries() over a Vec[(K,V)] with a tuple pattern -> a C++ structured
    // binding in the range-for header.
    CHECK(f.out.source.find("for (auto&& [k, v] : __vstr::map_entries(m))") != std::string::npos);
    CHECK(f.out.source.find("for (auto&& x : __vstr::map_values(m))") != std::string::npos);
    CHECK(f.out.source.find("static_cast<std::intptr_t>(__vstr::map_keys(m).size())")
          != std::string::npos);
}

TEST_CASE("HashMap[K, V] lowers to std::unordered_map with set / get / contains / len") {
    SemaEmitFixture f("func f(_ k: Str) using Alloc -> Int32 {\n"
                      "    var m: HashMap[Str, Int32] = HashMap.new()\n"
                      "    m.set(\"a\", 1)\n"
                      "    let has = m.contains(k)\n"
                      "    let n = m.len()\n"
                      "    return (m.get(k) ?? 0) + n\n"
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    CHECK(f.out.source.find("std::unordered_map<std::string_view, std::int32_t> m = "
                            "std::unordered_map<std::string_view, std::int32_t>{}")
          != std::string::npos);
    CHECK(f.out.source.find("m.insert_or_assign(std::string_view(\"a\"), 1)") != std::string::npos);
    CHECK(f.out.source.find("m.contains(k)") != std::string::npos);
    CHECK(f.out.source.find("__vstr::map_get(m, k)") != std::string::npos);
    CHECK(f.out.source.find("static_cast<std::intptr_t>(m.size())") != std::string::npos);
    // The optional-returning lookup helper is emitted into the prelude.
    CHECK(f.out.header.find("std::optional<typename M::mapped_type> map_get(")
          != std::string::npos);
}

TEST_CASE("StrConst flowing into a String slot is wrapped in std::string(...)") {
    SemaEmitFixture f("func g(_ x: String) -> Int32 { return 0 }\n"
                      "struct Named { var label: String }\n"
                      "func f() -> String {\n"
                      "    var s: String = \"a\"\n"               // let init
                      "    var n: Named = Named(label: \"b\")\n"  // struct field
                      "    var k: Int32 = g(\"c\")\n"             // call arg
                      "    return \"d\"\n"                        // return
                      "}\n");
    CHECK_FALSE(f.rep.has_errors());
    // Each StrConst→String site wraps the string_view in an explicit
    // std::string ctor (the implicit conversion doesn't exist).
    CHECK(f.out.source.find("std::string s = std::string(std::string_view(\"a\"))")
          != std::string::npos);
    CHECK(f.out.source.find(".label = std::string(std::string_view(\"b\"))") != std::string::npos);
    CHECK(f.out.source.find("g(std::string(std::string_view(\"c\")))") != std::string::npos);
    CHECK(f.out.source.find("return std::string(std::string_view(\"d\"))") != std::string::npos);
}

// ---- §5/§18.4 split(at:) partition primitive ------------------------------

TEST_CASE("split(at:) lowers to __vstr::split_at and destructures to auto [lo, hi]") {
    SemaEmitFixture f("func f(_ s: MutSpan[Int32], _ k: Int) -> Int32 {\n"
                      "    let (lo, hi) = s.split(at: k)\n"
                      "    return lo.count + hi.count\n"
                      "}\n");
    CHECK(f.out.header.find("split_at(std::span<T> s, std::intptr_t at)") != std::string::npos);
    CHECK(f.out.source.find("auto [lo, hi] = __vstr::split_at(s, static_cast<std::intptr_t>(k))")
          != std::string::npos);
}

// ---- §5/§18.4 chunks(of:) partition primitive -----------------------------

TEST_CASE("chunks(of:) lowers to a __vstr::Chunks iterator in a for-loop") {
    SemaEmitFixture f("func f(_ s: MutSpan[Int32], _ n: Int) {\n"
                      "    for chunk in s.chunks(of: n) {\n"
                      "        var i = 0\n"
                      "        while i < chunk.count {\n"
                      "            chunk[i] = chunk[i] * 2\n"
                      "            i = i + 1\n"
                      "        }\n"
                      "    }\n"
                      "}\n");
    CHECK(f.out.header.find("struct Chunks {") != std::string::npos);
    CHECK(f.out.source.find("__vstr::Chunks{s, static_cast<std::size_t>(n)}") != std::string::npos);
}

TEST_CASE("a chunks result used as a value lowers .count to count() and indexes it") {
    SemaEmitFixture f("func g(_ s: Span[Int32], _ n: Int) -> Int32 {\n"
                      "    let cs = s.chunks(of: n)\n"
                      "    let c = cs[0]\n"
                      "    return cs.count + c.count\n"
                      "}\n");
    // The Chunks struct gains the first-class accessors in the runtime header.
    CHECK(f.out.header.find("count() const") != std::string::npos);
    CHECK(f.out.header.find("operator[](std::size_t i) const") != std::string::npos);
    // `.count` on the ChunkIter value lowers to count(); indexing casts.
    CHECK(f.out.source.find("(cs).count()") != std::string::npos);
    CHECK(f.out.source.find("__vstr::at(cs, ") != std::string::npos);
}

TEST_CASE("binary operands are parenthesized where C++ precedence would regroup them") {
    // §17.7 binds `&`/`^`/`|` tighter than the comparisons; C++ does the
    // opposite, so the emitter must parenthesize (F7). Where the two tables
    // agree, the output stays unparenthesized.
    SemaEmitFixture f("func t(_ x: UInt64, _ m: UInt64) -> Bool {\n"
                      "    return x & m != 0 || x ^ m == m\n"
                      "}\n"
                      "func r(_ a: UInt64, _ b: UInt64) -> Bool {\n"
                      "    return a == b | 1\n"
                      "}\n"
                      "func k(_ a: Int32, _ b: Int32) -> Int32 {\n"
                      "    return a + b * 2 << 1\n"
                      "}\n");
    CHECK(f.out.source.find("return (x & m) != 0 || (x ^ m) == m;") != std::string::npos);
    CHECK(f.out.source.find("return a == (b | 1);") != std::string::npos);
    // A shift is a prelude call (§4 amount check), so it needs no parentheses.
    CHECK(f.out.source.find("return __vstr::shl(__vstr::add(a, __vstr::mul(b, __vstr::wlit(2))), 1);")
          != std::string::npos);
}

TEST_CASE("@extern functions pass read parameters by value (Tier C)") {
    // §15: an `@extern(conv)` item follows the foreign ABI, so a scalar
    // argument travels in a register, not by address (F8). Declarations and
    // definitions agree; inout stays a reference; ordinary functions keep
    // the Tier V `const T&` form.
    SemaEmitFixture f("struct Frame { var x0: UInt64 }\n"
                      "@extern(\"C\") @symbol(\"k_put\") func put(_ c: UInt8, _ port: UInt64)\n"
                      "@extern(\"C\") @symbol(\"k_enter\") func enter(_ f: inout Frame)\n"
                      "@extern(\"C\") @symbol(\"k_entry\")\n"
                      "func entry(_ id: UInt64) -> UInt64 { return id }\n"
                      "func plain(_ a: UInt64) -> UInt64 { return a }\n");
    CHECK(f.out.header.find("void put(std::uint8_t c, std::uint64_t port) asm(\"k_put\");")
          != std::string::npos);
    CHECK(f.out.header.find("void enter(Frame& f) asm(\"k_enter\");") != std::string::npos);
    CHECK(f.out.source.find("std::uint64_t entry(std::uint64_t id) {") != std::string::npos);
    CHECK(f.out.source.find("std::uint64_t plain(const std::uint64_t& a) {")
          != std::string::npos);
}

TEST_CASE("a Unit-returning throws function always returns its success value (F9b)") {
    // std::expected<void, E>: falling off the end is UB, a bare `return;` is
    // ill-formed, and `*r` is void (no binding, no `std::optional{*r}`).
    SemaEmitFixture f("enum No {\n    case dead\n}\n"
                      "func check(_ x: Int32) throws(No) {\n"
                      "    if x < 0 { throw No.dead }\n"
                      "    if x == 0 { return }\n"
                      "}\n"
                      "func use(_ x: Int32) throws(No) -> Int32 {\n"
                      "    try check(x)\n"
                      "    try? check(x)\n"
                      "    return x\n"
                      "}\n");
    CHECK(f.out.source.find("if (x == 0) { return {};") != std::string::npos);
    CHECK(f.out.source.find("    return {};\n}") != std::string::npos);
    CHECK(f.out.source.find("auto __vstr_t0 = *") == std::string::npos);
    CHECK(f.out.source.find("    *__vstr_t0_r;") != std::string::npos);
    CHECK(f.out.source.find("std::optional<std::monostate>{std::in_place}") != std::string::npos);
}

TEST_CASE("a -> Never function is declared [[noreturn]] (F9)") {
    SemaEmitFixture f("func halt() -> Never { while true { } }\n"
                      "func g() -> Int32 { halt() }\n");
    CHECK(f.out.header.find("[[noreturn]] __vstr::Never halt();") != std::string::npos);
    CHECK(f.out.header.find("[[nodiscard]] std::int32_t g();") != std::string::npos);
}

TEST_CASE("asm lowers to GCC/Clang inline asm (§14.4)") {
    SemaEmitFixture f("func named(_ x: UInt64) using Asm -> UInt64 {\n"
                      "    var r: UInt64 = 0\n"
                      "    asm(volatile: false, in: [x], out: [r], clobbers: [\"cc\"]) {\n"
                      "        \"adds {r}, {x}, #1 // 100%\"\n"
                      "        \"ld1 {{v0.16b}}, [{x}]\"\n"
                      "    }\n"
                      "    return r\n"
                      "}\n"
                      "func pinned(_ n: UInt64, _ a: UInt64) using Asm -> UInt64 {\n"
                      "    var r: UInt64 = 0\n"
                      "    asm(in: [\"x8\": n, \"x0\": a], out: [\"x0\": r]) { \"svc #0\" }\n"
                      "    return r\n"
                      "}\n"
                      "func bump(_ n: inout UInt64) using Asm {\n"
                      "    asm(inout: [n]) { \"add {n}, {n}, #1\" }\n"
                      "}\n"
                      "@naked\n"
                      "func entry() using Asm -> Never {\n"
                      "    asm { \"b entry\" }\n"
                      "}\n");
    CHECK(f.out.source.find("__asm__(\"adds %[r], %[x], #1 // 100%%\\n\\tld1 {v0.16b}, [%[x]]\" : "
                            "[r] \"=&r\"(r) : [x] \"r\"(static_cast<std::uint64_t>(x)) : \"cc\");")
          != std::string::npos);
    CHECK(f.out.source.find("register std::uint64_t __vstr_asm_x8 __asm__(\"x8\") = n;")
          != std::string::npos);
    CHECK(f.out.source.find("register std::uint64_t __vstr_asm_x0 __asm__(\"x0\") = a;")
          != std::string::npos);
    CHECK(f.out.source.find("__asm__ volatile(\"svc #0\" : \"+r\"(__vstr_asm_x0) : "
                            "\"r\"(__vstr_asm_x8));")
          != std::string::npos);
    CHECK(f.out.source.find("r = __vstr_asm_x0;") != std::string::npos);
    CHECK(f.out.source.find("__asm__ volatile(\"add %[n], %[n], #1\" : [n] \"+r\"(n));")
          != std::string::npos);
    CHECK(f.out.header.find("[[gnu::naked]] [[noreturn]] __vstr::Never entry();") != std::string::npos);
    CHECK(f.out.source.find("__asm__ volatile(\"b entry\");") != std::string::npos);
}

TEST_CASE("the Sysreg table's gated writes get the post-write barrier (F4)") {
    SemaEmitFixture f("func f(_ v: UInt64) using Asm {\n"
                      "    Sysreg.cpacr_el1.write(v)\n"
                      "    Sysreg.icc_igrpen1_el1.write(1)\n"
                      "    Sysreg.icc_eoir1_el1.write(v)\n"
                      "}\n");
    CHECK(f.out.source.find("__vstr::sysreg::write_cpacr_el1(v);") != std::string::npos);
    CHECK(f.out.source.find("__vstr::sysreg::write_icc_igrpen1_el1(1);") != std::string::npos);
    CHECK(f.out.source.find("__vstr::sysreg::icc_eoir1_el1.write(v);") != std::string::npos);
    CHECK(f.out.header.find("inline void write_icc_sre_el1(std::uint64_t v) noexcept {")
          != std::string::npos);
}

TEST_CASE("p.address and @align on a static lower to C++ (F6)") {
    SemaEmitFixture f("@align(4096) @noinit static l1: [512]UInt64\n"
                      "func base() -> UInt64 {\n    return (&l1).address\n}\n");
    CHECK(f.out.header.find("alignas(4096) inline std::array<std::uint64_t, 512> l1;")
          != std::string::npos);
    CHECK(f.out.source.find("static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>((&l1)))")
          != std::string::npos);
}

TEST_CASE("@extern functions have C linkage (F21)") {
    SemaEmitFixture f("@extern(\"C\") func ext_plain(_ x: UInt64) -> UInt64\n"
                      "@extern(\"C\") @symbol(\"named\") func extNamed(_ x: UInt64)\n");
    CHECK(f.out.header.find("extern \"C\" [[nodiscard]] std::uint64_t ext_plain(std::uint64_t x);")
          != std::string::npos);
    CHECK(f.out.header.find("extern \"C\" void extNamed(std::uint64_t x) asm(\"named\");")
          != std::string::npos);
}

TEST_CASE("Str.bytes() is a Span[UInt8] view, no allocation (§18.6)") {
    SemaEmitFixture f("func n(_ s: Str) -> Int { return s.bytes().count }\n");
    CHECK(f.out.source.find("std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(")
          != std::string::npos);
}

TEST_CASE("hosted compilerFence is a full compiler barrier, not a signal fence") {
    SemaEmitFixture f("func f() using Asm { compilerFence(.seqCst) }\n");
    CHECK(f.out.header.find("__asm__ volatile(\"\" ::: \"memory\");") != std::string::npos);
    CHECK(f.out.header.find("std::atomic_signal_fence(ord)") == std::string::npos);
}

TEST_CASE("a Vestra memcpy replaces the builtin (Annex §15.4)") {
    SemaEmitFixture f("@extern(\"C\") @symbol(\"memcpy\")\n"
                      "func memcpy(_ d: MutPtr[UInt8], _ s: Ptr[UInt8], _ n: Int) using RawMemory { }\n"
                      "func use(_ d: MutPtr[UInt8], _ s: Ptr[UInt8]) using RawMemory { memcpy(d, s, 4) }\n");
    CHECK(f.out.source.find("    memcpy(d, s, 4);") != std::string::npos);
    CHECK(f.out.source.find("__builtin_memcpy") == std::string::npos);
}

TEST_CASE("without a Vestra memcpy, the builtin lowers to __builtin_memcpy") {
    SemaEmitFixture f("func use(_ d: MutPtr[UInt8], _ s: Ptr[UInt8]) using RawMemory { memcpy(d, s, 4) }\n");
    CHECK(f.out.source.find("__builtin_memcpy(d, s, static_cast<std::size_t>(4))") != std::string::npos);
}

TEST_CASE("§19.9 effectful arguments and operands evaluate left to right through lr") {
    SemaEmitFixture f("func g(_ x: Int32) -> Int32 { return x }\n"
                      "func three(_ a: Int32, _ b: Int32, _ c: Int32) -> Int32 { return a }\n"
                      "func use(_ n: Int32) -> Int32 {\n"
                      "    let a = three(g(1), g(2), n)\n"
                      "    let b = three(g(1), n, n)\n"
                      "    return a + g(n) * g(3)\n"
                      "}\n");
    CHECK(f.out.source.find("auto a = __vstr::lr{[&](auto&&... __a) -> decltype(auto) { return "
                            "three(static_cast<decltype(__a)&&>(__a)...); }, g(1), g(2), n}.r();")
          != std::string::npos);
    // One argument that can do something needs no ordering.
    CHECK(f.out.source.find("auto b = three(g(1), n, n);") != std::string::npos);
    CHECK(f.out.source.find("__vstr::add(a, __vstr::lr{[&](auto&&... __a) -> decltype(auto) { "
                            "return __vstr::mul(static_cast<decltype(__a)&&>(__a)...); }, g(n), "
                            "g(3)}.r())")
          != std::string::npos);
}
