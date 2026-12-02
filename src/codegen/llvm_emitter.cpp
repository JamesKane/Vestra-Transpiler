// SPDX-License-Identifier: BSD-2-Clause
// Copyright (c) 2026 James Kane

// Mid-level IR -> textual LLVM IR. See llvm_backend.hpp.
//
// The translation is one to one: a stack slot is an `alloca` in the entry
// block, a temporary an SSA value, a panic a call to the module's
// `__vstr_panic` (which writes "vestra panic: <message>" to stderr and
// aborts, as the C++ prelude's `panic` does). No instruction carries `nsw`,
// `nuw` or `exact`: every overflow the language defines is checked or wraps
// in the IR itself, so nothing is left undefined.

#include "vestra/codegen/llvm_backend.hpp"
#include "vestra/sema/sysregs.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <format>
#include <set>
#include <sstream>
#include <string>
#include <string_view>

namespace vestra::codegen {

namespace {

using mir::Operand;
using mir::Ty;

// The module being printed: an Array's element type is in its type table.
thread_local const mir::Module* g_module = nullptr;

std::string ty_name(Ty t) {
    switch (t.kind) {
    case Ty::Kind::Array:
        return std::format("[{} x {}]", t.count, ty_name(g_module->types[t.elem]));
    case Ty::Kind::Void:
        return "void";
    case Ty::Kind::Bool:
        return "i1";
    case Ty::Kind::Int:
        return std::format("i{}", t.bits);
    case Ty::Kind::Float:
        return t.bits == 32 ? "float" : "double";
    case Ty::Kind::Str:
    case Ty::Kind::Span:
        return "{ ptr, i64 }";
    case Ty::Kind::String:
    case Ty::Kind::Vec:
    case Ty::Kind::Chunks:
        return "{ ptr, i64, i64 }";
    case Ty::Kind::Ptr:
    case Ty::Kind::Box:
        return "ptr";
    case Ty::Kind::Struct:
        return std::format("%vstr.s{}", t.elem);
    case Ty::Kind::Enum:
        return std::format("%vstr.e{}", t.elem);
    }
    return "void";
}

// The C ABI extends a sub-word argument or result to a register: the
// attribute says how. Applied to every function, so a Vestra function and a
// C one agree.
std::string ext_attr(Ty t) {
    if (t.kind == Ty::Kind::Bool || (t.kind == Ty::Kind::Int && t.bits < 32 && !t.is_signed)) {
        return " zeroext";
    }
    if (t.kind == Ty::Kind::Int && t.bits < 32) {
        return " signext";
    }
    return "";
}

std::string global(std::string_view name) {
    const bool plain = !name.empty() && !(name[0] >= '0' && name[0] <= '9')
                       && name.find_first_not_of("abcdefghijklmnopqrstuvwxyz"
                                                 "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                                 "0123456789$._-")
                              == std::string_view::npos;
    if (plain) {
        return std::format("@{}", name);
    }
    std::string out = "@\"";
    for (char c : name) {
        if (c == '"' || c == '\\' || static_cast<unsigned char>(c) < 0x20) {
            out += std::format("\\{:02X}", static_cast<unsigned char>(c));
        } else {
            out += c;
        }
    }
    return out + "\"";
}

std::string operand(const Operand& o) {
    if (o.kind == Operand::Kind::SlotAddr) {
        return std::format("%s{}", o.temp);
    }
    if (o.kind == Operand::Kind::GlobalAddr) {
        return std::format("@\"{}\"", g_module->globals[o.temp].symbol);
    }
    if (o.kind == Operand::Kind::FuncAddr) {
        return std::format("@\"{}\"", g_module->functions[o.temp].symbol);
    }
    if (o.kind == Operand::Kind::Temp) {
        return std::format("%t{}", o.temp);
    }
    if (o.ty.kind == Ty::Kind::Bool) {
        return o.imm != 0 ? "true" : "false";
    }
    if (o.ty.kind == Ty::Kind::Ptr) {
        return "null";  // the only pointer immediate (`nil` of a `Ptr[T]?`)
    }
    if (o.ty.is_owned() || o.ty.kind == Ty::Kind::Struct || o.ty.kind == Ty::Kind::Enum
        || o.ty.kind == Ty::Kind::Array || o.ty.kind == Ty::Kind::Span
        || o.ty.kind == Ty::Kind::Chunks) {
        return "zeroinitializer";  // an aggregate immediate: all zero (an empty value)
    }
    if (o.ty.kind == Ty::Kind::Str) {
        return std::format("{{ ptr @.vstr.str.{}, i64 {} }}", o.imm, o.str_len);
    }
    if (o.ty.is_float()) {
        // LLVM spells a float constant exactly as the hex of its double
        // value (a Float32 immediate is exactly representable as one).
        return std::format("0x{:016X}", std::bit_cast<std::uint64_t>(o.fimm));
    }
    return std::to_string(o.imm);
}

std::string typed(const Operand& o) {
    return std::format("{} {}", ty_name(o.ty), operand(o));
}

std::string_view bin_name(mir::BinOp op) {
    switch (op) {
    case mir::BinOp::Add:
        return "add";
    case mir::BinOp::Sub:
        return "sub";
    case mir::BinOp::Mul:
        return "mul";
    case mir::BinOp::SDiv:
        return "sdiv";
    case mir::BinOp::UDiv:
        return "udiv";
    case mir::BinOp::SRem:
        return "srem";
    case mir::BinOp::URem:
        return "urem";
    case mir::BinOp::And:
        return "and";
    case mir::BinOp::Or:
        return "or";
    case mir::BinOp::Xor:
        return "xor";
    case mir::BinOp::Shl:
        return "shl";
    case mir::BinOp::LShr:
        return "lshr";
    case mir::BinOp::AShr:
        return "ashr";
    case mir::BinOp::FAdd:
        return "fadd";
    case mir::BinOp::FSub:
        return "fsub";
    case mir::BinOp::FMul:
        return "fmul";
    case mir::BinOp::FDiv:
        return "fdiv";
    case mir::BinOp::FRem:
        return "frem";
    }
    return "add";
}

// A float comparison is ordered (false when either side is NaN) except
// `!=`, which is true then, as in C++ and IEEE.
std::string_view fcmp_name(mir::CmpOp op) {
    switch (op) {
    case mir::CmpOp::Eq:
        return "oeq";
    case mir::CmpOp::Ne:
        return "une";
    case mir::CmpOp::Lt:
        return "olt";
    case mir::CmpOp::Le:
        return "ole";
    case mir::CmpOp::Gt:
        return "ogt";
    case mir::CmpOp::Ge:
        return "oge";
    }
    return "oeq";
}

std::string_view cmp_name(mir::CmpOp op, bool is_signed) {
    switch (op) {
    case mir::CmpOp::Eq:
        return "eq";
    case mir::CmpOp::Ne:
        return "ne";
    case mir::CmpOp::Lt:
        return is_signed ? "slt" : "ult";
    case mir::CmpOp::Le:
        return is_signed ? "sle" : "ule";
    case mir::CmpOp::Gt:
        return is_signed ? "sgt" : "ugt";
    case mir::CmpOp::Ge:
        return is_signed ? "sge" : "uge";
    }
    return "eq";
}

std::string overflow_intrinsic(mir::OvOp op, Ty t) {
    const char* base = op == mir::OvOp::Add ? "add" : op == mir::OvOp::Sub ? "sub" : "mul";
    return std::format("llvm.{}{}.with.overflow.{}", t.is_signed ? 's' : 'u', base, ty_name(t));
}

std::string c_string(std::string_view text) {
    std::string out;
    for (char c : text) {
        const auto u = static_cast<unsigned char>(c);
        if (u < 0x20 || u >= 0x7f || c == '"' || c == '\\') {
            out += std::format("\\{:02X}", u);
        } else {
            out += c;
        }
    }
    return out;
}

// The runtime the backend calls, in LLVM IR, emitted only when used (with
// what it uses). Every heap allocation goes through __vstr_alloc /
// __vstr_realloc / __vstr_free, so a checked build can count live ones.
struct RuntimeFn {
    std::string_view name;
    std::vector<std::string_view> deps;
    // The body; `CHECK_*` lines appear only in a checked build.
    std::string_view text;
};

const std::vector<RuntimeFn>& runtime_fns() {
    static const std::vector<RuntimeFn> fns = {
        {"__vstr_alloc", {"malloc", "abort"},
         "define internal ptr @__vstr_alloc(i64 %n) {\n"
         "entry:\n"
         "  %p = call ptr @malloc(i64 %n)\n"
         "  %bad = icmp eq ptr %p, null\n"
         "  br i1 %bad, label %oom, label %ok\n"
         "oom:\n"
         "  call void @abort()\n"
         "  unreachable\n"
         "ok:\n"
         "CHECK  %l = load i64, ptr @__vstr_live\n"
         "CHECK  %l1 = add i64 %l, 1\n"
         "CHECK  store i64 %l1, ptr @__vstr_live\n"
         "  ret ptr %p\n"
         "}\n"},
        {"__vstr_realloc", {"realloc", "abort"},
         "define internal ptr @__vstr_realloc(ptr %old, i64 %n) {\n"
         "entry:\n"
         "CHECK  %fresh = icmp eq ptr %old, null\n"
         "CHECK  %l = load i64, ptr @__vstr_live\n"
         "CHECK  %inc = zext i1 %fresh to i64\n"
         "CHECK  %l1 = add i64 %l, %inc\n"
         "CHECK  store i64 %l1, ptr @__vstr_live\n"
         "  %p = call ptr @realloc(ptr %old, i64 %n)\n"
         "  %bad = icmp eq ptr %p, null\n"
         "  br i1 %bad, label %oom, label %ok\n"
         "oom:\n"
         "  call void @abort()\n"
         "  unreachable\n"
         "ok:\n"
         "  ret ptr %p\n"
         "}\n"},
        {"__vstr_free", {"free"},
         "define internal void @__vstr_free(ptr %p) {\n"
         "entry:\n"
         "CHECK  %live = icmp ne ptr %p, null\n"
         "CHECK  %l = load i64, ptr @__vstr_live\n"
         "CHECK  %dec = zext i1 %live to i64\n"
         "CHECK  %l1 = sub i64 %l, %dec\n"
         "CHECK  store i64 %l1, ptr @__vstr_live\n"
         "  call void @free(ptr %p)\n"
         "  ret void\n"
         "}\n"},
        // A String holding a copy of `n` bytes at `p` (no allocation for 0).
        {"__vstr_string_from", {"__vstr_alloc", "llvm.memcpy"},
         "define internal { ptr, i64, i64 } @__vstr_string_from(ptr %p, i64 %n) {\n"
         "entry:\n"
         "  %empty = icmp eq i64 %n, 0\n"
         "  br i1 %empty, label %none, label %some\n"
         "none:\n"
         "  ret { ptr, i64, i64 } zeroinitializer\n"
         "some:\n"
         "  %d = call ptr @__vstr_alloc(i64 %n)\n"
         "  call void @llvm.memcpy.p0.p0.i64(ptr %d, ptr %p, i64 %n, i1 false)\n"
         "  %a = insertvalue { ptr, i64, i64 } poison, ptr %d, 0\n"
         "  %b = insertvalue { ptr, i64, i64 } %a, i64 %n, 1\n"
         "  %c = insertvalue { ptr, i64, i64 } %b, i64 %n, 2\n"
         "  ret { ptr, i64, i64 } %c\n"
         "}\n"},
        {"__vstr_string_from_view", {"__vstr_string_from"},
         "define internal { ptr, i64, i64 } @__vstr_string_from_view({ ptr, i64 } %v) {\n"
         "entry:\n"
         "  %p = extractvalue { ptr, i64 } %v, 0\n"
         "  %n = extractvalue { ptr, i64 } %v, 1\n"
         "  %s = call { ptr, i64, i64 } @__vstr_string_from(ptr %p, i64 %n)\n"
         "  ret { ptr, i64, i64 } %s\n"
         "}\n"},
        {"__vstr_string_copy", {"__vstr_string_from"},
         "define internal { ptr, i64, i64 } @__vstr_string_copy({ ptr, i64, i64 } %v) {\n"
         "entry:\n"
         "  %p = extractvalue { ptr, i64, i64 } %v, 0\n"
         "  %n = extractvalue { ptr, i64, i64 } %v, 1\n"
         "  %s = call { ptr, i64, i64 } @__vstr_string_from(ptr %p, i64 %n)\n"
         "  ret { ptr, i64, i64 } %s\n"
         "}\n"},
        // Frees the String in slot `s` and leaves it empty, so a second
        // drop (or one of a String never made) does nothing.
        {"__vstr_string_drop", {"__vstr_free"},
         "define internal void @__vstr_string_drop(ptr %s) {\n"
         "entry:\n"
         "  %p = load ptr, ptr %s\n"
         "  call void @__vstr_free(ptr %p)\n"
         "  store { ptr, i64, i64 } zeroinitializer, ptr %s\n"
         "  ret void\n"
         "}\n"},
        {"__vstr_string_view", {},
         "define internal { ptr, i64 } @__vstr_string_view({ ptr, i64, i64 } %v) {\n"
         "entry:\n"
         "  %p = extractvalue { ptr, i64, i64 } %v, 0\n"
         "  %n = extractvalue { ptr, i64, i64 } %v, 1\n"
         "  %a = insertvalue { ptr, i64 } poison, ptr %p, 0\n"
         "  %b = insertvalue { ptr, i64 } %a, i64 %n, 1\n"
         "  ret { ptr, i64 } %b\n"
         "}\n"},
        {"__vstr_string_len", {},
         "define internal i64 @__vstr_string_len({ ptr, i64, i64 } %v) {\n"
         "entry:\n"
         "  %n = extractvalue { ptr, i64, i64 } %v, 1\n"
         "  ret i64 %n\n"
         "}\n"},
        // Appends `n` bytes to the String in slot `s`, growing it (to at least
        // 16 bytes, doubling) when it is full.
        {"__vstr_string_push", {"__vstr_realloc", "llvm.memcpy"},
         "define internal void @__vstr_string_push(ptr %s, ptr %b, i64 %n) {\n"
         "entry:\n"
         "  %lenp = getelementptr inbounds { ptr, i64, i64 }, ptr %s, i32 0, i32 1\n"
         "  %capp = getelementptr inbounds { ptr, i64, i64 }, ptr %s, i32 0, i32 2\n"
         "  %len = load i64, ptr %lenp\n"
         "  %cap = load i64, ptr %capp\n"
         "  %need = add i64 %len, %n\n"
         "  %fits = icmp ule i64 %need, %cap\n"
         "  br i1 %fits, label %copy, label %grow\n"
         "grow:\n"
         "  %dbl = shl i64 %cap, 1\n"
         "  %big = icmp ugt i64 %dbl, %need\n"
         "  %c1 = select i1 %big, i64 %dbl, i64 %need\n"
         "  %small = icmp ult i64 %c1, 16\n"
         "  %newcap = select i1 %small, i64 16, i64 %c1\n"
         "  %old = load ptr, ptr %s\n"
         "  %np = call ptr @__vstr_realloc(ptr %old, i64 %newcap)\n"
         "  store ptr %np, ptr %s\n"
         "  store i64 %newcap, ptr %capp\n"
         "  br label %copy\n"
         "copy:\n"
         "  %data = load ptr, ptr %s\n"
         "  %dst = getelementptr i8, ptr %data, i64 %len\n"
         "  call void @llvm.memcpy.p0.p0.i64(ptr %dst, ptr %b, i64 %n, i1 false)\n"
         "  store i64 %need, ptr %lenp\n"
         "  ret void\n"
         "}\n"},
        {"__vstr_string_push_view", {"__vstr_string_push"},
         "define internal void @__vstr_string_push_view(ptr %s, { ptr, i64 } %v) {\n"
         "entry:\n"
         "  %p = extractvalue { ptr, i64 } %v, 0\n"
         "  %n = extractvalue { ptr, i64 } %v, 1\n"
         "  call void @__vstr_string_push(ptr %s, ptr %p, i64 %n)\n"
         "  ret void\n"
         "}\n"},
        // Appends an integer in decimal, as std::format's `{}` writes it.
        {"__vstr_string_push_int", {"__vstr_string_push", "snprintf", "fmt.2", "fmt.3"},
         "define internal void @__vstr_string_push_int(ptr %s, i64 %v, i1 %signed) {\n"
         "entry:\n"
         "  %buf = alloca [24 x i8]\n"
         "  %fmt = select i1 %signed, ptr @.vstr.fmt.2, ptr @.vstr.fmt.3\n"
         "  %n = call i32 (ptr, i64, ptr, ...) @snprintf(ptr %buf, i64 24, ptr %fmt, i64 %v)\n"
         "  %n64 = sext i32 %n to i64\n"
         "  call void @__vstr_string_push(ptr %s, ptr %buf, i64 %n64)\n"
         "  ret void\n"
         "}\n"},
        // §18 Vec: the address of a new last element (`size` bytes),
        // growing the buffer (to at least 4 elements, doubling) when full.
        {"__vstr_vec_push_slot", {"__vstr_realloc"},
         "define internal ptr @__vstr_vec_push_slot(ptr %v, i64 %size) {\n"
         "entry:\n"
         "  %lenp = getelementptr inbounds { ptr, i64, i64 }, ptr %v, i32 0, i32 1\n"
         "  %capp = getelementptr inbounds { ptr, i64, i64 }, ptr %v, i32 0, i32 2\n"
         "  %len = load i64, ptr %lenp\n"
         "  %cap = load i64, ptr %capp\n"
         "  %full = icmp eq i64 %len, %cap\n"
         "  br i1 %full, label %grow, label %place\n"
         "grow:\n"
         "  %dbl = shl i64 %cap, 1\n"
         "  %small = icmp ult i64 %dbl, 4\n"
         "  %newcap = select i1 %small, i64 4, i64 %dbl\n"
         "  %bytes = mul i64 %newcap, %size\n"
         "  %old = load ptr, ptr %v\n"
         "  %np = call ptr @__vstr_realloc(ptr %old, i64 %bytes)\n"
         "  store ptr %np, ptr %v\n"
         "  store i64 %newcap, ptr %capp\n"
         "  br label %place\n"
         "place:\n"
         "  %data = load ptr, ptr %v\n"
         "  %off = mul i64 %len, %size\n"
         "  %p = getelementptr i8, ptr %data, i64 %off\n"
         "  %len1 = add i64 %len, 1\n"
         "  store i64 %len1, ptr %lenp\n"
         "  ret ptr %p\n"
         "}\n"},
        // §15.4 the memory intrinsics, as LLVM's (a libc call or inline
        // code, as the C++ backend's __builtin_mem*).
        {"__vstr_memcpy", {"llvm.memcpy"},
         "define internal void @__vstr_memcpy(ptr %d, ptr %s, i64 %n) {\n"
         "entry:\n"
         "  call void @llvm.memcpy.p0.p0.i64(ptr %d, ptr %s, i64 %n, i1 false)\n"
         "  ret void\n"
         "}\n"},
        {"__vstr_memset", {"llvm.memset"},
         "define internal void @__vstr_memset(ptr %d, i8 %v, i64 %n) {\n"
         "entry:\n"
         "  call void @llvm.memset.p0.i64(ptr %d, i8 %v, i64 %n, i1 false)\n"
         "  ret void\n"
         "}\n"},
        {"__vstr_memmove", {"llvm.memmove"},
         "define internal void @__vstr_memmove(ptr %d, ptr %s, i64 %n) {\n"
         "entry:\n"
         "  call void @llvm.memmove.p0.p0.i64(ptr %d, ptr %s, i64 %n, i1 false)\n"
         "  ret void\n"
         "}\n"},
        {"__vstr_view_of", {},
         "define internal { ptr, i64 } @__vstr_view_of(ptr %p, i64 %n) {\n"
         "entry:\n"
         "  %a = insertvalue { ptr, i64 } poison, ptr %p, 0\n"
         "  %b = insertvalue { ptr, i64 } %a, i64 %n, 1\n"
         "  ret { ptr, i64 } %b\n"
         "}\n"},
        // §18.4 `s.split(at: k)`: k clamped to [0, count]; `hi` selects the
        // part after it. `size` is an element's size in bytes.
        {"__vstr_view_split", {},
         "define internal { ptr, i64 } @__vstr_view_split({ ptr, i64 } %v, i64 %at, i64 %size, i1 %hi) {\n"
         "entry:\n"
         "  %p = extractvalue { ptr, i64 } %v, 0\n"
         "  %n = extractvalue { ptr, i64 } %v, 1\n"
         "  %neg = icmp slt i64 %at, 0\n"
         "  %big = icmp sgt i64 %at, %n\n"
         "  %k0 = select i1 %big, i64 %n, i64 %at\n"
         "  %k = select i1 %neg, i64 0, i64 %k0\n"
         "  %off = mul i64 %k, %size\n"
         "  %q = getelementptr i8, ptr %p, i64 %off\n"
         "  %rest = sub i64 %n, %k\n"
         "  %rp = select i1 %hi, ptr %q, ptr %p\n"
         "  %rn = select i1 %hi, i64 %rest, i64 %k\n"
         "  %a = insertvalue { ptr, i64 } poison, ptr %rp, 0\n"
         "  %b = insertvalue { ptr, i64 } %a, i64 %rn, 1\n"
         "  ret { ptr, i64 } %b\n"
         "}\n"},
        // §18.4 `s.chunks(of: n)`: the view and its chunk size; the count
        // of chunks (none when n is 0), and chunk i ([i*n, i*n+n), the last
        // one shorter), in unsigned arithmetic as the C++ backend's.
        {"__vstr_chunks_of", {},
         "define internal { ptr, i64, i64 } @__vstr_chunks_of({ ptr, i64 } %v, i64 %step) {\n"
         "entry:\n"
         "  %p = extractvalue { ptr, i64 } %v, 0\n"
         "  %n = extractvalue { ptr, i64 } %v, 1\n"
         "  %a = insertvalue { ptr, i64, i64 } poison, ptr %p, 0\n"
         "  %b = insertvalue { ptr, i64, i64 } %a, i64 %n, 1\n"
         "  %c = insertvalue { ptr, i64, i64 } %b, i64 %step, 2\n"
         "  ret { ptr, i64, i64 } %c\n"
         "}\n"},
        {"__vstr_chunks_count", {},
         "define internal i64 @__vstr_chunks_count({ ptr, i64, i64 } %c) {\n"
         "entry:\n"
         "  %n = extractvalue { ptr, i64, i64 } %c, 1\n"
         "  %step = extractvalue { ptr, i64, i64 } %c, 2\n"
         "  %zero = icmp eq i64 %step, 0\n"
         "  br i1 %zero, label %none, label %some\n"
         "none:\n"
         "  ret i64 0\n"
         "some:\n"
         "  %t = add i64 %n, %step\n"
         "  %u = sub i64 %t, 1\n"
         "  %k = udiv i64 %u, %step\n"
         "  ret i64 %k\n"
         "}\n"},
        {"__vstr_chunks_at", {},
         "define internal { ptr, i64 } @__vstr_chunks_at({ ptr, i64, i64 } %c, i64 %i, i64 %size) {\n"
         "entry:\n"
         "  %p = extractvalue { ptr, i64, i64 } %c, 0\n"
         "  %n = extractvalue { ptr, i64, i64 } %c, 1\n"
         "  %step = extractvalue { ptr, i64, i64 } %c, 2\n"
         "  %start = mul i64 %i, %step\n"
         "  %end = add i64 %start, %step\n"
         "  %full = icmp ule i64 %end, %n\n"
         "  %tail = sub i64 %n, %start\n"
         "  %len = select i1 %full, i64 %step, i64 %tail\n"
         "  %off = mul i64 %start, %size\n"
         "  %q = getelementptr i8, ptr %p, i64 %off\n"
         "  %a = insertvalue { ptr, i64 } poison, ptr %q, 0\n"
         "  %b = insertvalue { ptr, i64 } %a, i64 %len, 1\n"
         "  ret { ptr, i64 } %b\n"
         "}\n"},
        {"__vstr_view_len", {},
         "define internal i64 @__vstr_view_len({ ptr, i64 } %v) {\n"
         "entry:\n"
         "  %n = extractvalue { ptr, i64 } %v, 1\n"
         "  ret i64 %n\n"
         "}\n"},
        {"__vstr_vec_len", {},
         "define internal i64 @__vstr_vec_len({ ptr, i64, i64 } %v) {\n"
         "entry:\n"
         "  %n = extractvalue { ptr, i64, i64 } %v, 1\n"
         "  ret i64 %n\n"
         "}\n"},
        // Frees a Vec of plain elements in slot `v` and leaves it empty.
        {"__vstr_vec_drop_plain", {"__vstr_free"},
         "define internal void @__vstr_vec_drop_plain(ptr %v) {\n"
         "entry:\n"
         "  %p = load ptr, ptr %v\n"
         "  call void @__vstr_free(ptr %p)\n"
         "  store { ptr, i64, i64 } zeroinitializer, ptr %v\n"
         "  ret void\n"
         "}\n"},
        // Drops each String element, then the buffer.
        {"__vstr_vec_drop_strings", {"__vstr_free", "__vstr_string_drop"},
         "define internal void @__vstr_vec_drop_strings(ptr %v) {\n"
         "entry:\n"
         "  %data = load ptr, ptr %v\n"
         "  %lenp = getelementptr inbounds { ptr, i64, i64 }, ptr %v, i32 0, i32 1\n"
         "  %len = load i64, ptr %lenp\n"
         "  br label %test\n"
         "test:\n"
         "  %i = phi i64 [ 0, %entry ], [ %i1, %body ]\n"
         "  %more = icmp ult i64 %i, %len\n"
         "  br i1 %more, label %body, label %done\n"
         "body:\n"
         "  %e = getelementptr { ptr, i64, i64 }, ptr %data, i64 %i\n"
         "  call void @__vstr_string_drop(ptr %e)\n"
         "  %i1 = add i64 %i, 1\n"
         "  br label %test\n"
         "done:\n"
         "  call void @__vstr_free(ptr %data)\n"
         "  store { ptr, i64, i64 } zeroinitializer, ptr %v\n"
         "  ret void\n"
         "}\n"},
        // A copy of a Vec of plain elements (`size` bytes each).
        {"__vstr_vec_copy_plain", {"__vstr_alloc", "llvm.memcpy"},
         "define internal { ptr, i64, i64 } @__vstr_vec_copy_plain({ ptr, i64, i64 } %v, i64 %size) {\n"
         "entry:\n"
         "  %n = extractvalue { ptr, i64, i64 } %v, 1\n"
         "  %empty = icmp eq i64 %n, 0\n"
         "  br i1 %empty, label %none, label %some\n"
         "none:\n"
         "  ret { ptr, i64, i64 } zeroinitializer\n"
         "some:\n"
         "  %src = extractvalue { ptr, i64, i64 } %v, 0\n"
         "  %bytes = mul i64 %n, %size\n"
         "  %d = call ptr @__vstr_alloc(i64 %bytes)\n"
         "  call void @llvm.memcpy.p0.p0.i64(ptr %d, ptr %src, i64 %bytes, i1 false)\n"
         "  %a = insertvalue { ptr, i64, i64 } poison, ptr %d, 0\n"
         "  %b = insertvalue { ptr, i64, i64 } %a, i64 %n, 1\n"
         "  %c = insertvalue { ptr, i64, i64 } %b, i64 %n, 2\n"
         "  ret { ptr, i64, i64 } %c\n"
         "}\n"},
        // A copy of a Vec of Strings: each element copied.
        {"__vstr_vec_copy_strings", {"__vstr_alloc", "__vstr_string_copy"},
         "define internal { ptr, i64, i64 } @__vstr_vec_copy_strings({ ptr, i64, i64 } %v) {\n"
         "entry:\n"
         "  %n = extractvalue { ptr, i64, i64 } %v, 1\n"
         "  %empty = icmp eq i64 %n, 0\n"
         "  br i1 %empty, label %none, label %some\n"
         "none:\n"
         "  ret { ptr, i64, i64 } zeroinitializer\n"
         "some:\n"
         "  %src = extractvalue { ptr, i64, i64 } %v, 0\n"
         "  %bytes = mul i64 %n, 24\n"
         "  %d = call ptr @__vstr_alloc(i64 %bytes)\n"
         "  br label %test\n"
         "test:\n"
         "  %i = phi i64 [ 0, %some ], [ %i1, %body ]\n"
         "  %more = icmp ult i64 %i, %n\n"
         "  br i1 %more, label %body, label %done\n"
         "body:\n"
         "  %sp = getelementptr { ptr, i64, i64 }, ptr %src, i64 %i\n"
         "  %dp = getelementptr { ptr, i64, i64 }, ptr %d, i64 %i\n"
         "  %e = load { ptr, i64, i64 }, ptr %sp\n"
         "  %c = call { ptr, i64, i64 } @__vstr_string_copy({ ptr, i64, i64 } %e)\n"
         "  store { ptr, i64, i64 } %c, ptr %dp\n"
         "  %i1 = add i64 %i, 1\n"
         "  br label %test\n"
         "done:\n"
         "  %a = insertvalue { ptr, i64, i64 } poison, ptr %d, 0\n"
         "  %b = insertvalue { ptr, i64, i64 } %a, i64 %n, 1\n"
         "  %r = insertvalue { ptr, i64, i64 } %b, i64 %n, 2\n"
         "  ret { ptr, i64, i64 } %r\n"
         "}\n"},
        // §18 `args()`: the command-line arguments `main` saved, argv[0]
        // (the program name) first, as views in a new Vec each call.
        {"__vstr_args", {"__vstr_alloc", "strlen"},
         "@__vstr_argc = internal global i32 0\n"
         "@__vstr_argv = internal global ptr null\n"
         "\n"
         "define internal { ptr, i64, i64 } @__vstr_args() {\n"
         "entry:\n"
         "  %argc = load i32, ptr @__vstr_argc\n"
         "  %argv = load ptr, ptr @__vstr_argv\n"
         "  %n = sext i32 %argc to i64\n"
         "  %empty = icmp sle i64 %n, 0\n"
         "  br i1 %empty, label %none, label %some\n"
         "none:\n"
         "  ret { ptr, i64, i64 } zeroinitializer\n"
         "some:\n"
         "  %bytes = mul i64 %n, 16\n"
         "  %d = call ptr @__vstr_alloc(i64 %bytes)\n"
         "  br label %test\n"
         "test:\n"
         "  %i = phi i64 [ 0, %some ], [ %i1, %body ]\n"
         "  %more = icmp slt i64 %i, %n\n"
         "  br i1 %more, label %body, label %done\n"
         "body:\n"
         "  %ap = getelementptr ptr, ptr %argv, i64 %i\n"
         "  %a = load ptr, ptr %ap\n"
         "  %len = call i64 @strlen(ptr %a)\n"
         "  %v0 = insertvalue { ptr, i64 } poison, ptr %a, 0\n"
         "  %v1 = insertvalue { ptr, i64 } %v0, i64 %len, 1\n"
         "  %dp = getelementptr { ptr, i64 }, ptr %d, i64 %i\n"
         "  store { ptr, i64 } %v1, ptr %dp\n"
         "  %i1 = add i64 %i, 1\n"
         "  br label %test\n"
         "done:\n"
         "  %r0 = insertvalue { ptr, i64, i64 } poison, ptr %d, 0\n"
         "  %r1 = insertvalue { ptr, i64, i64 } %r0, i64 %n, 1\n"
         "  %r2 = insertvalue { ptr, i64, i64 } %r1, i64 %n, 2\n"
         "  ret { ptr, i64, i64 } %r2\n"
         "}\n"},
    };
    return fns;
}

// Declarations the runtime needs from libc and LLVM.
std::string_view runtime_decl(std::string_view name) {
    if (name == "malloc") { return "declare ptr @malloc(i64)"; }
    if (name == "realloc") { return "declare ptr @realloc(ptr, i64)"; }
    if (name == "free") { return "declare void @free(ptr)"; }
    if (name == "abort") { return "declare void @abort() noreturn"; }
    if (name == "snprintf") { return "declare i32 @snprintf(ptr, i64, ptr, ...)"; }
    if (name == "strlen") { return "declare i64 @strlen(ptr)"; }
    if (name == "llvm.memset") {
        return "declare void @llvm.memset.p0.i64(ptr, i8, i64, i1 immarg)";
    }
    if (name == "llvm.memmove") {
        return "declare void @llvm.memmove.p0.p0.i64(ptr, ptr, i64, i1 immarg)";
    }
    if (name == "llvm.memcpy") {
        return "declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1 immarg)";
    }
    return {};
}

class Printer {
public:
    explicit Printer(const mir::Module& m) : m_(m) {}

    std::string run() {
        os_ << "; Generated by vestra-transpiler. Do not edit.\n";
        if (!m_.triple.empty()) {
            os_ << std::format("target triple = \"{}\"\n", m_.triple);
        }
        // §6 each struct as a named type, its fields in declaration order.
        for (std::size_t i = 0; i < m_.structs.size(); ++i) {
            std::string fields;
            for (const auto& t : m_.structs[i].fields) {
                fields += (fields.empty() ? "" : ", ") + ty_name(t);
            }
            // An empty struct takes a byte, as in C (ASan can't
            // instrument a zero-sized slot); no field names it.
            if (fields.empty()) {
                fields = "i8";
            }
            os_ << std::format("%vstr.s{} = type {{ {} }}  ; {}\n", i, fields,
                               m_.structs[i].name);
        }
        // §6 each enum, a tagged union: the i32 tag, then one region every
        // case's payload (its own struct type) shares, as large as the
        // largest and aligned as the strictest (an array of an integer that
        // aligned; none when no case has a payload).
        for (std::size_t i = 0; i < m_.enums.size(); ++i) {
            for (std::size_t c = 0; c < m_.enums[i].cases.size(); ++c) {
                std::string fields;
                for (const auto& t : m_.enums[i].cases[c]) {
                    fields += (fields.empty() ? "" : ", ") + ty_name(t);
                }
                os_ << std::format("%vstr.e{}.c{} = type {{ {} }}\n", i, c, fields);
            }
            const auto [size, align] = region(static_cast<std::uint32_t>(i));
            os_ << std::format("%vstr.e{} = type {{ i32{} }}  ; {}\n", i,
                               size == 0 ? std::string{}
                                         : std::format(", [{} x i{}]", size / align, align * 8),
                               m_.enums[i].name);
        }
        for (std::size_t i = 0; i < m_.panic_messages.size(); ++i) {
            const auto text = panic_text(i);
            os_ << std::format(
                "@.vstr.panic.{} = private unnamed_addr constant [{} x i8] c\"{}\"\n",
                i,
                text.size(),
                c_string(text));
        }
        for (std::size_t i = 0; i < m_.strings.size(); ++i) {
            os_ << std::format(
                "@.vstr.str.{} = private unnamed_addr constant [{} x i8] c\"{}\"\n",
                i,
                m_.strings[i].size(),
                c_string(m_.strings[i]));
        }
        for (const auto& f : m_.functions) {
            symbols_.insert(f.symbol);
            // §18 a program that calls `args()` has `main` save argc / argv.
            for (const auto& b : f.blocks) {
                for (const auto& inst : b.insts) {
                    if (const auto* c = std::get_if<mir::RtCall>(&inst); c != nullptr && c->fn == "__vstr_args") {
                        saves_args_ = true;
                    }
                }
            }
        }
        // §4.5 the statics.
        for (const auto& g : m_.globals) {
            std::string init = "zeroinitializer";
            if (g.init.size() == 1 && g.ty.kind != Ty::Kind::Array) {
                init = operand(g.init[0]);
            } else if (!g.init.empty()) {
                init = "[";
                for (std::size_t k = 0; k < g.init.size(); ++k) {
                    init += (k == 0 ? "" : ", ") + typed(g.init[k]);
                }
                init += "]";
            }
            os_ << std::format("\n@\"{}\" = {}global {} {}", g.symbol,
                               g.external ? "" : "internal ", ty_name(g.ty), init);
            if (!g.section.empty()) {
                os_ << std::format(", section \"{}\"", g.section);
            }
            if (g.align != 0) {
                os_ << std::format(", align {}", g.align);
            }
            os_ << "\n";
        }
        for (const auto& f : m_.functions) {
            os_ << "\n";
            if (f.is_decl) {
                os_ << "declare " << signature(f, false) << "\n";
            } else {
                define(f);
            }
        }
        emit_machine();
        // §9, §15.5 a runtime panic's message is "vestra panic: <msg>\n";
        // the `@panic_handler`, if any, gets <msg>. Hosted, the line goes
        // to stderr and the process aborts; freestanding, the CPU parks.
        if (!m_.panic_messages.empty()) {
            os_ << "\ndefine internal void @__vstr_panic(ptr %msg, i64 %len) noreturn cold "
                   "noinline {\n"
                   "entry:\n";
            if (m_.panic_handler) {
                os_ << "  %raw = getelementptr i8, ptr %msg, i64 14\n"
                       "  %rn = sub i64 %len, 15\n";
                call_panic_handler("%raw", "%rn");
            }
            if (m_.freestanding) {
                uses_halt_ = true;
                os_ << "  call void @__vstr_halt()\n";
            } else {
                os_ << "  %w = call i64 @write(i32 2, ptr %msg, i64 %len)\n"
                       "  call void @abort()\n";
            }
            os_ << "  unreachable\n"
                   "}\n";
        }
        if (uses_panic_str_) {
            if (!m_.freestanding) {
                os_ << "\n@.vstr.panic.prefix = private unnamed_addr constant [14 x i8] "
                       "c\"vestra panic: \"\n"
                       "@.vstr.nl = private unnamed_addr constant [1 x i8] c\"\\0A\"\n";
            }
            os_ << "\ndefine internal void @__vstr_panic_str(ptr %msg, i64 %len) noreturn cold "
                   "noinline {\n"
                   "entry:\n";
            if (m_.panic_handler) {
                call_panic_handler("%msg", "%len");
            }
            if (m_.freestanding) {
                uses_halt_ = true;
                os_ << "  call void @__vstr_halt()\n";
            } else {
                os_ << "  %a = call i64 @write(i32 2, ptr @.vstr.panic.prefix, i64 14)\n"
                       "  %b = call i64 @write(i32 2, ptr %msg, i64 %len)\n"
                       "  %c = call i64 @write(i32 2, ptr @.vstr.nl, i64 1)\n"
                       "  call void @abort()\n";
            }
            os_ << "  unreachable\n"
                   "}\n";
        }
        // §9 `abort()`: libc's, or (freestanding) the CPU parks.
        if (runtime_used_.contains("__vstr_abort")) {
            os_ << "\ndefine internal void @__vstr_abort() noreturn cold noinline {\n"
                   "entry:\n";
            if (m_.freestanding) {
                uses_halt_ = true;
                os_ << "  call void @__vstr_halt()\n";
            } else {
                os_ << "  call void @abort()\n";
            }
            os_ << "  unreachable\n"
                   "}\n";
            if (!m_.freestanding && !symbols_.contains("abort")) {
                declared_abort_ = true;
            }
        }
        // §15.5 park the CPU: wait for an event or interrupt, forever.
        if (uses_halt_) {
            const char* wait = m_.arch == "aarch64"  ? "wfe"
                               : m_.arch == "x86_64" ? "hlt"
                               : m_.arch == "riscv64" ? "wfi"
                                                      : "";
            os_ << "\ndefine internal void @__vstr_halt() noreturn cold noinline {\n"
                   "entry:\n"
                   "  br label %park\n"
                   "park:\n";
            if (*wait != '\0') {
                os_ << std::format("  call void asm sideeffect \"{}\", \"~{{memory}}\"()\n", wait);
            }
            os_ << "  br label %park\n"
                   "}\n";
        }
        if (declared_abort_ && m_.panic_messages.empty() && !uses_panic_str_) {
            os_ << "\ndeclare void @abort() noreturn\n";
        }
        if (!m_.freestanding && (!m_.panic_messages.empty() || uses_panic_str_)) {
            declared_write_ = true;
            if (!symbols_.contains("write")) {
                os_ << "\ndeclare i64 @write(i32, ptr, i64)\n";
            }
            if (!symbols_.contains("abort")) {
                os_ << "\ndeclare void @abort() noreturn\n";
            }
        }
        emit_runtime();
        emit_layout_check();
        emit_ctors();
        // `%.*s` prints exactly the view's bytes (up to a NUL inside it).
        if (uses_print_[0]) {
            os_ << "\n@.vstr.fmt.0 = private unnamed_addr constant [5 x i8] c\"%.*s\\00\"\n";
        }
        if (uses_print_[1]) {
            os_ << "\n@.vstr.fmt.1 = private unnamed_addr constant [6 x i8] c\"%.*s\\0A\\00\"\n";
        }
        if (uses_int_fmt_[0]) {
            os_ << "\n@.vstr.fmt.2 = private unnamed_addr constant [5 x i8] c\"%lld\\00\"\n";
        }
        if (uses_int_fmt_[1]) {
            os_ << "\n@.vstr.fmt.3 = private unnamed_addr constant [5 x i8] c\"%llu\\00\"\n";
        }
        // §15.5 freestanding: 0 when n bytes agree, as memcmp's test.
        if (uses_memeq_) {
            os_ << "\ndefine internal i32 @__vstr_memneq(ptr %a, ptr %b, i64 %n) {\n"
                   "entry:\n"
                   "  br label %test\n"
                   "test:\n"
                   "  %i = phi i64 [ 0, %entry ], [ %next, %same ]\n"
                   "  %more = icmp ult i64 %i, %n\n"
                   "  br i1 %more, label %body, label %equal\n"
                   "body:\n"
                   "  %pa = getelementptr i8, ptr %a, i64 %i\n"
                   "  %pb = getelementptr i8, ptr %b, i64 %i\n"
                   "  %ca = load i8, ptr %pa\n"
                   "  %cb = load i8, ptr %pb\n"
                   "  %eq = icmp eq i8 %ca, %cb\n"
                   "  %next = add i64 %i, 1\n"
                   "  br i1 %eq, label %same, label %differ\n"
                   "same:\n"
                   "  br label %test\n"
                   "differ:\n"
                   "  ret i32 1\n"
                   "equal:\n"
                   "  ret i32 0\n"
                   "}\n";
        }
        if (uses_memcmp_ && !symbols_.contains("memcmp")) {
            os_ << "\ndeclare i32 @memcmp(ptr, ptr, i64)\n";
        }
        if (uses_printf_ && !symbols_.contains("printf")) {
            os_ << "\ndeclare i32 @printf(ptr, ...)\n";
        }
        if (uses_dprintf_ && !symbols_.contains("dprintf")) {
            os_ << "\ndeclare i32 @dprintf(i32, ptr, ...)\n";
        }
        for (const auto& name : intrinsics_) {
            os_ << "\n" << name << "\n";
        }
        return os_.str();
    }

private:
    const mir::Module& m_;
    std::ostringstream os_;

    // §6 a value's size and alignment as LLVM lays it out on the 64-bit
    // targets the backend builds for (C's rules for a struct; i1 takes a
    // byte; i128 aligns to 16). A checked build verifies each enum's region
    // against LLVM's own numbers when it starts (layout_check).
    struct Layout {
        std::int64_t size = 0;
        std::int64_t align = 1;
    };
    static std::int64_t round_up(std::int64_t n, std::int64_t a) { return (n + a - 1) / a * a; }
    Layout layout(Ty t) const {
        switch (t.kind) {
        case Ty::Kind::Bool:
            return {1, 1};
        case Ty::Kind::Int:
        case Ty::Kind::Float:
            return {t.bits / 8, t.bits / 8};
        case Ty::Kind::Str:
        case Ty::Kind::Span:
            return {16, 8};
        case Ty::Kind::String:
        case Ty::Kind::Vec:
        case Ty::Kind::Chunks:
            return {24, 8};
        case Ty::Kind::Ptr:
        case Ty::Kind::Box:
            return {8, 8};
        case Ty::Kind::Array: {
            const auto [size, align] = layout(m_.types[t.elem]);
            return {size * static_cast<std::int64_t>(t.count), align};
        }
        case Ty::Kind::Struct: {
            const auto& fields = m_.structs[t.elem].fields;
            if (fields.empty()) {
                return {1, 1};  // `{ i8 }`
            }
            return aggregate(fields);
        }
        case Ty::Kind::Enum: {
            const auto [size, align] = region(t.elem);
            const std::int64_t a = std::max<std::int64_t>(4, align);
            return {round_up(round_up(4, align) + size, a), a};
        }
        case Ty::Kind::Void:
            break;
        }
        return {0, 1};
    }
    Layout aggregate(const std::vector<Ty>& fields) const {
        Layout out;
        for (const Ty f : fields) {
            const Layout l = layout(f);
            out.size = round_up(out.size, l.align) + l.size;
            out.align = std::max(out.align, l.align);
        }
        out.size = round_up(out.size, out.align);
        return out;
    }
    // An enum's payload region: the largest case's size (rounded to the
    // region's alignment), the strictest case's alignment.
    Layout region(std::uint32_t e) const {
        Layout out;
        for (const auto& c : m_.enums[e].cases) {
            if (c.empty()) {
                continue;
            }
            const Layout l = aggregate(c);
            out.size = std::max(out.size, l.size);
            out.align = std::max(out.align, l.align);
        }
        out.size = round_up(out.size, out.align);
        return out;
    }
    std::set<std::string> symbols_;
    std::set<std::string> intrinsics_;  // declarations, printed sorted
    bool uses_print_[2] = {false, false};  // the `%.*s` and `%.*s\n` formats
    bool uses_printf_ = false;
    bool uses_dprintf_ = false;
    int prints_ = 0;  // names each print's locals
    bool uses_panic_str_ = false;
    bool uses_int_fmt_[2] = {false, false};  // `%lld`, `%llu`
    bool uses_memcmp_ = false;
    bool uses_memeq_ = false;   // §15.5 freestanding: memcmp's job, in the module

    // ------------------------------------------------------------------
    // §A5 (§14.10) the machine intrinsics: barriers, pipeline hints, cache
    // and TLB maintenance, and the memory intrinsics. Each is a module
    // function, emitted when used, with the body the C++ backend's prelude
    // gives it: hosted, portable fences and no-ops (zeroData zeroes); in the
    // freestanding profile, the target's instructions (aarch64, x86_64,
    // riscv64), the same asm strings, alignment checks and panics. Which
    // optional extension an instruction needs (INVPCID, Zicbom, Zicboz) is
    // decided where the IR is assembled, as the C++ build decides it by its
    // compile flags.
    std::vector<std::string> machine_msgs_;
    // A call that panics with `msg` (through __vstr_panic_str).
    std::string machine_panic(std::string_view msg) {
        uses_panic_str_ = true;
        const auto k = machine_msgs_.size();
        machine_msgs_.emplace_back(msg);
        return std::format("  call void @__vstr_panic_str(ptr @.vstr.mm.{}, i64 {})\n  unreachable\n",
                           k, msg.size());
    }
    static std::string asm_call(std::string_view text, std::string_view cons = "~{memory}",
                                std::string_view args = "") {
        return std::format("  call void asm sideeffect \"{}\", \"{}\"({})\n", text, cons, args);
    }
    bool fs(std::string_view arch) const { return m_.freestanding && m_.arch == arch; }
    // A range's start and end (as integers), %a and %e, from the view %r.
    static std::string range_prologue() {
        return "  %p = extractvalue { ptr, i64 } %r, 0\n"
               "  %n = extractvalue { ptr, i64 } %r, 1\n"
               "  %a = ptrtoint ptr %p to i64\n"
               "  %e = add i64 %a, %n\n";
    }
    // Panics with `msg` unless start and length are multiples of %line.
    std::string align_check(std::string_view msg) {
        return "  %or = or i64 %a, %n\n"
               "  %lm = sub i64 %line, 1\n"
               "  %mis = and i64 %or, %lm\n"
               "  %bad = icmp ne i64 %mis, 0\n"
               "  br i1 %bad, label %misaligned, label %go\n"
               "misaligned:\n" + machine_panic(msg) + "go:\n";
    }
    // `asm_text` (with $0 the address) for each %line-sized step from %from
    // to %e, then `after`.
    static std::string range_loop(std::string_view asm_text, std::string_view from,
                                  std::string_view after, std::string_view tag = "") {
        return std::format(
            "  br label %test{0}\n"
            "test{0}:\n"
            "  %i{0} = phi i64 [ {1}, %go{0}.pre ], [ %next{0}, %step{0} ]\n"
            "  %more{0} = icmp ult i64 %i{0}, %e\n"
            "  br i1 %more{0}, label %step{0}, label %done{0}\n"
            "step{0}:\n"
            "  call void asm sideeffect \"{2}\", \"r,~{{memory}}\"(i64 %i{0})\n"
            "  %next{0} = add i64 %i{0}, %line{3}\n"
            "  br label %test{0}\n"
            "done{0}:\n{4}",
            tag, from, asm_text, tag, after);
    }

    std::string machine_body(std::string_view name) {
        const bool a64 = fs("aarch64");
        const bool x86 = fs("x86_64");
        const bool rv = fs("riscv64");
        const bool host_a64 = !m_.freestanding && m_.arch == "aarch64";
        const bool host_x86 = !m_.freestanding && m_.arch == "x86_64";
        if (name == "__vstr_nop") {
            return "define internal void @__vstr_nop() alwaysinline {\nentry:\n" +
                   asm_call("nop", "") + "  ret void\n}\n";
        }
        // A full compiler barrier, as both C++ preludes' (never removed).
        if (name == "__vstr_cfence") {
            return "define internal void @__vstr_cfence() alwaysinline {\nentry:\n" + asm_call("") +
                   "  ret void\n}\n";
        }
        if (name == "__vstr_mbar") {
            std::string s = "define internal void @__vstr_mbar(i32 %scope, i32 %kind) {\nentry:\n";
            if (a64) {
                // dmb sy / ld / st for the full system; ish / osh / nsh narrow it.
                static constexpr const char* doms[] = {"", "ish", "osh", "nsh"};
                s += "  switch i32 %scope, label %s3 [ i32 0, label %s0 i32 1, label %s1 i32 2, "
                     "label %s2 ]\n";
                for (int d = 0; d < 4; ++d) {
                    const std::string dom = doms[d];
                    const std::string full = d == 0 ? "sy" : dom;
                    s += std::format("s{0}:\n  switch i32 %kind, label %s{0}k3 [ i32 0, label %s{0}k0 "
                                     "i32 1, label %s{0}k1 i32 2, label %s{0}k2 ]\n",
                                     d);
                    const std::string kinds[] = {dom + "ld", dom + "st", dom + "ld", full};
                    for (int k = 0; k < 4; ++k) {
                        s += std::format("s{}k{}:\n", d, k) + asm_call("dmb " + kinds[k]) + "  ret void\n";
                    }
                }
            } else if (x86 || rv) {
                const char* const x[] = {"lfence", "sfence", "", "mfence"};
                const char* const r[] = {"fence r, r", "fence w, w", "fence r, w", "fence rw, rw"};
                s += "  switch i32 %kind, label %k3 [ i32 0, label %k0 i32 1, label %k1 i32 2, label "
                     "%k2 ]\n";
                for (int k = 0; k < 4; ++k) {
                    s += std::format("k{}:\n", k) + asm_call(x86 ? x[k] : r[k]) + "  ret void\n";
                }
            } else {
                // Hosted: a fence of the kind's strength.
                const char* const o[] = {"acquire", "release", "acq_rel", "seq_cst"};
                s += "  switch i32 %kind, label %k3 [ i32 0, label %k0 i32 1, label %k1 i32 2, label "
                     "%k2 ]\n";
                for (int k = 0; k < 4; ++k) {
                    s += std::format("k{}:\n  fence {}\n  ret void\n", k, o[k]);
                }
            }
            return s + "}\n";
        }
        if (name == "__vstr_sbar") {
            std::string s = "define internal void @__vstr_sbar(i32 %scope) {\nentry:\n";
            if (a64) {
                static constexpr const char* d[] = {"dsb sy", "dsb ish", "dsb osh", "dsb nsh"};
                s += "  switch i32 %scope, label %s3 [ i32 0, label %s0 i32 1, label %s1 i32 2, "
                     "label %s2 ]\n";
                for (int k = 0; k < 4; ++k) {
                    s += std::format("s{}:\n", k) + asm_call(d[k]) + "  ret void\n";
                }
            } else if (x86) {
                s += asm_call("mfence") + "  ret void\n";
            } else if (rv) {
                s += asm_call("fence iorw, iorw") + "  ret void\n";
            } else {
                s += "  fence seq_cst\n  ret void\n";
            }
            return s + "}\n";
        }
        if (name == "__vstr_ibar") {
            std::string s = "define internal void @__vstr_ibar() {\nentry:\n";
            if (a64 || host_a64) {
                s += asm_call("isb");
            } else if (x86) {
                // cpuid is architecturally serializing.
                s += "  %c = call { i32, i32, i32, i32 } asm sideeffect \"cpuid\", "
                     "\"={ax},={bx},={cx},={dx},0,2,~{memory}\"(i32 0, i32 0)\n";
            } else if (rv) {
                s += asm_call("fence.i");
            } else {
                s += "  fence seq_cst\n";
            }
            return s + "  ret void\n}\n";
        }
        // The hints: hosted, no-ops (relax spins politely where it can).
        auto hint = [&](std::string_view fn, std::string_view a, std::string_view x,
                        std::string_view r, std::string_view hosted) {
            std::string s = std::format("define internal void @{}() {{\nentry:\n", fn);
            const std::string_view text = a64 ? a : x86 ? x : rv ? r : hosted;
            if (!text.empty()) {
                s += asm_call(text);
            }
            return s + "  ret void\n}\n";
        };
        if (name == "__vstr_wfi") {
            return hint(name, "wfi", "hlt", "wfi", "");
        }
        if (name == "__vstr_wfe") {
            return hint(name, "wfe", "", "", "");
        }
        if (name == "__vstr_sev") {
            return hint(name, "sev", "", "", "");
        }
        if (name == "__vstr_relax") {
            return hint(name, "yield", "pause", ".insn i 0x0F, 0, x0, x0, 0x010",
                        host_a64 ? "yield" : host_x86 ? "pause" : "");
        }
        // §14.10.3 data cache maintenance over a range.
        struct Dc {
            std::string_view fn, a64, x86, rv, msg_a64, msg_rv;
        };
        static constexpr Dc dcs[] = {
            {"__vstr_dc_clean", "dc cvac, $0", "clflush ($0)", "cbo.clean ($0)",
             "Cache.cleanData: range is not cache-line aligned",
             "Cache.cleanData: range is not cache-block aligned"},
            {"__vstr_dc_inval", "dc ivac, $0", "clflush ($0)", "cbo.inval ($0)",
             "Cache.invalidateData: range is not cache-line aligned",
             "Cache.invalidateData: range is not cache-block aligned"},
            {"__vstr_dc_civac", "dc civac, $0", "clflush ($0)", "cbo.flush ($0)",
             "Cache.cleanInvalidateData: range is not cache-line aligned",
             "Cache.cleanInvalidateData: range is not cache-block aligned"},
        };
        for (const auto& dc : dcs) {
            if (name != dc.fn) {
                continue;
            }
            std::string s = std::format("define internal void @{}({{ ptr, i64 }} %r) {{\nentry:\n", dc.fn);
            if (a64) {
                s += range_prologue() +
                     "  %ctr = call i64 asm sideeffect \"mrs $0, ctr_el0\", \"=r\"()\n"
                     "  %dsh = lshr i64 %ctr, 16\n"
                     "  %df = and i64 %dsh, 15\n"
                     "  %line = shl i64 4, %df\n" +
                     align_check(dc.msg_a64) + "  br label %go.pre\ngo.pre:\n" +
                     range_loop(dc.a64, "%a", asm_call("dsb sy") + "  ret void\n");
            } else if (x86 || rv) {
                s += range_prologue() + "  %line = add i64 64, 0\n" +
                     align_check(x86 ? dc.msg_a64 : dc.msg_rv) + "  br label %go.pre\ngo.pre:\n" +
                     range_loop(x86 ? dc.x86 : dc.rv, "%a",
                                asm_call(x86 ? "mfence" : "fence rw, rw") + "  ret void\n");
            } else {
                s += "  ret void\n";
            }
            return s + "}\n";
        }
        if (name == "__vstr_dc_zero") {
            std::string s = "define internal void @__vstr_dc_zero({ ptr, i64 } %r) {\nentry:\n";
            if (a64) {
                s += range_prologue() +
                     "  %dczid = call i64 asm sideeffect \"mrs $0, dczid_el0\", \"=r\"()\n"
                     "  %dzp = and i64 %dczid, 16\n"
                     "  %prohibited = icmp ne i64 %dzp, 0\n"
                     "  br i1 %prohibited, label %nozva, label %sized\n"
                     "nozva:\n" +
                     machine_panic("Cache.zeroData: DC ZVA is prohibited (DCZID_EL0.DZP)") +
                     "sized:\n"
                     "  %bs = and i64 %dczid, 15\n"
                     "  %line = shl i64 4, %bs\n" +
                     align_check("Cache.zeroData: range is not aligned to the DC ZVA block") +
                     "  br label %go.pre\ngo.pre:\n" +
                     range_loop("dc zva, $0", "%a", asm_call("dsb ish") + "  ret void\n");
            } else if (rv) {
                s += range_prologue() + "  %line = add i64 64, 0\n" +
                     align_check("Cache.zeroData: range is not cache-block aligned") +
                     "  br label %go.pre\ngo.pre:\n" + range_loop("cbo.zero ($0)", "%a", "  ret void\n");
            } else {
                // Hosted, and x86_64 (after its alignment check): every byte
                // stored, volatile on bare metal as the C++ prelude's.
                s += range_prologue();
                if (x86) {
                    s += "  %line = add i64 64, 0\n" +
                         align_check("Cache.zeroData: range is not cache-line aligned") +
                         "  br label %go.pre\ngo.pre:\n";
                } else {
                    s += "  br label %go.pre\ngo.pre:\n";
                }
                s += std::format("  br label %ztest\n"
                                 "ztest:\n"
                                 "  %zi = phi i64 [ 0, %go.pre ], [ %znext, %zstep ]\n"
                                 "  %zmore = icmp ult i64 %zi, %n\n"
                                 "  br i1 %zmore, label %zstep, label %zdone\n"
                                 "zstep:\n"
                                 "  %zp = getelementptr i8, ptr %p, i64 %zi\n"
                                 "  store {}i8 0, ptr %zp\n"
                                 "  %znext = add i64 %zi, 1\n"
                                 "  br label %ztest\n"
                                 "zdone:\n"
                                 "  ret void\n",
                                 x86 ? "volatile " : "");
            }
            return s + "}\n";
        }
        if (name == "__vstr_ic_publish") {
            std::string s = "define internal void @__vstr_ic_publish({ ptr, i64 } %r) {\nentry:\n";
            if (a64) {
                // dc cvau ; dsb ish ; ic ivau ; dsb ish ; isb, over the
                // lines the range touches.
                s += range_prologue() +
                     "  %ctr = call i64 asm sideeffect \"mrs $0, ctr_el0\", \"=r\"()\n"
                     "  %dsh = lshr i64 %ctr, 16\n"
                     "  %df = and i64 %dsh, 15\n"
                     "  %line = shl i64 4, %df\n"
                     "  %dmask = sub i64 %line, 1\n"
                     "  %dnot = xor i64 %dmask, -1\n"
                     "  %dstart = and i64 %a, %dnot\n"
                     "  %if = and i64 %ctr, 15\n"
                     "  %linei = shl i64 4, %if\n"
                     "  %imask = sub i64 %linei, 1\n"
                     "  %inot = xor i64 %imask, -1\n"
                     "  %istart = and i64 %a, %inot\n"
                     "  br label %go.pre\ngo.pre:\n" +
                     range_loop("dc cvau, $0", "%dstart",
                                asm_call("dsb ish") + "  br label %goi.pre\ngoi.pre:\n" +
                                    range_loop("ic ivau, $0", "%istart",
                                               asm_call("dsb ish\\0A isb") + "  ret void\n", "i"));
            } else if (x86) {
                s += "  call void @__vstr_ibar()\n  ret void\n";
            } else if (rv) {
                s += asm_call("fence.i") + "  ret void\n";
            } else {
                s += "  ret void\n";
            }
            return s + "}\n";
        }
        if (name == "__vstr_ic_inval_all") {
            std::string s = "define internal void @__vstr_ic_inval_all() {\nentry:\n";
            if (a64) {
                s += asm_call("ic ialluis\\0A dsb ish\\0A isb");
            } else if (x86) {
                s += "  call void @__vstr_ibar()\n";
            } else if (rv) {
                s += asm_call("fence.i");
            }
            return s + "  ret void\n}\n";
        }
        // §14.10.5 TLB maintenance. A scope the hardware can't honor from
        // here panics rather than narrowing.
        struct Tlb {
            std::string_view fn, params, what, a64_local, a64_shared;
        };
        static constexpr Tlb tlbs[] = {
            {"__vstr_tlb_all", "i32 %scope", "invalidateAll",
             "dsb nshst\\0A tlbi vmalle1\\0A dsb nsh\\0A isb",
             "dsb ishst\\0A tlbi vmalle1is\\0A dsb ish\\0A isb"},
            {"__vstr_tlb_page", "i64 %va, i1 %large, i32 %scope", "invalidatePage",
             "dsb nshst\\0A tlbi vae1, $0\\0A dsb nsh\\0A isb",
             "dsb ishst\\0A tlbi vae1is, $0\\0A dsb ish\\0A isb"},
            {"__vstr_tlb_asid", "i16 %asid, i32 %scope", "invalidateAsid",
             "dsb nshst\\0A tlbi aside1, $0\\0A dsb nsh\\0A isb",
             "dsb ishst\\0A tlbi aside1is, $0\\0A dsb ish\\0A isb"},
        };
        for (const auto& t : tlbs) {
            if (name != t.fn) {
                continue;
            }
            std::string s = std::format("define internal void @{}({}) {{\nentry:\n", t.fn, t.params);
            std::string arg;  // the register operand, when the instruction takes one
            if (t.fn == "__vstr_tlb_page") {
                arg = a64 ? "%arg" : "%va";
                if (a64) {
                    s += "  %vpn = lshr i64 %va, 12\n"
                         "  %arg = and i64 %vpn, 17592186044415\n";
                }
            } else if (t.fn == "__vstr_tlb_asid") {
                s += "  %wide = zext i16 %asid to i64\n";
                arg = "%wide";
                if (a64) {
                    s += "  %arg = shl i64 %wide, 48\n";
                    arg = "%arg";
                }
            }
            const std::string cons = arg.empty() ? "~{memory}" : "r,~{memory}";
            const std::string args = arg.empty() ? "" : "i64 " + arg;
            if (a64) {
                s += "  switch i32 %scope, label %shared [ i32 0, label %local i32 1, label %all ]\n"
                     "local:\n" + asm_call(t.a64_local, cons, args) + "  ret void\n"
                     "shared:\n" + asm_call(t.a64_shared, cons, args) + "  ret void\n"
                     "all:\n" +
                     machine_panic(std::format("Tlb.{}(scope: .allELs) needs EL2; EL1 can only "
                                               "invalidate EL1&0",
                                               t.what));
            } else if (x86 || rv) {
                s += "  %local = icmp eq i32 %scope, 0\n"
                     "  br i1 %local, label %ok, label %broadcast\n"
                     "broadcast:\n" +
                     machine_panic(x86 ? "x86_64 has no broadcast TLB invalidation; shoot down "
                                         "other CPUs with IPIs"
                                       : "RISC-V has no broadcast TLB invalidation; use an SBI "
                                         "remote fence") +
                     "ok:\n";
                if (x86) {
                    if (t.fn == "__vstr_tlb_all") {
                        s += "  %cr3 = call i64 asm sideeffect \"mov %cr3, $0\\0A mov $0, %cr3\", "
                             "\"=r,~{memory}\"()\n";
                    } else if (t.fn == "__vstr_tlb_page") {
                        s += asm_call("invlpg ($0)", "r,~{memory}", "i64 %va");
                    } else {
                        s += "  %desc = alloca { i64, i64 }\n"
                             "  %d0 = getelementptr { i64, i64 }, ptr %desc, i32 0, i32 0\n"
                             "  store i64 %wide, ptr %d0\n"
                             "  %d1 = getelementptr { i64, i64 }, ptr %desc, i32 0, i32 1\n"
                             "  store i64 0, ptr %d1\n" +
                             asm_call("invpcid $0, $1", "*m,r,~{memory}",
                                      "ptr elementtype({ i64, i64 }) %desc, i64 1");
                    }
                } else {
                    s += t.fn == "__vstr_tlb_all"    ? asm_call("sfence.vma")
                         : t.fn == "__vstr_tlb_page" ? asm_call("sfence.vma $0, zero", cons, args)
                                                     : asm_call("sfence.vma zero, $0", cons, args);
                }
                s += "  ret void\n";
            } else {
                s += "  ret void\n";
            }
            return s + "}\n";
        }
        return {};
    }

    // §14.12 a system register's accessors: hosted, a zero-initialized cell
    // (so a program can check its round trips); freestanding, the target's
    // instruction from the register table both backends read
    // (vestra/sema/sysregs.hpp): aarch64 mrs / msr, x86_64 rdmsr / wrmsr
    // on its MSR, riscv64 csrr / csrw. The post-write barrier is `isb` on
    // aarch64, `sfence.vma zero, zero` on riscv64, a seq_cst fence
    // elsewhere (hosted: `isb` on an aarch64 host), as the C++ preludes'.
    void emit_sysregs() {
        std::set<std::string> cells;
        for (const auto& name : runtime_used_) {
            const bool rd = name.starts_with("__vstr_sysreg_read.");
            const bool wr = name.starts_with("__vstr_sysreg_write.");
            if (!rd && !wr) {
                continue;
            }
            const auto reg = name.substr(name.find('.') + 1);
            const auto* info = sema::find_sysreg(reg);
            if (info == nullptr) {
                continue;
            }
            std::string body;
            if (!m_.freestanding) {
                cells.insert(reg);
                body = rd ? std::format("  %v = load i64, ptr @\"__vstr.sysreg.{}\"\n  ret i64 %v\n", reg)
                          : std::format("  store i64 %v, ptr @\"__vstr.sysreg.{}\"\n  ret void\n", reg);
            } else if (info->arch == "aarch64") {
                body = rd ? std::format("  %v = call i64 asm sideeffect \"mrs $0, {}\", \"=r\"()\n  ret i64 %v\n", reg)
                          : asm_call(std::format("msr {}, $0", reg), "r,~{memory}", "i64 %v") + "  ret void\n";
            } else if (info->arch == "x86_64") {
                std::string msr{info->msr};
                if (!msr.empty() && (msr.back() == 'u' || msr.back() == 'U')) {
                    msr.pop_back();
                }
                const auto n = std::stoull(msr, nullptr, 0);
                body = rd ? std::format("  %r = call {{ i32, i32 }} asm sideeffect \"rdmsr\", "
                                        "\"={{ax}},={{dx}},{{cx}}\"(i32 {})\n"
                                        "  %lo = extractvalue {{ i32, i32 }} %r, 0\n"
                                        "  %hi = extractvalue {{ i32, i32 }} %r, 1\n"
                                        "  %l = zext i32 %lo to i64\n"
                                        "  %h = zext i32 %hi to i64\n"
                                        "  %hs = shl i64 %h, 32\n"
                                        "  %v = or i64 %hs, %l\n"
                                        "  ret i64 %v\n",
                                        n)
                          : std::format("  %lo = trunc i64 %v to i32\n"
                                        "  %hs = lshr i64 %v, 32\n"
                                        "  %hi = trunc i64 %hs to i32\n"
                                        "  call void asm sideeffect \"wrmsr\", \"{{cx}},{{ax}},{{dx}},~{{memory}}\"("
                                        "i32 {}, i32 %lo, i32 %hi)\n"
                                        "  ret void\n",
                                        n);
            } else {
                body = rd ? std::format("  %v = call i64 asm sideeffect \"csrr $0, {}\", \"=r\"()\n  ret i64 %v\n", reg)
                          : asm_call(std::format("csrw {}, $0", reg), "r,~{memory}", "i64 %v") + "  ret void\n";
            }
            os_ << std::format("\ndefine internal {} @\"{}\"({}) {{\nentry:\n{}}}\n", rd ? "i64" : "void",
                               name, rd ? "" : "i64 %v", body);
        }
        for (const auto& reg : cells) {
            os_ << std::format("\n@\"__vstr.sysreg.{}\" = internal global i64 0\n", reg);
        }
        if (runtime_used_.contains("__vstr_post_write_barrier")) {
            os_ << "\ndefine internal void @__vstr_post_write_barrier() {\nentry:\n";
            if (m_.arch == "aarch64") {
                os_ << asm_call("isb");
            } else if (m_.freestanding && m_.arch == "riscv64") {
                os_ << asm_call("sfence.vma zero, zero");
            } else {
                os_ << "  fence seq_cst\n";
            }
            os_ << "  ret void\n}\n";
        }
    }

    // §14.14 Context (256 bytes) and Scheduler.swapContext, as the C++
    // preludes: hosted, swapping does nothing and Context.start records the
    // entry and the stack in the first two words; freestanding, a naked
    // function saves the callee-saved registers, the stack pointer, the
    // resume PC and the interrupt mask into *save and loads them from
    // *load (the same asm), and Context.start builds the register image
    // that starts `entry` on the 16-aligned stack top, interrupts unmasked.
    static constexpr std::string_view kSwapA64 =
        "stp x19, x20, [x0, #0]\\0Astp x21, x22, [x0, #16]\\0Astp x23, x24, [x0, #32]\\0A"
        "stp x25, x26, [x0, #48]\\0Astp x27, x28, [x0, #64]\\0Astp x29, x30, [x0, #80]\\0A"
        "mov x9, sp\\0Amrs x10, daif\\0Astp x9, x10, [x0, #96]\\0Aldp x19, x20, [x1, #0]\\0A"
        "ldp x21, x22, [x1, #16]\\0Aldp x23, x24, [x1, #32]\\0Aldp x25, x26, [x1, #48]\\0A"
        "ldp x27, x28, [x1, #64]\\0Aldp x29, x30, [x1, #80]\\0Aldp x9, x10, [x1, #96]\\0A"
        "mov sp, x9\\0Amsr daif, x10\\0Aret";
    static constexpr std::string_view kSwapX86 =
        "mov %rbx, 0(%rdi)\\0Amov %rbp, 8(%rdi)\\0Amov %r12, 16(%rdi)\\0Amov %r13, 24(%rdi)\\0A"
        "mov %r14, 32(%rdi)\\0Amov %r15, 40(%rdi)\\0Alea 8(%rsp), %rax\\0Amov %rax, 48(%rdi)\\0A"
        "mov (%rsp), %rax\\0Amov %rax, 56(%rdi)\\0Apushfq\\0Apop %rax\\0Amov %rax, 64(%rdi)\\0A"
        "mov 0(%rsi), %rbx\\0Amov 8(%rsi), %rbp\\0Amov 16(%rsi), %r12\\0Amov 24(%rsi), %r13\\0A"
        "mov 32(%rsi), %r14\\0Amov 40(%rsi), %r15\\0Amov 64(%rsi), %rax\\0Apush %rax\\0Apopfq\\0A"
        "mov 48(%rsi), %rsp\\0Ajmp *56(%rsi)";
    static constexpr std::string_view kSwapRv =
        "sd ra, 0(a0)\\0Asd sp, 8(a0)\\0Asd s0, 16(a0)\\0Asd s1, 24(a0)\\0Asd s2, 32(a0)\\0A"
        "sd s3, 40(a0)\\0Asd s4, 48(a0)\\0Asd s5, 56(a0)\\0Asd s6, 64(a0)\\0Asd s7, 72(a0)\\0A"
        "sd s8, 80(a0)\\0Asd s9, 88(a0)\\0Asd s10, 96(a0)\\0Asd s11, 104(a0)\\0A"
        "csrr t0, sstatus\\0Aandi t0, t0, 2\\0Asd t0, 112(a0)\\0Ald ra, 0(a1)\\0Ald sp, 8(a1)\\0A"
        "ld s0, 16(a1)\\0Ald s1, 24(a1)\\0Ald s2, 32(a1)\\0Ald s3, 40(a1)\\0Ald s4, 48(a1)\\0A"
        "ld s5, 56(a1)\\0Ald s6, 64(a1)\\0Ald s7, 72(a1)\\0Ald s8, 80(a1)\\0Ald s9, 88(a1)\\0A"
        "ld s10, 96(a1)\\0Ald s11, 104(a1)\\0Acsrci sstatus, 2\\0Ald t0, 112(a1)\\0A"
        "csrs sstatus, t0\\0Aret";
    void emit_context() {
        if (runtime_used_.contains("__vstr_swap_context")) {
            const std::string_view text = !m_.freestanding         ? ""
                                          : m_.arch == "aarch64"   ? kSwapA64
                                          : m_.arch == "x86_64"    ? kSwapX86
                                          : m_.arch == "riscv64"   ? kSwapRv
                                                                   : "";
            if (text.empty()) {
                os_ << "\ndefine internal void @__vstr_swap_context(ptr %save, ptr %load) {\n"
                       "entry:\n  ret void\n}\n";
            } else {
                os_ << "\ndefine internal void @__vstr_swap_context(ptr %save, ptr %load) naked "
                       "noinline {\nentry:\n"
                    << std::format("  call void asm sideeffect \"{}\", \"\"()\n", text)
                    << "  unreachable\n}\n";
            }
        }
        if (runtime_used_.contains("__vstr_context_start")) {
            // (word offset, value) pairs into the 256-byte image.
            std::string puts;
            auto put = [&](int off, std::string_view v) {
                puts += std::format("  %w{0} = getelementptr i8, ptr %c, i64 {0}\n"
                                    "  store i64 {1}, ptr %w{0}, align 1\n",
                                    off, v);
            };
            std::string pre = "  %pc = ptrtoint ptr %fn to i64\n"
                              "  %top = and i64 %stack, -16\n";
            if (!m_.freestanding) {
                put(0, "%pc");
                put(8, "%stack");
            } else if (m_.arch == "aarch64") {
                put(88, "%pc");
                put(96, "%top");
                put(104, "0");
            } else if (m_.arch == "x86_64") {
                pre += "  %ret = sub i64 %top, 8\n";
                put(48, "%ret");
                put(56, "%pc");
                put(64, "514");
            } else if (m_.arch == "riscv64") {
                put(0, "%pc");
                put(8, "%top");
                put(112, "2");
            }
            os_ << "\ndefine internal [256 x i8] @__vstr_context_start(ptr %fn, i64 %stack) {\n"
                   "entry:\n"
                   "  %c = alloca [256 x i8], align 16\n"
                   "  store [256 x i8] zeroinitializer, ptr %c\n"
                << pre << puts
                << "  %v = load [256 x i8], ptr %c\n"
                   "  ret [256 x i8] %v\n}\n";
        }
    }

    void emit_machine() {
        static constexpr std::string_view names[] = {
            "__vstr_nop",      "__vstr_cfence",   "__vstr_mbar",     "__vstr_sbar",
            "__vstr_ibar",     "__vstr_wfi",      "__vstr_wfe",      "__vstr_sev",
            "__vstr_relax",    "__vstr_dc_clean", "__vstr_dc_inval", "__vstr_dc_civac",
            "__vstr_dc_zero",  "__vstr_ic_publish", "__vstr_ic_inval_all", "__vstr_tlb_all",
            "__vstr_tlb_page", "__vstr_tlb_asid"};
        std::set<std::string> want;
        for (const auto n : names) {
            if (runtime_used_.contains(std::string{n})) {
                want.insert(std::string{n});
            }
        }
        // x86_64 publishes instructions with the serializing barrier.
        if (fs("x86_64") && (want.contains("__vstr_ic_publish") || want.contains("__vstr_ic_inval_all"))) {
            want.insert("__vstr_ibar");
        }
        for (const auto& n : want) {
            os_ << "\n" << machine_body(n);
        }
        emit_sysregs();
        emit_context();
        for (std::size_t k = 0; k < machine_msgs_.size(); ++k) {
            os_ << std::format("\n@.vstr.mm.{} = private unnamed_addr constant [{} x i8] c\"{}\"\n", k,
                               machine_msgs_[k].size(), c_string(machine_msgs_[k]));
        }
    }
    bool uses_halt_ = false;
    bool declared_abort_ = false;

    // §15.5 the `@panic_handler`, with the message at `ptr`/`len`, no file
    // and line 0; it never returns, but a parked CPU follows regardless.
    void call_panic_handler(std::string_view ptr, std::string_view len) {
        const auto& h = m_.functions[*m_.panic_handler];
        os_ << std::format("  %hm.a = insertvalue {{ ptr, i64 }} poison, ptr {}, 0\n", ptr);
        os_ << std::format("  %hm = insertvalue {{ ptr, i64 }} %hm.a, i64 {}, 1\n", len);
        os_ << std::format("  call void @\"{}\"({{ ptr, i64 }} %hm, {{ ptr, i64 }} zeroinitializer, "
                           "i64 0)\n",
                           h.symbol);
    }
    bool saves_args_ = false;  // `main` takes argc / argv for args()
    std::set<std::string> runtime_used_;  // runtime helpers called
    std::vector<std::string> ctors_;       // a checked build's constructors
    bool declared_write_ = false;
    bool declared_exit_ = false;

    void emit_ctors() {
        if (ctors_.empty()) {
            return;
        }
        os_ << std::format("\n@llvm.global_ctors = appending global [{} x {{ i32, ptr, ptr }}] [",
                           ctors_.size());
        for (std::size_t i = 0; i < ctors_.size(); ++i) {
            os_ << (i > 0 ? ", " : "")
                << std::format("{{ i32, ptr, ptr }} {{ i32 65535, ptr @{}, ptr null }}", ctors_[i]);
        }
        os_ << "]\n";
    }

    // A checked build checks, before main, that every enum case's payload
    // fits its region by LLVM's own size and alignment (`gep null, 1` and
    // the offset after an i8), so the layout calculator can't silently
    // under-allocate: it exits 98 with "vestra: enum layout mismatch".
    void emit_layout_check() {
        if (!m_.checked
            || std::ranges::all_of(m_.enums, [](const auto& e) {
                   return std::ranges::all_of(e.cases, [](const auto& c) { return c.empty(); });
               })) {
            return;
        }
        ctors_.emplace_back("__vstr_layout_check");
        if (!symbols_.contains("write") && !declared_write_) {
            os_ << "\ndeclare i64 @write(i32, ptr, i64)\n";
        }
        if (!symbols_.contains("_exit") && !declared_exit_) {
            os_ << "\ndeclare void @_exit(i32) noreturn\n";
        }
        os_ << "\n@.vstr.layout = private unnamed_addr constant [29 x i8] c\"vestra: enum "
               "layout mismatch\\0A\"\n"
               "\ndefine internal void @__vstr_layout_check() {\n"
               "entry:\n";
        std::string ok = "true";
        int n = 0;
        for (std::uint32_t i = 0; i < m_.enums.size(); ++i) {
            const Layout r = region(i);
            for (std::size_t c = 0; c < m_.enums[i].cases.size(); ++c) {
                if (m_.enums[i].cases[c].empty()) {
                    continue;
                }
                const auto ty = std::format("%vstr.e{}.c{}", i, c);
                os_ << std::format("  %sp{0} = getelementptr {1}, ptr null, i64 1\n"
                                   "  %s{0} = ptrtoint ptr %sp{0} to i64\n"
                                   "  %ap{0} = getelementptr {{ i8, {1} }}, ptr null, i32 0, i32 1\n"
                                   "  %a{0} = ptrtoint ptr %ap{0} to i64\n"
                                   "  %fs{0} = icmp ule i64 %s{0}, {2}\n"
                                   "  %fa{0} = icmp ule i64 %a{0}, {3}\n"
                                   "  %f{0} = and i1 %fs{0}, %fa{0}\n"
                                   "  %ok{0} = and i1 {4}, %f{0}\n",
                                   n, ty, r.size, r.align, ok);
                ok = std::format("%ok{}", n);
                ++n;
            }
        }
        os_ << std::format("  br i1 {}, label %done, label %bad\n", ok)
            << "bad:\n"
               "  %w = call i64 @write(i32 2, ptr @.vstr.layout, i64 29)\n"
               "  call void @_exit(i32 98)\n"
               "  unreachable\n"
               "done:\n"
               "  ret void\n"
               "}\n";
    }

    // The runtime helpers used, with what they use, then the libc and LLVM
    // declarations they need, and the checked build's leak check.
    void emit_runtime() {
        std::set<std::string> need;
        std::vector<std::string> work(runtime_used_.begin(), runtime_used_.end());
        while (!work.empty()) {
            const std::string name = work.back();
            work.pop_back();
            if (!need.insert(name).second) {
                continue;
            }
            for (const auto& f : runtime_fns()) {
                if (f.name == name) {
                    for (const auto d : f.deps) {
                        work.emplace_back(d);
                    }
                }
            }
        }
        if (need.empty()) {
            return;
        }
        for (const auto& f : runtime_fns()) {
            if (!need.contains(std::string{f.name})) {
                continue;
            }
            os_ << "\n";
            std::string_view text = f.text;
            while (!text.empty()) {
                const auto nl = text.find('\n');
                auto line = text.substr(0, nl + 1);
                text.remove_prefix(nl + 1);
                if (line.starts_with("CHECK")) {
                    if (!m_.checked) {
                        continue;
                    }
                    line.remove_prefix(5);
                }
                if (m_.checked && line.starts_with("define ")) {
                    std::string l{line};
                    l.insert(l.rfind(" {"), " sanitize_address");
                    os_ << l;
                    continue;
                }
                os_ << line;
            }
        }
        if (need.contains("fmt.2")) {
            uses_int_fmt_[0] = true;
        }
        if (need.contains("fmt.3")) {
            uses_int_fmt_[1] = true;
        }
        for (const auto& name : need) {
            if (const auto d = runtime_decl(name); !d.empty() && !symbols_.contains(name)) {
                if (name == "abort" && (!m_.panic_messages.empty() || uses_panic_str_)) {
                    continue;  // declared with the panic runtime
                }
                os_ << "\n" << d << "\n";
            }
        }
        if (m_.checked) {
            // A normal exit with heap allocations still live is a leak.
            os_ << "\n@__vstr_live = internal global i64 0\n"
                   "@.vstr.leak = private unnamed_addr constant [32 x i8] c\"vestra: heap allocations "
                   "leaked\\0A\"\n"
                   // Registered with atexit from a constructor: Mach-O doesn't
                   // run a module's global_dtors.
                   "\ndefine internal void @__vstr_leak_register() {\n"
                   "entry:\n"
                   "  %r = call i32 @atexit(ptr @__vstr_leak_check)\n"
                   "  ret void\n"
                   "}\n"
                   "\ndefine internal void @__vstr_leak_check() {\n"
                   "entry:\n"
                   "  %l = load i64, ptr @__vstr_live\n"
                   "  %leak = icmp ne i64 %l, 0\n"
                   "  br i1 %leak, label %report, label %done\n"
                   "report:\n"
                   "  %w = call i64 @write(i32 2, ptr @.vstr.leak, i64 32)\n"
                   "  call void @_exit(i32 99)\n"
                   "  unreachable\n"
                   "done:\n"
                   "  ret void\n"
                   "}\n"
                   "\ndeclare void @_exit(i32) noreturn\n"
                   "\ndeclare i32 @atexit(ptr)\n";
            ctors_.emplace_back("__vstr_leak_register");
            declared_exit_ = true;
            if (m_.panic_messages.empty() && !uses_panic_str_ && !symbols_.contains("write")) {
                os_ << "\ndeclare i64 @write(i32, ptr, i64)\n";
            }
            declared_write_ = true;
        }
    }

    std::string panic_text(std::size_t i) const {
        return std::format("vestra panic: {}\n", m_.panic_messages[i]);
    }

    static std::string signature(const mir::Function& f, bool named) {
        std::string s =
            std::format("{}{} {}(",
                        ext_attr(f.result).empty() ? "" : ext_attr(f.result).substr(1) + " ",
                        ty_name(f.result),
                        global(f.symbol));
        for (std::size_t i = 0; i < f.params.size(); ++i) {
            if (i > 0) {
                s += ", ";
            }
            s += ty_name(f.params[i]) + ext_attr(f.params[i]);
            if (named) {
                s += std::format(" %p{}", i);
            }
        }
        return s + ")";
    }

    void define(const mir::Function& f) {
        const bool entry_args = saves_args_ && f.symbol == "main" && f.params.empty();
        std::string sig = signature(f, true);
        if (entry_args) {
            sig.replace(sig.size() - 2, 2, "(i32 %argc, ptr %argv)");
        }
        // §A1 a weak definition is external; hidden / protected keep it
        // within the linked image.
        const std::string linkage = f.weak ? "weak " : f.external_def ? "" : "internal ";
        const std::string vis = f.visibility == "hidden"      ? "hidden "
                                : f.visibility == "protected" ? "protected "
                                                              : "";
        const std::string attrs = f.inline_mode == "always" ? " alwaysinline"
                                  : f.inline_mode == "never" ? " noinline"
                                  : f.inline_mode == "hint"  ? " inlinehint"
                                                             : "";
        os_ << "define " << linkage << vis << sig << (m_.checked ? " sanitize_address" : "")
            << attrs << (f.section.empty() ? "" : std::format(" section \"{}\"", f.section))
            << " {\n";

        for (std::size_t b = 0; b < f.blocks.size(); ++b) {
            os_ << "bb" << b << ":\n";
            if (b == 0) {
                for (std::size_t s = 0; s < f.slots.size(); ++s) {
                    os_ << std::format("  %s{} = alloca {}\n", s, ty_name(f.slots[s]));
                }
                // An owned slot starts empty, so dropping it before it is
                // filled (a path that skipped its initializer) does nothing.
                for (std::size_t s = f.params.size(); s < f.slots.size(); ++s) {
                    if (f.slots[s].is_owned()) {
                        os_ << std::format("  store {} zeroinitializer, ptr %s{}\n",
                                           ty_name(f.slots[s]), s);
                    }
                }
                if (entry_args) {
                    os_ << "  store i32 %argc, ptr @__vstr_argc\n"
                           "  store ptr %argv, ptr @__vstr_argv\n";
                }
                for (std::size_t p = 0; p < f.params.size(); ++p) {
                    os_ << std::format("  store {} %p{}, ptr %s{}\n", ty_name(f.params[p]), p, p);
                }
            }
            const auto& block = f.blocks[b];
            for (const auto& inst : block.insts) {
                std::visit([&](const auto& i) { print(f, i); }, inst);
            }
            std::visit([&](const auto& t) { print_term(f, t); }, *block.term);
        }
        os_ << "}\n";
    }

    void print(const mir::Function& f, const mir::Load& i) {
        os_ << std::format("  %t{} = load {}, ptr %s{}\n", i.dst, ty_name(f.slots[i.slot]), i.slot);
    }
    void print(const mir::Function&, const mir::Store& i) {
        os_ << std::format("  store {}, ptr %s{}\n", typed(i.value), i.slot);
    }
    void print(const mir::Function&, const mir::Bin& i) {
        os_ << std::format("  %t{} = {} {} {}, {}\n",
                           i.dst,
                           bin_name(i.op),
                           ty_name(i.a.ty),
                           operand(i.a),
                           operand(i.b));
    }
    void print(const mir::Function&, const mir::Overflow& i) {
        const auto t = ty_name(i.a.ty);
        const auto name = overflow_intrinsic(i.op, i.a.ty);
        intrinsics_.insert(std::format("declare {{ {}, i1 }} @{}({}, {})", t, name, t, t));
        os_ << std::format("  %t{}.pair = call {{ {}, i1 }} @{}({}, {})\n",
                           i.value,
                           t,
                           name,
                           typed(i.a),
                           typed(i.b));
        os_ << std::format(
            "  %t{} = extractvalue {{ {}, i1 }} %t{}.pair, 0\n", i.value, t, i.value);
        os_ << std::format("  %t{} = extractvalue {{ {}, i1 }} %t{}.pair, 1\n", i.flag, t, i.value);
    }
    void print(const mir::Function&, const mir::Cmp& i) {
        const bool f = i.a.ty.is_float();
        os_ << std::format("  %t{} = {} {} {} {}, {}\n",
                           i.dst,
                           f ? "fcmp" : "icmp",
                           f ? fcmp_name(i.op) : cmp_name(i.op, i.a.ty.is_signed),
                           ty_name(i.a.ty),
                           operand(i.a),
                           operand(i.b));
    }
    void print(const mir::Function&, const mir::Call& i) {
        const auto& callee = m_.functions[i.callee];
        os_ << "  ";
        if (i.dst) {
            os_ << std::format("%t{} = ", *i.dst);
        }
        os_ << "call " << ty_name(callee.result) << " " << global(callee.symbol) << "(";
        for (std::size_t a = 0; a < i.args.size(); ++a) {
            if (a > 0) {
                os_ << ", ";
            }
            os_ << ty_name(i.args[a].ty) << ext_attr(i.args[a].ty) << " " << operand(i.args[a]);
        }
        os_ << ")\n";
    }

    void print(const mir::Function&, const mir::Print& i) {
        const int n = prints_++;
        const auto s = operand(i.text);
        const int fmt = i.newline ? 1 : 0;
        uses_print_[fmt] = true;
        os_ << std::format("  %pr{}.p = extractvalue {{ ptr, i64 }} {}, 0\n", n, s);
        os_ << std::format("  %pr{}.n64 = extractvalue {{ ptr, i64 }} {}, 1\n", n, s);
        os_ << std::format("  %pr{}.n = trunc i64 %pr{}.n64 to i32\n", n, n);
        if (i.to_stderr) {
            uses_dprintf_ = true;
            os_ << std::format("  %pr{}.r = call i32 (i32, ptr, ...) @dprintf(i32 2, ptr "
                               "@.vstr.fmt.{}, i32 %pr{}.n, ptr %pr{}.p)\n",
                               n, fmt, n, n);
        } else {
            uses_printf_ = true;
            os_ << std::format("  %pr{}.r = call i32 (ptr, ...) @printf(ptr @.vstr.fmt.{}, i32 "
                               "%pr{}.n, ptr %pr{}.p)\n",
                               n, fmt, n, n);
        }
    }
    void print(const mir::Function&, const mir::PrintInt& i) {
        const int n = prints_++;
        const Ty t = i.value.ty;
        const int fmt = t.is_signed ? 0 : 1;
        uses_int_fmt_[fmt] = true;
        std::string v = operand(i.value);
        if (t.bits < 64) {
            os_ << std::format("  %pr{}.w = {} {} to i64\n", n, t.is_signed ? "sext" : "zext",
                               typed(i.value));
            v = std::format("%pr{}.w", n);
        }
        if (i.to_stderr) {
            uses_dprintf_ = true;
            os_ << std::format("  %pr{}.r = call i32 (i32, ptr, ...) @dprintf(i32 2, ptr "
                               "@.vstr.fmt.{}, i64 {})\n",
                               n, fmt + 2, v);
        } else {
            uses_printf_ = true;
            os_ << std::format("  %pr{}.r = call i32 (ptr, ...) @printf(ptr @.vstr.fmt.{}, i64 {})\n",
                               n, fmt + 2, v);
        }
    }
    // Equal lengths and equal bytes. A length mismatch compares 0 bytes, so
    // memcmp never reads past the shorter view.
    void print(const mir::Function&, const mir::StrEq& i) {
        (m_.freestanding ? uses_memeq_ : uses_memcmp_) = true;
        const auto a = operand(i.a);
        const auto b = operand(i.b);
        const auto t = i.dst;
        os_ << std::format("  %t{}.ap = extractvalue {{ ptr, i64 }} {}, 0\n", t, a);
        os_ << std::format("  %t{}.an = extractvalue {{ ptr, i64 }} {}, 1\n", t, a);
        os_ << std::format("  %t{}.bp = extractvalue {{ ptr, i64 }} {}, 0\n", t, b);
        os_ << std::format("  %t{}.bn = extractvalue {{ ptr, i64 }} {}, 1\n", t, b);
        os_ << std::format("  %t{}.len = icmp eq i64 %t{}.an, %t{}.bn\n", t, t, t);
        os_ << std::format("  %t{}.n = select i1 %t{}.len, i64 %t{}.an, i64 0\n", t, t, t);
        os_ << std::format("  %t{}.c = call i32 @{}(ptr %t{}.ap, ptr %t{}.bp, i64 %t{}.n)\n", t,
                           m_.freestanding ? "__vstr_memneq" : "memcmp", t, t, t);
        os_ << std::format("  %t{}.z = icmp eq i32 %t{}.c, 0\n", t, t);
        os_ << std::format("  %t{} = and i1 %t{}.len, %t{}.z\n", t, t, t);
    }
    void print(const mir::Function&, const mir::RtCall& i) {
        runtime_used_.insert(i.fn);
        os_ << "  ";
        if (i.dst) {
            os_ << std::format("%t{} = ", *i.dst);
        }
        os_ << "call " << ty_name(i.result) << " @" << i.fn << "(";
        for (std::size_t a = 0; a < i.args.size(); ++a) {
            os_ << (a > 0 ? ", " : "") << typed(i.args[a]);
        }
        os_ << ")\n";
    }
    void print(const mir::Function&, const mir::ElemAddr& i) {
        os_ << std::format("  %t{}.d = extractvalue {}, 0\n", i.dst, typed(i.vec));
        os_ << std::format("  %t{} = getelementptr {}, ptr %t{}.d, {}\n", i.dst, ty_name(i.elem),
                           i.dst, typed(i.index));
    }
    void print(const mir::Function&, const mir::ArrayElemAddr& i) {
        os_ << std::format("  %t{} = getelementptr inbounds {}, {}, i64 0, {}\n", i.dst,
                           ty_name(i.array), typed(i.base), typed(i.index));
    }
    void print(const mir::Function&, const mir::FieldAddr& i) {
        os_ << std::format("  %t{} = getelementptr inbounds %vstr.s{}, {}, i32 0, i32 {}\n",
                           i.dst, i.structure, typed(i.base), i.field);
    }
    void print(const mir::Function&, const mir::TagAddr& i) {
        os_ << std::format("  %t{} = getelementptr inbounds %vstr.e{}, {}, i32 0, i32 0\n", i.dst,
                           i.enumeration, typed(i.base));
    }
    // The shared payload region, then the field in the case's own type.
    void print(const mir::Function&, const mir::PayloadAddr& i) {
        os_ << std::format("  %t{}.u = getelementptr inbounds %vstr.e{}, {}, i32 0, i32 1\n", i.dst,
                           i.enumeration, typed(i.base));
        os_ << std::format("  %t{} = getelementptr inbounds %vstr.e{}.c{}, ptr %t{}.u, i32 0, i32 {}\n",
                           i.dst, i.enumeration, i.which, i.dst, i.field);
    }
    void print(const mir::Function&, const mir::SizeOf& i) {
        os_ << std::format("  %t{}.p = getelementptr {}, ptr null, i64 1\n", i.dst, ty_name(i.ty));
        os_ << std::format("  %t{} = ptrtoint ptr %t{}.p to i64\n", i.dst, i.dst);
    }
    void print(const mir::Function&, const mir::LoadPtr& i) {
        os_ << std::format("  %t{} = load {}, {}\n", i.dst, ty_name(i.ty), typed(i.ptr));
    }
    void print(const mir::Function&, const mir::StorePtr& i) {
        os_ << std::format("  store {}, {}\n", typed(i.value), typed(i.ptr));
    }
    void print(const mir::Function&, const mir::FNeg& i) {
        os_ << std::format("  %t{} = fneg {}\n", i.dst, typed(i.a));
    }
    void print(const mir::Function&, const mir::AtomicLoad& i) {
        os_ << std::format("  %t{} = load atomic {}, {} {}, align {}\n", i.dst, ty_name(i.ty),
                           typed(i.ptr), i.order, layout(i.ty).size);
    }
    void print(const mir::Function&, const mir::AtomicStore& i) {
        os_ << std::format("  store atomic {}, {} {}, align {}\n", typed(i.value), typed(i.ptr),
                           i.order, layout(i.value.ty).size);
    }
    void print(const mir::Function&, const mir::AtomicRmw& i) {
        os_ << std::format("  %t{} = atomicrmw {} {}, {} {}, align {}\n", i.dst, i.op,
                           typed(i.ptr), typed(i.value), i.order, layout(i.value.ty).size);
    }
    void print(const mir::Function&, const mir::CmpXchg& i) {
        const auto t = ty_name(i.expected.ty);
        os_ << std::format("  %t{}.r = cmpxchg {}{}, {}, {} {} {}, align {}\n", i.found,
                           i.weak ? "weak " : "", typed(i.ptr), typed(i.expected),
                           typed(i.desired), i.success, i.failure, layout(i.expected.ty).size);
        os_ << std::format("  %t{} = extractvalue {{ {}, i1 }} %t{}.r, 0\n", i.found, t, i.found);
        os_ << std::format("  %t{} = extractvalue {{ {}, i1 }} %t{}.r, 1\n", i.ok, t, i.found);
    }
    void print(const mir::Function&, const mir::Fence& i) {
        os_ << std::format("  fence {}{}\n", i.single_thread ? "syncscope(\"singlethread\") " : "",
                           i.order);
    }
    void print(const mir::Function&, const mir::Cast& i) {
        // §A3 a pointer's address as an integer.
        if (i.a.ty.kind == Ty::Kind::Ptr && i.to.kind == Ty::Kind::Int) {
            os_ << std::format("  %t{} = ptrtoint {} to {}\n", i.dst, typed(i.a), ty_name(i.to));
            return;
        }
        // §A3 an integer address minted as a pointer.
        if (i.to.kind == Ty::Kind::Ptr) {
            os_ << std::format("  %t{} = inttoptr {} to ptr\n", i.dst, typed(i.a));
            return;
        }
        const auto from = i.a.ty.kind == Ty::Kind::Bool ? 1U : unsigned{i.a.ty.bits};
        const auto to = unsigned{i.to.bits};
        if (i.a.ty.is_float() || i.to.is_float()) {
            const char* op = nullptr;
            if (i.a.ty.is_float() && i.to.is_float()) {
                op = from < to ? "fpext" : from > to ? "fptrunc" : nullptr;
            } else if (i.to.is_float()) {
                op = i.a.ty.is_signed ? "sitofp" : "uitofp";
            } else {
                op = i.to.is_signed ? "fptosi" : "fptoui";
            }
            if (op == nullptr) {
                os_ << std::format("  %t{} = fadd {} {}, 0x8000000000000000\n",
                                   i.dst,
                                   ty_name(i.to),
                                   operand(i.a));
                return;
            }
            os_ << std::format("  %t{} = {} {} to {}\n", i.dst, op, typed(i.a), ty_name(i.to));
            return;
        }
        if (from == to) {
            // Same width: the value is unchanged, only its sign reading.
            os_ << std::format("  %t{} = add {} {}, 0\n", i.dst, ty_name(i.to), operand(i.a));
            return;
        }
        const char* op = from > to ? "trunc" : i.a.ty.is_signed ? "sext" : "zext";
        os_ << std::format("  %t{} = {} {} to {}\n", i.dst, op, typed(i.a), ty_name(i.to));
    }

    void print_term(const mir::Function&, const mir::Br& t) {
        os_ << std::format("  br label %bb{}\n", t.target);
    }
    void print_term(const mir::Function&, const mir::CondBr& t) {
        os_ << std::format(
            "  br i1 {}, label %bb{}, label %bb{}\n", operand(t.cond), t.if_true, t.if_false);
    }
    void print_term(const mir::Function& f, const mir::Ret& t) {
        if (t.value && !t.value->ty.is_void()) {
            os_ << std::format("  ret {} {}\n", ty_name(f.result), operand(*t.value));
        } else {
            os_ << "  ret void\n";
        }
    }
    void print_term(const mir::Function&, const mir::Panic& t) {
        os_ << std::format("  call void @__vstr_panic(ptr @.vstr.panic.{}, i64 {})\n",
                           t.message,
                           panic_text(t.message).size());
        os_ << "  unreachable\n";
    }
    void print_term(const mir::Function&, const mir::PanicStr& t) {
        uses_panic_str_ = true;
        const int n = prints_++;
        const auto s = operand(t.text);
        os_ << std::format("  %pr{}.p = extractvalue {{ ptr, i64 }} {}, 0\n", n, s);
        os_ << std::format("  %pr{}.n = extractvalue {{ ptr, i64 }} {}, 1\n", n, s);
        os_ << std::format("  call void @__vstr_panic_str(ptr %pr{}.p, i64 %pr{}.n)\n", n, n);
        os_ << "  unreachable\n";
    }
    void print_term(const mir::Function&, const mir::Unreachable&) { os_ << "  unreachable\n"; }
};

}  // namespace

std::string print_llvm(const mir::Module& module) {
    g_module = &module;
    auto out = Printer(module).run();
    g_module = nullptr;
    return out;
}

}  // namespace vestra::codegen
