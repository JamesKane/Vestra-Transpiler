// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 James Kane

#pragma once

// The mid-level IR between sema and the LLVM backend (ROADMAP, "The next
// phase: lower to LLVM IR"). Control flow is explicit (basic blocks ending in
// one terminator), locals live in stack slots rather than SSA values, every
// value carries its machine type, and evaluation order is the order of the
// instructions. Every safety check the language requires (overflow, division
// by zero) is already an explicit branch to a panic block here, so a printer
// translates instruction by instruction and adds no semantics of its own.

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace vestra::mir {

// A machine type. `Bool` is one bit; an integer carries its width and
// whether its comparisons, division and overflow checks are signed; a float
// is 32 or 64 bits (IEEE binary32 / binary64); a string view (`StrConst`,
// `Str`) is a pointer and a byte count.
struct Ty {
    // String: an owned heap string `{ data, len, cap }` (§18), dropped by
    // the scope that owns it. Ptr: an address (a slot's, for runtime
    // calls, or a §A3 `Ptr[T]` / `MutPtr[T]`).
    // Vec: an owned `{ data, len, cap }` of elements of type
    // Module::types[elem] (§18). Struct: the fields of Module::structs[elem]
    // in declaration order (§6). Enum: a tag and the payloads of
    // Module::enums[elem] (§6). Box: §18.3 the address of a heap cell
    // holding a Module::types[elem], owned (null when empty). Span: §18.3
    // a borrowed view `{ data, count }` of Module::types[elem] elements
    // (`Span[T]` and `MutSpan[T]` alike: sema checks the writes). Chunks:
    // §18.4 `s.chunks(of: n)`, a view and its chunk size `{ data, count,
    // n }`, of Module::types[elem] elements. Array: §4 `[N]T`, `count`
    // Module::types[elem] elements in place (owned when they are).
    enum class Kind : std::uint8_t {
        Void,
        Bool,
        Int,
        Float,
        Str,
        String,
        Ptr,
        Vec,
        Struct,
        Enum,
        Box,
        Span,
        Chunks,
        Array
    };
    Kind kind = Kind::Void;
    std::uint8_t bits = 0;
    bool is_signed = false;
    // A Vec's element type, as a Module::types index; a Struct's
    // Module::structs index; an Enum's Module::enums index.
    std::uint32_t elem = 0;
    bool owns = false;  // a Struct or Enum with a part that owns heap memory
    // A Ptr that may be null: §9 `Ptr[T]?`, whose `.none` is the null
    // pointer (the niche), one word like a C `T*`.
    bool niche = false;
    std::uint64_t count = 0;  // an Array's length

    static Ty void_() { return {}; }
    static Ty boolean() { return {Kind::Bool, 1, false}; }
    static Ty integer(std::uint8_t bits, bool is_signed) { return {Kind::Int, bits, is_signed}; }
    static Ty floating(std::uint8_t bits) { return {Kind::Float, bits, true}; }
    static Ty str() { return {Kind::Str, 0, false}; }
    static Ty string() { return {Kind::String, 0, false}; }
    static Ty ptr() { return {Kind::Ptr, 0, false}; }
    static Ty vec(std::uint32_t elem) { return {Kind::Vec, 0, false, elem}; }
    static Ty box(std::uint32_t elem) { return {Kind::Box, 0, false, elem}; }
    static Ty span(std::uint32_t elem) { return {Kind::Span, 0, false, elem}; }
    static Ty chunks(std::uint32_t elem) { return {Kind::Chunks, 0, false, elem}; }
    static Ty array(std::uint32_t elem, std::uint64_t n, bool owns) {
        return {Kind::Array, 0, false, elem, owns, false, n};
    }
    static Ty structure(std::uint32_t index, bool owns) {
        return {Kind::Struct, 0, false, index, owns};
    }
    static Ty enumeration(std::uint32_t index, bool owns) {
        return {Kind::Enum, 0, false, index, owns};
    }
    // Owns heap memory: copied when a place is used by value, dropped at
    // the end of its owner's scope.
    [[nodiscard]] bool is_owned() const {
        return kind == Kind::String || kind == Kind::Vec || kind == Kind::Box
               || ((kind == Kind::Struct || kind == Kind::Enum || kind == Kind::Array) && owns);
    }
    [[nodiscard]] bool is_float() const { return kind == Kind::Float; }
    [[nodiscard]] bool is_void() const { return kind == Kind::Void; }
    friend bool operator==(const Ty&, const Ty&) = default;
};

using Temp = std::uint32_t;  // an SSA temporary, defined once
using Slot = std::uint32_t;  // a stack slot (a local or a parameter's home)
using BlockId = std::uint32_t;

// An instruction operand: a temporary or an immediate of type `ty`.
struct Operand {
    // GlobalAddr: the address of Module::globals[temp]; FuncAddr: of
    // Module::functions[temp] (a function used as a value).
    enum class Kind : std::uint8_t { Temp, Imm, SlotAddr, GlobalAddr, FuncAddr };
    Kind kind = Kind::Imm;
    Temp temp = 0;
    std::int64_t imm = 0;  // two's complement in `ty`'s width; a Str: Module::strings index
    Ty ty;
    double fimm = 0;  // a float immediate (a Float32 one is exactly a float)
    std::uint64_t str_len = 0;  // a Str immediate's byte count

    static Operand of(Temp t, Ty ty) { return {Kind::Temp, t, 0, ty, 0}; }
    static Operand imm_of(std::int64_t v, Ty ty) { return {Kind::Imm, 0, v, ty, 0}; }
    static Operand addr_of(Slot s) { return {Kind::SlotAddr, s, 0, Ty::ptr()}; }
    static Operand global_addr(std::uint32_t g) { return {Kind::GlobalAddr, g, 0, Ty::ptr()}; }
    static Operand func_addr(std::uint32_t f) { return {Kind::FuncAddr, f, 0, Ty::ptr()}; }
    static Operand str_of(std::uint32_t index, std::uint64_t len) {
        return {Kind::Imm, 0, index, Ty::str(), 0, len};
    }
    static Operand fimm_of(double v, Ty ty) {
        return {
            Kind::Imm, 0, 0, ty, ty.bits == 32 ? static_cast<double>(static_cast<float>(v)) : v};
    }
};

// Shl, LShr and AShr need an amount below the width; lowering checks it.
// The F* ops are IEEE arithmetic (FRem is C's fmod).
enum class BinOp : std::uint8_t {
    Add,
    Sub,
    Mul,
    SDiv,
    UDiv,
    SRem,
    URem,
    And,
    Or,
    Xor,
    Shl,
    LShr,
    AShr,
    FAdd,
    FSub,
    FMul,
    FDiv,
    FRem
};
enum class OvOp : std::uint8_t { Add, Sub, Mul };
enum class CmpOp : std::uint8_t { Eq, Ne, Lt, Le, Gt, Ge };

struct Load {
    Temp dst = 0;
    Slot slot = 0;
};
struct Store {
    Slot slot = 0;
    Operand value;
};
// A wrapping operation; overflow is either checked before it or allowed.
struct Bin {
    Temp dst = 0;
    BinOp op = BinOp::Add;
    Operand a, b;
};
// The operation and whether it overflowed `a.ty` (signed or unsigned).
struct Overflow {
    Temp value = 0;
    Temp flag = 0;
    OvOp op = OvOp::Add;
    Operand a, b;
};
struct Cmp {
    Temp dst = 0;
    CmpOp op = CmpOp::Eq;
    Operand a, b;
};
struct Call {
    std::optional<Temp> dst;   // absent when the callee returns nothing
    std::uint32_t callee = 0;  // index into Module::functions
    std::vector<Operand> args;
};
// A numeric conversion. Integer to integer truncates or extends by the
// source's sign (the same width is a plain copy); integer to float and
// float to float round to nearest; float to integer truncates toward zero
// and needs the value in range, which lowering checks first.
struct Cast {
    Temp dst = 0;
    Operand a;
    Ty to;
};
struct FNeg {
    Temp dst = 0;
    Operand a;
};
// §18 `print` / `println` (stdout, through C's buffered stdio, as the C++
// backend's std::print is) and `eprint` / `eprintln` (stderr, unbuffered).
struct Print {
    Operand text;  // a Str
    bool newline = false;
    bool to_stderr = false;
};
// An integer printed in decimal, as std::format's `{}` prints it; to stdout
// or stderr like Print.
struct PrintInt {
    Operand value;
    bool to_stderr = false;
};
// Whether two string views hold the same bytes.
struct StrEq {
    Temp dst = 0;
    Operand a, b;
};
// A call to one of the runtime's helpers (`__vstr_string_drop`, ...), which
// the printer defines in the module when it is used.
struct RtCall {
    std::optional<Temp> dst;
    Ty result;
    std::string fn;
    std::vector<Operand> args;
};
// The address of element `index` (an i64, already bounds-checked) of a
// Vec value, and loads and stores through such an address.
struct ElemAddr {
    Temp dst = 0;
    Operand vec;
    Operand index;
    Ty elem;
};
// The address of field `field` of the struct Module::structs[structure]
// that `base` points at.
struct FieldAddr {
    Temp dst = 0;
    Operand base;
    std::uint32_t structure = 0;
    std::uint32_t field = 0;
};
// The address of the tag (an i32: the case's index) of the enum
// Module::enums[enumeration] that `base` points at, and of field `field`
// of case `which`'s payload.
struct TagAddr {
    Temp dst = 0;
    Operand base;
    std::uint32_t enumeration = 0;
};
struct PayloadAddr {
    Temp dst = 0;
    Operand base;
    std::uint32_t enumeration = 0;
    std::uint32_t which = 0;
    std::uint32_t field = 0;
};
// The size in bytes (an i64) of a value of type `ty` as LLVM lays it out,
// padding included: the stride between Vec elements.
// The address of element `index` (an i64, already bounds-checked) of the
// Array value of type `array` that `base` points at.
struct ArrayElemAddr {
    Temp dst = 0;
    Operand base;
    Operand index;
    Ty array;
};
struct SizeOf {
    Temp dst = 0;
    Ty ty;
};
struct LoadPtr {
    Temp dst = 0;
    Operand ptr;
    Ty ty;
};
struct StorePtr {
    Operand ptr;
    Operand value;
};
// §A4 (§14.9) atomic operations on the integer at `ptr`, each with an LLVM
// ordering ("monotonic", "acquire", "release", "acq_rel", "seq_cst").
struct AtomicLoad {
    Temp dst = 0;
    Operand ptr;
    Ty ty;
    std::string order;
};
struct AtomicStore {
    Operand ptr;
    Operand value;
    std::string order;
};
// `op` is an atomicrmw operation: xchg, add, sub, and, or, xor.
struct AtomicRmw {
    Temp dst = 0;
    std::string op;
    Operand ptr;
    Operand value;
    std::string order;
};
// The value found, and whether it was `expected` (and `desired` stored).
struct CmpXchg {
    Temp found = 0;
    Temp ok = 0;
    Operand ptr;
    Operand expected;
    Operand desired;
    std::string success;
    std::string failure;
    bool weak = false;
};
// A fence; `single_thread` is a compiler fence (it orders nothing between
// CPUs, only what the compiler may move).
struct Fence {
    std::string order;
    bool single_thread = false;
};
using Inst = std::variant<Load, Store, Bin, Overflow, Cmp, Call, Cast, FNeg, Print, PrintInt, StrEq,
                          RtCall, ElemAddr, ArrayElemAddr, FieldAddr, TagAddr, PayloadAddr, SizeOf,
                          LoadPtr, StorePtr, AtomicLoad, AtomicStore, AtomicRmw, CmpXchg, Fence>;

struct Br {
    BlockId target = 0;
};
struct CondBr {
    Operand cond;
    BlockId if_true = 0;
    BlockId if_false = 0;
};
struct Ret {
    std::optional<Operand> value;
};
// Report `message` through the runtime's panic path; never returns.
struct Panic {
    std::uint32_t message = 0;  // index into Module::panic_messages
};
// §9 the builtin `panic(msg)`: "vestra panic: <msg>" on stderr, then abort.
struct PanicStr {
    Operand text;  // a Str
};
struct Unreachable {};
using Terminator = std::variant<Br, CondBr, Ret, Panic, PanicStr, Unreachable>;

struct Block {
    std::vector<Inst> insts;
    std::optional<Terminator> term;
};

struct Function {
    std::string symbol;         // the linker name
    bool external_def = false;  // externally visible (public, main, @symbol)
    bool is_decl = false;       // a foreign declaration with no body
    // §A1, §A2 link and code attributes: `@section`, `@weak`,
    // `@visibility`, `@inline` (always / never / hint).
    std::string section;
    bool weak = false;
    std::string visibility;
    std::string inline_mode;
    std::vector<Ty> params;
    Ty result;
    // Definitions only.
    std::vector<Ty> slots;      // parameter i's home is slot i
    std::vector<Block> blocks;  // blocks[0] is the entry
    Temp temps = 0;
};

// A struct's layout: its fields' types in declaration order (§6: the
// compiler may reorder them; this backend doesn't yet).
struct StructDef {
    std::string name;
    std::vector<Ty> fields;
};

// An enum's cases, each with its payload's types. Laid out as a tagged
// union: the i32 tag, then one region the cases' payloads share (the
// printer's layout calculator sizes it; a checked build verifies it).
struct EnumDef {
    std::string name;
    std::vector<std::vector<Ty>> cases;
};

// §4.5, §A1 a static: storage for the program's lifetime, never a
// `constant` (`@noinit` storage and atomics are written through its
// address). `init` empty is all zero; one operand is a scalar's value; N
// are an array's elements.
struct Global {
    std::string symbol;
    Ty ty;
    std::vector<Operand> init;
    bool external = false;  // `@symbol`: visible to the linker by that name
    std::string section;    // `@section`
    std::uint32_t align = 0;  // `@align`, or the type's own
};

struct Module {
    std::vector<Function> functions;
    std::vector<Global> globals;
    std::vector<StructDef> structs;
    std::vector<EnumDef> enums;
    std::vector<std::string> panic_messages;
    std::vector<std::string> strings;  // string literals' bytes
    std::vector<Ty> types;             // Vec element types (Ty::elem)
    // A test build: every function is ASan-instrumented, and the runtime
    // counts live heap allocations and reports a leak at exit.
    bool checked = false;
    // §15.5 the freestanding profile (no libc), its target triple (empty:
    // the compiler's default), and the architecture whose instruction
    // parks the CPU after a panic.
    bool freestanding = false;
    std::string triple;
    std::string arch;
    // §15.5 the `@panic_handler` function (Module::functions), called
    // with the message before the default panic path.
    std::optional<std::uint32_t> panic_handler;
};

}  // namespace vestra::mir
