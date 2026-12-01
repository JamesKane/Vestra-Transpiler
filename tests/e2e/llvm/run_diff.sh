#!/bin/sh
# The LLVM backend's behavioural differential (ROADMAP, "Testing once
# byte-identity no longer applies"): build SRC with both backends, run both,
# and require the same stdout, stderr and exit status. The C++ backend is the
# reference. The .ll is compiled at -O0 and -O2, so IR that leans on
# undefined behaviour shows up as a difference.
#
# EXPECT, when given, is a line the run must print (to stdout or stderr), so
# a program that is meant to panic can't pass by exiting cleanly in both.
#
# RUN_ARGS, when set in the environment, is passed to every run (argv[0]
# differs between the builds, so a test shouldn't print it).
#
# usage: run_diff.sh VESTRA CXX SRC WORKDIR PROFILE [EXPECT]
set -u
vestra=$1 cxx=$2 src=$3 dir=$4 profile=$5 expect=${6:-}
stem=$(basename "$src" .vst)
rm -rf "$dir" && mkdir -p "$dir/cpp" "$dir/ll" "$dir/llc" || exit 1
"$vestra" build --profile="$profile" "$src" -o "$dir/cpp" >/dev/null || exit 1
"$cxx" -std=c++26 -O0 -w -I"$dir/cpp" "$dir/cpp/$stem.cpp" -o "$dir/cpp/app" || exit 1
"$vestra" build --backend=llvm --profile="$profile" "$src" -o "$dir/ll" >/dev/null || exit 1
# A subshell, so the shell's own "Abort trap" notice stays out of the log.
( "$dir/cpp/app" ${RUN_ARGS:-} >"$dir/cpp.out" 2>"$dir/cpp.err" ) 2>/dev/null
echo "exit $?" >>"$dir/cpp.out"
# A third build is checked: ASan on every function (a double free or a
# use after free aborts with a report) and the runtime's leak count (a
# leak exits 99 with a message), so memory errors show up as a difference
# too, not only wrong output.
"$vestra" build --backend=llvm --llvm-checks --profile="$profile" "$src" -o "$dir/llc" >/dev/null || exit 1
for opt in O0 O2 asan; do
    if [ "$opt" = asan ]; then
        "$cxx" -Wno-override-module -O0 -fsanitize=address -x ir "$dir/llc/$stem.ll" -o "$dir/ll/app_$opt" || exit 1
    else
        "$cxx" -Wno-override-module -$opt -x ir "$dir/ll/$stem.ll" -o "$dir/ll/app_$opt" || exit 1
    fi
    ( ASAN_OPTIONS=detect_leaks=0 "$dir/ll/app_$opt" ${RUN_ARGS:-} >"$dir/ll_$opt.out" 2>"$dir/ll_$opt.err" ) 2>/dev/null
    echo "exit $?" >>"$dir/ll_$opt.out"
    for k in out err; do
        if ! diff "$dir/cpp.$k" "$dir/ll_$opt.$k"; then
            echo "run_diff: the -$opt LLVM build's $k differs from the C++ build's"
            exit 1
        fi
    done
done
cat "$dir/cpp.out" "$dir/cpp.err"
if [ -n "$expect" ] && ! cat "$dir/cpp.out" "$dir/cpp.err" | grep -qxF -- "$expect"; then
    echo "run_diff: expected the line '$expect'"
    exit 1
fi
