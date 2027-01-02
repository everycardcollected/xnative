"""Audit the twelve store patterns at resource resolution. Run after wide_groups.py builds the CPU reader."""
from pathlib import Path
import re

from wide_groups import BUILD, INPUT, CC, run


# Print the SSA operands from a separate copy of the DXIL writer.
# The regular reader checks both sizes at the bitcode writer as well.
TRACE = r'''
  fprintf(stderr, "module\n");
  for (unsigned i = 0; i < fn->ninst; i++) {
    const V2Inst *u = &fn->insts[i];
    if (u->flags & V2_F_DEAD) continue;
    int bd = u->kind == V2_OP_BD_STORE || u->kind == V2_OP_BD_LOAD;
    int store = bd || u->kind == V2_OP_BUF_STORE;
    if (skip_inst[i] && store) continue;
    unsigned op = store ? u->aux0 : u->src_op;
    const Inst *ins = op < fn->c->nop ? &fn->c->op[op].i : NULL;
    unsigned v = bd ? fn->args[u->arg_off] : 0;
    unsigned slot = bd ? e.v_bp_slot[v] : e.inst_bp_slot[i];
    unsigned root = bd ? e.v_raw_uw[v] : e.inst_raw_uw[i];
    unsigned off = bd ? e.v_raw_off[v] : e.inst_raw_off[i];
    if (slot < e.bp->nslots) for (unsigned j = 0; j < e.bp->nuses; j++) {
      const BindUse *b = &e.bp->uses[j];
      if (b->slot == slot) { root = b->user_word; off = b->first_byte; break; }
    }
    fprintf(stderr, "%u %s %s %u %u %llu %u %u %u", u->dst, kinds[u->kind],
      ins ? ins->row->name : "-", u->kind == V2_OP_PARAM ? u->reg : u->aux0, u->aux1,
      (unsigned long long)(store ? instField(ins, 0, 12) : u->imm64), slot, root, off);
    for (unsigned j = 0; j < u->nargs; j++) fprintf(stderr, " %u", fn->args[u->arg_off+j]);
    fputc('\n', stderr);
  }
'''

ABI = r'''
  XnWcBinding bindings[2];
  const DxilAbi *abi = a.msc_abi;
  assert(abi && xnWcBindings(xnWcFamily(guest), abi, a.bind_slots, a.nbind_slots, bindings));
  fprintf(stderr, "flags %x\n", abi->flags);
'''


def build():
    compiler = Path("src/gpuc/backend/dxil_emit.c").read_text()
    tag = "  // Opt-in A/B exclusions"
    assert compiler.count(tag) == 1
    names = re.findall(r"^  (V2_OP_\w+)\s*[,=]", Path("src/gpuc/v2/v2.h").read_text(), re.M)
    kinds = "static const char *const kinds[256] = {" + ",".join(f'[{n}]="{n[6:]}"' for n in names) + "};\n"
    source = BUILD / "store_trace.c"
    source.write_text(compiler.replace(tag, kinds + TRACE + tag))
    c = [*CC, "-std=c2x", "-O1", "-Iinclude", "-Isrc/gpuc", "-Isrc/exec", "-Isrc/gfx",
         "-Isrc/gpuc/backend", "-I" + str(BUILD)]
    obj = BUILD / "store_trace.o"
    run([*c, "-c", source, "-o", obj], timeout=80)
    reader = Path("tools/shaders/wide_groups.c").read_text()
    main = BUILD / "store_reader.c"
    main.write_text('#include "exec_wide_proof.h"\n' + reader.replace("  group = a.reflect", ABI + "  group = a.reflect"))
    for name in ("ordinary", "fixed"):
        exe = BUILD / ("store_" + name)
        run([*c, *(["-DFIXED"] if name == "fixed" else []), main, obj, BUILD / "nocache.o",
             BUILD / "libxnative_shader.a", "-lz", "-lpthread", "-o", exe], timeout=80)
        yield name, exe


def audit(text, skin):
    rows = [line.split() for line in text.splitlines() if line and line[0].isdigit()]
    nodes = {r[0]: r for r in rows}

    def node(v, kind):
        n = nodes[v]
        assert n[1] == kind, n
        return n

    def const(v, value):
        assert int(node(v, "CONST")[5]) == value

    def param(v, reg):
        assert int(node(v, "PARAM")[3]) == reg

    def descriptor(v):
        n = node(v, "SMEM_LOAD")
        assert n[2:4] == ["s_load_dwordx4", "4"]
        param(n[9], 10 if skin else 4)
        const(n[10], 0)
        if not skin:
            assert n[4] == "1"
            return int(n[5])
        assert n[4:6] == ["0", "0"]
        rf = node(n[11], "READFIRSTLANE")
        shift = node(node(rf[9], "PSEL")[10], "VALU")
        assert shift[2] == "v_lshlrev_b32"
        const(shift[9], 5)
        mask = node(shift[10], "VALU")
        assert mask[2] == "v_and_b32"
        const(mask[9], 0xffffff)
        part = node(mask[10], "RESULT_PART")
        assert part[3] == "1"
        load = node(part[9], "BD_LOAD")
        assert load[2] == "buffer_load_dwordx2" and load[5] == "56" and load[7:9] == ["4", "448"]
        const(load[11], 0)
        const(load[12], 0)
        index = node(load[10], "PHI")
        const(node(index[9], "VALU")[9], 0xffffffff)
        choices = node(index[10], "PHI")
        pick = node(choices[9], "PSEL")
        add = node(node(pick[10], "VALU")[9], "SALU")
        assert add[2] == "s_add_i32"
        param(add[10], 6)
        counter = node(add[9], "PHI")
        const(counter[9], 0)
        inc = node(counter[10], "SALU")
        assert inc[2] == "s_add_i32" and inc[9] == counter[0]
        const(inc[10], 1)
        end = next(r for r in rows if r[2] == "s_cmp_ge_u32" and r[9] == inc[0])
        param(end[10], 7)

    static = dynamic = 0
    for r in rows:
        assert "ATOMIC" not in r[1] and not r[2].startswith(("image_store", "image_atomic"))
        if "STORE" not in r[1]:
            continue
        assert r[1] in ("BD_STORE", "BUF_STORE") and r[5] == "0", r
        if int(r[6]) not in (0xffffffff, 0xfffd):
            assert r[2].startswith("buffer_store_dword")
            assert tuple(r[7:9]) in ([("5", "224")] if skin else [("4", "768"), ("4", "800")])
            static += 1
            continue
        assert r[1] == "BUF_STORE"
        if skin:
            assert r[2] == "buffer_store_format_xyzw"
            const(r[14], 0)
            const(r[15], 0)
            sources = [[v] for v in r[9:13]]
        else:
            assert r[2].startswith("buffer_store_dword")
            const(r[13], 0)
            sources = [node(v, "PHI")[9:] for v in r[9:13]]
        assert {descriptor(v) for v in sources[0]} == ({None} if skin else {768, 800})
        for i in range(1, 4):
            assert len(sources[i]) == len(sources[0])
            for v, base in zip(sources[i], sources[0]):
                part = node(v, "RESULT_PART")
                assert int(part[3]) == i and part[9] == base
        dynamic += 1
    assert static and dynamic
    return static, dynamic


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("Run without -O so all assertions are active.")
    header = Path("src/exec/exec_wide_proof.h").read_text()
    hashes = re.findall(r"case 0x([0-9a-f]{16})ull:", header)
    assert len(hashes) == 12
    for name, exe in build():
        for key in hashes:
            result = run([exe, INPUT / (key + ".c.bin")], capture_output=True, text=True, timeout=30)
            if name == "fixed" and result.stdout.strip().endswith("no fixed formats"):
                print(name, key, "unavailable for this set of facts", flush=True)
                continue
            assert result.stdout.strip().endswith("taken"), result.stdout
            flags = int(re.search(r"^flags (\w+)$", result.stderr, re.M)[1], 16)
            skin = not (flags & 0x200)
            modules = result.stderr.split("module\n")[1:]
            counts = [audit(m, skin) for m in modules]
            assert len(counts) >= 2 and len(set(counts)) == 1
            print(name, key, hex(flags), *counts[0], flush=True)
