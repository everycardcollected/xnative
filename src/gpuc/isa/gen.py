#!/usr/bin/python3 -I
"""gen.py RDNA1.xml RDNA2.xml OUT.h: AMD's machine-readable ISA (MIT, gpuopen.com/machine-readable-isa, release 2026-02-20) as the decoder's tables.
gfx1013 is RDNA 1's instruction set with RDNA 2's two ray instructions. Nothing else is taken from RDNA 2. A row: an instruction in one encoding."""
import sys, hashlib, xml.etree.ElementTree as ET
a, b, out = sys.argv[1:4]; R1, R2 = (ET.parse(p).getroot().find('ISA') for p in (a, b)); RAYS = ('IMAGE_BVH_INTERSECT_RAY', 'IMAGE_BVH64_INTERSECT_RAY')
ENC = ['SOP1', 'SOP2', 'SOPC', 'SOPK', 'SOPP', 'SMEM', 'VOP1', 'VOP2', 'VOPC', 'VINTRP', 'VOP3', 'VOP3P', 'DS', 'FLAT', 'FLAT_GLBL', 'FLAT_SCRATCH', 'MUBUF', 'MTBUF', 'MIMG', 'EXP']
sets = {}
for t in R1.find('OperandTypes'):
    v = {int(x.findtext('Value')) for x in t.iter('PredefinedValue')}
    if v: sets[t.findtext('OperandTypeName')] = v
used, rows = ['ANY', 'OPR_SREG', 'OPR_SRC_SIMPLE', 'OPR_VGPR'], {}
def setid(n):
    if n not in sets: return 0
    if n not in used: used.append(n)
    return used.index(n)
SCALE = {'SRSRC': 4, 'SSAMP': 4, 'SBASE': 2}
fields = {e.findtext('EncodingName'): {f.findtext('FieldName'): [(int(r.findtext('BitOffset')), int(r.findtext('BitCount'))) for r in f.iter('Range')] for f in e.iter('Field')} for e in R1.find('Encodings')}
def add(i):
    n = i.findtext('InstructionName').lower()
    for e in i.find('InstructionEncodings'):
        en, c, op = e.findtext('EncodingName'), e.findtext('EncodingCondition'), int(e.findtext('Opcode'))
        base = en.replace('ENC_', '') if en.startswith('ENC_') else 'VOP3' if en.startswith('VOP3_SDST') or en.startswith('VOP3_INST') else 'VOP3P' if en.startswith('VOP3P') else en.split('_')[0]
        if base not in ENC: sys.exit(f'gen: encoding {en}')
        r = rows.setdefault((ENC.index(base), op), dict(name=n, flags=set(), ops=[], lits=0, full=False))
        if r['name'] != n: sys.exit(f"gen: {base} {op} is {r['name']} and {n}")
        o = [(x.findtext('FieldName'), x.findtext('OperandType')) for x in e.find('Operands') if x.get('IsImplicit') == 'false' and x.findtext('FieldName')]
        if 'INST_LITERAL' in en and c == 'default': r['flags'].add('K'); r['full'] = True # a constant that is always there
        elif 'INST_LITERAL' in en: r['flags'].add('L')
        if 'SDWA' in en: r['flags'].add('SDWA'); r['sdwa'] = 'SD' if 'VOPC' in en else 'SDST' if 'SDST' in en else ''
        if 'DPP8' in en: r['flags'].add('DPP8')
        if 'DPP16' in en: r['flags'].add('DPP16')
        if en.startswith('MIMG_NSA'): r['flags'].add('NSA')
        if en.startswith('VOP3_SDST'): r['flags'].add('B') # a second, scalar destination
        if (c == 'default' or c.startswith('Not')) and not r['ops']:
            for f, t in o:
                p = fields[en].get(f)
                if not p or f in ('LITERAL', 'SIMM16') or (base == 'VOP3' and t == 'OPR_ATTR') or base == 'VINTRP': continue
                s = setid(t)
                if s: r['ops'].append((p[0][0], p[0][1], s, SCALE.get(f, 1)))
for i in R1.find('Instructions'): add(i)
for i in R2.find('Instructions'):
    if i.findtext('InstructionName') in RAYS: add(i)
res = {}
for n, e in ((x.findtext('EncodingName'), x) for x in R1.find('Encodings')): # bits no field has
    if n.startswith('ENC_') and n[4:] in ENC:
        m = 0
        for f in fields[n].values():
            for o, c in f: m |= ((1 << c) - 1) << o
        res[n[4:]] = ~m & ((1 << int(e.findtext('BitCount'))) - 1)
w = ['// Made by gen.py from AMD\'s machine-readable ISA: MIT License, Copyright (c) 2026 Advanced Micro Devices, Inc. Do not edit.', f'// rdna1 {hashlib.sha256(open(a, "rb").read()).hexdigest()}', f'// rdna2 {hashlib.sha256(open(b, "rb").read()).hexdigest()} (the ray instructions only)']
w.append('enum { ' + ', '.join('E_' + x for x in ENC) + ', E_COUNT };')
w.append('enum { F_LITERAL = 1, F_ALWAYS = 2, F_SDWA = 4, F_DPP8 = 8, F_DPP16 = 16, F_NSA = 32, F_SDST = 64, F_SDWA_SD = 128, F_SDWA_SDST = 256 };')
w.append('typedef struct { uint8_t at, width, set, scale; } IsaField;\ntypedef struct { uint8_t enc; uint16_t op, flags; uint8_t fields; IsaField field[6]; const char *name; } IsaRow;')
w.append('static const uint64_t isaReserved[E_COUNT] = {' + ', '.join(f'0x{res[x]:x}u' for x in ENC) + '};')
FL = dict(L=1, K=2, SDWA=4, DPP8=8, DPP16=16, NSA=32, B=64)
w.append(f'static const uint32_t isaSets[{len(used)}][16] = {{')
for u in used:
    v = range(512) if u == 'ANY' else sets[u]; m = [0] * 16
    for x in v: m[x >> 5] |= 1 << (x & 31)
    w.append('  {' + ', '.join(f'0x{x:x}u' for x in m) + f'}}, // {u}')
w.append('};\nenum { ' + ', '.join(f'S_{u}' for u in used) + ' };\nstatic const IsaRow isaRows[] = {')
for (e, op), r in sorted(rows.items()):
    f = sum(FL[x] for x in r['flags']) | {'SD': 128, 'SDST': 256}.get(r.get('sdwa'), 0)
    if len(r['ops']) > 6: sys.exit(f"gen: {r['name']} has too many operands")
    w.append(f'  {{{e}, {op}, {f}, {len(r["ops"])}, {{' + ', '.join('{%d, %d, %d, %d}' % x for x in r['ops']) + f'}}, "{r["name"]}"}},')
w.append('};')
open(out, 'w').write('\n'.join(w) + '\n'); print(len(rows), 'rows,', len(used), 'sets')
