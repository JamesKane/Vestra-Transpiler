// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 James Kane

#include "vestra/diag/diagnostic.hpp"
#include "vestra/diag/source_manager.hpp"
#include "vestra/lex/lexer.hpp"
#include "vestra/parse/parser.hpp"
#include "vestra/sema/resolver.hpp"
#include "vestra/sema/types.hpp"

#include <doctest/doctest.h>

#include <string>
#include <string_view>

namespace {

// Helper: lex+parse+sema-check `source`, return how many errors the reporter
// accumulated. `unit` is held inside the call; we only care about the count.
std::size_t check_errors(std::string source) {
    vestra::diag::SourceManager sm;
    vestra::diag::DiagnosticReporter rep(sm);
    auto fid = sm.add_in_memory("<test>", std::move(source));
    vestra::lex::Lexer lex(sm, fid, rep);
    auto tokens = lex.tokenize();
    vestra::parse::Parser p(tokens, rep);
    auto unit = p.parse_unit();
    if (rep.has_errors()) {
        return rep.error_count();
    }
    vestra::sema::expand_declaration_macros(unit, rep);  // §12.4
    vestra::sema::fold_extensions(unit);                 // §5
    vestra::sema::TypeArena arena;
    vestra::sema::Resolver res(unit, arena, rep);
    res.resolve();
    return rep.error_count();
}

// Helper: as above but also returns the first error message text — useful for
// asserting on specific diagnostics.
struct CheckResult {
    std::size_t error_count = 0;
    std::string first_message;
};

CheckResult check_detail(std::string source) {
    vestra::diag::SourceManager sm;
    vestra::diag::DiagnosticReporter rep(sm);
    auto fid = sm.add_in_memory("<test>", std::move(source));
    vestra::lex::Lexer lex(sm, fid, rep);
    auto tokens = lex.tokenize();
    vestra::parse::Parser p(tokens, rep);
    auto unit = p.parse_unit();
    if (!rep.has_errors()) {
        vestra::sema::expand_declaration_macros(unit, rep);  // §12.4
        vestra::sema::fold_extensions(unit);                 // §5
        vestra::sema::TypeArena arena;
        vestra::sema::Resolver res(unit, arena, rep);
        res.resolve();
    }
    CheckResult cr;
    cr.error_count = rep.error_count();
    if (!rep.diagnostics().empty()) {
        cr.first_message = rep.diagnostics().front().message;
    }
    return cr;
}

// As above, but supplies a TargetContext so wide-atomic + lock-free
// pointer-swap sites can exercise the §14.9.4 feature gate.
CheckResult check_detail_target(std::string source, vestra::sema::TargetContext target) {
    vestra::diag::SourceManager sm;
    vestra::diag::DiagnosticReporter rep(sm);
    auto fid = sm.add_in_memory("<test>", std::move(source));
    vestra::lex::Lexer lex(sm, fid, rep);
    auto tokens = lex.tokenize();
    vestra::parse::Parser p(tokens, rep);
    auto unit = p.parse_unit();
    if (!rep.has_errors()) {
        vestra::sema::TypeArena arena;
        vestra::sema::Resolver res(unit, arena, rep, {}, std::move(target));
        res.resolve();
    }
    CheckResult cr;
    cr.error_count = rep.error_count();
    if (!rep.diagnostics().empty()) {
        cr.first_message = rep.diagnostics().front().message;
    }
    return cr;
}

// Helper: collect diagnostic messages of a given severity. Used by the
// §8 dead-arm warning tests so a test can assert on warnings without
// being thrown off by ordering relative to errors.
std::vector<std::string> collect_messages(std::string source, vestra::diag::Severity sev) {
    vestra::diag::SourceManager sm;
    vestra::diag::DiagnosticReporter rep(sm);
    auto fid = sm.add_in_memory("<test>", std::move(source));
    vestra::lex::Lexer lex(sm, fid, rep);
    auto tokens = lex.tokenize();
    vestra::parse::Parser p(tokens, rep);
    auto unit = p.parse_unit();
    if (!rep.has_errors()) {
        vestra::sema::TypeArena arena;
        vestra::sema::Resolver res(unit, arena, rep);
        res.resolve();
    }
    std::vector<std::string> out;
    for (const auto& d : rep.diagnostics()) {
        if (d.severity == sev) {
            out.push_back(d.message);
        }
    }
    return out;
}

}  // namespace

TEST_CASE("a clean program produces no sema errors") {
    CHECK(check_errors("func square(_ x: Int32) -> Int32 { return x * x }\n"
                       "func main() -> Int32 { return square(7) }\n")
          == 0);
}

TEST_CASE("undefined name is reported") {
    auto r = check_detail("func main() -> Int32 { return missing }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("undefined name 'missing'") != std::string::npos);
}

TEST_CASE("duplicate top-level definition is reported with a note") {
    auto r = check_detail("func foo() -> Int { return 1 }\n"
                          "func foo() -> Int { return 2 }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("duplicate definition of 'foo'") != std::string::npos);
}

TEST_CASE("binary operator with mismatched operand types") {
    auto r = check_detail("func bad() -> Bool {\n"
                          "    let a: Int32 = 0\n"
                          "    let b: Int64 = 0\n"
                          "    return a == b\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("different types") != std::string::npos);
}

TEST_CASE("wrong argument count to a call is reported") {
    auto r = check_detail("func one(_ x: Int) -> Int { return x }\n"
                          "func main() -> Int { return one(1, 2) }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("expects 1 argument") != std::string::npos);
}

TEST_CASE("argument type mismatch is reported") {
    auto r = check_detail("func need_bool(_ b: Bool) -> Bool { return b }\n"
                          "func main() -> Bool {\n"
                          "    let i: Int32 = 0\n"
                          "    return need_bool(i)\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("does not match parameter type") != std::string::npos);
}

TEST_CASE("function return type mismatch is reported") {
    auto r = check_detail("func f() -> Int32 {\n"
                          "    let b: Bool = true\n"
                          "    return b\n"
                          "}\n");
    CHECK(r.error_count >= 1);
}

TEST_CASE("integer literal adapts to its annotated type (no error)") {
    // Without bidirectional checking this would fail: `42` would be `Int` and
    // not match `Int32`.
    CHECK(check_errors("const X: Int32 = 42\n") == 0);
    CHECK(check_errors("func f() -> Int32 { return 42 }\n") == 0);
    CHECK(check_errors("func add(_ x: Int32, _ y: Int32) -> Int32 { return x + y }\n"
                       "func main() -> Int32 { return add(1, 2) }\n")
          == 0);
}

TEST_CASE("logical operators require Bool") {
    auto r = check_detail("func bad() -> Bool {\n"
                          "    let i: Int32 = 0\n"
                          "    return i && i\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("require Bool operands") != std::string::npos);
}

TEST_CASE("while condition must be Bool") {
    auto r = check_detail("func bad() {\n"
                          "    var n: Int32 = 0\n"
                          "    while n {\n"
                          "        n = n + 1\n"
                          "    }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("while condition must be Bool") != std::string::npos);
}

TEST_CASE("if condition must be Bool") {
    auto r = check_detail("func bad() -> Int32 {\n"
                          "    let n: Int32 = 0\n"
                          "    return if n { 1 } else { 0 }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("if condition must be Bool") != std::string::npos);
}

TEST_CASE("nominal struct types resolve and pass through funcs") {
    CHECK(check_errors("struct Point { var x: Int32; var y: Int32 }\n"
                       "func id(_ p: Point) -> Point { return p }\n")
          == 0);
}

TEST_CASE("unknown type in an annotation is reported") {
    auto r = check_detail("const X: NoSuchType = 0\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("unknown type 'NoSuchType'") != std::string::npos);
}

// ---- Member access ----------------------------------------------------------

TEST_CASE("struct field access types correctly") {
    CHECK(check_errors("struct Point { var x: Int32; var y: Int32 }\n"
                       "func sum(_ p: Point) -> Int32 { return p.x + p.y }\n")
          == 0);
}

TEST_CASE("unknown field on a struct is reported") {
    auto r = check_detail("struct Point { var x: Int32 }\n"
                          "func bad(_ p: Point) -> Int32 { return p.zzz }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("no field or method 'zzz'") != std::string::npos);
}

TEST_CASE("embed flattens fields into the enclosing struct") {
    CHECK(check_errors("struct Inner { var v: Int32 }\n"
                       "struct Outer { embed inner: Inner; var w: Int32 }\n"
                       "func sum(_ o: Outer) -> Int32 { return o.v + o.w }\n")
          == 0);
}

// ---- Struct construction ----------------------------------------------------

TEST_CASE("struct construction with labeled fields") {
    CHECK(check_errors("struct Point { var x: Int32; var y: Int32 }\n"
                       "func make() -> Point { return Point(x: 1, y: 2) }\n")
          == 0);
}

TEST_CASE("struct construction missing a field is reported") {
    auto r = check_detail("struct Point { var x: Int32; var y: Int32 }\n"
                          "func bad() -> Point { return Point(x: 1) }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("missing field 'y'") != std::string::npos);
}

TEST_CASE("struct construction with the wrong field name is reported") {
    auto r = check_detail("struct Point { var x: Int32; var y: Int32 }\n"
                          "func bad() -> Point { return Point(x: 1, z: 2) }\n");
    CHECK(r.error_count >= 1);
}

// ---- Enum case construction -------------------------------------------------

TEST_CASE("enum case construction via Color.red") {
    CHECK(check_errors("enum Color { case red; case green; case blue }\n"
                       "func ok() -> Color { return Color.red }\n")
          == 0);
}

TEST_CASE("leading-dot enum case resolves against expected type") {
    CHECK(check_errors("enum Color { case red; case green; case blue }\n"
                       "func ok() -> Color { return .green }\n")
          == 0);
}

TEST_CASE("unknown enum case is reported") {
    auto r = check_detail("enum Color { case red; case green }\n"
                          "func bad() -> Color { return Color.purple }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("no case 'purple'") != std::string::npos);
}

TEST_CASE("leading-dot without expected enum is reported") {
    auto r = check_detail("func bad() -> Int { return .red }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("no contextual type") != std::string::npos);
}

// ---- Match ------------------------------------------------------------------

TEST_CASE("match over a bare enum is well-formed when exhaustive") {
    CHECK(check_errors("enum Color { case red; case green; case blue }\n"
                       "func channel(_ c: Color) -> Int32 {\n"
                       "    return match c { case .red: 1 case .green: 2 case .blue: 3 }\n"
                       "}\n")
          == 0);
}

TEST_CASE("non-exhaustive match over an enum is reported") {
    auto r = check_detail("enum Color { case red; case green; case blue }\n"
                          "func bad(_ c: Color) -> Int32 {\n"
                          "    return match c { case .red: 1 case .green: 2 }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("not exhaustive") != std::string::npos);
}

TEST_CASE("match with a default arm avoids the exhaustiveness check") {
    CHECK(check_errors("enum Color { case red; case green; case blue }\n"
                       "func ok(_ c: Color) -> Int32 {\n"
                       "    return match c { case .red: 1 default: 0 }\n"
                       "}\n")
          == 0);
}

TEST_CASE("match arms with mismatched result types are reported") {
    auto r = check_detail("enum Color { case red; case green }\n"
                          "func bad(_ c: Color) -> Bool {\n"
                          "    return match c { case .red: true case .green: 1 }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
}

// ---- §4 string lattice (StrConst -> Str -> String) -------------------------

TEST_CASE("a string literal is assignable to a String binding") {
    CHECK(check_errors("func f() -> String {\n"
                       "    let s: String = \"hi\"\n"
                       "    return s\n"
                       "}\n")
          == 0);
}

TEST_CASE("a string literal is assignable to a Str binding") {
    CHECK(check_errors("func f() -> Str {\n"
                       "    let s: Str = \"hi\"\n"
                       "    return s\n"
                       "}\n")
          == 0);
}

TEST_CASE("a Str widens to a String but not the reverse") {
    CHECK(check_errors("func widen(_ v: Str) -> String { return v }\n") == 0);
    auto r = check_detail("func narrow(_ v: String) -> Str { return v }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("String") != std::string::npos);
}

TEST_CASE("an owned String read-borrows as a Str at a call argument") {
    // §18.5: an owned String flows into a Str parameter (the borrow lives only
    // for the call), so `take(owned)` and `s.append(owned)` both check clean.
    CHECK(check_errors("func take(_ v: Str) -> Int32 { return 0 }\n"
                       "func f(_ owned: String) -> Int32 { return take(owned) }\n")
          == 0);
    CHECK(check_errors("func f(_ owned: String) using Alloc -> Int {\n"
                       "    var s: String = \"\"\n"
                       "    s.append(owned)\n"
                       "    return s.len()\n"
                       "}\n")
          == 0);
}

TEST_CASE("String does not read-borrow as Str at a binding or return") {
    // The read-borrow relaxation is scoped to call arguments; binding a Str to
    // an owned String (or returning one) would dangle, so both still error.
    CHECK(check_errors("func f(_ owned: String) -> Int32 {\n"
                       "    let v: Str = owned\n"
                       "    return 0\n"
                       "}\n")
          >= 1);
    CHECK(check_errors("func f(_ owned: String) -> Str { return owned }\n") >= 1);
}

TEST_CASE("string-literal patterns match a string scrutinee") {
    CHECK(check_errors("func classify(_ s: Str) -> Int32 {\n"
                       "    return match s {\n"
                       "        case \"yes\": 1\n"
                       "        case \"no\": 0\n"
                       "        default: -1\n"
                       "    }\n"
                       "}\n")
          == 0);
}

TEST_CASE("string-literal patterns match a String scrutinee too") {
    CHECK(check_errors("func classify(_ s: String) -> Int32 {\n"
                       "    return match s {\n"
                       "        case \"yes\": 1\n"
                       "        default: -1\n"
                       "    }\n"
                       "}\n")
          == 0);
}

// ---- §18.5 String/Str read-only queries -----------------------------------

TEST_CASE("the read-only query surface type-checks on a Str") {
    // len/isEmpty/slice/byteAt/find/contains/startsWith/endsWith are all
    // synthesized on a borrowed Str view, returning Int / Bool / Str / UInt8? /
    // Int? respectively.
    CHECK(check_errors("func q(_ s: Str) -> Int {\n"
                       "    let n: Int = s.len()\n"
                       "    let e: Bool = s.isEmpty()\n"
                       "    let sub: Str = s.slice(0, n)\n"
                       "    let b: UInt8? = s.byteAt(0)\n"
                       "    let p: Int? = s.find(\".\")\n"
                       "    let c: Bool = s.contains(\"x\")\n"
                       "    let pre: Bool = s.startsWith(\"a\")\n"
                       "    let suf: Bool = s.endsWith(\"z\")\n"
                       "    return n\n"
                       "}\n")
          == 0);
}

TEST_CASE("the read-only query surface type-checks on an owned String") {
    // The same methods are shared with the owned String receiver.
    CHECK(check_errors("func q(_ s: String) -> Bool {\n"
                       "    let n: Int = s.len()\n"
                       "    let sub: Str = s.slice(1, n)\n"
                       "    let b: UInt8? = s.byteAt(0)\n"
                       "    return s.contains(\"x\") && s.startsWith(\"a\")\n"
                       "}\n")
          == 0);
}

TEST_CASE("a query needle must be a Str, not another type") {
    // contains/find/startsWith/endsWith take a Str needle; an Int arg is a typed
    // mismatch.
    auto r = check_detail("func q(_ s: Str) -> Bool { return s.contains(5) }\n");
    CHECK(r.error_count >= 1);
}

TEST_CASE("byteAt yields a UInt8 optional, not a bare byte") {
    // The result is `UInt8?` — binding it to a non-optional UInt8 is an error,
    // confirming the optional wrapping reached the binding.
    auto r = check_detail("func q(_ s: Str) -> Int {\n"
                          "    let b: UInt8 = s.byteAt(0)\n"
                          "    return 0\n"
                          "}\n");
    CHECK(r.error_count >= 1);
}

TEST_CASE("toString renders numeric primitives to an owned String") {
    // Synthesized on the numeric primitives; the result is an owned String.
    // (The Alloc gate is enforced in the capability phase — see capability_test.)
    CHECK(check_errors("func r(_ n: Int) using Alloc -> String { return n.toString() }\n"
                       "func r32(_ n: Int32) using Alloc -> String { return n.toString() }\n"
                       "func rf(_ x: Float64) using Alloc -> String { return x.toString() }\n")
          == 0);
    // The 128-bit kinds are excluded (no portable __int128 formatter yet), so
    // toString is not synthesized on them.
    auto r = check_detail("func r(_ n: Int128) using Alloc -> String { return n.toString() }\n");
    CHECK(r.error_count >= 1);
}

TEST_CASE("toInt parses a string to an Int optional") {
    // Synthesized on Str / String; the result is `Int?` (nil on a bad parse).
    CHECK(check_errors("func p(_ s: Str) -> Int { return s.toInt() ?? -1 }\n") == 0);
    CHECK(check_errors("func p(_ s: String) -> Int { return s.toInt() ?? -1 }\n") == 0);
    // The result is an optional, not a bare Int — binding to Int errors.
    auto r = check_detail("func p(_ s: Str) -> Int {\n"
                          "    let n: Int = s.toInt()\n"
                          "    return n\n"
                          "}\n");
    CHECK(r.error_count >= 1);
}

TEST_CASE("split yields a Vec[Str] usable through the Vec surface") {
    // split(sep) -> Vec[Str]; the result drives for-in, len, and get.
    CHECK(check_errors("func n(_ s: Str) using Alloc -> Int { return s.split(\",\").len() }\n")
          == 0);
    CHECK(check_errors("func f(_ s: Str) using Alloc -> Str {\n"
                       "    let parts: Vec[Str] = s.split(\",\")\n"
                       "    return parts.get(0) ?? \"\"\n"
                       "}\n")
          == 0);
    CHECK(check_errors("func each(_ s: Str) using Alloc -> Int {\n"
                       "    var c: Int = 0\n"
                       "    for p in s.split(\",\") {\n"
                       "        c = c + p.len()\n"
                       "    }\n"
                       "    return c\n"
                       "}\n")
          == 0);
    // A non-Str separator is a typed mismatch.
    auto r = check_detail("func n(_ s: Str) using Alloc -> Int { return s.split(5).len() }\n");
    CHECK(r.error_count >= 1);
}

TEST_CASE("charAt yields a Char optional and chars a Vec[Char]") {
    // charAt(i) -> Char? (no alloc); chars() -> Vec[Char] for for-in scanning.
    CHECK(check_errors("func f(_ s: Str) -> Char { return s.charAt(0) ?? ' ' }\n") == 0);
    CHECK(check_errors("func n(_ s: Str) using Alloc -> Int {\n"
                       "    var c: Int = 0\n"
                       "    for ch in s.chars() {\n"
                       "        c = c + 1\n"
                       "    }\n"
                       "    return c\n"
                       "}\n")
          == 0);
    // charAt's result is an optional, not a bare Char — binding to Char errors.
    auto r = check_detail("func f(_ s: Str) -> Int {\n"
                          "    let c: Char = s.charAt(0)\n"
                          "    return 0\n"
                          "}\n");
    CHECK(r.error_count >= 1);
}

TEST_CASE("Char ASCII classifiers type-check and compare against char literals") {
    // isDigit/isAlpha/isAlnum/isSpace on a Char -> Bool; `c == 'x'` is Char==Char.
    CHECK(check_errors("func f(_ s: Str) -> Bool {\n"
                       "    let c: Char = s.charAt(0) ?? ' '\n"
                       "    return c.isDigit() || c.isAlpha() || c.isAlnum()\n"
                       "          || c.isSpace() || c == 'x'\n"
                       "}\n")
          == 0);
    // The classifiers are Char-only — a non-existent method still errors, and a
    // numeric receiver doesn't get them.
    auto r = check_detail("func f(_ n: Int) -> Bool { return n.isDigit() }\n");
    CHECK(r.error_count >= 1);
}

TEST_CASE("HashMap iteration yields Vec[K] / Vec[V] / Vec[(K,V)]") {
    // keys/values return single-element Vecs; entries returns a Vec of 2-tuples
    // destructurable in for-in.
    CHECK(check_errors("func ks(_ m: HashMap[Str, Int]) using Alloc -> Int {\n"
                       "    return m.keys().len()\n"
                       "}\n")
          == 0);
    CHECK(check_errors("func vs(_ m: HashMap[Str, Int]) using Alloc -> Int {\n"
                       "    var s: Int = 0\n"
                       "    for x in m.values() {\n"
                       "        s = s + x\n"
                       "    }\n"
                       "    return s\n"
                       "}\n")
          == 0);
    CHECK(check_errors("func es(_ m: HashMap[Str, Int]) using Alloc -> Int {\n"
                       "    var s: Int = 0\n"
                       "    for (key, val) in m.entries() {\n"
                       "        s = s + key.len() + val\n"
                       "    }\n"
                       "    return s\n"
                       "}\n")
          == 0);
}

// ---- §9 Optional ----------------------------------------------------------

TEST_CASE("nil is assignable to any Optional<T> slot") {
    CHECK(check_errors("func mk() -> Int32? { return nil }\n") == 0);
}

TEST_CASE("a T value is assignable to a T? slot (implicit some)") {
    CHECK(check_errors("func mk() -> Int32? { return 7 }\n") == 0);
}

TEST_CASE("?? requires an Optional left operand") {
    auto r = check_detail("func bad(_ x: Int32) -> Int32 { return x ?? 0 }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("Optional") != std::string::npos);
}

TEST_CASE("?? yields the wrapped T type") {
    CHECK(check_errors("func use(_ o: Int32?) -> Int32 { return o ?? 0 }\n") == 0);
}

TEST_CASE("postfix ! requires an Optional operand") {
    auto r = check_detail("func bad(_ x: Int32) -> Int32 { return x! }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("Optional") != std::string::npos);
}

TEST_CASE("postfix ! unwraps to the Optional's inner T") {
    CHECK(check_errors("func use(_ o: Int32?) -> Int32 { return o! }\n") == 0);
}

TEST_CASE("if let binds the unwrapped T in the then-branch") {
    CHECK(check_errors("func use(_ o: Int32?) -> Int32 {\n"
                       "    return if let v = o { v } else { 0 }\n"
                       "}\n")
          == 0);
}

TEST_CASE("if let on a non-Optional initializer is reported") {
    auto r = check_detail("func bad(_ x: Int32) -> Int32 {\n"
                          "    return if let v = x { v } else { 0 }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("Optional") != std::string::npos);
}

// ---- §9 Result / throws / try / throw -------------------------------------

TEST_CASE("a throws(E) function's external return type is Result<T, E>") {
    CHECK(check_errors("enum E { case bad }\n"
                       "func f() throws(E) -> Int32 { return 7 }\n"
                       "func use() -> Int32 { return try! f() }\n")
          == 0);
}

TEST_CASE("try on a non-throwing call is reported") {
    auto r = check_detail("func g() -> Int32 { return 7 }\n"
                          "enum E { case bad }\n"
                          "func use() throws(E) -> Int32 { return try g() }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("Result") != std::string::npos);
}

TEST_CASE("try? converts a Result<T, E> to Optional<T>") {
    CHECK(check_errors("enum E { case bad }\n"
                       "func f() throws(E) -> Int32 { return 7 }\n"
                       "func use() -> Int32? { return try? f() }\n")
          == 0);
}

TEST_CASE("try! yields T") {
    CHECK(check_errors("enum E { case bad }\n"
                       "func f() throws(E) -> Int32 { return 7 }\n"
                       "func use() -> Int32 { return try! f() }\n")
          == 0);
}

TEST_CASE("try propagation requires the enclosing fn to also declare throws") {
    auto r = check_detail("enum E { case bad }\n"
                          "func f() throws(E) -> Int32 { return 7 }\n"
                          "func use() -> Int32 { return try f() }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("throws") != std::string::npos);
}

TEST_CASE("throw outside a throws function is reported") {
    auto r = check_detail("enum E { case bad }\n"
                          "func bad() -> Int32 { throw E.bad }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("throws") != std::string::npos);
}

TEST_CASE("try? on an Optional points the user at the Optional idioms") {
    // The diagnostic should mention `try?` specifically and suggest
    // the non-try idioms — `?.`, `if let`, `match`. The user is
    // probably reaching for `try?` by analogy with Result and just
    // needs to drop the prefix.
    auto r = check_detail("func opt() -> Int32? { return 7 }\n"
                          "func use() -> Int32? { return try? opt() }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("try?") != std::string::npos);
    CHECK(r.first_message.find("?.") != std::string::npos);
}

TEST_CASE("try on an Optional suggests ?. / match / ! instead of propagation") {
    auto r = check_detail("func opt() -> Int32? { return 7 }\n"
                          "func use() -> Int32? { return try opt() }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("Optional doesn't carry an error") != std::string::npos);
}

TEST_CASE("try! on an Optional suggests postfix ! instead") {
    auto r = check_detail("func opt() -> Int32? { return 7 }\n"
                          "func use() -> Int32 { return try! opt() }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("postfix `!`") != std::string::npos);
}

TEST_CASE("try over a non-Result non-Optional keeps the generic message") {
    // Sanity: the old shape (try over a plain Int32) still emits the
    // "must produce a Result<T, E>" diagnostic with no Optional hint.
    auto r = check_detail("func use() -> Int32 { return try 7 }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("must produce a Result") != std::string::npos);
    CHECK(r.first_message.find("Optional") == std::string::npos);
}

// ---- §6 tuple destructuring -----------------------------------------------

TEST_CASE("let (a, b) = pair binds each element at its tuple-element type") {
    CHECK(check_errors("func mk() -> (Int32, Int32) { return (1, 2) }\n"
                       "func sum() -> Int32 {\n"
                       "    let (a, b) = mk()\n"
                       "    return a + b\n"
                       "}\n")
          == 0);
}

TEST_CASE("tuple-pattern arity mismatch is reported") {
    auto r = check_detail("func mk() -> (Int32, Int32) { return (1, 2) }\n"
                          "func bad() -> Int32 {\n"
                          "    let (a, b, c) = mk()\n"
                          "    return a\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("elements") != std::string::npos);
}

TEST_CASE("tuple pattern on a non-tuple value is reported") {
    auto r = check_detail("func bad(_ x: Int32) -> Int32 {\n"
                          "    let (a, b) = x\n"
                          "    return a\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("tuple") != std::string::npos);
}

TEST_CASE("wildcards inside a tuple pattern are accepted") {
    CHECK(check_errors("func mk() -> (Int32, Int32) { return (1, 2) }\n"
                       "func only_first() -> Int32 {\n"
                       "    let (a, _) = mk()\n"
                       "    return a\n"
                       "}\n")
          == 0);
}

TEST_CASE("function-param tuple pattern binds leaves into the body scope") {
    CHECK(check_errors("func add_pair((a, b): (Int32, Int32)) -> Int32 {\n"
                       "    return a + b\n"
                       "}\n")
          == 0);
}

TEST_CASE("nested tuple-pattern param destructures all the way down") {
    CHECK(check_errors("func sum3(((p, q), r): ((Int32, Int32), Int32)) -> Int32 {\n"
                       "    return p + q + r\n"
                       "}\n")
          == 0);
}

TEST_CASE("tuple-pattern param against a non-tuple type is reported") {
    auto r = check_detail("func bad((a, b): Int32) -> Int32 { return a + b }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("tuple") != std::string::npos);
}

TEST_CASE("match arm with tuple pattern inside enum payload binds leaves") {
    CHECK(check_errors("enum Action {\n"
                       "    case quit\n"
                       "    case point(p: (Int32, Int32))\n"
                       "}\n"
                       "func score(_ a: Action) -> Int32 {\n"
                       "    return match a {\n"
                       "        case .quit: 0\n"
                       "        case .point((let x, let y)): x + y\n"
                       "    }\n"
                       "}\n")
          == 0);
}

// ---- §10 Box[T] + Alloc capability ---------------------------------------

TEST_CASE("Box.new in a function with `using Alloc` type-checks") {
    CHECK(check_errors("func mk(_ x: Int32) using Alloc -> Box[Int32] {\n"
                       "    return Box.new(x)\n"
                       "}\n")
          == 0);
}

TEST_CASE("box.value reads the heap-pointee at type T") {
    CHECK(check_errors("func deref(_ b: Box[Int32]) -> Int32 { return b.value }\n") == 0);
}

TEST_CASE("Box.new with wrong arity is reported") {
    auto r = check_detail("func bad() using Alloc -> Box[Int32] { return Box.new(1, 2) }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("Box.new") != std::string::npos);
}

// ---- §3 opaque type -------------------------------------------------------

TEST_CASE("opaque type constructor takes one arg of the underlying type") {
    CHECK(check_errors("opaque type UserId = Int64\n"
                       "func mk(_ x: Int64) -> UserId { return UserId(x) }\n")
          == 0);
}

TEST_CASE("opaque type constructor rejects wrong underlying type") {
    auto r = check_detail("opaque type UserId = Int64\n"
                          "func mk() -> UserId { return UserId(true) }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("UserId") != std::string::npos);
}

TEST_CASE("opaque .value extracts the underlying type") {
    CHECK(check_errors("opaque type UserId = Int64\n"
                       "func raw(_ id: UserId) -> Int64 { return id.value }\n")
          == 0);
}

TEST_CASE("opaque inherits no underlying operations") {
    auto r = check_detail("opaque type UserId = Int64\n"
                          "func bad(_ a: UserId, _ b: UserId) -> UserId { return a + b }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("numeric") != std::string::npos);
}

// ---- §4 Display conformance on interpolation splices ---------------------

TEST_CASE("interpolation of a primitive is Display-conformant") {
    CHECK(check_errors("func r(_ n: Int32) -> String { return \"n = \\(n)\" }\n") == 0);
}

TEST_CASE("interpolation of a user struct requires derive(Display) or Debug") {
    auto r = check_detail("struct Point { var x: Int32 }\n"
                          "func r(_ p: Point) -> String { return \"p = \\(p)\" }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("Display") != std::string::npos);
}

TEST_CASE("derive(Display) makes a struct interpolation-OK") {
    CHECK(check_errors("struct Point { var x: Int32 }\n"
                       "derive(Display) for Point\n"
                       "func r(_ p: Point) -> String { return \"p = \\(p)\" }\n")
          == 0);
}

TEST_CASE("derive(Debug) also makes a struct interpolation-OK") {
    CHECK(check_errors("struct Point { var x: Int32 }\n"
                       "derive(Debug) for Point\n"
                       "func r(_ p: Point) -> String { return \"p = \\(p)\" }\n")
          == 0);
}

// ---- §5 for-in over Iterator ---------------------------------------------

TEST_CASE("for-in over a Range types the loop variable as the range element") {
    CHECK(check_errors("func sum() -> Int32 {\n"
                       "    var total: Int32 = 0\n"
                       "    for i in Int32(0)..Int32(9) { total = total + i }\n"
                       "    return total\n"
                       "}\n")
          == 0);
}

TEST_CASE("for-in over a struct with next()->T? uses T as the loop variable type") {
    CHECK(check_errors("struct Counter {\n"
                       "    var n: Int32\n"
                       "    inout func next() -> Int32? { return nil }\n"
                       "}\n"
                       "func use() -> Int32 {\n"
                       "    var c = Counter(n: 0)\n"
                       "    var t: Int32 = 0\n"
                       "    for v in c { t = t + v }\n"
                       "    return t\n"
                       "}\n")
          == 0);
}

TEST_CASE("for-in over a non-iterator without next() is reported") {
    auto r = check_detail("struct S { var x: Int32 }\n"
                          "func bad() -> Int32 {\n"
                          "    var t: Int32 = 0\n"
                          "    for v in S(x: 0) { t = t + v }\n"
                          "    return t\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("next") != std::string::npos);
}

// ---- §9 iterator combinators (zip / take) --------------------------------

static constexpr const char* kIter = "struct It {\n"
                                     "    var n: Int32\n"
                                     "    inout func next() -> Int32? {\n"
                                     "        if self.n <= 0 { return nil }\n"
                                     "        let v = self.n\n"
                                     "        self.n = self.n - 1\n"
                                     "        return v\n"
                                     "    }\n"
                                     "}\n";

TEST_CASE("zip(a, b) types as a ZipIter and the for-loop binds tuple elements") {
    CHECK(check_errors(std::string{kIter}
                       + "func use() -> Int32 {\n"
                         "    var t: Int32 = 0\n"
                         "    var a = It(n: 3)\n"
                         "    var b = It(n: 5)\n"
                         "    for (x, y) in zip(a, b) { t = t + x + y }\n"
                         "    return t\n"
                         "}\n")
          == 0);
}

TEST_CASE("take(xs, n) types as a TakeIter and the loop variable is the inner element") {
    CHECK(check_errors(std::string{kIter}
                       + "func use() -> Int32 {\n"
                         "    var t: Int32 = 0\n"
                         "    var a = It(n: 100)\n"
                         "    for v in take(a, 3) { t = t + v }\n"
                         "    return t\n"
                         "}\n")
          == 0);
}

TEST_CASE("zip rejects a non-iterator argument with a clear diagnostic") {
    auto r = check_detail("struct NotIter { var x: Int32 }\n"
                          "func use() -> Int32 {\n"
                          "    var n = NotIter(x: 0)\n"
                          "    var t: Int32 = 0\n"
                          "    for v in zip(n, n) { t = t + v }\n"
                          "    return t\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("zip") != std::string::npos);
    CHECK(r.first_message.find("next") != std::string::npos);
}

TEST_CASE("map(xs, closure) types as a MapIter with the closure's return as element type") {
    CHECK(check_errors(std::string{kIter}
                       + "func use() -> Int32 {\n"
                         "    var t: Int32 = 0\n"
                         "    var a = It(n: 5)\n"
                         "    for v in map(a, { x => x * 2 }) { t = t + v }\n"
                         "    return t\n"
                         "}\n")
          == 0);
}

TEST_CASE("filter(xs, closure) types as a FilterIter keeping the source element type") {
    CHECK(check_errors(std::string{kIter}
                       + "func use() -> Int32 {\n"
                         "    var t: Int32 = 0\n"
                         "    var a = It(n: 10)\n"
                         "    for v in filter(a, { x => (x % 2) == 0 }) { t = t + v }\n"
                         "    return t\n"
                         "}\n")
          == 0);
}

TEST_CASE("a closure used outside a function-typed slot is rejected") {
    // No contextual function type means the closure can't be typed
    // in v0.5; sema points the user at the function-slot use site.
    auto r = check_detail("func use() -> Int32 {\n"
                          "    let f = { x => x + 1 }\n"
                          "    return 0\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("closure type cannot be inferred") != std::string::npos);
}

TEST_CASE("filter rejects a closure whose return type isn't Bool") {
    // The closure's expected result type is Bool (filter sets that as
    // its predicate shape); the closure-body diagnostic fires first
    // because the closure's own return-type mismatch is caught before
    // we get back to filter's outer check. Either message is fine
    // for the user — we pin the closure-level one since it's the
    // first thing they see.
    auto r = check_detail(std::string{kIter}
                          + "func use() -> Int32 {\n"
                            "    var a = It(n: 5)\n"
                            "    var t: Int32 = 0\n"
                            "    for v in filter(a, { x => x + 1 }) { t = t + v }\n"
                            "    return t\n"
                            "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("closure body types as") != std::string::npos);
    CHECK(r.first_message.find("Bool") != std::string::npos);
}

// ---- §A4 Atomic[T] (§14.9) -----------------------------------------------

TEST_CASE("Atomic[T] type-checks for primitive T and exposes the core ops") {
    CHECK(check_errors("static c: Atomic[UInt32] = 0\n"
                       "func use() -> UInt32 {\n"
                       "    c.store(0, .release)\n"
                       "    let a = c.fetchAdd(1, .acqRel)\n"
                       "    let b = c.fetchSub(1, .release)\n"
                       "    let prev = c.exchange(7, .seqCst)\n"
                       "    return c.load(.acquire) + a + b + prev\n"
                       "}\n")
          == 0);
}

TEST_CASE("Atomic[T] rejects a non-primitive T") {
    auto r = check_detail("struct S { var x: Int32 }\n"
                          "static c: Atomic[S] = S(x: 0)\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("Atomic[T] requires T to be a primitive type") != std::string::npos);
}

TEST_CASE("Atomic[UInt128] / Atomic[Int128] admit the core ops") {
    // §A4 (§14.9.4) wide-atomic surface. The load-bearing kernel use is
    // 128-bit tagged-pointer CAS; UInt128 + Int128 are admitted as
    // primitive T for Atomic, so the existing method-synthesis path
    // hands out load / store / exchange / fetchAdd / compareExchange
    // typed at the wide width.
    CHECK(check_errors("static p: Atomic[UInt128] = 0\n"
                       "func use() -> UInt128 {\n"
                       "    p.store(0, .release)\n"
                       "    let prev = p.exchange(7, .seqCst)\n"
                       "    let added = p.fetchAdd(1, .acqRel)\n"
                       "    return p.load(.acquire) + prev + added\n"
                       "}\n")
          == 0);
    CHECK(check_errors("static q: Atomic[Int128] = 0\n"
                       "func use() -> Int128 {\n"
                       "    let cas = q.compareExchange(0, 1, .seqCst, .acquire)\n"
                       "    if cas.succeeded {\n"
                       "        return cas.actual\n"
                       "    }\n"
                       "    return q.load(.acquire)\n"
                       "}\n")
          == 0);
}

TEST_CASE("UInt128 / Int128 admit primitive conversions") {
    CHECK(check_errors("func widen(_ x: UInt64) -> UInt128 {\n"
                       "    return UInt128(x)\n"
                       "}\n"
                       "func narrow(_ y: UInt128) -> UInt64 {\n"
                       "    return UInt64(y)\n"
                       "}\n")
          == 0);
}

TEST_CASE("Atomic[T] surfaces the bitwise fetch ops + compareExchange") {
    CHECK(check_errors("static c: Atomic[UInt32] = 0\n"
                       "func use() -> UInt32 {\n"
                       "    let a = c.fetchAnd(0xFF, .relaxed)\n"
                       "    let b = c.fetchOr(0x100, .relaxed)\n"
                       "    let d = c.fetchXor(0xAA, .relaxed)\n"
                       "    let r = c.compareExchange(a, b, .seqCst, .acquire)\n"
                       "    if r.succeeded {\n"
                       "        return r.actual\n"
                       "    }\n"
                       "    return r.actual + d\n"
                       "}\n")
          == 0);
}

// ---- §A4 AtomicTaggedPointer (§14.9.5) -----------------------------------

TEST_CASE("AtomicTaggedPointer[T] admits the typed (Ptr[T], tag) surface") {
    // §A4 (§14.9.5) lock-free wide-atomic wrapper. Compose with a
    // nominal Struct (the canonical Treiber-stack node shape). The
    // synthesized methods are .load(ordering) -> (Ptr[T], UInt64),
    // .store(ptr, tag, ordering) -> Unit, and .compareExchange(...)
    // -> CASResult[(Ptr[T], UInt64)] — the CAS auto-bumps the tag,
    // so callers thread only the pointer through.
    CHECK(check_errors("struct Node { var next: UInt64 }\n"
                       "@noinit static head: AtomicTaggedPointer[Node]\n"
                       "func peek() -> UInt64 {\n"
                       "    let (p, t) = head.load(.acquire)\n"
                       "    return t\n"
                       "}\n"
                       "func cas_push(_ exp: MutPtr[Node], _ exp_tag: UInt64, _ des: MutPtr[Node]) "
                       "-> Bool {\n"
                       "    let r = head.compareExchange(exp, exp_tag, des, .seqCst, .acquire)\n"
                       "    return r.succeeded\n"
                       "}\n")
          == 0);
}

TEST_CASE("AtomicTaggedPointer[T] rejects a non-struct / non-primitive T") {
    // The tagged-pointer wrapper holds a single T* slot, not a
    // structural composition; pointer-of-pointer, optional, etc.
    // don't fit. The diagnostic names the rule + the rejected
    // type's spelling so the user sees what to use instead.
    auto r = check_detail("@noinit static head: AtomicTaggedPointer[UInt32?]\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("AtomicTaggedPointer[T] requires T to be a struct or primitive")
          != std::string::npos);
}

// ---- §A4 wide-atomic target-feature gate (§14.9.4) -----------------------

TEST_CASE("aarch64 without lse2 rejects Atomic[UInt128]") {
    // §14.9.4 — the spec calls a missing target feature a link
    // error; the Vestra-side gate moves it to compile time and
    // names the feature the user needs to add.
    auto r = check_detail_target("@noinit static c: Atomic[UInt128]\n",
                                 vestra::sema::TargetContext{"aarch64", {}});
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("Atomic[T] requires the 'lse2' target feature on aarch64")
          != std::string::npos);
}

TEST_CASE("aarch64 with lse2 admits Atomic[UInt128] + AtomicTaggedPointer") {
    CHECK(check_detail_target("struct Node { var next: UInt64 }\n"
                              "@noinit static c: Atomic[UInt128]\n"
                              "@noinit static p: AtomicTaggedPointer[Node]\n",
                              vestra::sema::TargetContext{"aarch64", {"lse2"}})
              .error_count
          == 0);
}

TEST_CASE("x86_64 without cx16 rejects AtomicTaggedPointer") {
    auto r = check_detail_target("struct Node { var next: UInt64 }\n"
                                 "@noinit static p: AtomicTaggedPointer[Node]\n",
                                 vestra::sema::TargetContext{"x86_64", {}});
    CHECK(r.error_count >= 1);
    CHECK(
        r.first_message.find("AtomicTaggedPointer[T] requires the 'cx16' target feature on x86_64")
        != std::string::npos);
}

TEST_CASE("x86_64 with cx16 admits wide atomics") {
    CHECK(check_detail_target("@noinit static c: Atomic[Int128]\n",
                              vestra::sema::TargetContext{"x86_64", {"cx16"}})
              .error_count
          == 0);
}

TEST_CASE("riscv64 rejects wide atomics outright (no 128-bit CAS)") {
    auto r = check_detail_target("@noinit static c: Atomic[UInt128]\n",
                                 vestra::sema::TargetContext{"riscv64", {}});
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("Atomic[T] is not supported on target 'riscv64'")
          != std::string::npos);
}

TEST_CASE("host target admits wide atomics without any features (libatomic fallback)") {
    // The hosted default is what the existing wide-atomics e2e
    // relies on; if this regressed, every Atomic[UInt128] use in
    // the test suite would start erroring.
    CHECK(check_detail_target("@noinit static c: Atomic[UInt128]\n"
                              "@noinit static d: Atomic[Int128]\n",
                              vestra::sema::TargetContext{"host", {}})
              .error_count
          == 0);
}

// ---- §A10 @panic_handler (§15.5) -----------------------------------------

TEST_CASE("@panic_handler accepts the canonical signature") {
    CHECK(check_errors("@panic_handler\n"
                       "func myPanic(_ msg: Str, _ file: StrConst, _ line: Int) -> Never {\n"
                       "    abort()\n"
                       "}\n")
          == 0);
}

TEST_CASE("@panic_handler rejects a mistyped parameter") {
    auto r = check_detail("@panic_handler\n"
                          "func bad(_ msg: Int32, _ file: StrConst, _ line: Int) -> Never {\n"
                          "    abort()\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("(message: Str, file: StrConst, line: Int) -> Never")
          != std::string::npos);
}

TEST_CASE("@panic_handler rejects a non-Never return") {
    auto r = check_detail("@panic_handler\n"
                          "func bad(_ msg: Str, _ file: StrConst, _ line: Int) -> Int32 {\n"
                          "    return 0\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("return type must be `Never`") != std::string::npos);
}

TEST_CASE("@panic_handler rejects a using row") {
    auto r =
        check_detail("@panic_handler\n"
                     "func bad(_ msg: Str, _ file: StrConst, _ line: Int) using Asm -> Never {\n"
                     "    abort()\n"
                     "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("cannot declare a `using` row") != std::string::npos);
}

TEST_CASE("duplicate @panic_handler in one unit is diagnosed") {
    auto r = check_detail("@panic_handler\n"
                          "func first(_ m: Str, _ f: StrConst, _ l: Int) -> Never { abort() }\n"
                          "@panic_handler\n"
                          "func second(_ m: Str, _ f: StrConst, _ l: Int) -> Never { abort() }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("duplicate @panic_handler") != std::string::npos);
}

// ---- §A8 @interrupt handlers (§14.5.2) -----------------------------------

TEST_CASE("@interrupt accepts the canonical inout-TrapFrame shape") {
    CHECK(check_errors("struct TrapFrame { var x0: UInt64 }\n"
                       "@interrupt(0)\n"
                       "func isr(_ frame: inout TrapFrame) {\n"
                       "    frame.x0 = frame.x0 + 1\n"
                       "}\n")
          == 0);
}

TEST_CASE("@interrupt requires the first parameter to be inout") {
    auto r = check_detail("struct TrapFrame { var x0: UInt64 }\n"
                          "@interrupt\n"
                          "func bad(_ frame: TrapFrame) {}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("@interrupt requires an `inout TrapFrame`") != std::string::npos);
}

TEST_CASE("@interrupt rejects a non-Unit return") {
    auto r = check_detail("struct TrapFrame { var x0: UInt64 }\n"
                          "@interrupt\n"
                          "func bad(_ frame: inout TrapFrame) -> Int32 { return 0 }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("@interrupt functions return Unit") != std::string::npos);
}

TEST_CASE("@interrupt rejects Alloc / Async / Extern in the using row") {
    auto r = check_detail("struct TrapFrame { var x0: UInt64 }\n"
                          "@interrupt\n"
                          "func bad(_ frame: inout TrapFrame) using Alloc {}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("@interrupt cannot declare `using Alloc`") != std::string::npos);
}

// ---- §A12 &decl + @extern("conv") (§14.6.1 + §14.6.3) --------------------

TEST_CASE("&static yields Ptr[T]") {
    CHECK(check_errors("static n: Int32 = 42\n"
                       "func get_addr() -> Ptr[Int32] { return &n }\n")
          == 0);
}

TEST_CASE("&decl on a non-static identifier is rejected") {
    auto r = check_detail("func bad() -> Ptr[Int32] {\n"
                          "    let x: Int32 = 0\n"
                          "    return &x\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("&decl operand must be a static or func") != std::string::npos);
}

TEST_CASE("&func types as the callee's function-pointer signature") {
    // §A12 follow-up (§14.6.3) — `&some_func` has the function-pointer
    // type matching the callee's signature. The result flows into a
    // typed slot spelled `(T1, ...) -> R`; mismatched arities or
    // result types are caught at the assignment site.
    CHECK(check_errors("func helper(_ x: Int32) -> Int32 { return x }\n"
                       "func wire() -> Int32 {\n"
                       "    let f: (Int32) -> Int32 = &helper\n"
                       "    return f(7)\n"
                       "}\n")
          == 0);
}

TEST_CASE("&func with mismatched signature is rejected at the slot") {
    auto r = check_detail("func helper(_ x: Int32) -> Int32 { return x }\n"
                          "func bad() -> Int32 {\n"
                          "    let f: (Int32, Int32) -> Int32 = &helper\n"
                          "    return f(1, 2)\n"
                          "}\n");
    CHECK(r.error_count >= 1);
}

TEST_CASE("@extern admits the known calling conventions") {
    CHECK(check_errors("@extern(\"C\") @symbol(\"a\") func a() -> Int32 { return 0 }\n"
                       "@extern(\"sysv64\") @symbol(\"b\") func b() -> Int32 { return 0 }\n"
                       "@extern(\"interrupt\") @symbol(\"c\") func c() -> Int32 { return 0 }\n")
          == 0);
}

TEST_CASE("@extern rejects an unknown calling convention") {
    auto r = check_detail("@extern(\"fastcall\") @symbol(\"f\") func f() -> Int32 { return 0 }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("@extern(\"fastcall\") is not a recognized") != std::string::npos);
}

// ---- §A11 PerCpu (§14.8) -------------------------------------------------

TEST_CASE("PerCpu[T] type-checks and .mine() returns T") {
    CHECK(check_errors("@noinit static c: PerCpu[Atomic[UInt32]]\n"
                       "func bump() -> UInt32 {\n"
                       "    return c.mine().fetchAdd(1, .seqCst)\n"
                       "}\n")
          == 0);
}

TEST_CASE("PerCpu[T] with a primitive inner") {
    CHECK(check_errors("@noinit static c: PerCpu[UInt32]\n"
                       "func get() -> UInt32 { return c.mine() }\n")
          == 0);
}

// ---- §14.8 / §12.6 cfg.option(name) --------------------------------------

TEST_CASE("cfg.option(\"cache_line_bytes\") types as Int and folds to 64") {
    CHECK(check_errors("const lineBytes: Int = cfg.option(\"cache_line_bytes\")\n") == 0);
}

TEST_CASE("cfg.option with an unknown name is rejected") {
    auto r = check_detail("const x: Int = cfg.option(\"not_a_real_option\")\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("unknown option") != std::string::npos);
    CHECK(r.first_message.find("cache_line_bytes") != std::string::npos);
}

TEST_CASE("cfg.option with a non-literal argument is rejected") {
    // The argument must be a literal at compile time so sema can
    // fold the value; binding a name and passing the variable
    // through fails the check.
    auto r = check_detail("func f() -> Int {\n"
                          "    let name = \"cache_line_bytes\"\n"
                          "    return cfg.option(name)\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("must be a literal string") != std::string::npos);
}

// ---- §8 dead-code match-arm warning --------------------------------------

TEST_CASE("dead arm after unguarded case is warned") {
    auto ws = collect_messages("enum Shape {\n"
                               "    case circle(radius: Int32)\n"
                               "    case square(side: Int32)\n"
                               "}\n"
                               "func bad(_ s: Shape) -> Int32 {\n"
                               "    return match s {\n"
                               "        case .circle(let r) where r > 0: r\n"
                               "        case .circle(_):                 -1\n"
                               "        case .circle(let r) where r < 0: r\n"
                               "        case .square(let s):             s\n"
                               "    }\n"
                               "}\n",
                               vestra::diag::Severity::Warning);
    REQUIRE(ws.size() == 1);
    CHECK(ws[0].find("a previous unguarded arm for case '.circle'") != std::string::npos);
}

TEST_CASE("dead arm after default/wildcard is warned") {
    auto ws = collect_messages("enum Shape {\n"
                               "    case circle(radius: Int32)\n"
                               "    case square(side: Int32)\n"
                               "}\n"
                               "func bad(_ s: Shape) -> Int32 {\n"
                               "    return match s {\n"
                               "        case .circle(_): 1\n"
                               "        case _:          0\n"
                               "        case .square(_): 2\n"
                               "    }\n"
                               "}\n",
                               vestra::diag::Severity::Warning);
    REQUIRE(ws.size() == 1);
    CHECK(ws[0].find("default/wildcard arm dominates") != std::string::npos);
}

TEST_CASE("ordinary multi-arm enum match (no shared case) doesn't warn") {
    auto ws = collect_messages("enum Shape {\n"
                               "    case circle(radius: Int32)\n"
                               "    case square(side: Int32)\n"
                               "}\n"
                               "func ok(_ s: Shape) -> Int32 {\n"
                               "    return match s {\n"
                               "        case .circle(let r): r\n"
                               "        case .square(let s): s\n"
                               "    }\n"
                               "}\n",
                               vestra::diag::Severity::Warning);
    CHECK(ws.empty());
}

TEST_CASE("guarded arm before unguarded one for the same case doesn't warn") {
    // The canonical "specific guard then catch-all" shape is fine —
    // the guarded arm comes first and the unguarded arm follows;
    // neither dominates the other (the guard might fail).
    auto ws = collect_messages("enum Shape {\n"
                               "    case circle(radius: Int32)\n"
                               "    case square(side: Int32)\n"
                               "}\n"
                               "func ok(_ s: Shape) -> Int32 {\n"
                               "    return match s {\n"
                               "        case .circle(let r) where r > 0: r\n"
                               "        case .circle(_):                 -1\n"
                               "        case .square(let s):             s\n"
                               "    }\n"
                               "}\n",
                               vestra::diag::Severity::Warning);
    CHECK(ws.empty());
}

// ---- §14.12.2 &Sysreg.X is a compile error -------------------------------

TEST_CASE("&Sysreg.X is rejected with a targeted spec-rule diagnostic") {
    // §14.12.2: "&Sysreg.daif is a compile error (a sysreg is not a
    // memory cell with a linkage symbol)." The diagnostic names
    // Sysreg specifically + the spec section so the user sees it's
    // a rule about architectural cells, not a parser quirk.
    auto r = check_detail("func bad() -> Int32 {\n"
                          "    let p = &Sysreg.daif\n"
                          "    return 0\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("&Sysreg.daif is rejected") != std::string::npos);
    CHECK(r.first_message.find("§14.12.2") != std::string::npos);
}

TEST_CASE("&otherStruct.field still gets the generic non-identifier diagnostic") {
    // Other MemberExpr operands (a field access, etc.) fall through
    // to the generic "must be a static or func identifier" rejection.
    auto r = check_detail("struct Foo { var x: Int32 }\n"
                          "func bad(_ f: Foo) -> Int32 {\n"
                          "    let p = &f.x\n"
                          "    return 0\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("must be a static or func identifier") != std::string::npos);
}

// ---- §14.12 typed sysreg access (first slice) ----------------------------

TEST_CASE("Sysreg.<name>.read / .write type-check under Asm") {
    CHECK(check_errors("func wire(_ v: UInt64) using Asm -> UInt64 {\n"
                       "    Sysreg.ttbr0_el1.write(v)\n"
                       "    return Sysreg.midr_el1.read()\n"
                       "}\n")
          == 0);
}

TEST_CASE("Sysreg.midr_el1.write is rejected (read-only handle)") {
    // §14.12.1 — midr_el1 is the CPU model identification register
    // with no architectural write path. The RO handle's
    // lookup_method has no `write` entry, so the call falls
    // through to the no-such-method error, which names the
    // ReadOnlySysreg kind so the user knows why.
    auto r = check_detail("func bad() using Asm {\n"
                          "    Sysreg.midr_el1.write(0)\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("'write' on type ReadOnlySysreg[UInt64]") != std::string::npos);
}

TEST_CASE("Sysreg.midr_el1.read type-checks (read-only handle admits read)") {
    CHECK(check_errors("func cpu_id() using Asm -> UInt64 {\n"
                       "    return Sysreg.midr_el1.read()\n"
                       "}\n")
          == 0);
}

TEST_CASE("extended aarch64 EL1 sysregs admit the expected ops") {
    // §14.12.2 v0.5 per-target table extension. mpidr_el1 / cntpct_el0
    // / dczid_el0 are read-only; tcr_el1 / mair_el1 / esr_el1 /
    // far_el1 / elr_el1 / spsr_el1 / tpidr_el1 / ttbr1_el1 admit both.
    CHECK(check_errors("func use() using Asm {\n"
                       "    let _ = Sysreg.mpidr_el1.read()\n"
                       "    let _ = Sysreg.cntpct_el0.read()\n"
                       "    let _ = Sysreg.dczid_el0.read()\n"
                       "    Sysreg.tcr_el1.write(0)\n"
                       "    Sysreg.mair_el1.write(0)\n"
                       "    Sysreg.esr_el1.write(0)\n"
                       "    Sysreg.ttbr1_el1.write(0)\n"
                       "}\n")
          == 0);
}

TEST_CASE("Sysreg.mpidr_el1.write is rejected (read-only handle)") {
    auto r = check_detail("func bad() using Asm {\n"
                          "    Sysreg.mpidr_el1.write(0)\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("'write' on type ReadOnlySysreg[UInt64]") != std::string::npos);
}

TEST_CASE("x86_64 MSRs + RISC-V CSRs admit read/write as RW handles") {
    CHECK(check_errors("func use() using Asm {\n"
                       "    Sysreg.ia32_efer.write(0)\n"
                       "    let _ = Sysreg.ia32_apic_base.read()\n"
                       "    Sysreg.satp.write(0)\n"
                       "    let _ = Sysreg.stvec.read()\n"
                       "}\n")
          == 0);
}

TEST_CASE("Sysreg.daif admits both read and write (RW handle)") {
    CHECK(check_errors("func wire(_ v: UInt64) using Asm -> UInt64 {\n"
                       "    Sysreg.daif.write(v)\n"
                       "    return Sysreg.daif.read()\n"
                       "}\n")
          == 0);
}

TEST_CASE("Sysreg.<unknown> is rejected with the canonical-set diagnostic") {
    auto r = check_detail("func bad() using Asm -> UInt64 {\n"
                          "    return Sysreg.nonsense_reg.read()\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("Sysreg.nonsense_reg") != std::string::npos);
}

// ---- §A6 last: @no_auto_barrier (§14.11.5 / §14.12.3) --------------------

TEST_CASE("@no_auto_barrier on a @kernel_init function type-checks") {
    CHECK(check_errors("@kernel_init\n@no_auto_barrier\nfunc mmu_setup() {}\n") == 0);
}

TEST_CASE("@no_auto_barrier outside @kernel_init is rejected") {
    auto r = check_detail("@no_auto_barrier\nfunc bad() {}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("@no_auto_barrier is admitted only") != std::string::npos);
}

TEST_CASE("@no_auto_barrier on @boot (without @kernel_init) is rejected") {
    auto r = check_detail("@boot\n@no_auto_barrier\nfunc bad() {}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("@no_auto_barrier is admitted only") != std::string::npos);
}

// ---- §A10 follow-up: @stack_protector (§15.4) ----------------------------

TEST_CASE("@stack_protector admits .none / .strong / .all") {
    CHECK(check_errors("@stack_protector(.none)\nfunc a() -> Int32 { return 0 }\n"
                       "@stack_protector(.strong)\nfunc b() -> Int32 { return 0 }\n"
                       "@stack_protector(.all)\nfunc c() -> Int32 { return 0 }\n")
          == 0);
}

TEST_CASE("@stack_protector rejects unknown cases") {
    auto r = check_detail("@stack_protector(.fast)\nfunc bad() -> Int32 { return 0 }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("@stack_protector(.fast)") != std::string::npos);
}

TEST_CASE("@stack_protector with no argument is rejected") {
    auto r = check_detail("@stack_protector\nfunc bad() -> Int32 { return 0 }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("@stack_protector expects one of") != std::string::npos);
}

// ---- §A11 Padded[T] (§14.8) ----------------------------------------------

TEST_CASE("Padded[T] resolves and .value returns T") {
    // `@noinit` storage is reached through its address (Annex §4.5).
    CHECK(check_errors("@noinit static slot: Padded[UInt64]\n"
                       "func read_it() using RawMemory -> UInt64 {\n"
                       "    let p: Ptr[Padded[UInt64]] = &slot\n"
                       "    return p.value.value\n"
                       "}\n")
          == 0);
    CHECK(check_detail("@noinit static slot: Padded[UInt64]\n"
                       "func read_it() -> UInt64 { return slot.value }\n")
              .first_message.find("'slot' is @noinit storage")
          != std::string::npos);
    // Writing by name is rejected too: the write goes through `&slot`.
    auto r = check_detail("@noinit static slot: Padded[UInt64]\n"
                          "func write_it(_ v: UInt64) { slot.value = v }\n");
    CHECK(r.first_message.find("reach it through `&slot` under `RawMemory`")
          != std::string::npos);
}

TEST_CASE("§4 a static can't be written; an Atomic static changes through its methods") {
    auto r = check_detail("static g: UInt64 = 0\nfunc f() { g = 1 }\n");
    CHECK(r.first_message.find("'g' is a static") != std::string::npos);
    CHECK(check_errors("static n: Atomic[UInt64] = 0\nfunc f() { n.store(1, .seqCst) }\n") == 0);
}

TEST_CASE("Padded[T] composes with Atomic for the per-hart counter shape") {
    // Padded[Atomic[UInt32]] is the load-bearing shape for a single
    // cell of the kernel's per-hart array region.
    CHECK(check_errors("@noinit static c: Padded[Atomic[UInt32]]\n"
                       "func bump() -> UInt32 { return c.value.fetchAdd(1, .seqCst) }\n")
          == 0);
}

// ---- §A9 @boot + @kernel_init (§14.7) ------------------------------------

TEST_CASE("@boot with Asm/RawMemory/Mmio using row + no throws type-checks") {
    CHECK(check_errors("@boot\nfunc _start() using Asm {}\n"
                       "@boot\nfunc _start_raw() using RawMemory {}\n"
                       "@boot\nfunc _start_mmio() using Mmio {}\n")
          == 0);
}

TEST_CASE("@boot rejects `using Alloc`") {
    auto r = check_detail("@boot\nfunc bad() using Alloc {}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("@boot cannot declare `using Alloc`") != std::string::npos);
}

TEST_CASE("@boot rejects `throws(E)`") {
    auto r = check_detail("@boot\nfunc bad() throws(Int32) {}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("@boot cannot declare `throws(E)`") != std::string::npos);
}

TEST_CASE("@kernel_init rejects `using Async`") {
    auto r = check_detail("@kernel_init\nfunc bad() using Async {}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("@kernel_init cannot declare `using Async`") != std::string::npos);
}

TEST_CASE("@kernel_init with `using Alloc` is admitted (audit-time, not static)") {
    // Spec rule 3 — `using Alloc` is admitted only after the
    // allocator's @kernel_init initialiser has returned. The compiler
    // doesn't statically check the order; that's audit-time.
    CHECK(check_errors("@kernel_init\nfunc ok() using Alloc {}\n") == 0);
}

TEST_CASE("Ptr[T].value reads through to T (read-only)") {
    // §A3 follow-up (§10.5) deref via .value. Mirrors Box[T].value.
    CHECK(check_errors("func touch(_ addr: UInt64) -> UInt32 {\n"
                       "    with RawMemory {\n"
                       "        let p: Ptr[UInt32] = Ptr.unchecked(fromAddress: addr)\n"
                       "        return p.value\n"
                       "    }\n"
                       "}\n")
          == 0);
}

TEST_CASE("MutPtr[T].value admits assignment-through") {
    CHECK(check_errors("func touch(_ addr: UInt64, _ v: UInt32) {\n"
                       "    with RawMemory {\n"
                       "        let p: MutPtr[UInt32] = MutPtr.unchecked(fromAddress: addr)\n"
                       "        p.value = v\n"
                       "    }\n"
                       "}\n")
          == 0);
}

TEST_CASE("PerCpu.new(value) returns Box[PerCpu[T]]") {
    // §A11 (§14.8) heap factory. The Vestra-side call needs Alloc in
    // scope; the resulting Box wraps a PerCpu[T] whose inner T matches
    // the value's type.
    CHECK(check_errors("func make() -> UInt32 {\n"
                       "    with Alloc {\n"
                       "        let pc: Box[PerCpu[UInt32]] = PerCpu.new(7)\n"
                       "        return pc.value.mine()\n"
                       "    }\n"
                       "}\n")
          == 0);
}

TEST_CASE("PerCpu[T].slot(hartId) returns Ptr[T] under RawMemory") {
    // §A11 (§14.8) cross-hart accessor.
    CHECK(check_errors("@noinit static c: PerCpu[UInt32]\n"
                       "func at(_ h: UInt16) -> UInt32 {\n"
                       "    with RawMemory {\n"
                       "        let p: Ptr[UInt32] = c.slot(h)\n"
                       "    }\n"
                       "    return 0\n"
                       "}\n")
          == 0);
}

// ---- §A7 InterruptsOff + Scheduler.swapContext (§14.13, §14.14) ----------

TEST_CASE("`with InterruptsOff { ... }` resolves cleanly") {
    CHECK(check_errors("func ok() {\n"
                       "    with InterruptsOff {\n"
                       "        let x: Int32 = 7\n"
                       "    }\n"
                       "}\n")
          == 0);
}

TEST_CASE("Scheduler.swapContext takes MutPtr[Context] and Ptr[Context]") {
    CHECK(check_errors("@noinit static a: Context\n"
                       "@noinit static b: Context\n"
                       "func ok(_ s: MutPtr[Context]) {\n"
                       "    let l: Ptr[Context] = &b\n"
                       "    Scheduler.swapContext(saving: s, loading: l)\n"
                       "    Scheduler.swapContext(saving: s, loading: s)\n"
                       "}\n")
          == 0);
}

TEST_CASE("Scheduler.swapContext rejects a non-pointer argument") {
    auto r = check_detail("func bad(_ s: MutPtr[Context], _ x: Int32) {\n"
                          "    Scheduler.swapContext(saving: s, loading: x)\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("Scheduler.swapContext loading argument must be Ptr[Context]")
          != std::string::npos);
}

TEST_CASE("Scheduler.swapContext needs its labels, and a Context static isn't a value") {
    auto r = check_detail("@noinit static a: Context\n"
                          "func bad(_ s: MutPtr[Context]) { Scheduler.swapContext(s, a) }\n");
    CHECK(r.first_message.find("argument 1 of 'swapContext' is missing its label 'saving:'")
          != std::string::npos);
    CHECK(r.error_count >= 3);
}

// ---- §A6 MMIO views (§14.11) ---------------------------------------------

TEST_CASE("MmioView + MmioRegion type-check under RawMemory + Mmio") {
    CHECK(check_errors("func touch(_ addr: UInt64) -> UInt32 {\n"
                       "    var observed: UInt32 = 0\n"
                       "    with RawMemory {\n"
                       "        with Mmio {\n"
                       "            let p: MutPtr[UInt32] = MutPtr.unchecked(fromAddress: addr)\n"
                       "            let view = MmioView.at(p)\n"
                       "            view.write(42)\n"
                       "            observed = view.read()\n"
                       "            let r = MmioRegion.at(p, 4)\n"
                       "            observed = r.index(0).read() + UInt32(0)\n"
                       "        }\n"
                       "    }\n"
                       "    return observed\n"
                       "}\n")
          == 0);
}

TEST_CASE("MmioView.at rejects a non-MutPtr argument") {
    auto r = check_detail("func bad(_ addr: UInt64) {\n"
                          "    with RawMemory {\n"
                          "        with Mmio {\n"
                          "            let view = MmioView.at(addr)\n"
                          "        }\n"
                          "    }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("MmioView.at first argument must be MutPtr[T]")
          != std::string::npos);
}

TEST_CASE("MmioView[T] requires T to be a primitive") {
    auto r = check_detail("struct S { var x: Int32 }\n"
                          "func bad() -> Int32 {\n"
                          "    let v: MmioView[S] = MmioView.at(MutPtr.unchecked(fromAddress: 0))\n"
                          "    return 0\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("MmioView[T] requires T to be a primitive") != std::string::npos);
}

TEST_CASE("MmioWireView[T].at + .read / .write type-check under RawMemory + Mmio") {
    CHECK(check_errors("func talk(_ addr: UInt64) -> UInt32 {\n"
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
                       "}\n")
          == 0);
}

TEST_CASE("MmioWireView.at rejects a non-MutPtr first argument") {
    auto r = check_detail("func bad(_ addr: UInt64) {\n"
                          "    with RawMemory {\n"
                          "        with Mmio {\n"
                          "            let w = MmioWireView.at(addr, .little)\n"
                          "        }\n"
                          "    }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("MmioWireView.at first argument must be MutPtr[T]")
          != std::string::npos);
}

TEST_CASE("MmioWireView[T] requires T to be a primitive") {
    auto r = check_detail(
        "struct S { var x: Int32 }\n"
        "func bad() -> Int32 {\n"
        "    let w: MmioWireView[S] = MmioWireView.at(MutPtr.unchecked(fromAddress: 0), .native)\n"
        "    return 0\n"
        "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("MmioWireView[T] requires T to be a primitive")
          != std::string::npos);
}

// ---- §A6 follow-up: @repr(union) (§6.8 / §14.11.4) -----------------------

TEST_CASE("@repr(union) struct with overlay members type-checks") {
    CHECK(check_errors("@repr(packed)\n"
                       "struct Bits {\n"
                       "    @bits(1) var rxReady: UInt32\n"
                       "    @bits(31) var rest:   UInt32\n"
                       "}\n"
                       "@repr(union)\n"
                       "struct Status {\n"
                       "    var raw:    UInt32\n"
                       "    var fields: Bits\n"
                       "}\n"
                       "func peek() -> UInt32 {\n"
                       "    let s = Status(raw: 5)\n"
                       "    return s.raw\n"
                       "}\n")
          == 0);
}

TEST_CASE("@bits on a direct @repr(union) member is rejected") {
    auto r = check_detail("@repr(union)\n"
                          "struct Bad {\n"
                          "    @bits(4) var lo: UInt8\n"
                          "    var raw:         UInt8\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("@bits on a direct member of @repr(union)") != std::string::npos);
}

// ---- §A8 follow-up: typed vector tables (§14.5.3) ------------------------

TEST_CASE("vector-table static of @interrupt(T) accepts ISR-shaped functions") {
    CHECK(check_errors("struct TrapFrame { var x: UInt64 }\n"
                       "@interrupt\n"
                       "func a(_ f: inout TrapFrame) { f.x = 1 }\n"
                       "@interrupt\n"
                       "func b(_ f: inout TrapFrame) { f.x = 2 }\n"
                       "@interrupt\n"
                       "func c(_ f: inout TrapFrame) { f.x = 3 }\n"
                       "@interrupt\n"
                       "func d(_ f: inout TrapFrame) { f.x = 4 }\n"
                       "static vt: [4]@interrupt(TrapFrame) = [a, b, c, d]\n")
          == 0);
}

TEST_CASE("vector-table slot rejects a function with mismatched trap-frame type") {
    auto r = check_detail("struct TrapFrame { var x: UInt64 }\n"
                          "struct OtherFrame { var y: UInt64 }\n"
                          "@interrupt\n"
                          "func a(_ f: inout OtherFrame) { f.y = 1 }\n"
                          "static vt: [1]@interrupt(TrapFrame) = [a]\n");
    CHECK(r.error_count >= 1);
}

TEST_CASE("@interrupt(T) in a non-type position is rejected") {
    auto r = check_detail("func bad() -> Int32 { let x: @interrupt = 0; return 0 }\n");
    CHECK(r.error_count >= 1);
}

TEST_CASE("derive(Eq) on a @repr(union) struct is rejected") {
    auto r = check_detail("@repr(union)\n"
                          "struct Cell {\n"
                          "    var raw:    UInt32\n"
                          "    var halves: UInt32\n"
                          "}\n"
                          "derive(Eq) for Cell\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("derive on @repr(union) struct 'Cell'") != std::string::npos);
}

// ---- §A5 cache + TLB management (§14.10.3, §14.10.4, §14.10.5) -----------

// ---- §A10 follow-up: memcpy / memset / memmove intrinsics (§15.4) --------

TEST_CASE("memcpy / memset / memmove type-check under RawMemory") {
    CHECK(check_errors("func use(_ d_addr: UInt64, _ s_addr: UInt64) {\n"
                       "    with RawMemory {\n"
                       "        let d: MutPtr[UInt8] = MutPtr.unchecked(fromAddress: d_addr)\n"
                       "        let s: Ptr[UInt8]    = Ptr.unchecked(fromAddress: s_addr)\n"
                       "        memcpy(d, s, 4)\n"
                       "        memset(d, 0xFF, 2)\n"
                       "        memmove(d, s, 4)\n"
                       "    }\n"
                       "}\n")
          == 0);
}

TEST_CASE("memcpy rejects a Ptr[UInt8] as the destination") {
    // memcpy's destination must be MutPtr[UInt8] — a read-only Ptr is
    // an argument-type mismatch (mirrors zeroData's read-only-arg
    // rejection in §A5).
    auto r = check_detail("func bad(_ a: UInt64) {\n"
                          "    with RawMemory {\n"
                          "        let p: Ptr[UInt8] = Ptr.unchecked(fromAddress: a)\n"
                          "        memcpy(p, p, 4)\n"
                          "    }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
}

TEST_CASE("cache + TLB builtins type-check with the right argument shapes") {
    CHECK(check_errors("func use(_ addr: UInt64, _ n: Int) {\n"
                       "    with RawMemory {\n"
                       "        let mp: MutPtr[UInt8] = MutPtr.unchecked(fromAddress: addr)\n"
                       "        let m = MutSpan.raw(at: mp, count: n)\n"
                       "        zeroData(m)\n"
                       "        let p: Ptr[UInt8] = Ptr.unchecked(fromAddress: addr)\n"
                       "        let s = Span.raw(at: p, count: n)\n"
                       "        cleanData(s)\n"
                       "        invalidateData(s)\n"
                       "        cleanInvalidateData(s)\n"
                       "        publishInstructions(s)\n"
                       "    }\n"
                       "    invalidateAllInstructions()\n"
                       "    tlbInvalidateAll(.innerShareable)\n"
                       "    tlbInvalidatePage(0x1000, false, .currentEL)\n"
                       "    tlbInvalidateAsid(7, .innerShareable)\n"
                       "}\n")
          == 0);
}

TEST_CASE("zeroData rejects a Span (read-only) argument") {
    // zeroData mutates; passing a Span[UInt8] (read-only) instead of
    // MutSpan[UInt8] is an argument-type mismatch.
    auto r = check_detail("func bad(_ addr: UInt64, _ n: Int) {\n"
                          "    with RawMemory {\n"
                          "        let p: Ptr[UInt8] = Ptr.unchecked(fromAddress: addr)\n"
                          "        let s = Span.raw(at: p, count: n)\n"
                          "        zeroData(s)\n"
                          "    }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
}

// ---- §A3 raw-mint primitives (§10.5) -------------------------------------

TEST_CASE("MutPtr.unchecked + MutSpan.raw under RawMemory type-checks") {
    CHECK(check_errors("func touch(_ addr: UInt64) {\n"
                       "    with RawMemory {\n"
                       "        let p: MutPtr[UInt32] = MutPtr.unchecked(fromAddress: addr)\n"
                       "        let s = MutSpan.raw(at: p, count: 4)\n"
                       "        s[0] = 42\n"
                       "    }\n"
                       "}\n")
          == 0);
}

TEST_CASE("Ptr.unchecked needs an expected Ptr[T] at the call site") {
    auto r = check_detail("func bad(_ addr: UInt64) {\n"
                          "    with RawMemory {\n"
                          "        let p = Ptr.unchecked(fromAddress: addr)\n"
                          "    }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("needs an expected Ptr[T] type") != std::string::npos);
}

TEST_CASE("Span.raw 'at' arg must be a Ptr[T]") {
    auto r = check_detail(
        "func bad(_ addr: UInt64) {\n"
        "    with RawMemory {\n"
        "        let p: MutPtr[UInt32] = MutPtr.unchecked(fromAddress: addr)\n"
        "        let s: Span[UInt32] = Span.raw(at: p, count: 4)\n"  // MutPtr to Span — mismatch
        "    }\n"
        "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("Span.raw 'at' must be a Ptr[T]") != std::string::npos);
}

// ---- §A5 sync intrinsics (§14.10) ----------------------------------------

TEST_CASE("sync-intrinsic builtins are registered and type-check") {
    CHECK(check_errors("func use() {\n"
                       "    compilerFence(.acquire)\n"
                       "    memoryBarrier(.full, .storeStore)\n"
                       "    syncBarrier(.inner)\n"
                       "    instructionBarrier()\n"
                       "    waitForInterrupt()\n"
                       "    waitForEvent()\n"
                       "    signalEvent()\n"
                       "    relax()\n"
                       "    nop()\n"
                       "}\n")
          == 0);
}

TEST_CASE("memoryBarrier rejects a swap of its enum arguments") {
    // The first param is BarrierScope, the second BarrierKind. Mixing
    // them up should fail because the leading-dot resolution flows the
    // expected enum type from each slot.
    auto r = check_detail("func bad() { memoryBarrier(.loadLoad, .full) }\n");
    CHECK(r.error_count >= 1);
}

TEST_CASE("compareExchangeWeak admitted inside `while true { ... }`") {
    CHECK(check_errors("static c: Atomic[UInt32] = 0\n"
                       "func use(_ desired: UInt32) -> UInt32 {\n"
                       "    while true {\n"
                       "        let r = c.compareExchangeWeak(0, desired, .seqCst, .acquire)\n"
                       "        if r.succeeded { return r.actual }\n"
                       "    }\n"
                       "    return 0\n"
                       "}\n")
          == 0);
}

TEST_CASE("compareExchangeWeak admitted inside `while !r.succeeded`") {
    CHECK(check_errors("static c: Atomic[UInt32] = 0\n"
                       "func use(_ exp: UInt32, _ desired: UInt32) -> UInt32 {\n"
                       "    var r = c.compareExchange(exp, desired, .seqCst, .acquire)\n"
                       "    while !r.succeeded {\n"
                       "        r = c.compareExchangeWeak(r.actual, desired, .seqCst, .acquire)\n"
                       "    }\n"
                       "    return r.actual\n"
                       "}\n")
          == 0);
}

TEST_CASE("free-standing compareExchangeWeak is rejected with a clear hint") {
    auto r = check_detail("static c: Atomic[UInt32] = 0\n"
                          "func bad() -> UInt32 {\n"
                          "    let r = c.compareExchangeWeak(0, 1, .seqCst, .acquire)\n"
                          "    return r.actual\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("compareExchangeWeak is admitted only as the CAS of a recognized") != std::string::npos);
    CHECK(r.first_message.find("compareExchange") != std::string::npos);
}

TEST_CASE("compareExchangeWeak in a `while cond { ... }` with a non-admitted cond is rejected") {
    // `while x > 0 { ... }` isn't one of the two admitted shapes —
    // the loop doesn't terminate on the CAS's succeeded flag, so
    // the loop guarantee the spec relies on doesn't hold.
    auto r = check_detail("static c: Atomic[UInt32] = 0\n"
                          "func bad(_ x: UInt32) -> UInt32 {\n"
                          "    var i = x\n"
                          "    while i > 0 {\n"
                          "        let r = c.compareExchangeWeak(0, 1, .seqCst, .acquire)\n"
                          "        if r.succeeded { return r.actual }\n"
                          "        i = i - 1\n"
                          "    }\n"
                          "    return 0\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("compareExchangeWeak is admitted only as the CAS of a recognized") != std::string::npos);
}

TEST_CASE("@no_auto_barrier on a statement is admitted only inside @kernel_init") {
    auto r = check_detail("func f(_ v: UInt64) using Asm {\n"
                          "    @no_auto_barrier\n"
                          "    Sysreg.ttbr0_el1.write(v)\n"
                          "}\n");
    CHECK(r.error_count == 1);
    CHECK(r.first_message.find("@no_auto_barrier is admitted only on functions also attributed "
                               "@kernel_init")
          != std::string::npos);
    auto ok = check_detail("@kernel_init\n"
                           "func f(_ v: UInt64) using Asm {\n"
                           "    @no_auto_barrier\n"
                           "    Sysreg.ttbr0_el1.write(v)\n"
                           "    Sysreg.sctlr_el1.write(v)\n"
                           "}\n");
    CHECK(ok.error_count == 0);
}

TEST_CASE("@allow_weak_cas admits the weak CAS of its statement, trailing ones included") {
    auto r = check_detail("static c: Atomic[UInt32] = 0\n"
                          "func g() -> Bool {\n"
                          "    @allow_weak_cas\n"
                          "    c.compareExchangeWeak(0, 1, .seqCst, .acquire).succeeded\n"
                          "}\n");
    CHECK(r.error_count == 0);
}

TEST_CASE("Atomic[T] initial value adopts the inner T from context") {
    // The Int literal `7` would otherwise default to Int and fail
    // assignment to Atomic[UInt32]. The hint-peel through Atomic in
    // IntLit makes it type as UInt32.
    CHECK(check_errors("static c: Atomic[UInt32] = 7\n") == 0);
}

// ---- §A2 @inline + layout reflection (§6.8, §7.8) ------------------------

TEST_CASE("@inline accepts .always / .never / .hint") {
    CHECK(check_errors("@inline(.always)\n"
                       "func a() -> Int32 { return 1 }\n"
                       "@inline(.never)\n"
                       "func b() -> Int32 { return 2 }\n"
                       "@inline(.hint)\n"
                       "func c() -> Int32 { return 3 }\n")
          == 0);
}

TEST_CASE("@inline rejects an unknown case") {
    auto r = check_detail("@inline(.maybe)\n"
                          "func f() -> Int32 { return 0 }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("@inline(.maybe)") != std::string::npos);
}

TEST_CASE("T.size and T.alignment type as Int") {
    CHECK(check_errors("struct S { var x: UInt32; var y: UInt16 }\n"
                       "func size() -> Int { return S.size }\n"
                       "func align() -> Int { return S.alignment }\n")
          == 0);
}

TEST_CASE("T.fields[i] carries offset / size / alignment as Int members") {
    CHECK(check_errors("struct S {\n"
                       "    var id: UInt64\n"
                       "    var flag: UInt8\n"
                       "}\n"
                       "func at_off() -> Int { return S.fields[0].offset }\n"
                       "func at_size() -> Int { return S.fields[0].size }\n"
                       "func at_align() -> Int { return S.fields[0].alignment }\n")
          == 0);
}

TEST_CASE("layout reflection fails on a struct with no v0.5 layout for a field") {
    // Optional<T> isn't sized by the v0.5 fold (its layout depends on
    // std::optional's host implementation). Sema diagnoses cleanly
    // instead of returning a wrong number.
    auto r = check_detail("struct S { var maybe: Int32? }\n"
                          "func size() -> Int { return S.size }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("can't compute") != std::string::npos);
}

// ---- §A1 link attributes (§4.5, §6.7) ------------------------------------

TEST_CASE("@noinit static type-checks with no initializer") {
    CHECK(check_errors("@noinit @section(\"__BSS,__buf\")\n"
                       "static buf: [16]UInt8\n")
          == 0);
}

TEST_CASE("@section / @symbol / @alias require a string-literal argument") {
    auto r = check_detail("@section(42)\n"
                          "func f() -> Int32 { return 0 }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("@section") != std::string::npos);
    CHECK(r.first_message.find("string literal") != std::string::npos);
}

TEST_CASE("@weak takes no arguments") {
    auto r = check_detail("@weak(\"oops\")\n"
                          "func f() -> Int32 { return 0 }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("@weak takes no arguments") != std::string::npos);
}

TEST_CASE("@visibility rejects an unknown case") {
    auto r = check_detail("@visibility(.invisible)\n"
                          "func f() -> Int32 { return 0 }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("@visibility(.invisible)") != std::string::npos);
}

TEST_CASE("take rejects a non-integer count") {
    auto r = check_detail(std::string{kIter}
                          + "func use() -> Int32 {\n"
                            "    var a = It(n: 10)\n"
                            "    var t: Int32 = 0\n"
                            "    for v in take(a, true) { t = t + v }\n"
                            "    return t\n"
                            "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("integer count") != std::string::npos);
}

// ---- §12.3 derive(Clone) --------------------------------------------------

TEST_CASE("derive(Clone) surfaces a synthetic .clone() on the struct") {
    CHECK(check_errors("struct Point { var x: Int32 }\n"
                       "derive(Clone) for Point\n"
                       "func dup(_ p: Point) -> Point { return p.clone() }\n")
          == 0);
}

TEST_CASE("derive(Clone) surfaces .clone() on a payloaded enum") {
    CHECK(check_errors("enum Shape { case circle(r: Float64); case point }\n"
                       "derive(Clone) for Shape\n"
                       "func dup(_ s: Shape) -> Shape { return s.clone() }\n")
          == 0);
}

TEST_CASE("without derive(Clone), .clone() is reported as missing") {
    auto r = check_detail("struct Point { var x: Int32 }\n"
                          "func dup(_ p: Point) -> Point { return p.clone() }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("clone") != std::string::npos);
}

TEST_CASE("derive(Clone) on a bare enum does NOT surface .clone() (no method slot)") {
    auto r = check_detail("enum Color { case red; case green }\n"
                          "derive(Clone) for Color\n"
                          "func bad(_ c: Color) -> Color { return c.clone() }\n");
    CHECK(r.error_count >= 1);
}

// ---- §9 do/catch where guard ---------------------------------------------

TEST_CASE("do/catch with a where guard type-checks under the bound error name") {
    // §9 the guard runs after the catch binding is established, so
    // `e` is visible. The enclosing fn carries `throws(E)` because
    // the guard's fall-through propagates the bound error.
    CHECK(check_errors("enum E { case bad; case worse }\n"
                       "func f() throws(E) -> Int32 { return 1 }\n"
                       "func isBad(_ e: E) -> Bool { return match e {\n"
                       "    case .bad: true\n"
                       "    case .worse: false\n"
                       "} }\n"
                       "func go() throws(E) -> Int32 {\n"
                       "    return do { try f() } catch (e: E) where isBad(e) { -1 }\n"
                       "}\n")
          == 0);
}

TEST_CASE("non-Bool guard is rejected with a clear diagnostic") {
    auto r = check_detail("enum E { case bad }\n"
                          "func f() throws(E) -> Int32 { return 1 }\n"
                          "func go() throws(E) -> Int32 {\n"
                          "    return do { try f() } catch (e: E) where 42 { -1 }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("where-guard must be Bool") != std::string::npos);
}

TEST_CASE("where-guard requires an enclosing throws(E) context") {
    // No `throws` on the enclosing fn means the failed-guard
    // propagation has nowhere to go — sema rejects with a clear
    // diagnostic pointing at the guard.
    auto r = check_detail("enum E { case bad }\n"
                          "func f() throws(E) -> Int32 { return 1 }\n"
                          "func isBad(_ e: E) -> Bool { return true }\n"
                          "func go() -> Int32 {\n"
                          "    return do { try f() } catch (e: E) where isBad(e) { -1 }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("where-guard requires the enclosing function to be")
          != std::string::npos);
}

TEST_CASE("bare-form catch with a where guard infers E from the do-body's try sites") {
    // §9 catch binding without `: E` annotation — sema infers the
    // error type from the do-body's try-expressions and routes it
    // into the guard's scope. Same propagation semantic as the
    // annotated form: a failed guard propagates the inferred E to
    // the enclosing throws(E) context.
    CHECK(check_errors("enum E { case bad }\n"
                       "func f() throws(E) -> Int32 { return 1 }\n"
                       "func go() throws(E) -> Int32 {\n"
                       "    return do { try f() } catch e where e == E.bad { -1 }\n"
                       "}\n")
          == 0);
}

TEST_CASE("where-guard rejects a throws context whose E differs from the caught E") {
    // The do-catch catches NetErr; the enclosing fn throws DbErr.
    // The fall-through can't propagate NetErr through a DbErr slot,
    // so sema rejects.
    auto r = check_detail("enum NetErr { case timeout }\n"
                          "enum DbErr  { case lost }\n"
                          "func f() throws(NetErr) -> Int32 { return 1 }\n"
                          "func isBad(_ e: NetErr) -> Bool { return true }\n"
                          "func go() throws(DbErr) -> Int32 {\n"
                          "    return do { try f() } catch (e: NetErr) where isBad(e) { -1 }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("fall-through propagates") != std::string::npos);
}

// ---- §17.4 with name = expr { ... } binding ------------------------------

TEST_CASE("with-binding name is visible inside the block body") {
    CHECK(check_errors("struct R { var x: Int32 }\n"
                       "func mk() -> R { return R(x: 42) }\n"
                       "func use() -> Int32 {\n"
                       "    var total: Int32 = 0\n"
                       "    with r = mk() {\n"
                       "        total = r.x\n"
                       "    }\n"
                       "    return total\n"
                       "}\n")
          == 0);
}

TEST_CASE("with-binding admits a type annotation: `with x: T = expr`") {
    CHECK(check_errors("func mk() -> Int32 { return 7 }\n"
                       "func wire() -> Int32 {\n"
                       "    with x: Int32 = mk() {\n"
                       "        return x * 2\n"
                       "    }\n"
                       "}\n")
          == 0);
}

TEST_CASE("with-binding type annotation rejects a value of the wrong type") {
    auto r = check_detail("func wire() -> Int32 {\n"
                          "    with x: Int32 = \"wrong\" {\n"
                          "        return 0\n"
                          "    }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("with-binding value of type") != std::string::npos);
    CHECK(r.first_message.find("does not match annotation Int32") != std::string::npos);
}

TEST_CASE("with-binding name does not leak past the block") {
    auto r = check_detail("struct R { var x: Int32 }\n"
                          "func mk() -> R { return R(x: 42) }\n"
                          "func bad() -> Int32 {\n"
                          "    with r = mk() {\n"
                          "        let _ = r.x\n"
                          "    }\n"
                          "    return r.x\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("undefined name 'r'") != std::string::npos);
}

TEST_CASE("cap-only with form still type-checks (no name introduced)") {
    CHECK(check_errors("func mk(_ x: Int32) using Alloc -> Box[Int32] {\n"
                       "    return Box.new(x)\n"
                       "}\n"
                       "func use() {\n"
                       "    with Alloc {\n"
                       "        let b = mk(7)\n"
                       "        let _ = b\n"
                       "    }\n"
                       "}\n")
          == 0);
}

// ---- §9 .mapError(_ f) on Result -----------------------------------------

TEST_CASE("mapError widens the error type via a (E) -> E' function") {
    CHECK(check_errors("enum A { case bad }\n"
                       "enum B { case bad }\n"
                       "func f(_ x: Int32) throws(A) -> Int32 { return x }\n"
                       "func toB(_ e: A) -> B { return B.bad }\n"
                       "func g(_ x: Int32) throws(B) -> Int32 {\n"
                       "    return try f(x).mapError(toB)\n"
                       "}\n")
          == 0);
}

TEST_CASE("mapError rejects a closure whose input doesn't match the Result error") {
    auto r = check_detail("enum A { case bad }\n"
                          "enum B { case bad }\n"
                          "func f(_ x: Int32) throws(A) -> Int32 { return x }\n"
                          "func wrongIn(_ e: B) -> B { return e }\n"
                          "func bad(_ x: Int32) throws(B) -> Int32 {\n"
                          "    return try f(x).mapError(wrongIn)\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("mapError function expects") != std::string::npos);
}

TEST_CASE("mapError accepts a closure literal whose param adopts the Result's error") {
    // §9 + §16 — when the .mapError argument is a closure literal,
    // sema pushes `(E) -> ?` down so the closure's param adopts E
    // without an explicit annotation. The body's last expression
    // types the new error E'; the result is Result[T, E'].
    CHECK(check_errors("enum ParseErr { case bad }\n"
                       "enum AppErr {\n"
                       "    case parseFailed\n"
                       "    case other\n"
                       "}\n"
                       "func parse() throws(ParseErr) -> Int32 { throw ParseErr.bad }\n"
                       "func wrap() throws(AppErr) -> Int32 {\n"
                       "    return try parse().mapError({ pe => AppErr.parseFailed })\n"
                       "}\n")
          == 0);
}

TEST_CASE("mapError requires exactly one argument") {
    auto r = check_detail("enum A { case bad }\n"
                          "func f() throws(A) -> Int32 { return 0 }\n"
                          "func toB(_ e: A) -> A { return e }\n"
                          "func bad() throws(A) -> Int32 { return try f().mapError(toB, 1) }\n");
    CHECK(r.error_count >= 1);
}

// ---- §3 opaque newtype follow-ons ----------------------------------------

TEST_CASE("opaque with derive(Debug) is Display-conformant in an interpolation splice") {
    CHECK(check_errors("opaque type UserId = UInt32\n"
                       "derive(Debug) for UserId\n"
                       "func render(_ u: UserId) -> String { return \"u=\\(u)\" }\n")
          == 0);
}

TEST_CASE("derive(Default) admits an opaque whose underlying is Default-conformant") {
    // §3 follow-on: an opaque wrapping a primitive (which is always
    // Default-conformant) becomes Default-conformant itself, so
    // `derive(Default) for UserId` is admitted. The C++ side's
    // `enum class UserId : UInt32 {}` already provides `UserId{}`
    // = `UserId(0)` for free, so no codegen change was needed.
    CHECK(check_errors("opaque type UserId = UInt32\n"
                       "derive(Default) for UserId\n"
                       "func mk() -> UserId { return UserId(0) }\n")
          == 0);
}

TEST_CASE("derive(Default) for opaque rejects a non-Default-conformant underlying") {
    auto r = check_detail("struct NoDefault { var f: Int32 }\n"
                          "opaque type Wrap = NoDefault\n"
                          "derive(Default) for Wrap\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("derive(Default) for opaque 'Wrap'") != std::string::npos);
    CHECK(r.first_message.find("not Default-conformant") != std::string::npos);
}

TEST_CASE("opaque without derive(Debug|Display) is still rejected in a splice") {
    auto r = check_detail("opaque type UserId = UInt32\n"
                          "func render(_ u: UserId) -> String { return \"u=\\(u)\" }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("Display-conformant") != std::string::npos);
}

TEST_CASE("inverse conversion T(q) accepts opaque arg with numeric underlying") {
    CHECK(check_errors("opaque type UserId = UInt32\n"
                       "func unwrap(_ u: UserId) -> UInt32 { return UInt32(u) }\n")
          == 0);
}

TEST_CASE("forward conversion Q(t) still type-checks the underlying") {
    CHECK(check_errors("opaque type UserId = UInt32\n"
                       "func wrap(_ n: UInt32) -> UserId { return UserId(n) }\n")
          == 0);
}

// ---- §17.7 pattern matching enhancements ---------------------------------

TEST_CASE("literal patterns type-check against the scrutinee") {
    CHECK(check_errors("func test(_ n: Int32) -> Int32 {\n"
                       "    return match n {\n"
                       "        case 0: 1\n"
                       "        case 1: 2\n"
                       "        default: 3\n"
                       "    }\n"
                       "}\n")
          == 0);
}

TEST_CASE("range patterns require an integer scrutinee") {
    CHECK(check_errors("func test(_ n: Int32) -> Int32 {\n"
                       "    return match n {\n"
                       "        case 0..<10: 1\n"
                       "        case 10..20: 2\n"
                       "        default: 0\n"
                       "    }\n"
                       "}\n")
          == 0);
}

TEST_CASE("or-patterns stacking enum cases are accepted") {
    CHECK(check_errors("enum Color { case red\n    case green\n    case blue\n}\n"
                       "func is_warm(_ c: Color) -> Int32 {\n"
                       "    return match c {\n"
                       "        case .red | .green: 1\n"
                       "        case .blue: 0\n"
                       "    }\n"
                       "}\n")
          == 0);
}

TEST_CASE("or-patterns drain exhaustiveness coverage") {
    // Without `case .blue`, the or-pattern still covers red and green;
    // a single un-covered case fires the diagnostic.
    auto r = check_detail("enum Color { case red\n    case green\n    case blue\n}\n"
                          "func partial(_ c: Color) -> Int32 {\n"
                          "    return match c {\n"
                          "        case .red | .green: 1\n"
                          "    }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("'blue' is not covered") != std::string::npos);
}

TEST_CASE("match over a tuple scrutinee accepts a tuple pattern") {
    CHECK(check_errors("func classify(_ p: (Int32, Int32)) -> Int32 {\n"
                       "    return match p {\n"
                       "        case (0, 0): 1\n"
                       "        case (0, _): 2\n"
                       "        case (_, 0): 3\n"
                       "        default: 4\n"
                       "    }\n"
                       "}\n")
          == 0);
}

// ---- §4 Optional in a Display splice -------------------------------------

TEST_CASE("Optional<T> is Display-conformant when T is") {
    CHECK(check_errors("func render(_ a: Int32?) -> String { return \"a=\\(a)\" }\n") == 0);
}

TEST_CASE("Optional<T> over a non-conformant T is still rejected") {
    auto r = check_detail("struct Bare { var n: Int32 }\n"
                          "func render(_ b: Bare?) -> String { return \"b=\\(b)\" }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("Display-conformant") != std::string::npos);
}

// ---- §10 Span[T] / MutSpan[T] --------------------------------------------

TEST_CASE("Span[T] type resolution + array-to-Span call-site coercion") {
    CHECK(check_errors("func sum(_ s: Span[Int32]) -> Int32 { return 0 }\n"
                       "const A: [4]Int32 = comptime { [1, 2, 3, 4] }\n"
                       "func use() -> Int32 { return sum(A) }\n")
          == 0);
}

TEST_CASE("MutSpan[T] widens to Span[T] but not the other way") {
    // (`read` is a parameter-mode keyword in Vestra — `consume` is the
    // convention for sink-style test functions.)
    CHECK(check_errors("func consume(_ s: Span[Int32]) -> Int32 { return 0 }\n"
                       "func mutate(_ s: MutSpan[Int32]) -> Int32 { return 0 }\n"
                       "func use(_ m: MutSpan[Int32]) -> Int32 { return consume(m) }\n")
          == 0);
    auto r = check_detail("func mutate(_ s: MutSpan[Int32]) -> Int32 { return 0 }\n"
                          "func use(_ s: Span[Int32]) -> Int32 { return mutate(s) }\n");
    CHECK(r.error_count >= 1);
}

TEST_CASE("Span .count returns Int and .isEmpty returns Bool") {
    CHECK(check_errors("func test(_ s: Span[Int32]) -> Bool {\n"
                       "    let c: Int = s.count\n"
                       "    let _ = c\n"
                       "    return s.isEmpty\n"
                       "}\n")
          == 0);
}

TEST_CASE("Span indexing returns the element type") {
    CHECK(check_errors("func first(_ s: Span[Int32]) -> Int32 {\n"
                       "    return s[0]\n"
                       "}\n")
          == 0);
}

TEST_CASE("non-integer index is rejected") {
    auto r = check_detail("func bad(_ s: Span[Int32]) -> Int32 {\n"
                          "    return s[\"oops\"]\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("integer") != std::string::npos);
}

// ---- §17 natural-width integer flow --------------------------------------

TEST_CASE("Int (natural-width) flows implicitly into Int32 slot and back") {
    CHECK(check_errors("func use(_ n: Int, _ m: Int32) -> Int32 {\n"
                       "    let a: Int32 = n\n"
                       "    let b: Int = m\n"
                       "    return a + b\n"
                       "}\n")
          == 0);
}

TEST_CASE("specific widths do not implicitly cross") {
    auto r = check_detail("func bad(_ x: Int8) -> Int32 { return x }\n");
    CHECK(r.error_count >= 1);
}

// ---- §10 panic / abort / unreachable -------------------------------------

TEST_CASE("panic(msg) type-checks against any return slot (Never is bottom)") {
    CHECK(check_errors("func bad() -> Int32 { panic(\"out of range\") }\n") == 0);
}

TEST_CASE("abort() and unreachable() are zero-arg and return Never") {
    CHECK(check_errors("func a() -> Float64 { abort() }\n"
                       "func u() -> Bool { unreachable() }\n")
          == 0);
}

TEST_CASE("panic requires exactly one StrConst arg") {
    auto r0 = check_detail("func bad() -> Int32 { panic() }\n");
    CHECK(r0.error_count >= 1);
    auto r1 = check_detail("func bad() -> Int32 { panic(\"a\", \"b\") }\n");
    CHECK(r1.error_count >= 1);
}

TEST_CASE("panic admits an interpolated message? no — v0.5 needs a literal") {
    // v0.5 panic takes StrConst; an interpolation produces `String`
    // which doesn't assign. The diagnostic guides the user toward a
    // literal until the @panic_handler annex item widens the surface.
    auto r = check_detail("func bad(_ n: Int32) -> Int32 { panic(\"err \\(n)\") }\n");
    CHECK(r.error_count >= 1);
}

// ---- §12.3 derive(Default) ------------------------------------------------

TEST_CASE("derive(Default) surfaces a static T.default() with primitive fields") {
    CHECK(check_errors("struct Point { var x: Int32\n    var y: Int32 }\n"
                       "derive(Default) for Point\n"
                       "func zero() -> Point { return Point.default() }\n")
          == 0);
}

TEST_CASE("derive(Default) composes through nested struct fields") {
    CHECK(check_errors("struct Inner { var n: Int32 }\n"
                       "derive(Default) for Inner\n"
                       "struct Outer { var a: Int32\n    var b: Inner }\n"
                       "derive(Default) for Outer\n"
                       "func z() -> Outer { return Outer.default() }\n")
          == 0);
}

TEST_CASE("derive(Default) accepts Optional fields (default is nil)") {
    CHECK(check_errors("struct Cell { var label: Str?\n    var count: Int32 }\n"
                       "derive(Default) for Cell\n"
                       "func empty() -> Cell { return Cell.default() }\n")
          == 0);
}

TEST_CASE("derive(Default) rejects a struct with a non-conformant field") {
    auto r = check_detail("struct Inner { var n: Int32 }\n"
                          "struct Outer { var a: Int32\n    var b: Inner }\n"
                          "derive(Default) for Outer\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("Default-conformant") != std::string::npos);
    CHECK(r.first_message.find("Inner") != std::string::npos);
}

TEST_CASE("without derive(Default), T.default() is rejected") {
    auto r = check_detail("struct Point { var x: Int32 }\n"
                          "func zero() -> Point { return Point.default() }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("default") != std::string::npos);
}

// ---- §9 do / catch inline error handling ---------------------------------

TEST_CASE("do/catch type-checks: catch binding has the annotated error type") {
    CHECK(check_errors("enum E { case bad }\n"
                       "func f() throws(E) -> Int32 { return 7 }\n"
                       "func g() -> Int32 {\n"
                       "    return do { try f() } catch (e: E) { -1 }\n"
                       "}\n")
          == 0);
}

TEST_CASE("do/catch arms with different types are reported") {
    auto r = check_detail("enum E { case bad }\n"
                          "func f() throws(E) -> Int32 { return 7 }\n"
                          "func bad() -> Int32 {\n"
                          "    return do { try f() } catch (e: E) { true }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("different types") != std::string::npos);
}

TEST_CASE("bare 'catch NAME' infers the error type from the body's try") {
    CHECK(check_errors("enum E { case bad }\n"
                       "func f() throws(E) -> Int32 { return 7 }\n"
                       "func g() -> Int32 {\n"
                       "    return do { try f() } catch e { -1 }\n"
                       "}\n")
          == 0);
}

TEST_CASE("bare 'catch NAME' with no try in the body is reported") {
    auto r = check_detail("func g() -> Int32 {\n"
                          "    return do { 7 } catch e { -1 }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("at least one") != std::string::npos);
}

TEST_CASE("bare 'catch NAME' with mismatched try error types is reported") {
    auto r = check_detail("enum E1 { case bad }\n"
                          "enum E2 { case bad }\n"
                          "func f() throws(E1) -> Int32 { return 7 }\n"
                          "func g() throws(E2) -> Int32 { return 7 }\n"
                          "func bad() -> Int32 {\n"
                          "    return do { (try f()) + (try g()) } catch e { 0 }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("mismatched") != std::string::npos);
}

TEST_CASE("do-body's try uses the annotated error type as its throws context") {
    // `f` throws E; the do-block's `catch (e: E)` matches, so `try f()`
    // is OK even though the enclosing function does not throw.
    CHECK(check_errors("enum E { case bad }\n"
                       "func f() throws(E) -> Int32 { return 7 }\n"
                       "func g() -> Int32 {\n"
                       "    return do { try f() } catch (e: E) { 0 }\n"
                       "}\n")
          == 0);
}

// ---- §9 Optional chaining (`?.`) ------------------------------------------

TEST_CASE("?. requires an Optional base") {
    auto r = check_detail("struct S { var x: Int32 }\n"
                          "func bad(_ s: S) -> Int32? { return s?.x }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("Optional") != std::string::npos);
}

TEST_CASE("?. on an Optional struct wraps the field type") {
    CHECK(check_errors("struct S { var x: Int32 }\n"
                       "func use(_ s: S?) -> Int32? { return s?.x }\n")
          == 0);
}

TEST_CASE("?. flattens an already-Optional field (no nested Optional)") {
    // `u?.profile` is Optional<Profile> (not Optional<Optional<Profile>>);
    // then `?.name` is Optional<Str>. Chain types as Str?.
    CHECK(check_errors("struct Profile { var name: Str }\n"
                       "struct User { var profile: Profile? }\n"
                       "func get_name(_ u: User?) -> Str? { return u?.profile?.name }\n")
          == 0);
}

TEST_CASE("throw inside a throws(E) fn requires the value type to match E") {
    auto r = check_detail("enum E { case bad }\n"
                          "func ok() throws(E) -> Int32 { throw E.bad }\n"
                          "func bad() throws(E) -> Int32 { throw 42 }\n");
    CHECK(r.error_count >= 1);
}

// ---- §12.4 quote / splice (expression context) ----------------------------

TEST_CASE("an expression-context quote with splices type-checks") {
    CHECK(check_errors("func square(_ x: Int32) -> Int32 { return quote { $(x) * $(x) } }\n") == 0);
}

TEST_CASE("a splice outside a quote is rejected") {
    auto r = check_detail("func bad(_ x: Int32) -> Int32 { return $x }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("`$` splice is only valid inside a `quote") != std::string::npos);
}

TEST_CASE("an expression macro type-checks via its expansion") {
    // @twice(n) expands to (n + n) : Int32, so useT returns Int32 cleanly.
    CHECK(check_errors("comptime func twice(_ x: Expr) -> Expr { return quote { $x + $x } }\n"
                       "func useT(_ n: Int32) -> Int32 { return @twice(n) }\n")
          == 0);
}

TEST_CASE("an unknown macro is rejected") {
    auto r = check_detail("func f() -> Int32 { return @nope(1) }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("unknown macro 'nope'") != std::string::npos);
}

TEST_CASE("invoking a non-macro function as a macro is rejected") {
    // `plain` is an ordinary func, not a comptime Expr->Expr macro.
    auto r = check_detail("func plain(_ x: Int32) -> Int32 { return x }\n"
                          "func f() -> Int32 { return @plain(1) }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("is not an expression macro") != std::string::npos);
}

TEST_CASE("a declaration macro expands and the generated decls check clean") {
    // @addC replaces the struct with itself ($d) + a companion func; both are
    // ordinary decls that type-check, and the macro func is gone after expand.
    CHECK(check_errors("comptime func addC(_ d: Decl) -> [Decl] {\n"
                       "    return quote { $d  func companion() -> Int32 { return 0 } }\n"
                       "}\n"
                       "@addC\n"
                       "struct Point { var x: Int32 }\n"
                       "func use() -> Int32 { let p = Point(x: 1)  return companion() + p.x }\n")
          == 0);
}

TEST_CASE("a declaration macro with $(d.name) reflection checks clean") {
    CHECK(check_errors("comptime func named(_ d: Decl) -> [Decl] {\n"
                       "    return quote { $d  func typeName() -> StrConst { return $(d.name) } }\n"
                       "}\n"
                       "@named\n"
                       "struct Widget { var n: Int32 }\n"
                       "func use() -> StrConst { return typeName() }\n")
          == 0);
}

TEST_CASE("a declaration macro is cloned per application (the template is reusable)") {
    // The template is deep-cloned per site (no longer single-use), so applying
    // the same macro to two structs expands both; a fixed-name generated decl
    // then collides, caught by the ordinary duplicate-definition check.
    auto r = check_detail("comptime func addC(_ d: Decl) -> [Decl] {\n"
                          "    return quote { $d  func c() -> Int32 { return 0 } }\n"
                          "}\n"
                          "@addC\n"
                          "struct A { var x: Int32 }\n"
                          "@addC\n"
                          "struct B { var y: Int32 }\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("duplicate definition") != std::string::npos);
}

// ---- §5/§18.4 split(at:) partition primitive ------------------------------

TEST_CASE("split(at:) on a MutSpan yields a tuple of two sub-views") {
    CHECK(check_errors("func f(_ s: MutSpan[Int32], _ k: Int) -> Int32 {\n"
                       "    let (lo, hi) = s.split(at: k)\n"
                       "    return lo.count + hi.count\n"
                       "}\n")
          == 0);
}

TEST_CASE("split on a non-span value is rejected") {
    auto r = check_detail("func bad(_ n: Int32) -> Int32 {\n"
                          "    let (a, b) = n.split(at: 1)\n"
                          "    return 0\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("'split' on type Int32") != std::string::npos);
}

// ---- §5/§18.4 chunks(of:) partition primitive -----------------------------

TEST_CASE("chunks(of:) on a Span yields an iterable of sub-views") {
    CHECK(check_errors("func f(_ s: Span[Int32], _ n: Int) -> Int32 {\n"
                       "    var t: Int32 = 0\n"
                       "    for chunk in s.chunks(of: n) {\n"
                       "        var i = 0\n"
                       "        while i < chunk.count {\n"
                       "            t = t + chunk[i]\n"
                       "            i = i + 1\n"
                       "        }\n"
                       "    }\n"
                       "    return t\n"
                       "}\n")
          == 0);
}

TEST_CASE("chunks(of:) on a MutSpan binds a mutable sub-view in the loop") {
    CHECK(check_errors("func f(_ s: MutSpan[Int32], _ n: Int) {\n"
                       "    for chunk in s.chunks(of: n) {\n"
                       "        var i = 0\n"
                       "        while i < chunk.count {\n"
                       "            chunk[i] = chunk[i] * 2\n"
                       "            i = i + 1\n"
                       "        }\n"
                       "    }\n"
                       "}\n")
          == 0);
}

TEST_CASE("chunks size must be an integer") {
    auto r = check_detail("func f(_ s: Span[Int32]) {\n"
                          "    for chunk in s.chunks(of: true) { }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("chunks size must be an integer") != std::string::npos);
}

TEST_CASE("chunks rejects a label other than 'of'") {
    auto r = check_detail("func f(_ s: Span[Int32], _ n: Int) {\n"
                          "    for chunk in s.chunks(at: n) { }\n"
                          "}\n");
    CHECK(r.error_count >= 1);
    CHECK(r.first_message.find("chunks expects the label 'of'") != std::string::npos);
}

TEST_CASE("a chunks result is a first-class value: .count and indexing") {
    CHECK(check_errors("func f(_ s: Span[Int32], _ n: Int) -> Int32 {\n"
                       "    let cs = s.chunks(of: n)\n"
                       "    var total: Int32 = 0\n"
                       "    var i = 0\n"
                       "    while i < cs.count {\n"
                       "        let c = cs[i]\n"
                       "        total = total + c.count\n"
                       "        i = i + 1\n"
                       "    }\n"
                       "    return total\n"
                       "}\n")
          == 0);
}

TEST_CASE("indexing a chunks result yields a mutable sub-view for a MutSpan") {
    CHECK(check_errors("func f(_ s: MutSpan[Int32], _ n: Int) {\n"
                       "    let cs = s.chunks(of: n)\n"
                       "    let c = cs[0]\n"
                       "    c[0] = 9\n"
                       "}\n")
          == 0);
}

TEST_CASE("a -> Never function whose body can complete normally is rejected (F9)") {
    auto r = check_detail("func bad() -> Never { }\n");
    CHECK(r.error_count == 1);
    CHECK(r.first_message.find("returns Never but its body can complete normally")
          != std::string::npos);
    // A `while true` that can `break` out of itself still completes.
    CHECK(check_errors("func brk(_ c: Bool) -> Never {\n"
                       "    while true { if c { break } }\n"
                       "}\n")
          == 1);
    // An `if` without an `else` can fall through.
    CHECK(check_errors("func halt() -> Never { while true { } }\n"
                       "func half(_ c: Bool) -> Never {\n"
                       "    if c { halt() }\n"
                       "}\n")
          == 1);
}

TEST_CASE("-> Never bodies that diverge are accepted (F9)") {
    CHECK(check_errors("func halt() -> Never { while true { } }\n"
                       "func viaCall(_ m: Str) -> Never { halt() }\n"
                       "func viaPanic() -> Never { panic(\"no\") }\n"
                       "func viaBranches(_ c: Bool) -> Never {\n"
                       "    if c { halt() } else { panic(\"x\") }\n"
                       "}\n"
                       "func viaInnerBreak() -> Never {\n"
                       "    while true { while true { break } }\n"
                       "}\n"
                       "func viaLet() -> Never {\n"
                       "    let x: Int32 = halt()\n"
                       "}\n")
          == 0);
}

// ---- §14.4 inline asm --------------------------------------------------------

TEST_CASE("asm operands, placeholders and volatility are checked") {
    auto msg = [](const char* body) {
        return check_detail(std::string("func f(_ k: UInt64, _ s: Str) using Asm {\n    var v: UInt64 = 0\n    ")
                            + body + "\n}\n")
            .first_message;
    };
    CHECK(msg("asm(in: [s]) { \"nop\" }").find("integer, Bool or pointer") != std::string::npos);
    CHECK(msg("asm(out: [o: k + 1]) { \"nop\" }").find("must be a place") != std::string::npos);
    CHECK(msg("asm(in: [k]) { \"mov x0, {nope}\" }").find("'{nope}', which is not a named operand")
          != std::string::npos);
    CHECK(msg("asm(in: [k]) { \"x }\" }").find("stray '}'") != std::string::npos);
    CHECK(msg("asm(in: [k]) { \"x {k\" }").find("unclosed '{'") != std::string::npos);
    CHECK(msg("asm(volatile: false, in: [k]) { \"nop\" }").find("non-volatile asm with no outputs")
          != std::string::npos);
    CHECK(msg("asm(in: [a: 1, a: 2]) { \"{a}\" }").find("duplicate asm operand name 'a'")
          != std::string::npos);
    CHECK(msg("asm(in: [\"x0\": k], out: [\"x0\": v, \"x0\": v]) { \"nop\" }")
              .find("pinned twice")
          != std::string::npos);
    CHECK(msg("asm(in: [\"x0\": k], clobbers: [\"x0\"]) { \"nop\" }")
              .find("both an operand and a clobber")
          != std::string::npos);
    // `{{` / `}}` are literal braces; a pinned register in and out is fine.
    CHECK(check_errors("func f(_ k: UInt64) using Asm -> UInt64 {\n"
                       "    var r: UInt64 = 0\n"
                       "    asm(in: [\"x0\": k], out: [\"x0\": r]) { \"ld1 {{v0.16b}}, [x0]\" }\n"
                       "    return r\n"
                       "}\n")
          == 0);
}

TEST_CASE("a @naked body holds only operand-free asm") {
    CHECK(check_errors("@naked\nfunc f() using Asm -> Never {\n    asm { \"b f\" }\n}\n") == 0);
    auto r = check_detail("@naked\nfunc f() using Asm {\n    var x: UInt64 = 1\n    asm(in: [x]) { \"nop\" }\n}\n");
    CHECK(r.error_count == 2);
    CHECK(r.first_message.find("may contain only asm") != std::string::npos);
    CHECK(check_detail("@boot\nfunc g() using Asm {\n    asm(clobbers: [\"x0\"]) { \"nop\" }\n}\n")
              .first_message.find("can't take operands or clobbers")
          != std::string::npos);
}

// ---- §14.12 the Sysreg target table (F4) --------------------------------------

TEST_CASE("Sysreg access follows the table's access column") {
    CHECK(check_errors("func f() using Asm -> UInt64 {\n"
                       "    Sysreg.icc_sre_el1.write(7)\n"
                       "    Sysreg.icc_eoir1_el1.write(Sysreg.icc_iar1_el1.read())\n"
                       "    return Sysreg.currentel.read() + Sysreg.cntp_ctl_el0.read()\n"
                       "}\n")
          == 0);
    CHECK(check_detail("func f() using Asm {\n    Sysreg.icc_iar1_el1.write(1)\n}\n")
              .first_message.find("no field or method 'write' on type ReadOnlySysreg")
          != std::string::npos);
    CHECK(check_detail("func f() using Asm -> UInt64 {\n    return Sysreg.icc_eoir1_el1.read()\n}\n")
              .first_message.find("no field or method 'read' on type WriteOnlySysreg")
          != std::string::npos);
    CHECK(check_detail("func f() using Asm -> UInt64 {\n    return Sysreg.icc_bogus_el1.read()\n}\n")
              .first_message.find("unknown system register")
          != std::string::npos);
}

TEST_CASE("a value-returning function must return on every path (F22)") {
    auto r = check_detail("func c(_ x: Int32) -> Int32 {\n    if x > 0 { return 1 }\n}\n");
    CHECK(r.error_count == 1);
    CHECK(r.first_message.find("'c' can reach the end of its body without returning its Int32")
          != std::string::npos);
    CHECK(check_errors("func w(_ x: Int32) -> Int32 {\n    while x > 0 { return 1 }\n}\n") == 1);
    CHECK(check_errors("func a(_ x: Int32) -> Int32 {\n    if x > 0 { return 1 } else { return 2 }\n}\n"
                       "func b(_ x: Int32) -> Int32 {\n    while true { if x > 0 { return 1 } }\n}\n"
                       "func c(_ x: Int32) -> Int32 {\n    x + 1\n}\n"
                       "func d(_ x: Int32) -> Int32 {\n    panic(\"no\")\n}\n")
          == 0);
}

// ---- §14.5 interrupt-handler body rules (gaps #5) -------------------------------

namespace {
const char* kIsr = "struct TrapFrame {\n    var x0: UInt64\n}\n"
                   "static count: UInt64 = 0\n"
                   "static ticks: Atomic[UInt64] = 0\n"
                   "func bump(_ v: inout UInt64) { }\n"
                   "func alloc() using Alloc { }\n";
}  // namespace

TEST_CASE("an @interrupt handler can't open Alloc / Async / Extern with `with`") {
    auto r = check_detail(std::string(kIsr)
                          + "@interrupt\nfunc h(_ f: inout TrapFrame) {\n    with Alloc {\n        alloc()\n    }\n}\n");
    CHECK(r.first_message.find("can't open `with Alloc`") != std::string::npos);
}

TEST_CASE("an @interrupt handler writes only atomic statics") {
    auto r = check_detail(std::string(kIsr)
                          + "@interrupt\nfunc h(_ f: inout TrapFrame) {\n    count = count + 1\n}\n");
    CHECK(r.first_message.find("shares state only through a `static Atomic`") != std::string::npos);
    CHECK(check_errors(std::string(kIsr)
                       + "@interrupt\nfunc h(_ f: inout TrapFrame) {\n    bump(&count)\n}\n")
          == 1);
    CHECK(check_errors(std::string(kIsr)
                       + "@interrupt\nfunc h(_ f: inout TrapFrame) {\n"
                         "    ticks.fetchAdd(1, .relaxed)\n    f.x0 = count\n}\n")
          == 0);
}

TEST_CASE("a @boot body can't call ordinary code: it holds only asm (§14.7)") {
    auto r = check_detail("func ordinary() { }\n@boot\nfunc start() using Asm {\n    ordinary()\n}\n");
    CHECK(r.first_message.find("may contain only asm") != std::string::npos);
}

TEST_CASE("a pointer's address is a UInt64, with no capability (F6)") {
    CHECK(check_errors("static tbl: [4]UInt64 = [0, 0, 0, 0]\nfunc h() { }\n"
                       "func a() -> UInt64 {\n    return (&tbl).address + (&h).address\n}\n")
          == 0);
    CHECK(check_detail("func a(_ x: UInt64) -> UInt64 {\n    return x.address\n}\n")
              .first_message.find("no field or method 'address'")
          != std::string::npos);
}

TEST_CASE("Context.start takes a `() -> Never` entry and a UInt64 stack top (§14.14)") {
    const char* fns = "func task() -> Never {\n    while true { }\n}\nfunc plain() { }\n";
    CHECK(check_errors(std::string(fns)
                       + "func f() using Asm -> Context {\n"
                         "    return Context.start(entry: task, stack: 0x1000)\n}\n")
          == 0);
    CHECK(check_detail(std::string(fns)
                       + "func f() using Asm -> Context {\n"
                         "    return Context.start(entry: plain, stack: 0x1000)\n}\n")
              .first_message.find("must be a `() -> Never` function")
          != std::string::npos);
}

TEST_CASE("§4 a let binding and a read parameter can't be written") {
    auto r = check_detail("func f() { let x: Int32 = 1\n x = 2 }\n");
    CHECK(r.first_message.find("'x' is bound with `let`") != std::string::npos);
    auto p = check_detail("struct P { var a: Int32 }\nfunc f(_ q: P) { q.a = 1 }\n");
    CHECK(p.first_message.find("'q' is a `read` parameter") != std::string::npos);
    CHECK(check_errors("func f() { var x: Int32 = 1\n x = 2 }\n") == 0);
}

TEST_CASE("§4 a write through a view held in a let changes the view's memory") {
    CHECK(check_errors("func f(_ mp: MutPtr[UInt8]) using RawMemory {\n"
                       "    let d = MutSpan.raw(at: mp, count: 2)\n    d[0] = 1\n"
                       "    let q = mp\n    q.value = 3\n}\n")
          == 0);
}

// ---- §12.6 cfg follows the build target ------------------------------------
//
// Each source gates two `f`s on a cfg test; only the selected one returns
// Int32, so `g` checks clean exactly when the gate picked it.

namespace {

std::size_t cfg_pick_errors(std::string_view predicate, vestra::sema::TargetContext target) {
    std::string src = "@when(" + std::string{predicate} + ")\n"
                      "func f() -> Int32 { return 1 }\n"
                      "@when(!(" + std::string{predicate} + "))\n"
                      "func f() -> Bool { return true }\n"
                      "func g() -> Int32 { return f() }\n";
    return check_detail_target(std::move(src), std::move(target)).error_count;
}

}  // namespace

TEST_CASE("cfg.arch and cfg.pointerBits follow --target, not the host") {
    vestra::sema::TargetContext x86;
    x86.arch = "x86_64";
    CHECK(cfg_pick_errors("cfg.arch == .x86_64", x86) == 0);
    vestra::sema::TargetContext arm;
    arm.arch = "aarch64";
    CHECK(cfg_pick_errors("cfg.arch == .arm64", arm) == 0);
    CHECK(cfg_pick_errors("cfg.arch == .x86_64", arm) == 1);
    CHECK(cfg_pick_errors("cfg.pointerBits == 64", arm) == 0);
}

TEST_CASE("cfg.has folds against --target-features") {
    vestra::sema::TargetContext with;
    with.arch = "aarch64";
    with.features = {"lse2"};
    CHECK(cfg_pick_errors("cfg.has(\"lse2\")", with) == 0);
    vestra::sema::TargetContext without;
    without.arch = "aarch64";
    CHECK(cfg_pick_errors("cfg.has(\"lse2\")", without) == 1);
}

TEST_CASE("cfg.os is freestanding under --no-libc; cfg.profile follows --profile") {
    vestra::sema::TargetContext fs;
    fs.freestanding = true;
    CHECK(cfg_pick_errors("cfg.os == .freestanding", fs) == 0);
    vestra::sema::TargetContext rel;
    rel.profile = "release";
    CHECK(cfg_pick_errors("cfg.profile == .release", rel) == 0);
    vestra::sema::TargetContext dbg;
    CHECK(cfg_pick_errors("cfg.profile == .debug", dbg) == 0);
}

// ---- §12.6 rule 1: every @when branch is checked ---------------------------

TEST_CASE("an unselected @when branch is type-checked") {
    vestra::sema::TargetContext arm;
    arm.arch = "aarch64";
    auto r = check_detail_target("@when(cfg.arch == .x86_64)\n"
                                 "func f() -> Int32 { return notDefined }\n",
                                 arm);
    CHECK(r.error_count == 1);
    CHECK(r.first_message == "undefined name 'notDefined'");
}

TEST_CASE("an unselected branch sees its own declarations over the selected ones") {
    vestra::sema::TargetContext arm;
    arm.arch = "aarch64";
    CHECK(check_detail_target("@when(cfg.arch == .x86_64)\n"
                              "struct Frame { var rip: UInt64 }\n"
                              "@when(cfg.arch == .arm64)\n"
                              "struct Frame { var elr: UInt64 }\n"
                              "@when(cfg.arch == .x86_64)\n"
                              "func pc(_ f: Frame) -> UInt64 { return f.rip + helper() }\n"
                              "@when(cfg.arch == .x86_64)\n"
                              "func helper() -> UInt64 { return 1 }\n"
                              "@when(cfg.arch == .arm64)\n"
                              "func pc(_ f: Frame) -> UInt64 { return f.elr }\n"
                              "@when(cfg.arch == .x86_64 && cfg.os == .linux)\n"
                              "func other() -> UInt64 { return helper() }\n",
                              arm)
              .error_count
          == 0);
}

TEST_CASE("a const-expression array length folds, and must be a constant") {
    CHECK(check_detail("const LEN = 2\n"
                       "func f() -> [LEN * 2]UInt8 { return [1, 2, 3, 4] }\n")
              .error_count
          == 0);
    auto wrong = check_detail("const LEN = 2\n"
                              "func f() -> [LEN * 2]UInt8 { return [1, 2, 3] }\n");
    CHECK(wrong.error_count == 1);
    CHECK(wrong.first_message
          == "return value of type [3]UInt8 does not match function result type [4]UInt8");
    auto runtime = check_detail("func f(_ n: Int) -> Int32 {\n"
                                "    let a: [n + 1]Int32 = [1]\n"
                                "    return a[0]\n"
                                "}\n");
    CHECK(runtime.first_message
          == "array length names 'n', which is not a compile-time constant");
    auto negative = check_detail("const LEN = 2\n"
                                 "func f() -> [LEN - 5]UInt8 { return [1] }\n");
    CHECK(negative.first_message == "an array length must be a non-negative integer");
}

TEST_CASE("a bare name in a match pattern compares against an existing value") {
    CHECK(check_detail("func f(_ v: Int32, _ k: Int32) -> Int32 {\n"
                       "    return match v {\n"
                       "        case k: 1\n"
                       "        default: 0\n"
                       "    }\n"
                       "}\n")
              .error_count
          == 0);
    auto wrong = check_detail("func f(_ v: Int32, _ k: Bool) -> Int32 {\n"
                              "    return match v {\n"
                              "        case k: 1\n"
                              "        default: 0\n"
                              "    }\n"
                              "}\n");
    CHECK(wrong.first_message
          == "pattern value 'k' of type Bool does not match scrutinee of type Int32");
    auto missing = check_detail("func f(_ v: Int32) -> Int32 {\n"
                                "    return match v {\n"
                                "        case k: 1\n"
                                "        default: 0\n"
                                "    }\n"
                                "}\n");
    CHECK(missing.error_count == 1);
    CHECK(missing.first_message
          == "a bare name in a pattern matches an existing value, and 'k' is not one in "
             "scope; write 'let k' to bind it");
    // A bare name covers nothing, so the match still needs a default.
    auto open = check_detail("enum D { case a  case b }\n"
                             "func f(_ d: D, _ c: D) -> Int32 {\n"
                             "    return match d {\n"
                             "        case c: 1\n"
                             "        case .a: 2\n"
                             "    }\n"
                             "}\n");
    CHECK(open.first_message == "match is not exhaustive: case 'b' is not covered");
}

TEST_CASE("§4 a shift on constants by an amount outside 0 to the width is an error") {
    auto wide = check_detail("func f() -> Int32 { return 1 << 32 }\n");
    CHECK(wide.error_count == 1);
    CHECK(wide.first_message
          == "this shift on constants has an amount outside 0 to the width of Int32, so it "
             "would trap at run time");
    auto neg = check_detail("const K: Int8 = 1\nconst S: Int8 = K >> -1\n");
    CHECK(neg.error_count == 1);
    // In range: the bits shifted out of the top are lost, not an overflow.
    CHECK(check_detail("const A: Int8 = 3 << 7\n"
                       "const B: Int32 = 1 << 31\n"
                       "const C: UInt8 = 0xF0 << 2\n"
                       "const D: Int16 = -64 >> 15\n"
                       "func f(_ n: Int32) -> Int32 { return 1 << n }\n")
              .error_count
          == 0);
}

TEST_CASE("§4 integer arithmetic on constants that overflows its type is an error") {
    const std::string msg =
        "this arithmetic on constants overflows Int8, so it would trap at run time";
    auto lit = check_detail("func f() -> Int8 {\n"
                            "    let y: Int8 = 100 + 28\n"
                            "    return y\n"
                            "}\n");
    CHECK(lit.error_count == 1);
    CHECK(lit.first_message == msg);
    // Through consts, reported once at the inner expression.
    auto viaConst = check_detail("const Y: Int8 = 100 + 27\n"
                                 "const Z: Int8 = Y * 2 + 1\n");
    CHECK(viaConst.error_count == 1);
    CHECK(viaConst.first_message == msg);
    // `-MIN`, and an unsigned subtraction below zero.
    auto neg = check_detail("const M: Int32 = -2147483647 - 1\n"
                            "const N: Int32 = -M\n");
    CHECK(neg.error_count == 1);
    CHECK(neg.first_message
          == "this arithmetic on constants overflows Int32, so it would trap at run time");
    auto under = check_detail("const U: UInt8 = 3 - 4\n");
    CHECK(under.first_message
          == "this arithmetic on constants overflows UInt8, so it would trap at run time");
    // In range, and at the edge, is fine; so is arithmetic on a runtime value.
    CHECK(check_detail("const A: Int8 = 120 + 7\n"
                       "const B: Int8 = -128\n"
                       "func f(_ a: Int8) -> Int8 { return a + 100 + A }\n")
              .error_count
          == 0);
}
