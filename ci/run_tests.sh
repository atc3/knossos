#!/bin/bash
# Compile and run every tests/*_test.cpp the way tests/README.md describes it, and fail if any
# test fails to build or run. CI runs this; it also works locally from any directory.
#
#   ci/run_tests.sh [--toml11 <toml11's single_include dir>] [--fixtures <skeleton watershed fixture dir>]
#
# A test is picked up by its file name, so a new *_test.cpp runs without touching this script
# unless it needs a library: add those to the case statement below.
#   --toml11    datasetmaxid_test needs it. A configured build has it at
#               <build>/_deps/toml11-src/single_include. Without it that test is skipped.
#   --fixtures  skeletonwatershed_test's generated fixtures (see tests/README.md). Without
#               them it runs only the checks that need none.
# snappy (segcode_test) comes from Homebrew on macOS and from the system elsewhere.
toml11=""
fixtures=""
# Relative paths are the caller's: made absolute here, before the cd below. CI's macOS job passes
# build/_deps/..., which read from tests/ pointed nowhere and failed datasetmaxid_test there.
absolute() { case $1 in /*) echo "$1";; *) echo "$PWD/$1";; esac; }
while [ $# -gt 0 ]; do
    case $1 in
        --toml11) toml11=$(absolute "$2"); shift 2;;
        --fixtures) fixtures=$(absolute "$2"); shift 2;;
        *) echo "unknown argument: $1" >&2; exit 2;;
    esac
done
cd "$(dirname "$0")/../tests" || exit 2
brew=$(brew --prefix 2>/dev/null)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
group() { [ -n "${GITHUB_ACTIONS:-}" ] && echo "::group::$1" || echo "== $1"; }
endgroup() { [ -n "${GITHUB_ACTIONS:-}" ] && echo "::endgroup::"; }

passed=()
failed=()
skipped=()
for src in *_test.cpp; do
    name=${src%.cpp}
    flags=(-std=c++17 -O2 -I ..)
    libs=()
    args=()
    case $name in
        segcode_test)
            if [ -n "$brew" ]; then
                flags+=(-I "$brew/include")
                libs+=(-L "$brew/lib")
            fi
            libs+=(-lsnappy);;
        datasetmaxid_test)
            if [ -z "$toml11" ]; then
                skipped+=("$name (needs --toml11)")
                continue
            fi
            flags+=(-I "$toml11");;
        skeletonwatershed_test)
            if [ -n "$fixtures" ]; then
                args+=("$fixtures")
            fi;;
    esac
    group "$name"
    # ${a[@]+"${a[@]}"}: macOS's bash 3.2 calls an empty array unbound
    if c++ "${flags[@]}" -o "$out/$name" "$src" ${libs[@]+"${libs[@]}"} && "$out/$name" ${args[@]+"${args[@]}"}; then
        passed+=("$name")
    else
        failed+=("$name")
        echo "FAILED: $name"
    fi
    endgroup
done

echo
echo "${#passed[@]} passed, ${#failed[@]} failed, ${#skipped[@]} skipped"
for s in ${skipped[@]+"${skipped[@]}"}; do echo "  skipped: $s"; done
for f in ${failed[@]+"${failed[@]}"}; do echo "  FAILED: $f"; done
[ ${#failed[@]} -eq 0 ]
