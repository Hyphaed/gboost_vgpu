#!/bin/sh
# Unnormalized-sampler rewrite: Bias/ConstOffset folded, result must validate. Self-skips without spirv-as/val.
command -v spirv-as >/dev/null && command -v spirv-val >/dev/null || { echo "spv_fold_test: skipped (no spirv tools)"; exit 0; }
d=$(mktemp -d); trap 'rm -rf "$d"' EXIT
cc -O1 -g -std=gnu11 -Wall -o "$d/fix" tools/gbpvg-spvfix.c || exit 1
spirv-as --target-env vulkan1.1 tests/data/spv/offset_fold.spvasm -o "$d/in.spv" || exit 1
"$d/fix" lod "$d/in.spv" "$d/out.spv" 5 || exit 1
spirv-val --target-env vulkan1.1 "$d/out.spv" || exit 1
spirv-dis "$d/out.spv" | grep -q "OpImageSampleExplicitLod" || exit 1
! spirv-dis "$d/out.spv" | grep -q "ConstOffset\|Bias" || exit 1
# BGRA8 storage image: read result and written texel are shuffled (r,g,b,a) <-> (b,g,r,a)
spirv-as --target-env vulkan1.1 tests/data/spv/bgra_storage.spvasm -o "$d/bgra_in.spv" || exit 1
"$d/fix" bgra "$d/bgra_in.spv" "$d/bgra_out.spv" 3 || exit 1
spirv-val --target-env vulkan1.1 "$d/bgra_out.spv" || exit 1
test "$(spirv-dis "$d/bgra_out.spv" | grep -c 'OpVectorShuffle .* 2 1 0 3')" = 2 || exit 1
"$d/fix" bgra "$d/bgra_in.spv" "$d/bgra_none.spv" 9 | grep -q . ; test ! -s "$d/bgra_none.spv" || exit 1
echo "spv_fold_test: OK"
