# Roadmap

The path forward for the Vestra compiler. It lists what is left to do and in
what order, and nothing about what is already done: `git log` is the record of
shipped work, and an item is deleted from this file in the same commit that
finishes it.

Companion documents:

- [`VESTRA_DRAFT.md`](VESTRA_DRAFT.md) and
  [`VESTRA_ANNEX_A.md`](VESTRA_ANNEX_A.md): the language definition.
- [`SPEC_GAPS.md`](SPEC_GAPS.md): every place the compiler falls short of
  that definition, with the probe that showed it. This roadmap orders that
  list; it does not repeat its evidence. Section references below (for
  example "Gaps §5") point into it.
- [`HANDOFF.md`](HANDOFF.md): orientation for the self-hosting work and how
  a session proceeds.

## Where things stand

- **Bootstrap compiler** (`vestra`, C++26, `src/` and `include/`): parses,
  checks and transpiles the whole working language to C++26, hosted or
  freestanding (`--no-libc`, with aarch64 / x86_64 / riscv64 lowerings). It
  boots a bare-metal aarch64 kernel (the Vestra-POC spike: GICv3, EL0
  domains, IPC capabilities).
- **Self-hosted compiler** (`selfhost/`, written in Vestra and built by the
  bootstrap): the lexer and parser are byte-identical to the bootstrap's; the
  sema covers resolution, capabilities, exclusivity, ownership including the
  linear rules, and a subset of type checking; codegen produces byte-identical
  C++ for 136 of 150 corpus files and for every spike module without inline
  asm.
- **The C++ backend is the ceiling.** The spec names LLVM for v1, and a
  family of guarantees cannot be kept while Vestra lowers to C++ (Gaps,
  "The backend is C++26"): defined overflow, left-to-right evaluation, the
  FP contract, the Tier V calling convention and edition-stamped symbols,
  niche-optimized `Ptr[T]?`, and reproducible output independent of the host
  C++ compiler.

## The next phase: lower to LLVM IR

The next phase replaces the C++ transpile step with direct lowering to LLVM
IR. Vestra stops inheriting C++ semantics and gets the code generation its
spec assumes.

### Shape

1. **A typed, lowered IR inside the compiler.** Today codegen walks the AST
   and the sema side tables and prints C++ text. LLVM wants explicit control
   flow, explicit temporaries and explicit types. The first step is a small
   mid-level IR between sema and the backend: basic blocks, SSA-free
   locals, explicit moves and drops, evaluation order fixed left to right,
   `try` / `match` / `if let` desugared to branches. This is also where the
   ownership facts sema already computes (moves, linear consumption,
   `deinit` points) become drop instructions.
2. **Emit textual LLVM IR** (`.ll`) from that IR and hand it to `llc` /
   `clang` for object code. Textual IR keeps the compiler free of the LLVM
   C++ API, works the same from the bootstrap and from the self-hosted
   compiler, and is easy to diff in tests.
3. **Bring the language over in order of dependency:**
   1. Scalars, arithmetic, control flow, functions, the C ABI (`@extern`,
      `@repr(C)`).
   2. Structs, enums with payloads (tagged unions), `T?` with the pointer
      niche, `throws` as a result pair, `match`.
   3. Ownership: moves, drops, `deinit`, `Box`, `Vec`, `String`, `Span`
      (done in the LLVM backend; "Where it stands" says how).
   4. The runtime: panic, the hosted entry point, the freestanding profile,
      and the Annex A intrinsics as LLVM intrinsics or inline asm. Done
      when the LLVM backend lowers each of these, hosted and with
      `--no-libc` (where the C++ backend's freestanding tests build them):
      - `panic` and `@panic_handler`; the hosted entry point (done);
      - the freestanding profile: `--no-libc` with `--target`, a target
        triple, no libc symbol in the object;
      - statics: initialized, `@noinit`, written through their address
        (`&s`, `.address`), with `@section` / `@align` / `@symbol`;
      - `Atomic[T]` with real orderings (load, store, exchange, the
        `fetch` operations, strong and weak compareExchange, 128-bit);
      - barriers, cache and TLB maintenance, and the pipeline hints
        (`memoryBarrier`, `syncBarrier`, `instructionBarrier`,
        `compilerFence`, `cleanData` …, `tlbInvalidate…`,
        `waitForInterrupt` / `waitForEvent` / `signalEvent`, `relax`,
        `nop`), and the memory intrinsics;
      - `Sysreg` reads and writes;
      - `Context` and `Scheduler.swapContext`;
      - vector tables and `@interrupt` handlers;
      - the function attributes `@inline`, `@stack_protector` and
        `@kernel_init`.
   5. Generics by monomorphization, closures, `async` / `spawn` /
      `Channel` / `parallel`.
   6. The rest of Annex A's types: MMIO views and `Volatile`,
      `PerCpu`, `AtomicTaggedPointer`, `with InterruptsOff`.
4. **Retire the C++ backend** once the spike kernel and the example corpus
   build and run through LLVM. Until then both backends stay green.

**Where it stands.** `vestra build --backend=llvm` lowers a checked unit
through the mid-level IR (`include/vestra/codegen/mir.hpp`,
`src/codegen/mir_lower.cpp`) to a `.ll` (`src/codegen/llvm_emitter.cpp`).
It covers part of step 3.1: integer (to 128 bits), float and Bool scalars, locals, `if` (also as
a value), `while` / `repeat`, `for` over a range, `break` / `continue` (labeled too), calls, `const` values,
numeric conversions (float to integer checked), `StrConst` / `Str` literals and values,
`==` on them, `print` / `println` / `eprint` / `eprintln` (of an interpolation
too, printed piece by piece) and `panic(msg)`, owned `String` (from a
literal, an interpolation, `copy` or a call; `len()`, `==`; `read` and
`sink` arguments; dropped on every exit from its scope), `Vec[T]` of
scalars, views and Strings (`Vec.new`, `push`, `len`, bounds-checked
`v[i]` reads and writes, `for x in v`, copies; a change to a Vec a `for`
is iterating is reported), `args()` (`main` saves argc / argv when the
program calls it), `@extern("C")` declarations, and §4 checked arithmetic
(overflow, division, shifts) in both profiles. From 3.2: structs
(the memberwise initializer, its arguments in written order; field reads,
writes and compound assignments, nested too; methods, with `self` passed
by address: read, `inout` and `sink` receivers), including fields that own
memory (a String, a Vec, a struct holding one: dropped and copied field by
field; a `push` to a Vec field); and enums (construction as `.c(...)` or
`E.c(...)`, methods, `==` without payloads, and `match` on an enum:
case, literal, nested and or-patterns, `let` bindings, `where` guards,
`default`, as a value or a statement; an or-pattern's alternatives bind
the same names, one slot each, and a false guard on a top-level one tries
the next alternative), including payloads that own memory
(dropped and copied by the case held; a binding borrows the payload, and
a change to the scrutinee while an arm borrows it is reported); and
`match` on an integer, a Bool, a Str or a String (literals, ranges, a
bare name's value, bindings; a value no arm takes panics). A Vec's
elements may be structs and enums (sized by LLVM; `v[i]` is a place, so
`v[i].x = …` and an `inout` method on it work; owned elements dropped and
copied one by one, a type that holds itself through a Vec too: drop and
copy glue are per-type functions).
`T?` is an enum `{ none, some(T) }` per T (`nil` all zero; a T where a T?
is wanted is wrapped): `??`, `if let` (a borrowed binding), `!`, `== nil`,
`match` on `.some(p)` / `.none`, `?.` on a field, `take()` and `put(v)`;
with the pointer niche: `Ptr[T]?` / `MutPtr[T]?` are one `ptr`, `.none`
null, bit-identical to a C `T*` across `@extern`. (§A3 raw pointers lower
that far: `Ptr.unchecked(fromAddress:)`, `.value` reads and writes, as
fields and elements; `with Cap { … }` without a value is a plain block.)
`throws(E)` returns a Result enum `{ ok(T), err(E) }`: `throw`, `try`
(to the innermost `do`'s handler, or out of the function, dropping what is
open), `try?`, `try!`, and `do { … } catch e { … }` with a `where` guard
that passes the error on; methods throw too.
An enum is a tagged union: the i32 tag, then one region its cases'
payloads share, sized by the emitter's layout calculator (a checked build
checks each case fits by LLVM's own numbers before `main`).
From 3.3: a struct's `deinit` (sema's synthesized `inout` method) runs
from the drop glue once per value, while a hidden live flag (the struct's
last field: set by the initializer, cleared by a move or a drop) says the
value is live; then the fields drop in reverse declaration order.
`Box[T]` is one pointer to a heap cell (null when empty): `Box.new(v)`,
`b.value` read and written in place, as a field, a payload (a type may
hold itself through it) or a Vec element; dropping it drops the pointee
and frees the cell. A `linear` struct lowers as any struct: sema has
proved each value consumed, and its module's consumers drop it. A value
holding a `deinit` type, a Box or a linear struct is never copied: a use
sema doesn't count as a move (a Vec element read by value) is reported. `Span[T]` and
`MutSpan[T]` are a borrowed `{ data, count }` view (one representation;
sema checks the writes): `Span.raw(at:count:)` / `MutSpan.raw`, `count`,
`isEmpty`, a bounds-checked `s[i]` read and written in place,
`let (lo, hi) = s.split(at: k)` (k clamped to the count), and
`s.chunks(of: n)` (a `for` over it, its `count`, chunk `i`); an `[N]T`
passes where one is wanted, viewing the array where it lies. 3.3 is done.
`[N]T` vectors are an LLVM `[N x T]` in place: literals, `.zero`, a
folded `const`, nesting, and a bounds-checked `a[i]` read and written;
owned elements drop last first and copy one by one, and such an array
moves whole. A Vec's elements may be Vecs (each inner one dropped and
copied through the element glue).
From 3.4: `--no-libc` builds the freestanding profile (with `--target`,
the module's triple is ARCH-none-elf): nothing from libc, so a panic
calls the unit's `@panic_handler` (hosted too, before the default path)
and then parks the CPU (`wfe` / `hlt` / `wfi`), `abort()` parks it, and
string equality compares in the module rather than through memcmp.
`tests/e2e/llvm/fs_build.sh` assembles such a build for the target and
fails if its object needs a symbol the C++ backend's freestanding object
doesn't. Statics are module globals (never `constant`): a folded
initializer, `@noinit` zero storage, `@section` / `@align` / `@symbol`,
read by name and written through `&s` (a `Ptr`) and `.address`.
`Atomic[T]` (an integer, a Bool in a byte, 128 bits) lowers to LLVM's
atomic load, store, atomicrmw and cmpxchg (weak too); `CASResult` is a
`{ succeeded, actual }` struct. A literal ordering reaches LLVM as
written; one held in a variable gets the C++ backend's run-time checks
(the same panics) and then runs `seq_cst`, which is never weaker. The
builtin payload-less enums (`MemoryOrder`, `TlbScope`, ...) are tag
enums. The barriers, pipeline hints, cache and TLB maintenance and memory
intrinsics are module functions with the C++ prelude's bodies: hosted,
fences and no-ops (`zeroData` zeroes); freestanding, the target's
instructions for aarch64, x86_64 and riscv64 (the same alignment checks
and panics; what an extension gates, INVPCID or Zicbom / Zicboz, is
decided where the IR is assembled). `fs_build.sh` also compares the
system instructions in the two backends' objects (registers normalized),
so their lowerings can't drift; where this compiler has no RISC-V backend
the riscv64 IR is verified but its asm isn't assembled, as for the C++
build. `Sysreg.X.read()` / `.write(v)` read the register table both
backends share: hosted a zero-initialized cell, freestanding `mrs` /
`msr`, `rdmsr` / `wrmsr` on the MSR, `csrr` / `csrw`; a write to a
gated register is followed by the post-write barrier (`isb`,
`sfence.vma`, a fence) outside a `@no_auto_barrier` function. Functions
take `@inline`, `@section`, `@weak`, `@visibility`, `@kernel_init` (a
sema rule) and `@stack_protector` (as the C++ backend: no per-function
canary). `Context` is 256 bytes (16-aligned as a static);
`Scheduler.swapContext` is a no-op hosted and, freestanding, a naked
function with the C++ prelude's save / restore (fs_build.sh diffs the
two disassemblies instruction for instruction); `Context.start` builds
the register image. A function used as a value is its address.
Anything else, and any build with imports, is reported as not lowered
yet. 3.2 is done; a struct across the C ABI and `@repr` (3.1)
and `derive` are reported. Next in 3.1:
a struct across the C ABI and `@repr(C)` (and the other layout
attributes), `inout` parameters, imports, `derive`, tuples, `Char`,
`for` over an iterator, a float splice (printf can't match std::format's
shortest form), 128-bit constants past the Int64 range, and
`@panic_handler`.
`print` goes through `printf("%.*s")`, so a NUL inside a string ends its
output there; the C++ backend prints the whole view. Tests:
`tests/e2e/llvm/` (`run_diff.sh` is the behavioural differential; its
third, `--llvm-checks` build runs under ASan with a leak count, so a
double free, a use after free or a leak fails it).

A named owned value (a `String`, a `Vec`, a struct or enum that owns
memory) that sema finds moved (the ownership checker's consumption facts,
`Resolution::is_move`) is **moved** when it lies in storage the function
owns: a `let` / `var`, a `sink` parameter, a field of one, or a `match` /
`if let` binding's part of its scrutinee. The part is left all zero, and
all zero is the drop flag (an empty String or Vec, a struct whose live
flag is clear), so a scope that moved it on some paths only drops nothing
there. Any other use by value still **copies**: a `read` parameter,
`self`, an element, and the uses sema doesn't count as moves (`if c { a }
else { b }`, a `sink` method's receiver). An owned value made partway through an expression sits in a
statement temporary until its consumer takes it, so a `try` that leaves
later in the expression drops it (the only way out mid-expression today:
sema types a branch that returns, breaks or continues as Unit, so such a
branch can't stand where a value is wanted).

### Testing once byte-identity no longer applies

The current oracle is byte-identical C++ between the two compilers. That stays
for the front end (tokens, AST dumps, diagnostics), but LLVM output has no
reference to match. The backend is held instead to:

- **Behavioural differential:** each example and e2e program runs under both
  backends and must produce the same output and exit status. The C++ backend
  is the reference until it is retired.
- **IR snapshot tests** for the lowering rules the spec pins (overflow traps,
  evaluation order, `&+` wrapping, vector-table layout, atomic orderings).
- **The spike kernel** booting on QEMU, as now (`tools/run.py`,
  `tools/test.py`, `tools/flaws.py`).

### Gaps the LLVM backend owns

These are listed in SPEC_GAPS as unsound or weaker, and every one comes from
lowering to C++. They are fixed by the new backend, not patched in the C++
emitter, unless a patch is a few lines and closes an unsoundness the spike can
hit:

- ~~Integer overflow traps in debug (Gaps §4).~~ Done in the LLVM backend
  (checked `+ - *`, shifts, conversions; wrapping in release).
- ~~Division by zero traps (Gaps §4).~~ Done in the C++ emitter: `/`, `%`,
  `/=` and `%=` go through the prelude's `idiv` / `irem` unless the divisor
  is a nonzero literal.
- ~~`&+ &- &*` wrap (Gaps §4).~~ Done in the C++ emitter, through prelude
  helpers.
- ~~Bounds-checked `[N]T` and `Span` indexing (Gaps §19.10).~~ Done in the C++
  emitter: a single index lowers to the prelude's `__vstr::at`.
- ~~Left-to-right evaluation of arguments and operands (Gaps §19.9).~~ Done
  in the LLVM backend, which evaluates in written order (struct
  constructor arguments too).
- ~~`??` evaluates its right side lazily (Gaps §19.9).~~ Done in the C++
  emitter for any default with an effect; a global's initializer and a
  default holding `try` / `await` / `if` / `match` stay eager.
- ~~`Ptr[T]?` is one word (Gaps §9).~~ Done in the LLVM backend (the
  pointer niche).
- The `@deterministic` FP contract (Gaps §13).
- Tier V ABI: capabilities as parameters, editions, the link-time check
  (Gaps §15); lowered calling conventions such as `hvc64` / `win64`
  (Annex §14.6.1).
- Explicit SIMD lowering of `[N]T` rather than reliance on the
  auto-vectorizer (Gaps §13).
- ~~`as` byte reinterpretation, which needs layout knowledge the C++ path
  never had (Gaps §4).~~ Lowered to `__builtin_bit_cast` on the C++ path.

## Before and alongside the backend: front-end soundness

These gaps are in sema and do not depend on the backend. They should be closed
first, in both front ends (bootstrap and `selfhost/sema.vst`, held to
identical diagnostics), because the new backend will trust whatever sema
accepts. Ordered by how likely each is to let a wrong program through:

The Annex A list (MMIO payloads, fences, `using InterruptsOff`,
`@kernel_init` addresses, `@noinit` values, `self` typing, variable
orderings, `Atomic[T]`, `swapContext`) is closed, and so is the list of
sema-side `unsound` rows from the Gaps tables below:

1. ~~Integer literals range-checked against the target type (`return 300` as
   `Int8`; Gaps §4).~~ Done.
2. ~~Exclusivity across an `inout` method receiver (`p.bump(&p.a)`; Gaps
   §19.3).~~ Done.
3. ~~`send` takes its argument by `sink` (`ch.send(b); return b.n`; Gaps
   §11.1).~~ Done, with `Box.new`.
4. ~~No moving a field out of a `deinit` type (`take(r.b)`; Gaps §6).~~
   Done.
5. ~~`nonescaping` closure parameters, and a closure's capability row (Gaps
   §7, §8).~~ Done.
6. ~~Opaque types inherit no operations (`==` on an opaque `EntityId`; Gaps
   §6).~~ Done, with struct comparisons and compound assignment.
7. ~~String interpolation needs `using Alloc` (Gaps §4).~~ Done.
8. ~~`as` byte reinterpretation checks size, alignment and `Trivial` (Gaps
   §4).~~ Done, and lowered to `__builtin_bit_cast`.
9. ~~`derive` validation beyond `Default` (Gaps §12.3).~~ Done.
10. ~~An implicit `asm` clobber is an error, and the weak-CAS loop shapes
    (Annex §14.4, §14.9.3).~~ Done (asm on aarch64 only), with the
    `repeat { … } while !r.succeeded` shape.
11. ~~`Vec.push` takes its value by `sink` (Gaps §18).~~ Done.

The codegen-side `unsound` rows (overflow traps, evaluation order) belong
to the backend work above. A name spelled as a C++ keyword is rejected with a diagnostic until the
backend renames it.

## Self-hosting

The self-hosted compiler moves to the LLVM path with the bootstrap; it does
not keep chasing the C++ output.

- **Sema breadth.** Over `examples/`, `vsema` still reports about 470 lines
  that `vestra check` does not: built-in types it doesn't know, string `+`,
  and other inference gaps. Closing these is the main front-end work, and
  it's the precondition for the self-hosted compiler checking real programs
  on its own.
- **Literal typing.** `vsema` types a number literal as `Int` and patches
  that only where a value meets a declared type. A real expected-type pass,
  as the bootstrap has, removes a class of false positives.
- **Codegen to C++.** The corpus burndown (136/150) stops here. vgen keeps
  passing its differentials so it stays usable as a second front-end check,
  but new lowering work goes into the IR and LLVM backend.
- **Imports.** vgen and vsema find imported modules only in the entry file's
  directory; they need `-I` search roots, as the driver has.
- **Inline asm** stays bootstrap-only until the LLVM backend, where it becomes
  LLVM inline asm in one place for both compilers.
- **The self-hosting milestone:** the self-hosted compiler, built by the
  bootstrap, compiles itself to a working binary through the LLVM backend,
  once that backend is ported from the bootstrap.

## Language features still missing

Roughly in order of how much existing or kernel code wants them (details in
SPEC_GAPS):

1. **Protocols for real:**
   - conformance checking, and protocol methods on a bounded `T`;
   - extensions on primitive types;
   - associated types, `some P`, `dyn P`;
   - operator overloading via `static func +`;
   - `@retroactive`.

   (Gaps §7)
2. **Functions:** default arguments; explicit type arguments on calls; const
   generics as values and in array lengths (`[N + 1]T`) (Gaps §7, §17).
3. **Errors and optionals:** `.none`; several `catch` clauses and pattern
   catches (Gaps §9).
4. **Comptime and reflection:**
   - `comptime if` / `comptime match`;
   - `Type` as a value and `Type.structOf`;
   - reflection of enum cases, signatures and attributes;
   - protocol `comptime` defaults;
   - macro hygiene, the builder API, `error(at:)`, statement quotes.

   (Gaps §12)
5. **Patterns:** slice patterns and struct patterns; a bare identifier that
   matches an existing value, `case k:` (Gaps §6, §17.6).
6. **Structs:** `embed` construction and promotion; `@repr(wire)` byte order;
   `@padding`, anonymous `embed _:`, flexible array members (Gaps §6, Annex
   §6.8).
7. **Lexical:** `'\u{...}'` escapes, `b'x'` byte chars, Unicode identifiers
   (Gaps §3).
8. ~~**Conversions:** `x.to[T]()` / `x.toWrapping[T]()`, `addingChecked` and
   friends, `Enum.from(raw)` (Gaps §4).~~ Done; `from` reads a case by its
   declaration index, since the draft gives enums no discriminants.
9. **Modules and packages:** a package manifest, `package` / `internal` /
    `private` visibility, the panic-behaviour setting (Gaps §15, §9).
10. **Concurrency:** a real multi-threaded runtime, bounded channels, `send`
    by `sink`, `select` send arms, `parallel` as the spec's library function
    (Gaps §11).
11. **SIMD:** `%`, bitwise ops and shifts, scalar broadcast, masks, swizzles,
    reductions, `shuffle` (Gaps §13).
12. **C interop:** `import c` synthesizing declarations, with `T*` as
    `Ptr[T]?` (Gaps §14.6).

## Standard library (§18)

Missing entirely, in rough order of need:

- **Containers:** `Buffer` (with `Buffer(fixed:)` and `chunks`), `Arc`,
  `StridedSpan`, `HashSet`, `TreeMap`, `BitSet`.
- **Sync:** `Mutex`, `RwLock`.
- **Allocators:** `Arena`, `ObjectPool`, `FixedAllocator`, and drops through
  the allocator that built the value.
- **Iteration:** the combinators as `Iterator` methods, plus `skip`,
  `enumerate` and `chain`; `Range` composing with them; a borrowing
  `Str.chars()`.
- **Text:** `String.push(Char)`, `asStr()`; slicing a `StrConst` yields a
  `StrConst`.
- **Protocols as protocols:** `Eq`, `Hash`, `Display` and the rest, not only
  `derive` names. (~~`compare()` returning `Ordering`~~ done; the atomic
  memory order is `MemoryOrder`.)
- **Spelled-out types:** `Optional[T]`, `Result[T, E]`.
- **Numerics:** `core.math`, `Matrix`, `Quat`, and math over `Float32`.

## Annex A (bare-metal) deepening

Most of this is cheaper to do once, in the LLVM backend, than twice:

- **`with InterruptsOff`** masks on entry and restores on every exit (today a
  bare block).
- **`PerCpu[T]`:** one slot per hart, read through `tpidr_el1` / `gs` / `tp`.
- **Vector tables:**
  - the full §14.5.3 rule: in-slot bodies, `.text.vec_table.<i>`
    sub-sections, FP/SIMD save;
  - x86_64 IDT and RISC-V `stvec` forms;
  - typed trap frames from `core.systems.trap`;
  - `@interrupt(class:, fromEL1:)`.
- **Context switch:** `FpContext` with lazy FP save, `Context.size` by
  reflection.
- **`@boot`:** Vestra statements in the body under the seven rules, a checked
  hand-off to the kernel entry, and the spilled-argument rule.
- **`@kernel_init`:** call-graph reachability and `Alloc`-init ordering.
- **Inline asm:** the implicit-clobber rule's remaining gaps: SIMD register
  lists, control-register and CSR writes, and what a trap callee writes.
  (~~aarch64, x86_64 and riscv64 instruction models~~ done.)
- **Statement-level escapes:** the library `withRetry` combinator, which needs
  the `Primitive` bound. (~~`@no_auto_barrier` and `@allow_weak_cas` on a
  statement, the `@retry_loop` predicate~~ done.)
- **Atomics:** default orderings, `fetchSet` / `fetchClear` on
  `Atomic[Bool]`, the `+lse` / `+cx16` gates checked at link time.
- **Cache and barriers:** `cleanDataRounding` / `invalidateDataRounding`,
  `prefetch`, compile-time cache-range alignment, the `Cpu.` / `Cache.` /
  `Tlb.` namespaces. (~~RISC-V `SFENCE.VMA` after `satp`~~ done.)
- **Registers:** a privilege column in the table and a link-time privilege
  check; `currentEL` spelling.
- **`vestra audit`:**
  - the ten missing modes;
  - `--sysreg` coverage of loops, matches and methods;
  - `--no-libc` listing the symbols the build actually resolved.
- **Freestanding guarantees:**
  - exactly one `@panic_handler` per binary;
  - the handler receives file and line;
  - Vestra-supplied `memcpy` bodies required;
  - `@stack_protector` modes;
  - undeclared externals rejected.
- **Not yet verified:** freestanding output linking on all three targets, and
  the aarch64 vector stub under nested exceptions (SPEC_GAPS, "Not
  determined").

## Decisions needed

These block or shape work above and are the user's to make:

Decided (least prework first):

- **The LLVM backend is written in the bootstrap (C++).** It needs no
  self-hosted sema breadth first. The self-hosted compiler reaches LLVM by
  porting the backend once the bootstrap's is proven.
- **Textual `.ll`, not the LLVM C API.** No new library dependency; revisit
  if compile times or debug-info emission demand the API.

Still open:

1. **Spec holes** (SPEC_GAPS, "Spec holes"):
   - `Ordering` names both the comparison result and the atomic memory
     order (decided for the compiler: `MemoryOrder` for atomics; the draft
     still needs the rename);
   - `Hash` vs `Hashable`;
   - the `type Element = ...` production;
   - whether `internal` is module- or package-scoped.
2. **Questions the spike raised** (Vestra-POC `FINDINGS.md`):
   - enum raw values, `[x; n]` repeat literals, `case a, b`;
   - `&` on an element of a static array;
   - a pointer accessor on `Span` (for a syscall's `(ptr, len)`);
   - system registers by encoding;
   - whether `@symbol` implies the C calling convention (the Annex
     `memcpy` example);
   - whether a dropped non-Unit result is an error or the generated
     `[[nodiscard]]` goes.

## Working with this file

- Each round, the next phase is picked from the top of the earliest
  section that isn't blocked.
- Items too large for one session ship as self-contained slices; the item
  stays here until its last slice lands.
- Finishing an item deletes it here and, if SPEC_GAPS lists it, there too,
  in the same commit. Nothing moves to an "already shipped" section; `git
  log` holds that.
