# Spec gaps: the bootstrap compiler versus the current draft

*As of 2026-11-14, at commit `e40c3d4`.*

This file records where the bootstrap compiler (`vestra`, the C++26
implementation under `src/` and `include/vestra/`) falls short of the
current language definition:

- [`VESTRA_DRAFT.md`](VESTRA_DRAFT.md): Draft 3.2, the core language.
- [`VESTRA_ANNEX_A.md`](VESTRA_ANNEX_A.md): the consolidated bare-metal annex
  (Drafts 3.3, 3.4 and 3.5). It supersedes `VESTRA_DRAFT_3_3.md` and
  `VESTRA_DRAFT_3_4.md`.

It is a snapshot, not a plan. [`ROADMAP.md`](ROADMAP.md) remains the
priority-ordered menu, and [`HANDOFF.md`](HANDOFF.md) tracks the self-hosting
work. The self-hosted compiler is held to byte-identical output with the
bootstrap, so every gap listed here is inherited by `selfhost/` as well.

## How this was produced

Each chapter of both documents was walked rule by rule. Nearly every entry was
confirmed with a small probe program run through `vestra check` and
`vestra build`, and the generated C++ was inspected. The probes were scratch
files and are not kept in the tree. Entries confirmed only by reading the
source are marked *(code)*. Rules that work as written are not listed. At
least 45 core rules from §3 to §7 alone passed.

Each gap has one of four kinds:

| Kind | Meaning |
|---|---|
| **unsound** | Accepts a program the spec rejects, or emits C++ with undefined or different behaviour. The most important kind. |
| **missing** | The feature is rejected, or the name is unknown. |
| **weaker** | Accepted, but lowered to something weaker than the spec requires, such as a no-op, a host fallback, or a runtime check where a compile-time one is required. |
| **divergent** | Works, but with a different surface or semantics from the spec. Some of these are deliberate v0.5 simplifications, and are marked so. |

## Headline findings

1. **Several safety checks the spec makes static are not enforced.**
   - `let` bindings are mutable.
   - `copy` is accepted on any type.
   - A move inside a loop body is not caught.
   - Views (`Span`, `MutSpan`, `Str`), futures and raw-minted spans can escape
     their scope.
2. **Generated C++ can have undefined or reordered behaviour where Vestra
   defines it.**
   - `??` evaluates its right side eagerly in a global's initializer, or
     when it holds a `try`, `await`, `if` or `match`.
3. **Unfoldable comptime constructs degrade to a warning.** `build` prints
   "codegen does not yet support: expression" and emits
   `/* unsupported: expression */`. The output then either fails to compile
   or silently drops a statement. `comptime if` / `comptime match` in a body,
   `Type.structOf`, `as` reinterpretation and comptime calls to runtime
   functions all end up here.
4. **Annex A kernel lowerings exist only with `--no-libc`.** Building with
   `--target=aarch64` without `--no-libc` uses the hosted prelude:
   - system registers become memory cells;
   - `swapContext` is a no-op;
   - barriers become `std::atomic_thread_fence`.

   Even with `--no-libc`, the following are weaker than the spec:
   - `with InterruptsOff` never masks interrupts;
   - `PerCpu[T]` is a single shared slot;
   - the vector table is trampoline-only;
   - 10 of the 12 `vestra audit` modes do not exist.

   The Annex A acceptance criterion cannot be met today.
5. **Large parts of the §18 standard library do not exist**, and the builtin
   `Ordering` collides with the spec's comparison `Ordering`.

---

## Core draft (VESTRA_DRAFT.md)

### §3, §4: lexical structure, primitives, literals, bindings

| § | Gap | Kind | Evidence |
|---|---|---|---|
| §4 | Integer overflow traps in debug and wraps in release | weaker | Integer `+ - *`, `+= -= *=`, unary `-` and `MIN / -1` lower to prelude helpers that panic on overflow ("integer overflow in +"), computed in the operands' Vestra type, so an `Int8` overflows past 127. `--profile=release` defines `VESTRA_RELEASE` in the header, and they wrap there instead (never C++'s undefined signed overflow). Arithmetic on constants that overflows (`let y: Int8 = 100 + 28`, `-M` for `M` = `Int32` MIN) is a compile error. The 128-bit integers are checked at run time as the others are; the folder checks constants only to 64 bits, so a 128-bit product that fits can be rejected (`Int128(9223372036854775807) * 1000000000` "overflows Int128"). The self-hosted code generator emits the same helpers; the self-hosted checker doesn't report constant overflow. |
| §4 | `as` byte reinterpretation | missing (partial) | `as` is checked (both sides `Trivial`, one size and alignment, never into an enum) and lowers to `__builtin_bit_cast`. Sizes come from the `T.size` folder, so only primitives, vectors of them and structs of those can be reinterpreted. Nothing checks that the bytes are a valid value of the target, so `b as Bool` from a `UInt8` of 2 is accepted. `as?` is rejected, since the draft gives it no meaning (see [spec holes](#spec-holes-found-along-the-way)). |
| §4 | `addingChecked` result type | weaker | `addingChecked`, `subtractingChecked` and `multipliedChecked` exist on every integer type, but they return a plain `(T, Bool)`, not the draft's `(T, overflow: Bool)`: §17 gives tuples no element labels (see "Spec holes"). The other two names are this compiler's; the draft names only `addingChecked`. |
| §4 | `Enum.from(raw)` discriminants | weaker | `E.from(raw)` takes any integer and yields `E?`, but a case's discriminant is just its declaration index, and an enum whose cases carry payloads has none: the draft gives enums no explicit discriminants or raw type (see "Spec holes"). |
| §4, §12.1 | An interpolation folds to `StrConst` in a comptime context | weaker | In a `const` initializer, an interpolation whose every value folds (integers, floats, `Bool`, strings, other consts) is a `StrConst`: it emits as one literal, allocates nothing, and needs no `Alloc`. Values render as the runtime `{}` format would. Other comptime contexts (a `comptime func` body, `comptime { }`) still build a `String`. The self-hosted compilers don't fold strings. A `const` annotated `String` lowers to an immutable `inline const std::string` (built at startup, not at compile time). |
| §4 | `StrConst` copies freely | weaker | A `StrConst` is Trivial, as are `Ptr[T]` and `MutPtr[T]`: each copies at every use, so one may go to two `sink` parameters. The self-hosted checker doesn't know `StrConst` as a written type, so it rejects a parameter annotated with it. |
| §4, §13 | A literal meeting a `Float32` | divergent | The C++ backend emits a float literal as a C++ `double`, so `x * 0.1` with `x: Float32` computes in double and rounds once at the end, where the literal is a `Float32` and the product rounds in float. The results can differ in the last bit. The LLVM backend computes in the operands' type. |
| §17.4 | A range `for` in the C++ backend | unsound | `for x in lo..hi` lowers to `for (auto x = lo, __vstr_end = hi; x <= __vstr_end; ++x)`. `auto` takes each bound's C++ type, so `lo..255` with `lo: UInt8` doesn't compile (uint8_t vs int), and an inclusive range ending at the type's maximum never ends (`x <= MAX` always holds, and `++x` wraps or is undefined). The LLVM backend tests for the last value before stepping. |
| §3 | A block's tail value is its result | missing (partial) | `{ K }` with an untyped const gives "can reach the end of its body without returning". |
| §3, §17.1 | `'\u{...}'` char escapes | weaker | `\u{HEX}` works in char and string literals (lowered to C++'s `\U`), and a char literal may be any one UTF-8 character (`'é'`). Escapes are otherwise C++'s and aren't validated. Both emitters lower `\u{HEX}`. A `Char` spliced into an interpolation (`"\(c)"`) is UTF-8 encoded; elsewhere `Char` stays byte-oriented (`s.chars()` yields one `Char` per byte, so a non-ASCII string splits into bytes that re-encode differently). |
| §3 | Identifiers that are C++ keywords | missing | A declaration named with a C++ keyword (`mutable`, `class`, `signed`, `double`) is rejected with a diagnostic that asks for a rename, since the C++ backend writes names as they are. Words that are only contextual in C++ (`final`, `override`) and a payload enum's cases (lowered as `<case>_t`) are accepted. The backend does not rename them yet. |
| §6, §17.1 | Byte-char literal `b'/'` | weaker | `b'/'` is the byte's value, a `UInt8` (an integer context may widen it), and works as a pattern. It must be one ASCII character or a byte escape (`\n`, `\t`, `\r`, `\0`, `\\`, `\'`, `\"`, `\u{..}` up to FF). The self-hosted lexers don't have it. |
| §17.1 | Unicode identifiers | weaker | `café`, `größe`, `π` work in all four front ends and lower as the same UTF-8 names. Every non-ASCII byte is taken as part of a name, so which scalars a name may hold is judged by the C++ compiler, not by Vestra's lexer (an emoji is accepted here and rejected by clang). |

### §5: ownership and exclusivity

| § | Gap | Kind | Evidence |
|---|---|---|---|
| §5 | The builtin math names `e`, `pi`, `tau`, `sin`, `cos`, `tan`, `sqrt` | weaker | They sit in the global scope with no declaration: a top-level declaration of the same name replaces the builtin, and a local shadows it. `pi`, `tau` and `e` lower to their shortest round-trip literals (they were emitted as undeclared C++ names, so any runtime use failed to compile). The self-hosted code generator keeps the name in any function that binds it anywhere, so C++ scoping still finds the right one. `sin` and friends lower to the C library's `double` functions. |
| §5 | Small `Trivial` structs copy implicitly | weaker | A struct copies implicitly when it isn't generic or linear, has no `deinit`, and every field is a scalar, a `StrConst`, a raw pointer or another such struct, in 16 bytes or less (two registers; an empty struct counts). So `struct P { var a: Int32 }` may go to `sink` twice. A generic struct, and one holding an array, an optional, a tuple or an enum, still moves even when its contents are Trivial. The draft says "register-sized" without a number, and 16 bytes is this compiler's reading. The C++ still passes these with `std::move`, which copies them. |
| §7 | Capturing a `var` in a closure | missing | Rejected outright: function types are plain function pointers, so a capturing closure can't be one. |

### §6: structs, enums, opaque types, layout

| § | Gap | Kind | Evidence |
|---|---|---|---|
| §19.2 | A branch's value moves on every path | weaker | An `if` / `match` used as a value moves the place each branch yields (`let c = if k { a } else { b }`), and both checkers mark every such place moved after it, not only the one the taken branch yields; the other stays live at run time and drops at its scope's end. A linear place yielded by some branches only is reported as leaking on the others. A linear call result yielded as a branch's value (`if k { relay(c) } else { ... }`) is reported as dropped ("the linear value this call returns ... is dropped"), a false positive. |
| §6 | `deinit` | weaker | Checked as an `inout` method with no capabilities, so `print` in a `deinit` is "missing capability 'Log'". It runs from a C++ destructor guarded by a live flag that a move clears: once per value at scope exit, and on the old value before an assignment. A `sink` parameter is a C++ `T&&`, so for an argument that is a place (`consume(p.a)`, a match binding) the `deinit` runs where that place dies, at the caller's scope exit, not in the callee as §19 has it; a temporary argument dies at the end of the caller's statement. The LLVM backend runs it in the callee, so the two backends differ in when, not whether. A `with` statement in a `deinit` body fails to parse ("undefined name '<unsupported-in-quote>'"); a function the `deinit` calls can open one. A `deinit` type's copies are deleted, and it constructs through a positional constructor, since it is no longer an aggregate. Stricter than the draft: a `deinit` gets no capabilities even when the type stores some. The self-hosted code generator doesn't lower `deinit`. |
| §6 | `embed` fields | missing (partial) | Memberwise init rejects the embed label ("not constructible (yet)", `resolver_call.cpp:1223`). The explicit `e.t.p` path fails. Ambiguous promoted names are not diagnosed. |
| §6 | Sub-patterns in a match whose arms leave | unsound | When an arm `return`s or `break`s, the C++ backend lowers the match to an if-chain that tests only each enum pattern's case: a literal or nested sub-pattern (`.circle(0)`, `.moved(.north, _)`, in an or-pattern too) is never tested, so `.circle(0)` matches every circle. The C++ emitter's expression-form match and the LLVM backend test them (`tests/e2e/llvm/ll_enum_nested.vst`). |
| §6 | A type that holds itself by value | unsound | Accepted: `enum Chain { case more(Chain) case done }`, or a struct and an enum that hold each other, has no finite size. The C++ output fails to compile (an incomplete type); the LLVM backend reports "a type that holds itself by value". |
| §6 | Two methods of one struct with the same name | unsound | Accepted: a call resolves to the first, and `@when` on a method isn't applied, so a gated pair is two definitions too. The C++ output then fails to compile ("class member cannot be redeclared"); the LLVM backend reports "a second method with the same name". |
| §6 | Or-patterns that bind | unsound (partial) | Sema accepts alternatives that bind different names, or one name at different types (`.a(let x) \| .b(let y)`, `.l(let n: Int32) \| .r(let n: Int64)`), and records only the first alternative's binding; the C++ output then fails to compile, and the LLVM backend reports "an or-pattern whose alternatives bind different names or types". The C++ backend declares an or-pattern's names only at the top of an arm in a match whose arms don't leave: in a leaving statement-form match, or nested in a payload, its output doesn't compile (`tests/e2e/llvm/ll_enum_or_only.vst` pins the LLVM answer). A false `where` guard retries the next alternative of a top-level or-pattern (both backends); for a nested one the draft doesn't say, and the LLVM backend reports the guard. |
| §6, §19.3 | A change to a scrutinee ends its bindings | weaker | A non-trivial `match` / `if let` binding reads its scrutinee in place, so a change to the scrutinee (an assignment, an `&` argument, a mutating method, a move) while the arm runs makes a later use of the binding an error ("take `copy s` before the change"). The change is tracked by the name it goes through, not the path: `match h.m { case .text(let s): { h.hits += 1; use(s) } }` is reported though `h.hits` and `h.m` don't overlap. The tracking isn't flow-sensitive: a change on a path that leaves the arm still ends the binding after the branch. The LLVM backend refuses any such change while an arm that binds runs, even after the binding's last use ("changing a value while a `match` arm or `if let` borrows part of it"). |
| §6 | `@repr(wire)` byte order | missing | "@repr(wire) is not supported yet". |
| §6 | Exhaustiveness beyond enum scrutinees | weaker | Checked only when the scrutinee is an enum (through nested enum, `Bool` and wildcard payload patterns). A match on an integer, `Bool`, tuple or optional with no `default` is not checked, and a tuple sub-pattern counts only when all its elements are wildcards. A value no arm takes is undefined behaviour in the C++ output (`std::unreachable()`); the LLVM backend panics with "no match arm matched" (`tests/e2e/llvm/ll_match_nomatch.vst`). |
| §6, §17.2 | Enum methods | weaker | `func`, `inout func` and `sink func` in an enum body lower to a free function `__vstr_<Enum>_<m>` that takes the receiver as `self` (`const E&`, `E&`, or moved in), and a call on an enum value calls it. A generic enum's methods are templates. A generic enum's or struct's method may name the type's parameters in its signature; called on an instance they are the instance's arguments. The prototypes sit after the enum, not in the hoisted block, so a struct method defined earlier can't call one. |
| §15 | Declarations in any order | weaker | The header forward-declares every type and repeats every non-generic function's prototype ahead of the definitions, so a signature may name a later type and a method may call a later function. A struct or enum that holds a later type by value (a field, a payload, an optional, an array or tuple element) has that type's definition moved up ahead of it; a cycle of by-value types can't be ordered and keeps source order. A generic function's template prototype is hoisted too, so a method or another template may call one declared later. One case is left: a prototype whose signature uses a const as an array length (it stays in place, since the const isn't declared that early). |
| §6, §17.6 | Slice patterns and struct patterns | missing | "expected pattern". |
| §17.6 | A bare identifier pattern matches an existing value | weaker | `case k:` compares the scrutinee against the local, parameter, const or static `k` with `==` (`let k` binds), at the top of an arm, in a tuple, an or-pattern, `.some(k)` or an enum case's payload (`.a(k)`), over a number, string, tuple, optional or payload-free enum. A bare name covers nothing for exhaustiveness. A value of a payloaded enum has no `==`, so a bare name matching one is still rejected ("not supported yet"). The self-hosted checker doesn't check the name's type against the scrutinee. |
| §17.7 | An enum case's payload sub-patterns | weaker | `.down(3)`, `.r(false, .y)`, `.s(.box(let w))`, `.q(0 \| 1)` and `.t((0, let b))` test the payload before binding from it, and a case's later arms take what they miss. They used to be ignored, so the first arm for a case took every value of it. Tuple scrutinees still reject an enum element (`case (.x, .y):`). |
| §7, §9, §18 | `.none` as the empty optional | weaker | `.none` is `nil` wherever an optional is expected, and any other leading-dot case fills an optional of its enum (`let c: Color? = .red`). For an optional of an enum that has its own `none` case, `.none` means the empty optional. `.some(x)` builds a present optional (`std::optional<T>(x)`), and in a `match` over an optional `.some(p)` and `.none` test presence, `p` matching the wrapped value. A guard may read the pattern's bindings. vgen lowers these at the top of a pattern only (it can't type a `.some` nested in a tuple), and its throwing-match path (`__vstr_mh`) still emits no pattern bindings at all. |

### §7: functions, generics, protocols

| § | Gap | Kind | Evidence |
|---|---|---|---|
| §7 | Argument labels on every call | weaker | Calls to a declared function or method must supply exactly each parameter's label. A call through a function value isn't checked (function types carry no labels), and enum-case payload labels are optional: `Shape.rect(3, 4)` is accepted, though a label that is given must be the payload field's. |
| §17.2 | Default arguments `= expr` | weaker | A call may leave out trailing parameters that have a default. Each default is checked once against its parameter type and filled in at the call. A name in it resolves where the function is defined, as a macro template's does: an imported function's default may name only public declarations of its module. Arguments are positional, so a defaulted parameter must not come before one without a default. Defaults are evaluated at each call. The self-hosted code generator fills them for free functions only, not for methods. |
| §17.5 | Explicit type arguments on a function call, `id[Int32](1)` | weaker | A generic function takes its type arguments in brackets, in declaration order. They win over what an argument would infer, and lower to C++ template arguments; a wrong count, or brackets on a non-generic function, is an error. Each must be a bare type name, as on construction (`id[Vec[Int32]]` isn't read as a type). Const generics are still only inferred. |
| §7 | A const generic `N` as a value in the body | weaker | `N` is a value of its declared type (`Int` by default) in a generic function's body and in a generic struct's methods. It lowers to the template parameter cast to that type. Construction may name the arguments in brackets (`Buf[4](…)`, `Buf[LEN](…)`, `Cell[Int32](…)`; a const argument must fold to an integer), and the self-hosted checker doesn't type a const-generic struct's construction. |
| §17.3 | Const-expression array lengths `[N + 1]T` | weaker | A length may be an integer expression. One whose names are all consts (or a const generic an instantiation binds) folds to a fixed length, so `[LEN * 2]T` checks as `[4]T`; a negative result or a name that is a runtime value (a local, a parameter, a static) is an error. One over an unbound const generic stays symbolic and is compared by its text, so `[N + 1]T` matches only itself. It lowers as written into the C++ bound. The self-hosted checker folds no length, so any length that isn't a plain count accepts any count. |
| §7 | Bounds `Primitive`, `Trivial`, `Copyable`, `Iterator` | missing | "bound 'Primitive' is not supported yet". (`Ord` and `Hashable` are checked as `Comparable` and `Hash`.) |
| §7 | Protocol conformance | missing | An extension missing a required method is accepted. A protocol method on a bounded `T` gives "no field or method". Extensions on primitive types don't attach. |
| §7 | `some P` | missing | Erased to the protocol type. `-> some Shape` returning `Sq` is a type mismatch. |
| §7 | `dyn P` existentials | missing | `let d: dyn Shape = Sq(...)` is a mismatch. |
| §7 | Associated types (`type Element = ...` in a conformance) | missing | Parse error. The spec's grammar has no production for it either; see [spec holes](#spec-holes-found-along-the-way). |
| §7 | `@retroactive` is required on a foreign conformance | missing | `extension Int32: Hashable {}` is accepted. |
| §7 | Operator overloading via `static func +` | missing | "expected 'let', 'var', 'embed', or 'func' inside struct". |

### §8: capabilities

| § | Gap | Kind | Evidence |
|---|---|---|---|
| §8 | A closure's row | weaker | A closure's type carries the row of the function type it is given, and its body is checked against that row. A closure handed straight to a builtin (`map`, `filter`, `parallel`, `mapError`) keeps the authority of the place it is written, since the spec's combinators are row-polymorphic and the builtins have no row parameter to bind. |
| §8 | Row polymorphism, `(T) using C -> U ... using C` | missing | "cannot infer generic parameter 'C'". |
| §8, §19.7 | `with Cap = value` binds and passes a real value | divergent (v0.5) | Capabilities are a set of names. The bound value is not type-checked (`with Alloc = 42` passes), and codegen discards it as `(void)(...)`. No hidden parameter is passed. |
| §8 | A capability name is a value in scope (`Log.info(...)`) | missing | "no field or method 'info'". |
| §8 | An unused `using` capability warns | missing | No warning is given. |
| §8, §15 | `vestra audit` extracts each function's row | missing | No `--capabilities` mode exists. |

### §9: errors and optionals

| § | Gap | Kind | Evidence |
|---|---|---|---|
| §19.9 | `??` short-circuits | weaker | A default with an effect (a call, an index, a division) runs in a callback handed to `__vstr::coalesce`, so `o ?? p(7)` calls `p` only when `o` is none; a plain default (a name, a literal, a member) still reads as `value_or`. Two forms stay eager: a const or static initializer (no block scope for the callback to capture from), and a default holding a `try`, `await`, `if`, `match` or other expression whose control flow a callback would change. |
| §9 | `Ptr[T]?` is niche-optimized to one word | weaker | The C++ backend lowers it to `std::optional<const T*>`, so an `@extern("C")` function returning `Ptr[T]?` (a C `T*`) is declared with a different ABI and clashes with a libc declaration. The LLVM backend has the niche: `Ptr[T]?` and `MutPtr[T]?` are one `ptr`, `.none` null (`tests/e2e/llvm/ll_ptr_only.vst`). A pointer minted from address 0 (which §14 says a `Ptr` never is) reads as `.none` there once made optional, and as `.some` in the C++ backend. |
| §9, §18 | A string literal where a `String?` is wanted | divergent | Accepted: `v.push("x")` on a `Vec[String?]`, `s ?? "x"`, a `String?` argument. The C++ backend's `std::optional<std::string>` takes no `string_view`, so its output doesn't compile; the LLVM backend copies the literal into a String and wraps it (`tests/e2e/llvm/ll_opt_only.vst`). |
| §9 | A throwing method | missing | Accepted: `inout func next() throws(E) -> Int32`. The C++ backend declares the method with its plain result type and returns `std::unexpected` from it, so its output doesn't compile; the LLVM backend returns a Result like any throwing function (`tests/e2e/llvm/ll_throws_only.vst`). |
| §9 | A statement-form `do` whose body ends in a Unit call | missing | `do { …; println(x) } catch e { … }`: the C++ backend returns the call's `void` from the body's `std::expected<void, E>` lambda, so its output doesn't compile (a body ending in an assignment or a `let` does). The LLVM backend lowers it (`tests/e2e/llvm/ll_throws_only.vst`). |
| §9 | `throw` inside a `catch` handler | unsound | Accepted when the enclosing function `throws(E)`. The C++ backend lowers the handler's `throw e` to `(void)(e); std::unreachable()`, so control falls into undefined behaviour (a trap at -O0) instead of the error leaving the function; the LLVM backend passes it on (`tests/e2e/llvm/ll_throws_only.vst`). |
| §9 | `nil` on the left of `==` / `!=`, and `.some` / `.none` sub-patterns in exhaustiveness | weaker | `nil != a` is rejected ("operands of different types: Never? vs Int32?"); `a != nil` works. A match whose arms cover a payload's optional with `.held(.some(let n))` and `.held(.none)` is "not exhaustive: case 'held(_)' is not covered". |
| §9 | Panic behaviour (`abort` / `hang` / `reset`) set per executable | missing | A hosted panic is hard-wired to `std::abort` (`cpp_emitter.cpp:3648`). No manifest exists. |
| §17.4 | `do` with several `catch` clauses and pattern catches | missing (partial) | One `catch` only, and it takes a name, not a pattern. A bare `catch {` is rejected. |

The core error model works as specified: typed `throws` only, `try` needs an
enclosing `throws`, `try?`/`try!`, `do`/`catch` and `mapError`.

### §10: heap and views

| § | Gap | Kind | Evidence |
|---|---|---|---|
| §10, §19.4 | Owned containers of views | weaker | A `Vec` / `HashMap` / array of views carries its elements' sources: a `split` of a local, `push` / `set` / `xs[i] =` of a local's view, an element read back out (index, `get`, `for`), a write of a local's view into a container the caller owns (`self.items`, an `inout` parameter), and a view stored into a field or element (`self.name = v`, `w.name = v`, `ws[0].name = v`) are all checked, as a statement, as a whole match arm, or as a `let` initializer (`let u = xs.push(v)`; every write returns Unit, so no larger expression can use one). A closure body's writes are not tracked, but a closure can't capture a container of views unless it is passed straight to a `nonescaping` parameter (row below), so they can't leave the function. |
| §7, §10 | A closure capturing a view | weaker | An escaping closure may not capture a non-escapable value or a container of views (`Vec[Str]`), so a returned or stored closure can't carry a view out. One passed straight to a `nonescaping` parameter, `parallel`, `.mapError`, `map` or `filter` may. `map` and `filter` are lazy, so their iterator holds the closure past the call. An iterator that holds a view, through such a closure or through a source iterator that is one, is a view itself: `map`, `filter`, `take`, `zip` and a span's `chunks(of:)`. An escaping closure can't capture it, and it can't be held across an `await`. The self-hosted checker has no iterator types, so it still admits these. |
| §10 | `Buffer[T]`, `Buffer(fixed:)` | missing | "undefined name". `Vec` is the substitute. |
| §10, §11 | `Arc[T]` | missing | "undefined name". |
| §10 | `StridedSpan[T]` | missing | "unknown type". |
| §10 | Library allocators, and drop freeing through the allocator that built the value | missing | No `Arena`, `ObjectPool` or `FixedAllocator`. `Box.new` lowers to `std::make_unique`, the global heap. |

### §11: concurrency

| § | Gap | Kind | Evidence |
|---|---|---|---|
| §11 | A real concurrent runtime | divergent (v0.5) | Single-threaded cooperative scheduler. `parallel` runs its chunks sequentially (`cpp_emitter_prelude.cpp:144`). |
| §11.2 | `parallel(over: world.chunks(8)) { slice in ... }` is an ordinary library function | divergent | It is a builtin, `parallel(data, chunks, body)`. The spec's trailing-closure form fails to parse. |
| §11.1 | Bounded channels | weaker | Unbounded. `Channel.new(capacity: 4)` is accepted, and the capacity is silently dropped. |
| §11.1 | `select` send-when-ready arm | missing | "select event must be a Future[T] or a channel receive". |
| §11.1 | `timeout` on a mixed channel/future select | missing | Rejected by design (ROADMAP §2, slice 6). *(docs)* |

### §12: compile-time execution and metaprogramming

| § | Gap | Kind | Evidence |
|---|---|---|---|
| §12.1 | `comptime` purity beyond calls | weaker | A `comptime func` can't declare capabilities, and comptime code can't call a runtime function or a capability-gated builtin (`print`, `readFile`, `memcpy`, ...). Other unfoldable comptime code still degrades to a warning (headline 3). |
| §12.1, §12.6 | `comptime if` / `comptime match` | missing | Rejected at module scope. The statement-arm `match` fails to parse. In a body it checks OK, then lowers to `/* unsupported */`, which silently dropped an assignment in one probe. |
| §12.6 rules 1, 3 | Every `@when` branch is checked in its own configuration | weaker | Unselected declarations are type-checked, grouped by identical predicate text; a group sees its own declarations over the selected ones of the same name, and any other unselected declaration whose name is otherwise undefined. There's no implication between predicates, so the build-target gates themselves (wide-atomic features, `--no-libc` types) apply the selected configuration, and rule 3 (a reference to a declaration the configuration lacks) is not diagnosed. The self-hosted checker treats every `@when` declaration as present, so same-name branches are duplicate definitions there. |
| §12.6 | `cfg.os` for a hosted cross build | weaker | `cfg.arch`, `cfg.pointerBits`, `cfg.has` and `cfg.profile` follow `--target`, `--target-features` and `--profile`; `cfg.os` is `.freestanding` under `--no-libc` and otherwise the compiler's host OS, since `--target` names only an architecture. `cfg.endian` is always `.little` (every supported target is). |
| §12.6 | `cfg.has` with manifest-declared features, and `cfg` as a value | missing | With no manifest, `cfg.has` admits only the ISA features the compiler acts on (`lse2`, `cx16`); any other is "unknown cfg feature". It folds against `--target-features`. `cfg` is undefined outside `@when`. `cfg.option` knows only `cache_line_bytes` = 64. |
| §12.6 rule 3 | The diagnostic names the missing configuration | missing (partial) | Only a plain "undefined name". |
| §12.2 | `Type` as a value (`t.fields` on a `Type` param) | missing | Only `Point.fields`, with a concrete name, works. |
| §12.2 | `Type.structOf(fields:)` | missing | Checks, then emits nothing. |
| §12.2 | Reflection of enum cases, function signatures and attributes | missing | Field `offset` is 0 at macro-expansion time. *(code)* |
| §12.3 | Protocol `comptime` default implementations (`Self.fields`, `self[f]`) | missing | "expected expression, got Self". |
| §12.3 | `derive` as adoption of a reflective default | divergent | Each derive is hand-written C++ emission (`cpp_emitter.cpp:260`, `:547`). |
| §12.3 | `derive` over arrays, tuples and `Vec` | weaker | Each field and payload is checked against the derived protocol, but the check follows what the C++ lowering supports: `[N]T` and tuples have no `Hash` (no `std::hash` for `std::array` / `std::tuple`), and a `Vec` field conforms only to `Eq` and `Clone`. A field typed by the target's generic parameter is checked only by clang at instantiation. |
| §12.3, §18.1 | `compare()` | weaker | `a.compare(b) -> Ordering` works on numbers, `Char`, strings and any type that derives `Ord`, through `<`; a type's own `compare` method wins. `Ordering` is the §18.1 enum (`less`, `equal`, `greater`), and the atomic memory order is spelled `MemoryOrder` (see "Spec holes"). It is not yet a protocol requirement a user type can satisfy by hand for a `T: Ord` bound: only `derive(Ord)` does. `Bool`, optionals, arrays, tuples and `Vec` have no ordering. |
| §12.4 | Hygiene across modules | weaker | A name in an expression macro's template resolves at the defining module's scope, past any use-site local, and is emitted module-qualified. An imported macro is called by its qualified name (`@mlib.addK(x)`, see "Spec holes"). Its template names resolve among that module's *public* declarations: naming a private one is an error, because the expansion may only name what the caller could write. Only expression macros can be imported; a declaration macro (`@bitField` on a struct) is still found in its own unit only. `gensym()` is still the way to make a fresh name. |
| §12.4 | `.asType()`, splices in struct-name position | missing | "expected struct name". |
| §12.4 | Builder API (`Decl.struct(...)`, `Expr.call(...)`) | weaker | In a declaration macro: `Expr.ident(name)`, `Expr.literal(v)`, `Expr.member(base, name)`, `Expr.call(callee, [args])`, `Expr.binary(op, l, r)`, `Decl.field(name, type)`, `Decl.struct(name, [Field])` and `Decl.func(name, [Field], result, body)`. Each builds what the matching `quote` would (see "Spec holes" for the signatures). A misuse fails the expansion and names the builder. There are no builders for statements, enums, methods or labelled arguments, and an expression macro is still a single `quote` template, so builders work only in declaration macros. |
| §12.4 | `error(at:, msg)` from a macro | missing | The macro fails with "did not expand to a declaration list". |
| §12.4 | `quote` yielding a `Stmt` | missing | "expected expression, got let". |
| §12.4 | `quote` only inside a comptime func | divergent (extension) | A plain function may use `quote` as an identity template. |
| §12.4 | A marker attribute read only by a macro | missing | An attribute is known only if the compiler acts on it or it names a `comptime func` of the same unit. A user marker that a macro of another name reads through `d.attribute(...)` (as the spec's `bitField` reads `@bits`, which happens to be built in) is "unknown attribute". |

### §13: numerics and SIMD

| § | Gap | Kind | Evidence |
|---|---|---|---|
| §13.1 | `%`, bitwise ops and shifts on `[N]T` | missing | "supports only elementwise + - * /". |
| §13.1 | Scalar broadcast (`v * 2`) | missing | Rejected. |
| §13.1 | Comparisons to `[N]Bool` masks, and vector `select` | missing | `select(...)` parses as the concurrency form. |
| §13.1 | Swizzles, reductions, `any`/`all`, saturating ops, `shuffle` | missing | "no field or method". |
| §13 | Explicit vector lowering, no reliance on the auto-vectorizer | divergent | A loop over `std::array` relies on the C++ compiler's auto-vectorizer. |
| §13.3 | `@deterministic` FP contract | missing | "attribute '@deterministic' is not supported yet". |
| §13, §18.8 | `core.math`, `Matrix`, `Quat` | missing | Unknown module or type. |
| §13 | Math functions over `Float32` | missing (partial) | `Float64` only. |
| §13 | `Soa[T]` | missing (partial) | Works. The open items are in ROADMAP §9. *(docs)* |

### §14 (core draft): systems programming and FFI

| § | Gap | Kind | Evidence |
|---|---|---|---|
| §14.1 | `Ptr.load()`, unchecked indexing | missing | |
| §14.2 | `Mmio.narrowed(to:)`, `MmioRegion(base:size:)` minting | missing | The `Mmio` capability carries no value (`capability.hpp:32`). |
| §14.3 | `Volatile[T]`, `Volatile(in:at:)` | missing | "unknown type". The annex's `MmioView` is the substitute. |
| §14.3 | `@volatile` fields | missing | "attribute '@volatile' is not supported yet". |
| §14.5 | `@interrupt` with no arguments | divergent | It requires an `inout TrapFrame` first param, which is the annex's model. |
| §14.6 | `import c` synthesizes declarations, `T*` becomes `Ptr[T]?` | missing | It lowers only to `#include`, and `@extern` prototypes are hand-written. *(code)* |

### §15: modules, ABI, tooling

| § | Gap | Kind | Evidence |
|---|---|---|---|
| §15 | Packages and a manifest | missing | One file per module (`driver.cpp:463`). There is no package concept. The `@embed` manifest is a CLI flag. |
| §15 | `package` / `internal` / `private` visibility | missing (partial) | Only `public` resolves across modules. `private` is never enforced (`resolver_generics.cpp:283`). |
| §15 | Tier V ABI (capabilities as params, editions, link check) | divergent | Capabilities are erased. `throws` is `std::expected`. Symbols are Itanium-mangled in a namespace, with no edition tag. |
| §15 | Tier C `@repr(C)` | weaker | Plain C++ standard-layout struct. Probably correct, but not checked against the platform ABI. |
| §15 | `vestra new` / `test` / `doc` | missing | `fmt` prints to stdout only. |
| §15 | `audit --capabilities` / `--unsafe` / `--abi` | missing | `--safety` stands in for `--unsafe`. |

**The backend is C++26, not LLVM.** The spec names LLVM for v1, and several
spec guarantees follow from that choice:

- Tier V calling conventions and edition-stamped symbols cannot be expressed.
- Reproducible builds depend on the host C++ compiler.
- FP-contract semantics are inherited from C++. Integer overflow and most
  evaluation order are overridden by the emitter (the §4 and §19.9 rows).

### §16: deliberate omissions

`unsafe`, `yield`, `null`, `class`, `#ifdef`, `any(N)` and `try`/`catch` are
all correctly rejected, as are the `T: Send` / `T: Sync` bounds (unknown
protocols) and the `@strict` / `@forExpansion` attributes (unknown
attributes). `<` on a struct with no ordering passes sema and
fails in clang.

### §18: standard library surface

- **Missing entirely:**
  - Containers: `Buffer`, `Arc`, `StridedSpan`, `HashSet`, `TreeMap`,
    `BitSet`.
  - Sync primitives: `Mutex`, `RwLock`, `MemoryOrder`.
  - Allocators: `Arena`, `ObjectPool`, `FixedAllocator`, `Pool`.
  - Runtime and others: `Cooperative`, `Executor`, `Volatile`, `Hasher`,
    `Sink`, `Matrix`, `Quat`.
  - The spelled-out `Optional[T]` and `Result[T, E]`. Only `T?` and `throws`
    exist.
- **`Ordering`:** the builtin `Ordering` is the §18.1 comparison result
  (`less`, `equal`, `greater`), and the atomic memory order is
  `MemoryOrder` (see "Spec holes"). A user type named either is a duplicate
  definition.
- **Protocols:** an `Iterator` with `type Element` does not parse.
  Iteration is structural, via a `next()` method. `Eq`, `Hash`, `Display`
  and the rest exist only as `derive` names, not as protocols.
- **Iteration (§18.7):** `zip`, `take`, `map` and `filter` are free functions,
  not iterator methods (`resolver_call.cpp:253`). `skip`, `enumerate` and
  `chain` are missing. `Range` does not compose with the combinators.
- **Views:** `Span.slice(_:)` is missing, and `count` is a property, not a
  method.
- **Text:** `String.push(Char)` and `asStr()` are missing. `Str.chars()`
  demands `using Alloc`, so it is not a borrowing iterator. Slicing a
  `StrConst` yields `Str`.
- **Concurrency:** `Channel.bounded` is missing, as is `Buffer.chunks`. The
  `parallel` signature differs from the spec.
- **`Box`:** `Box.new(1)` infers `Box[Int]` even where `Box[Int32]` is
  expected.

### §19: formal semantics (rules not covered above)

| § | Gap | Kind | Evidence |
|---|---|---|---|
| §19.6 | Consumed only by the type's consumer or a destructure | weaker | A linear value is dropped only by a function of the module that declares its type, which is this compiler's reading of "the type's consumer". Elsewhere a `sink` parameter of that type is owed a consumer like a local: an empty `func dropit(_ h: sink res.Handle) { }` in another module is "never consumed". Within the declaring module any `sink` function still drops it, and only a parameter whose type is the linear struct itself is checked, not one holding it (an `Optional`, a container or another struct). No destructure form exists. The self-hosted checker reads one file, so the rule never applies there. |
| §19.6 | Panic paths need not consume linear values | weaker | A path that ends in a call returning `Never` (`panic`, or a function declared `-> Never`) owes its linear values nothing: a branch, a match arm or a whole body ending in one is not a leak, and a match arm that panics doesn't take part in the join. Only a path whose last expression is such a call (or an `if` / `match` whose every branch is) counts; code after a mid-block `panic` is still checked. The self-hosted checker recognizes only a named function call, not a method returning `Never`. |
| §19.9 | Left-to-right evaluation of arguments and operands | weaker | A call with two or more arguments that can do something (a call, an index, a division, or anything the emitter doesn't recognize as plain), a binary operator whose operands both can, and an interpolation with two or more such splices are built through the prelude's `lr`, whose braced list C++ evaluates in order. Struct construction is a braced list already, but C++ evaluates designators in field order, so `P(y: f(), x: g())` calls `g` first (the LLVM backend evaluates in written order). Not covered: a builtin lowered to its own C++ (a `Vec` method, `parallel`, a conversion), a call whose callee itself can do something (`a().f(b(), c())`), a struct with a `deinit` (constructed with parentheses), an assignment (C++ evaluates `a[i()] = f()` right side first), and a global's initializer. |

Linear obligations do carry correctly through `Optional`, `Box` and generic
structs, contrary to an older ROADMAP note.

---

## Annex A (VESTRA_ANNEX_A.md)

The real kernel lowerings exist only under `--no-libc`. With
`--target=<arch>` and no `--no-libc`, the hosted prelude applies:

- system registers are memory cells;
- `swapContext` is a no-op;
- barriers and cache operations are fences or no-ops.

The table below describes the `--no-libc` build unless it says otherwise.

| § | Gap | Kind | Evidence |
|---|---|---|---|
| Audit table | Twelve `vestra audit` modes | missing (10 of 12) | Only `--sysreg`, `--no-libc` and `--safety` exist (`driver.cpp:215`). `--bss`, `--atomics`, `--extern`, `--vec-table`, `--raw-pointer`, `--mmio`, `--barriers`, `--cache-rounding`, `--interrupts-off`, `--context-switch` and §14.7.1's `--kernel-init` are absent. |
| §14.12.3 | `audit --sysreg` coverage | weaker | The walker skips `while`/`for`/`match` bodies and struct methods (`driver.cpp:894`). One probe with four gated writes reported one. There is no privilege column. |
| §15.5 | `audit --no-libc` lists the symbols the build resolved | weaker | It lists the source `@extern`/`@symbol` declarations only. |
| §4.5 | `@noinit` storage is not in scope as a value | divergent | Only `&buf` names plain storage, a `Context` included. A `@noinit` `Atomic`, `AtomicTaggedPointer`, `PerCpu` or `Padded` of one stays in scope, used through its methods, because no initializer form exists for those cells. `&buf` itself needs no capability; reading or writing through the pointer does. |
| §4.5, §12.2 | `T.size` over optionals and enums | missing | "can't compute K.size at fold time": the folder lays out only primitives, arrays of them and structs of those, so `@noinit` byte storage for such a type is sized by hand (the spike's `KERNEL_BYTES`, held to `sizeof` by its build). |
| §6.7 | `@alias` | weaker | Emits `[[gnu::alias("other")]]` with the unmangled name inside a namespace, and clang rejects it: "alias must point to a defined variable or function". |
| §6.8 | `@padding`, anonymous `embed _:`, flexible array members | missing | Parse errors. |
| §6.8 | `Type.of(T)`, top-level `comptime { assert(...) }` | missing | `T.size` and `T.fields[i].offset` do work. |
| §7.8 | `@inline(.always)` failure is a correctness error | weaker | Left to `[[gnu::always_inline]]`. A recursive `.always` passes sema. |
| §14.6.3 | `&table[i]` slot address | missing | "&decl operand must be a static or func identifier". |
| §14.6.1 | Calling conventions are lowered | weaker | `@extern("hvc64")` and `("win64")` are validated, then emitted as plain `extern "C"`. |
| §14.4 rule 1 | An implicit clobber is an error | weaker | Checked only with a named `--target`, one instruction at a time, in the C++ front end only. On aarch64, an undeclared written register is an error: a destination, a load pair, a store-exclusive status, a writeback base, or `bl`'s `x30`. So is a flag write (`adds`, `cmp`, `msr nzcv`) or a sysreg write (`msr daif, ...`), which is named in `clobbers:` and dropped from the C++ list. On x86_64 (AT&T syntax) the model covers the destination operand and flag writers. It also covers the implicit registers of `cpuid`, `rdtsc`, `rdmsr`, `syscall`, one-operand `mul`/`div`, `cmpxchg`, `xchg`, `leave` and the string instructions (with `%rcx` under `rep`). On riscv64 it covers `rd`, plus `ra` for `call` / one-operand `jal`, and `t1` for `tail`. Not modelled: SIMD register lists (`ld1 {v0.16b, v1.16b}`), `casp`'s second register, x86 control-register / MSR / segment-base writes, RISC-V CSR writes, and what an `svc` / `hvc` / `smc` / `ecall` callee writes. A balanced `push` / `pop` still counts as a write. Asm in a `@naked` function is exempt. |
| §14.5.2 | `@interrupt(class: .sync, fromEL1: true)` | missing | Labeled arguments are a parse error. |
| §14.5.1 | `core.systems.trap` frame types (`AArch64TrapFrame`, ...) | missing | "unknown type". |
| §14.5.3 | Vector-table lowering rule | weaker | aarch64 only (`cpp_emitter.cpp:1329`). Every slot is a stub that branches to one shared common path, which dispatches through a pointer table: no body inlined in the slot, no `.text.vec_table.<i>` sub-sections, no FP/SIMD save. x86_64 and riscv64 get a plain function-pointer array, not an IDT or `stvec` table. |
| §14.7 | `@boot` is "Vestra in surface" under seven rules | divergent (stricter) | The body may contain only `asm`. The hand-off is a raw `"b kmain"` string, unchecked and unmangled. The spilled-argument and comptime-`Trivial` rules are not checked: a nine-argument `@boot` passes. |
| §14.7.1 rules 2, 3 | Call-graph reachability, `Alloc`-init ordering | missing | Only the `using` rows are enforced. *(code)* |
| §14.7.1 rule 5 | One-way: ordinary code may not reach `@kernel_init` | weaker (self-hosted) | Calls and `&f` are rejected in both front ends. The self-hosted checker knows only the file's own free `@kernel_init` functions, not `@kernel_init` methods or ones reached through a module path. |
| §14.8 | `PerCpu[T]` layout | weaker | One `alignas(64)` slot shared by every hart (`cpp_emitter_prelude.cpp:369`). `slot(hartId)` ignores `hartId`. No `[MAX_HARTS]` array, and no `tpidr_el1` / `gs` / `tp` read. |
| §14.9.1, §14.9.3 | Ordering legality for an ordering held in a variable | weaker | A literal `.case` is a compile error; an ordering held in a variable is checked where it runs, and one the operation can't carry panics rather than reaching the C++ atomic. The self-hosted code generator doesn't emit the run-time check. |
| §14.9.2 | Orderings default to `.seqCst` | divergent | The ordering argument is mandatory. |
| §14.9.3 | CAS argument labels | divergent | Labels are optional: positional `compareExchange(0, 1, .seqCst, .acquire)` is accepted. A label that is given must be the one for its position, so reordered labels are an error rather than a silent swap. |
| §14.9.2 | `fetchSet` / `fetchClear` on `Atomic[Bool]` | missing | |
| §14.9.3 | `@retry_loop` and `withRetry` | weaker | The three-clause predicate is checked in both front ends, naming the failing clause. A site counts toward clause 2 only on an `Atomic` the checker can type. The annex's generic `withRetry[T: Primitive]` can't be written yet, because the `Primitive` bound is missing (§7 row), and the standard library has no `withRetry`. (`@allow_weak_cas` on a statement admits every weak CAS in that statement. On a declaration it is still "not supported yet".) |
| §14.9.4 | Wide-atomic gate on `aarch64 +lse` / `x86_64 +cx16` | divergent | It requires `lse2` and rejects plain `+lse`. A host or unset target bypasses the gate (`resolver.cpp:203`), so a lock-based libatomic fallback is possible. It is checked at compile time, not at link time. |
| §14.10 | `Cpu.` / `Cache.` / `Tlb.` namespaces, labeled `range:` / `scope:` | divergent | Free functions only. "undefined name 'Cpu'". |
| §14.10.3 | `cleanDataRounding` / `invalidateDataRounding` | missing | |
| §14.10.3 | Strict cache-range alignment | weaker | A runtime `panic` using the `CTR_EL0` line size, not a compile error against `cfg.option`. Hosted builds make every cache op a no-op. |
| §14.10.6 | `prefetch` | missing | |
| §14.11.1 | Debug-build alignment check | missing | The prelude `MmioView` is a bare volatile pointer. |
| §14.12.2 | Register spellings and typed handles | divergent (minor) | `currentEL` is unknown (the table spells it `currentel`). Every handle is `UInt64`. |
| §14.12.4 | Link-time privilege check | missing | The register table has no privilege data. |
| §14.13 rules 1, 6 | `with InterruptsOff` masks on entry and restores on every exit | weaker (no-op) | Lowers to a bare `{ }` block even with `--no-libc --target=aarch64`. Nothing in `src/codegen/` mentions `InterruptsOff`. |
| §14.14 rule 1 | `Context.size` via reflection | missing | "can't compute Context.size at fold time". |
| §14.14 rule 4 | `FpContext`, `saveFp` / `restoreFp` / `disableFp` / `enableFp` | missing | "unknown type 'FpContext'". |
| §15.4 | Compiler-emitted intrinsics have Vestra-supplied bodies | weaker | `memcpy` and friends lower to `__builtin_mem*`, with no in-tree bodies required. `@stack_protector(.strong / .all)` emits nothing. There is no `__vestra_overflow_trap`, because there is no overflow checking. |
| §15.5 rule 1 | Exactly one `@panic_handler` per binary | weaker | Checked per unit. The hook is `[[gnu::weak]]`, so a binary with no handler silently halts. |
| §15.5 rule 3 | The handler receives file and line | weaker | `panic()` passes an empty file and line 0 (`cpp_emitter_prelude.cpp:1936`). |
| §15.5 | `profile.freestanding.no_libc = true` is a build-time guarantee | weaker | A CLI flag, not a manifest entry. Undeclared externals are not rejected, and the generated artifact is not walked. |

---

## Spec holes found along the way

These are problems in the spec itself, not in the compiler:

- §17's `s-member` grammar has no production for `type Element = ...` inside a
  conformance, although §7 relies on it.
- The hashing protocol is named `Hash` in §18 and `Hashable` in §7.
- `Ordering` names both the comparison result (§18.1) and the atomic memory
  order (Annex §14.9.1). The compiler keeps `Ordering` for the comparison
  result and calls the atomic order `MemoryOrder`. Its cases (`.relaxed`
  … `.seqCst`) are unchanged, so only code that writes the type name
  differs from the annex.
- §4 doesn't say what a shift does when its amount is negative or at least
  the operand's width. Decided (2026-12-01) to follow §4 overflow: it traps
  in debug ("shift amount out of range") and the amount is taken mod the
  width in release. The shift happens in the operands' type, so bits
  shifted out of the top are lost and `>>` on a signed type is arithmetic.
  On constants an out-of-range amount is a compile error. Both backends do
  this; the draft's §4 text still needs the rule.
- §4 checks `x.to[T]()` but says nothing of the conversion-call form
  `Int32(x)`. Decided (2026-12-01): from a float to an integer type it is
  checked as `to` is (a value whose truncation doesn't fit, NaN included,
  panics in every profile); between integers it still truncates or extends
  like `toWrapping`.
- §4 types `addingChecked` as `(T, overflow: Bool)`, but §17's tuple type
  is `'(' type (',' type)+ ')'`, with no element labels.
- §4's `Command.from(raw)` "checks the discriminant", but nothing in the
  draft gives an enum discriminants: no raw type, no `case go = 1`.
- §15 does not say whether `internal` is module-scoped or package-scoped.
- §17.1's `CHARLIT`, `STRING` and `BYTESTRING` use an `ESCAPE` production
  the draft never defines. The bootstrap takes C++'s escapes plus `\u{HEX}`.
- §12.4 names a builder API (`Decl.struct(…)`, `Expr.call(…)`, …) that
  `quote` is sugar over, but gives no signatures. The bootstrap's are its
  own, each the exact equivalent of one quote: `Expr.ident(String)`,
  `Expr.literal(value)`, `Expr.member(Expr, String)`, `Expr.call(Expr,
  [Expr])`, `Expr.binary(String op, Expr, Expr)`, `Decl.field(String,
  type)`, `Decl.struct(String, [Field])` and `Decl.func(String, [Field],
  type, Expr)`, where a type is a reflected `f.type` or a type-name String
  and a `[Field]` is `d.fields` or `Decl.field` values.
- §12.4 says how a macro is invoked (`@name` where it is written) but not how
  an imported one is named, and §5 keeps imports out of the unqualified
  scope. The bootstrap calls it by its qualified path, `@mlib.addK(x)`. It
  is also silent on whether an imported macro's template may name a private
  declaration of its module. The bootstrap says no, by §12.4's rule that a
  macro can only produce code the developer could have written by hand.
- Annex §14.9.3 and §14.12.3 put `@allow_weak_cas` and `@no_auto_barrier`
  on a statement, but §17.4's `statement` has no attribute prefix, and a
  statement opening with `@name(...)` is already an expression (a macro or
  intrinsic call). The bootstrap reads only those two words as statement
  attributes; each applies to the one statement after it.
- Annex §14.9.3 writes the retry shape `repeat { … } while !r.succeeded`,
  but `repeat` is not in §17's keyword list and §17 has no `repeat`
  statement. The bootstrap reads `repeat` as contextual, like `asm`: an
  identifier opening a statement and followed by `{`.
- Annex §14.14's `swapContext(saving: MutPtr[Context], ...)` has no direct
  source: `&decl` yields a `Ptr[T]?` (Annex §14.6.3), so the saving side
  goes through `MutPtr.unchecked(fromAddress: (&ctx).address)` under
  `RawMemory`. And in an argument, `&ctx` is the `inout` marker, not
  `&decl` (§14.6.3 says position disambiguates them, but both are prefix
  `&` in the same position), so the pointer is bound first.
- §17.6's `literal` pattern is the §17.5 `literal`, which has no sign, so a
  match on a signed integer can't spell `case -1:`. The bootstrap follows
  the grammar and gives "expected pattern" at the `-`. Every
  integer literal is still range-checked against the scrutinee's type (§4).
- §17's grammar has `expr as? type` and lists `as?` among the operators, but
  no section says what it does: whether it checks a discriminant, a value's
  validity, or a dynamic type. The bootstrap rejects it.

## Not determined

- Whether freestanding output assembles and links on all three targets. Only
  one aarch64-none-elf unit was compiled.
- Whether the aarch64 vector stub is correct at run time (`sp_el0`, nested
  exceptions).
- Whether `@repr(C)` layout matches the platform ABI on every target.
- How `--target-features` reaches the C++ compiler's `-march`.
- Reverse-order destruction across every scope exit (`break`, `return`,
  `throw`); it follows C++'s, which the run test covers only for a block's end.
- Re-checking of macro output for exclusivity and capabilities. Type checking
  and the `Asm` gate are confirmed.
- Cross-module capability enforcement.
