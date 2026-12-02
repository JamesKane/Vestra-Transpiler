#!/bin/sh
# The LLVM backend's freestanding check (§15.5): build SRC with
# `--backend=llvm --no-libc` and compile the .ll to an object for TRIPLE, so
# the IR (its inline asm included) is valid there; then build the same SRC
# with the C++ backend's freestanding profile and require that the LLVM
# object leaves no symbol undefined that the C++ one doesn't (a stray
# malloc, printf, memcpy or __atomic_* call would).
#
# MODE is -c (assemble) or -fsyntax-only, for a triple this compiler has no
# backend for (Apple clang and RISC-V); EXTRA is passed to both compiles.
#
# usage: fs_build.sh VESTRA CXX SRC WORKDIR TRIPLE MODE [EXTRA] [VESTRA_FLAGS]
set -u
vestra=$1 cxx=$2 src=$3 dir=$4 triple=$5 mode=$6 extra=${7:-} vflags=${8:-}
stem=$(basename "$src" .vst)
rm -rf "$dir" && mkdir -p "$dir/ll" "$dir/cpp" || exit 1
"$vestra" build --backend=llvm --no-libc $vflags "$src" -o "$dir/ll" >/dev/null || exit 1
if [ "$mode" != "-c" ]; then
    # No backend to assemble with: check the IR parses and verifies.
    "$cxx" --target="$triple" $extra -Wno-override-module -O2 -S -emit-llvm -x ir \
        "$dir/ll/$stem.ll" -o /dev/null 2>"$dir/ll.err"
    rc=$?
    if [ $rc -ne 0 ] && ! grep -q "No available targets\|unable to create target" "$dir/ll.err"; then
        cat "$dir/ll.err"
        exit 1
    fi
    exit 0
fi
# -O0 keeps every function, unused internal ones too, so all of their inline
# asm is assembled; -O2 is the object compared with the C++ one.
"$cxx" --target="$triple" $extra -Wno-override-module -O0 -c -x ir "$dir/ll/$stem.ll" \
    -o "$dir/ll/$stem.O0.o" || exit 1
# The C++ backend gives a plain function external linkage, so its object
# keeps every one; for a like-for-like comparison the program's own
# functions (not the runtime's) are made external here too.
sed -E 's/^define internal (.*@"?vestra\.)/define \1/' "$dir/ll/$stem.ll" >"$dir/ll/$stem.ext.ll"
"$cxx" --target="$triple" $extra -Wno-override-module -O2 -c -x ir "$dir/ll/$stem.ext.ll" \
    -o "$dir/ll/$stem.o" || exit 1
"$vestra" build --no-libc $vflags "$src" -o "$dir/cpp" >/dev/null || exit 1
"$cxx" --target="$triple" $extra -ffreestanding -nostdlibinc -fno-exceptions -fno-rtti \
    -std=c++26 -O2 -c -I"$dir/cpp" "$dir/cpp/$stem.cpp" -o "$dir/cpp/$stem.o" || exit 1
nm -u "$dir/ll/$stem.o" | awk '{print $NF}' | sort -u >"$dir/ll.undef"
nm -u "$dir/cpp/$stem.o" | awk '{print $NF}' | sort -u >"$dir/cpp.undef"
extra_syms=$(comm -23 "$dir/ll.undef" "$dir/cpp.undef")
if [ -n "$extra_syms" ]; then
    echo "fs_build: the LLVM object needs symbols the C++ freestanding object doesn't:"
    echo "$extra_syms"
    exit 1
fi
# The machine instructions (barriers, cache and TLB maintenance, hints,
# system registers) the two objects contain must be the same set, so the
# backends' lowerings of the Annex A intrinsics can't drift apart.
case "$triple" in
    aarch64*) insns='^(dmb|dsb|isb|dc|ic|tlbi|wfi|wfe|sev|yield|mrs|msr|hvc|svc|smc|eret|brk)([[:space:]]|$)' ;;
    x86_64*) insns='^(lfence|sfence|mfence|cpuid|hlt|pause|clflush|invlpg|invpcid|wbinvd|rdmsr|wrmsr|cli|sti|iretq|mov[a-z]* %cr)' ;;
    *) insns='' ;;
esac
if [ -n "$insns" ]; then
    for side in ll cpp; do
        objdump -d --no-show-raw-insn "$dir/$side/$stem.o" \
            | sed -E 's/^[[:space:]]*[0-9a-f]+:[[:space:]]*//' \
            | grep -E "$insns" \
            | sed -E 's/[[:space:]]+/ /g; s/([ ,[])[xw][0-9]+/\1R/g; s/%[a-z0-9]+/%R/g; s/-?0x[0-9a-f]+\(/(/g; s/ +$//' \
            | sort -u >"$dir/$side.insns"
    done
    # The LLVM object may have one more: the instruction a panic parks the
    # CPU on, where it panics and the C++ backend's behaviour is undefined
    # (a match no arm takes).
    case "$triple" in aarch64*) park='wfe' ;; x86_64*) park='hlt' ;; *) park='' ;; esac
    missing=$(comm -23 "$dir/cpp.insns" "$dir/ll.insns")
    added=$(comm -13 "$dir/cpp.insns" "$dir/ll.insns" | grep -vx "$park")
    if [ -n "$missing$added" ]; then
        echo "fs_build: the machine instructions differ from the C++ freestanding object's:"
        [ -n "$missing" ] && echo "only in C++: $missing"
        [ -n "$added" ] && echo "only in LLVM: $added"
        exit 1
    fi
fi
# §14.14 the context switch, instruction for instruction, where both have one.
csym=$(nm "$dir/cpp/$stem.o" | awk '/scheduler_swap_context/ {print $NF; exit}')
if [ -n "$csym" ] && nm "$dir/ll/$stem.O0.o" | grep -q __vstr_swap_context; then
    swap_text() {
        objdump -d --no-show-raw-insn --disassemble-symbols="$2" "$1" \
            | grep -E '^[[:space:]]+[0-9a-f]+:' \
            | sed -E 's/^[[:space:]]*[0-9a-f]+:[[:space:]]*//; s/[[:space:]]+/ /g' \
            | grep -vE '^nop'  # alignment padding after the function
    }
    swap_text "$dir/cpp/$stem.o" "$csym" >"$dir/swap.cpp"
    swap_text "$dir/ll/$stem.O0.o" __vstr_swap_context >"$dir/swap.ll"
    if [ ! -s "$dir/swap.cpp" ] || ! diff "$dir/swap.cpp" "$dir/swap.ll"; then
        echo "fs_build: swapContext differs from the C++ freestanding object's"
        exit 1
    fi
fi
exit 0
