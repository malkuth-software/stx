#!/bin/bash
set -eu
cd "$(dirname "$0")/.."
out=build/tune
mkdir -p "$out"
cxx=${CXX:-clang++}
flags=(-std=c++20 -fno-rtti -fno-exceptions -ffp-contract=off -Iinclude)
if [ "$(uname)" = Darwin ]; then
    flags+=(-isysroot "$(xcrun --show-sdk-path)")
fi
"$cxx" --version | head -1
if [ "${1:-}" = check ]; then
    for mode in release sanitize; do
        opts=(-O3 -DNDEBUG)
        if [ "$mode" = sanitize ]; then opts=(-O2 -g -fsanitize=address,undefined -fno-sanitize-recover=all); fi
        for kind in blit gradient glyph; do
            "$cxx" "${flags[@]}" "${opts[@]}" -c "src/${kind}_kernels.cpp" -o "$out/$mode-$kind.o"
            objects=("$out/$mode-blit.o")
            if [ "$kind" != blit ]; then objects+=("$out/$mode-$kind.o"); fi
            "$cxx" "${flags[@]}" "${opts[@]}" "tests/${kind}_kernels.cpp" "${objects[@]}" -o "$out/$mode-$kind"
            "$out/$mode-$kind"
        done
    done
    exit
fi
# A mirrored checkout has no usable Git metadata. The reference
# directory, when supplied, is relative to the stx root.
if [ -n "${2:-}" ]; then
    for kind in gradient glyph; do
        cp "../$2/base-$kind.cpp" "$out/base-$kind.cpp"
    done
fi
(cd "$out" && shasum -a 256 -c - <<'HASHES'
fa7cd6e4278ae7251366fa8d0d5570f9de17f2306481d85b2bad04aae8e74499  base-gradient.cpp
37c24e5806a90a4ff6001bb125fc6bc10de9c1ca7fcede74436afdd0c2dc1647  base-glyph.cpp
HASHES
)
flags+=(-O3 -DNDEBUG)
for kind in gradient glyph; do
    "$cxx" "${flags[@]}" -Dfill_gradient=original_fill -Dfield_position=original_position -Dblend_run=original_run \
        -c "$out/base-$kind.cpp" -o "$out/original-$kind.o"
    "$cxx" "${flags[@]}" -Rpass=loop-vectorize -Rpass-missed=loop-vectorize \
        -c "src/${kind}_kernels.cpp" -o "$out/current-$kind.o" 2>"$out/current-$kind.txt" || { cat "$out/current-$kind.txt"; exit 1; }
done
"$cxx" "${flags[@]}" tools/compare_rows.cpp src/blit_kernels.cpp "$out"/{original,current}-{gradient,glyph}.o -o "$out/rows"
"$out/rows" > "$out/${1:-rows}.csv"
echo "Measurements saved in $out/${1:-rows}.csv"
