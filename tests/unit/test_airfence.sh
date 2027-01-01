#!/bin/bash
# test_airfence.sh: airfence.h swaps exactly the pairs of airfence.metal it should; then each planted fault must be noticed.
D=$(mktemp -d tests/airfence.XXXXXX) || exit 1; trap '/bin/rm -rf "$D"' EXIT; C=src/gpuc/compile; bad=0; faults=0
xcrun metal -std=metal4.0 -S -emit-llvm tests/unit/airfence.metal -o "$D/a.ll" && sed "s/@xn_fence/@air.atomic.fence/g; s/@xn_bar/@air.wg.barrier/g" "$D/a.ll" > "$D/b.ll" && xcrun metal-as "$D/b.ll" -o "$D/b.air" && xcrun metallib "$D/b.air" -o "$D/in.metallib" || exit 1
calls() { xcrun metal-objdump --disassemble "$1" </dev/null | sed -nE 's/.*call void @air\.(atomic\.fence|wg\.barrier)\((.*)\).*/\1 \2/p' | sed -E 's/i32 //g; s/noundef //g; s/, /,/g; s/atomic.fence/F/; s/wg.barrier/B/' | tr '\n' ' '; }
rest() { xcrun metal-objdump --disassemble "$1" </dev/null | grep -v 'air.atomic.fence(\|air.wg.barrier(\|file format\|-- main\|^!\|ModuleID\|source_filename' ; }
run() { clang -std=c2x -O1 -g -Wall -Wextra -Werror -Wno-unused-function -fsanitize=address,undefined -fno-sanitize-recover=undefined -I"$1" -I$C tests/unit/test_airfence.c -o "$D/t" 2>"$D/err" || { cat "$D/err"; return 1; }; "$D/t" "$D/in.metallib" "$D/out.metallib" 2>"$D/err"; }
IN="F 7,4,3 B 0,1 F 7,4,3 B 0,1 F 7,4,3 B 0,1 B 0,1 F 7,4,3 B 2,1 F 5,4,3 B 0,1 F 7,4,1 B 0,1 F 7,5,3 B 0,1 F 7,4,3 B 0,2 F 7,4,3 B 0,1 "
OUT="F 0,4,3 B 7,1 F 7,4,3 B 0,1 F 0,4,3 B 7,1 B 0,1 F 7,4,3 B 2,1 F 5,4,3 B 0,1 F 7,4,1 B 0,1 F 7,5,3 B 0,1 F 7,4,3 B 0,2 F 0,4,3 B 7,1 "
good() { [ "$1" = "3 pairs, 0 the second time" ] && [ "$(calls "$D/out.metallib")" = "$OUT" ] && [ "$(rest "$D/in.metallib")" = "$(rest "$D/out.metallib")" ]; }
[ "$(calls "$D/in.metallib")" = "$IN" ] || { echo "FAIL the test's own library isn't what it should be: $(calls "$D/in.metallib")"; exit 1; }
r=$(run $C); good "$r" || { echo "FAIL $r: $(calls "$D/out.metallib")"; cat "$D/err" | head -5; bad=1; }
plant() { mkdir -p "$D/p"; sed "$1" $C/airfence.h > "$D/p/airfence.h"; cp $C/airmesh.h $C/airlib.h "$D/p/"; cmp -s "$D/p/airfence.h" $C/airfence.h && { echo "FAIL fault not planted: $1"; bad=1; return; }; faults=$((faults + 1)); r=$(run "$D/p"); good "$r" && { echo "FAIL not noticed: $1"; bad=1; }; }
plant 's/was = fence; wasAt = at;/if (fence) { was = fence; wasAt = at; }/'
plant 's/IS(ARG(r, at, 0), 7u) \&\& //'
plant 's/ \&\& IS(ARG(r, at, 1), 4u)//'
plant 's/ \&\& IS(ARG(r, at, 2), 3u)//'
plant 's/ \&\& IS(ARG(r, at, 0), 0u)//'
plant 's/ \&\& IS(ARG(r, at, 1), 1u)//'
plant 's/r->op\[at + 1u\] = x;/r->op[at + 2u] = x;/'
plant 's/was->op\[wasAt + 1u\] = r->op\[at + 1u\];//'
plant 's/v, room)) return airNo(m, "values") - 1; continue; }/v, room)) return airNo(m, "values") - 1; nv++; continue; }/'
plant 's/return airNo(m, "values") - 1; nv++; }/return airNo(m, "values") - 1; }/'
echo "test_airfence: $faults planted faults, $([ $bad = 0 ] && echo "all noticed: PASS" || echo FAIL)"; exit $bad
