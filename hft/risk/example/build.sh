#!/usr/bin/env bash
set -euo pipefail
root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
mode="${1:-release}"
compiler="${CXX:-g++}"
out="$root/build-$mode"
mkdir -p "$out"
flags=(-std=c++20 -pthread -Wall -Wextra -Werror -I"$root/include")
case "$mode" in
  release) flags+=(-O2 -g) ;;
  asan) flags+=(-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer) ;;
  tsan) flags+=(-O1 -g -fsanitize=thread -fno-omit-frame-pointer) ;;
  *) echo "usage: $0 [release|asan|tsan]" >&2; exit 2 ;;
esac
objects=()
for unit in types journal runtime engine; do
  "$compiler" "${flags[@]}" -c "$root/src/$unit.cpp" -o "$out/$unit.o"
  objects+=("$out/$unit.o")
done
"$compiler" "${flags[@]}" "$root/src/main.cpp" "${objects[@]}" -o "$out/risk_demo"
"$compiler" "${flags[@]}" "$root/tests/risk_tests.cpp" "${objects[@]}" -o "$out/risk_tests"
echo "Built $out/risk_demo and $out/risk_tests"
