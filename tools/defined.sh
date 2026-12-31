#!/bin/bash
# defined.sh HEADER OBJECT...: every function the header declares is defined in the objects. `--self` shows that it can fail.
set -u
names() { clang -fsyntax-only -x c -Xclang -ast-dump=json "$1" 2>/dev/null | python3 -I -c '
import json,sys,os
h=os.path.realpath(sys.argv[1]); cur=""
for n in json.load(sys.stdin)["inner"]:
    l=n.get("loc",{}); l=l.get("expansionLoc",l); cur=l.get("file",cur)
    if n.get("kind")=="FunctionDecl" and os.path.realpath(cur)==h and n.get("storageClass")!="static" and not n.get("inline"): print("_"+n["name"])' "$1" | sort -u; }
run() { h=$1; shift; miss=$(comm -23 <(names "$h") <(nm -gU "$@" 2>/dev/null | awk 'NF==3{print $3}' | sort -u)); [ -n "$(names "$h")" ] || { echo "defined: $h declares nothing"; return 1; }
  [ -z "$miss" ] && { echo "defined: $h: all $(names "$h" | wc -l | tr -d ' ')"; return 0; }; echo "defined: $h: NOT defined:" $miss; return 1; }
if [ "${1:-}" = --self ]; then
  d=$(mktemp -d) || exit 2; trap 'rm -rf "$d"' EXIT; printf 'int a(void);\nint b(void);\n' > "$d/x.h"; printf 'int a(void){return 0;}\n' > "$d/x.c"; clang -c "$d/x.c" -o "$d/x.o"
  run "$d/x.h" "$d/x.o" > /dev/null && { echo "defined: self-test FAILED"; exit 1; }
  printf 'int a(void){return 0;}int b(void){return 0;}\n' > "$d/x.c"; clang -c "$d/x.c" -o "$d/x.o"; run "$d/x.h" "$d/x.o" > /dev/null || { echo "defined: self-test FAILED"; exit 1; }; echo "defined: self-test ok"; exit 0
fi
run "$@"
