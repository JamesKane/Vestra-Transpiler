#!/bin/sh
# The LLVM backend's acceptance sweep: every .vst under examples/ and tests/
# that `vestra build --backend=llvm` accepts must compile as IR, and every
# one with a `main` must pass tests/e2e/llvm/run_diff.sh (same output and
# exit status as the C++ backend, the checked build included) in both
# profiles. A file the backend reports as not lowered is skipped.
#
# usage: scripts/llvm_accept.sh [WORKDIR]   (default build/llvm_accept)
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
vestra=$root/build/debug/vestra
cxx=${CXX:-/usr/bin/c++}
work=${1:-$root/build/llvm_accept}
rm -rf "$work" && mkdir -p "$work" || exit 1
# Not comparable to the C++ backend: its `func main() -> Unit` is `void
# main`, its inclusive range to a type's maximum never ends, and it
# evaluates a struct's constructor arguments in field order, and its
# statement-form match skips an enum pattern's sub-patterns, and it doesn't declare
# an or-pattern's names in a leaving match or nested in a payload; a match
# no arm takes is undefined there; and a string literal as a String? doesn't
# compile there, nor a throwing method; a handler's `throw` is undefined there;
# an extern returning `Ptr[T]?` there returns a std::optional, and one
# declaring malloc with its own type clashes with its header's; a branch that
# panics beside one that returns Unit doesn't compile there (panicpath_ok). args_demo prints
# argv[0], the binary's own path, which differs between the builds.
skip="tests/e2e/llvm/snap_unit_main.vst tests/e2e/llvm/ll_for_max.vst tests/e2e/llvm/ll_struct_order.vst tests/e2e/llvm/ll_enum_nested.vst tests/e2e/llvm/ll_enum_or_only.vst tests/e2e/llvm/ll_match_nomatch.vst tests/e2e/llvm/ll_opt_only.vst tests/e2e/llvm/ll_throws_only.vst tests/e2e/llvm/ll_ptr_only.vst tests/e2e/llvm/ll_span_only.vst tests/e2e/sema/panicpath_ok.vst examples/args_demo.vst"
accepted=0
bad=0
cd "$root" || exit 1
for f in $(find examples tests -name '*.vst' | sort); do
    n=$(echo "$f" | tr '/' '_')
    "$vestra" build --backend=llvm "$f" -o "$work/$n" >/dev/null 2>&1 || continue
    accepted=$((accepted + 1))
    ll=$(ls "$work/$n"/*.ll | head -1)
    if ! "$cxx" -Wno-override-module -c -x ir "$ll" -o "$work/$n/o.o" 2>"$work/$n/cc.err"; then
        echo "IR-FAIL $f"
        bad=$((bad + 1))
        continue
    fi
    case " $skip " in *" $f "*) continue ;; esac
    grep -q '^define i32 @main' "$ll" || continue
    for p in debug release; do
        if ! sh tests/e2e/llvm/run_diff.sh "$vestra" "$cxx" "$f" "$work/$n/rd_$p" "$p" >"$work/$n/rd_$p.log" 2>&1; then
            echo "DIFF-FAIL $f $p (see $work/$n/rd_$p.log)"
            bad=$((bad + 1))
        fi
    done
done
echo "accepted=$accepted failed=$bad"
test "$bad" -eq 0
