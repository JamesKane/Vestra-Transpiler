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

std::string ty_name(Ty t) {
    switch (t.kind) {
    case Ty::Kind::Void:
        return "void";
    case Ty::Kind::Bool:
        return "i1";
    case Ty::Kind::Int:
        return std::format("i{}", t.bits);
    case Ty::Kind::Float:
        return t.bits == 32 ? "float" : "double";
    case Ty::Kind::Str:
        return "{ ptr, i64 }";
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
    if (o.kind == Operand::Kind::Temp) {
        return std::format("%t{}", o.temp);
    }
    if (o.ty.kind == Ty::Kind::Bool) {
        return o.imm != 0 ? "true" : "false";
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

class Printer {
public:
    explicit Printer(const mir::Module& m) : m_(m) {}

    std::string run() {
        os_ << "; Generated by vestra-transpiler. Do not edit.\n";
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
        }
        for (const auto& f : m_.functions) {
            os_ << "\n";
            if (f.is_decl) {
                os_ << "declare " << signature(f, false) << "\n";
            } else {
                define(f);
            }
        }
        if (!m_.panic_messages.empty()) {
            os_ << "\ndefine internal void @__vstr_panic(ptr %msg, i64 %len) noreturn cold "
                   "noinline {\n"
                   "entry:\n"
                   "  %w = call i64 @write(i32 2, ptr %msg, i64 %len)\n"
                   "  call void @abort()\n"
                   "  unreachable\n"
                   "}\n";
        }
        if (uses_panic_str_) {
            os_ << "\n@.vstr.panic.prefix = private unnamed_addr constant [14 x i8] c\"vestra "
                   "panic: \"\n"
                   "@.vstr.nl = private unnamed_addr constant [1 x i8] c\"\\0A\"\n"
                   "\ndefine internal void @__vstr_panic_str(ptr %msg, i64 %len) noreturn cold "
                   "noinline {\n"
                   "entry:\n"
                   "  %a = call i64 @write(i32 2, ptr @.vstr.panic.prefix, i64 14)\n"
                   "  %b = call i64 @write(i32 2, ptr %msg, i64 %len)\n"
                   "  %c = call i64 @write(i32 2, ptr @.vstr.nl, i64 1)\n"
                   "  call void @abort()\n"
                   "  unreachable\n"
                   "}\n";
        }
        if (!m_.panic_messages.empty() || uses_panic_str_) {
            if (!symbols_.contains("write")) {
                os_ << "\ndeclare i64 @write(i32, ptr, i64)\n";
            }
            if (!symbols_.contains("abort")) {
                os_ << "\ndeclare void @abort() noreturn\n";
            }
        }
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
    std::set<std::string> symbols_;
    std::set<std::string> intrinsics_;  // declarations, printed sorted
    bool uses_print_[2] = {false, false};  // the `%.*s` and `%.*s\n` formats
    bool uses_printf_ = false;
    bool uses_dprintf_ = false;
    int prints_ = 0;  // names each print's locals
    bool uses_panic_str_ = false;
    bool uses_int_fmt_[2] = {false, false};  // `%lld`, `%llu`
    bool uses_memcmp_ = false;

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
        os_ << "define " << (f.external_def ? "" : "internal ") << signature(f, true) << " {\n";
        for (std::size_t b = 0; b < f.blocks.size(); ++b) {
            os_ << "bb" << b << ":\n";
            if (b == 0) {
                for (std::size_t s = 0; s < f.slots.size(); ++s) {
                    os_ << std::format("  %s{} = alloca {}\n", s, ty_name(f.slots[s]));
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
        uses_memcmp_ = true;
        const auto a = operand(i.a);
        const auto b = operand(i.b);
        const auto t = i.dst;
        os_ << std::format("  %t{}.ap = extractvalue {{ ptr, i64 }} {}, 0\n", t, a);
        os_ << std::format("  %t{}.an = extractvalue {{ ptr, i64 }} {}, 1\n", t, a);
        os_ << std::format("  %t{}.bp = extractvalue {{ ptr, i64 }} {}, 0\n", t, b);
        os_ << std::format("  %t{}.bn = extractvalue {{ ptr, i64 }} {}, 1\n", t, b);
        os_ << std::format("  %t{}.len = icmp eq i64 %t{}.an, %t{}.bn\n", t, t, t);
        os_ << std::format("  %t{}.n = select i1 %t{}.len, i64 %t{}.an, i64 0\n", t, t, t);
        os_ << std::format("  %t{}.c = call i32 @memcmp(ptr %t{}.ap, ptr %t{}.bp, i64 %t{}.n)\n", t, t,
                           t, t);
        os_ << std::format("  %t{}.z = icmp eq i32 %t{}.c, 0\n", t, t);
        os_ << std::format("  %t{} = and i1 %t{}.len, %t{}.z\n", t, t, t);
    }
    void print(const mir::Function&, const mir::FNeg& i) {
        os_ << std::format("  %t{} = fneg {}\n", i.dst, typed(i.a));
    }
    void print(const mir::Function&, const mir::Cast& i) {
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
    return Printer(module).run();
}

}  // namespace vestra::codegen
