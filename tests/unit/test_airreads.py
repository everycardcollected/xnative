"""test_airreads.py: airreads.h on small pixel shaders made here with Apple's tools. What it writes must be the text of a rewrite done here line by line, every plain read of device memory turned and nothing else;
where a shader writes device memory of its own, the library must stay as it was, byte for byte. Then planted faults, each must be noticed. CPU only."""
import os,re,subprocess,sys,tempfile
C='src/gpuc/compile/'; CC=['clang','-O1','-g','-std=c2x','-Wall','-Wextra','-Werror','-Wno-unused-function','-Wno-unused-variable','-Wno-unused-parameter','-fsanitize=address,undefined','-fno-sanitize-recover=all']
HEAD='''#include <metal_stdlib>
using namespace metal;
struct Link { float4 v; device Link *next; };
struct Table { uint n; float4 a[4]; ushort s[8]; packed_float3 p; const device float4 *q; const device Link *l; ulong at; };
#define SET(i) atomic_fetch_or_explicit(m + (i), 1u, memory_order_relaxed)
#define MARK(i) if (!(atomic_load_explicit(m + (i), memory_order_relaxed) & 1u)) SET(i)
'''
MAIN='fragment float4 main0(float4 pos [[position]], const device Table *t [[buffer(0)]], device atomic_uint *m [[buffer(1)]], device uint *o [[buffer(2)]], constant uint &k [[buffer(3)]], texture2d<float, access::write> w [[texture(0)]]) {\n  uint i = uint(pos.x); float4 c = 0;\n'
END='  return c;\n}\n'
READ='  c = t->a[i & 3u] * float(t->s[i & 7u]) + float4(float3(t->p), 1) + t->q[i];\n'
WRITE='  w.write(c, uint2(pos.xy)); '
# the text route (our Metal text: a load in front of each or) and the converter's (or only); the third is what must be found
YES={'reads of all kinds':(1,MAIN+READ+WRITE+'MARK(3);\n'+END),
 'the converter\'s mark':(0,MAIN+READ+WRITE+'SET(3);\n'+END),
 'a loop, pointers from the turn before':(1,MAIN+'  for (const device Link *l = t->l; l; l = l->next) c += l->v;\n'+WRITE+'MARK(0);\n'+END),
 'reads behind a branch':(1,MAIN+'  if (i < t->n) { c = t->q[i]; if (c.x > 0) c += t->a[1]; }\n'+WRITE+'MARK(1); if (k) { MARK(2); }\n'+END),
 'a function of its own':(1,'__attribute__((noinline)) static float4 part(const device Table *t, uint i) { float4 s = 0; for (uint j = 0; j < i; j++) s += t->q[j] * t->a[j & 3u]; return s; }\n'+MAIN+'  c = part(t, i) + part(t, i + 1u) + t->a[0];\n'+WRITE+'MARK(0);\n'+END),
 'a pointer made of a number':(1,MAIN+'  c = ((const device float4 *)(t->at + 16u * i))[1];\n'+WRITE+'MARK(0);\n'+END),
 'a volatile read stays':(1,MAIN+READ+'  c.x += float(*(const volatile device uint *)&t->n);\n'+WRITE+'MARK(0);\n'+END)}
def behind(ll):   # the inner block goes in front of the block around it: its read now names an address that comes later (a loaded one; Apple's tool moves a computed one back to its read)
    a=ll.index('define '); e=ll.index('\n}\n',a); f=re.sub(r'(?m)^(\d+):',r'n\1:',re.sub(r'%(\d+)\b',r'%n\1',ll[a:e]))   # names, so that any order is allowed
    first=int(re.search(r'n(\d+)\) local_unnamed_addr',f)[1])+1; b=re.split(r'\n\n(?=n\d+:)',f.replace('{\n','{\nn%d:\n'%first,1))
    b[1],b[2]=b[2],b[1]; return ll[:a]+'\n\n'.join(b)+ll[e:]
AFTER='a read in front of its address'
YES[AFTER]=(1,MAIN+'  if (i < t->n) { const device float4 *q = t->q; c = q[1]; if (c.x > 0) c += *q; }\n'+WRITE+'MARK(1);\n'+END)
NO={'a store of its own':(1,MAIN+READ+'  o[i] = 1u;\n'+WRITE+'MARK(0);\n'+END,'store to device memory'),
 'a store in a function':(1,'__attribute__((noinline)) static void put(device uint *o, uint i) { o[i] = i; }\n'+MAIN+READ+'  put(o, i);\n'+WRITE+'MARK(0);\n'+END,'store to device memory'),
 'an atomic of its own':(1,MAIN+READ+'  atomic_fetch_add_explicit((device atomic_uint *)o, 1u, memory_order_relaxed);\n'+WRITE+'MARK(0);\n'+END,'device atomic or unknown call'),
 'an atomic read beside the converter\'s mark':(0,MAIN+READ+WRITE+'MARK(0);\n'+END,'device atomic or unknown call'),
 'no mark':(1,MAIN+READ+WRITE+'\n'+END,'no mark'),
 'nothing to turn':(1,MAIN+'  c = float4(k);\n'+WRITE+'SET(0);\n'+END,'no plain device load')}
def sh(*a): return subprocess.run(a,capture_output=True,text=True,errors='replace')
def text(lib):
    t=sh('xcrun','metal-objdump','--disassemble',lib).stdout
    return t[t.index('define '):t.index('\n!air.fragment')] if 'define ' in t else ''
PTR=r'(.+?) addrspace\(1\)\* (%[\w.$]+|%"[^"]+"|@[\w.$]+)'
def turned(t):   # the same change on the text
    out=[]; n=0
    for l in t.split('\n'):
        m=re.match(r'(\s+\S+ = load )(.+?), '+PTR+r'(, align.*)$',l)
        if m and m[2]==m[3]: out+=[f'  %turned.{n} = addrspacecast {m[2]} addrspace(1)* {m[4]} to {m[2]} addrspace(2)*',f'{m[1]}{m[2]}, {m[2]} addrspace(2)* %turned.{n}{m[5]}']; n+=1
        else: out.append(l)
    return '\n'.join(out),n
def plain(t):   # names by the order in which they come, blocks too; no notes about who jumps here
    out=[]
    for f in re.split(r'(?m)^(?=define )',t):
        n={}; f=re.sub(r'(?m)^([\w.]+):.*$',r'%\1:',re.sub(r'(?m) +; preds = .*$','',f))
        out.append(re.sub(r'%(?!struct\.|class\.|union\.|")([\w.$-]+)',lambda m:'%'+str(n.setdefault(m[1],len(n))),f))
    return ''.join(out)
def main():
    bad=[]; planted=0; reads=0
    with tempfile.TemporaryDirectory() as d:
        def build(h,to):
            r=sh(*CC,'-DAIRREADS="'+os.path.abspath(h)+'"','-I'+C,'tests/unit/test_airreads.c','-o',to)
            if r.returncode: print(r.stderr[:2000]); sys.exit(1)
        build(C+'airreads.h',d+'/t'); libs={}
        for i,(k,v) in enumerate({**YES,**NO}.items()):
            f=f'{d}/{i}'; open(f+'.metal','w').write(HEAD+v[1]); r=sh('xcrun','metal','-std=metal4.0','-O2',*(('-S','-emit-llvm') if k==AFTER else ()),f+'.metal','-o',f+('.ll' if k==AFTER else '.lib'))
            if k==AFTER and not r.returncode:
                t=behind(open(f+'.ll').read()); open(f+'.ll','w').write(t); r=sh('xcrun','metal-as',f+'.ll','-o',f+'.air')
                if not r.returncode: r=sh('xcrun','metallib',f+'.air','-o',f+'.lib')
            if r.returncode: print('FAIL the test itself:',k,r.stderr[:600]); sys.exit(1)
            libs[k]=f,v[0],text(f+'.lib')
            if 'addrspace(1)' not in libs[k][2]: print('FAIL the test itself:',k,'has no device memory'); sys.exit(1)
        def check(prog):
            w=[]; sums=0
            for k,(f,kind,was) in libs.items():
                if os.path.exists(f+'.new'): os.remove(f+'.new')
                r=sh(prog,f+'.lib',f+'.new',str(kind))
                if r.returncode not in (0,3) or not os.path.exists(f+'.new'): w.append(f'{k}: ended with {r.returncode} {r.stderr[:200]}'); continue
                if k in NO:
                    if r.returncode!=3 or NO[k][2] not in r.stdout or open(f+'.new','rb').read()!=open(f+'.lib','rb').read(): w.append(f'{k}: {r.stdout.strip()}, wanted "{NO[k][2]}"')
                    continue
                want,n=turned(was); got=text(f+'.new')
                if r.returncode or not n or not r.stdout.startswith(f'{n} loads'): w.append(f'{k}: {r.stdout.strip()}, wanted {n}'); continue
                if not got: w.append(k+': Apple\'s reader refuses it'); continue
                x,y=plain(got).split('\n'),plain(want).split('\n')
                if x!=y: w.append(f'{k}: another text: '+str(([p for p in zip(x,y) if p[0]!=p[1]] or [(len(x),len(y))])[0])); continue
                r=sh(prog,f+'.new',f+'.two',str(kind))   # what is written must be readable, and there is nothing left to do
                if r.returncode!=3 or 'no plain device load' not in r.stdout and 'volatile' not in k: w.append(f'{k}: the second time {r.stdout.strip()}')
                sums+=n
            return w,sums
        w,reads=check(d+'/t'); bad+=w
        if not re.search(r'load volatile i32, i32 addrspace\(1\)',libs['a volatile read stays'][2]): bad.append('the test itself: no volatile read')
        if len(re.findall('^define ',libs['a function of its own'][2],re.M))!=2: bad.append('the test itself: no function of its own')
        late=libs[AFTER][2]; at=re.findall(r'(?s)load <4 x float>, <4 x float> addrspace\(1\)\* (%\w+),(?=.*\1 = load )',late)
        if not at: bad.append('the test itself: no address behind its read')
        s=open(C+'airreads.h').read()
        for a,b in ((' && !q->t[3].v) n++',') n++'),('if (q->code == 44u && p->op[1] == 1u) return "store to device memory";',''),('return text && AR_IS("air.atomic.global.load.i32")','return 1'),('return text && AR_IS(','return AR_IS('),
                    ('if (!mark) return "no mark";',''),('ptr[] = {q->t[1].v, 2}','ptr[] = {q->t[1].v, 1}'),('cast[at + 1u] = AR_SPACECAST','cast[at + 1u] = 11'),('2ull * (v - cur) + 1u','2ull * (v - cur)'),
                    ('r->op[0] = b->index[r->op[0]]','(void)0'),('CC_SHA256(o + at, (CC_LONG)code, o + (w.hash - b));',''),('if (q->def != ACUT_NONE) c->v[q->def].to = q->def + n;',''),('if (at == 2u) cast[1] = r.op[1];','')):
            if s.count(a)!=1: bad.append('fault not planted: '+a); continue
            open(d+'/p.h','w').write(s.replace(a,b).replace('"airconst.h"','"'+os.path.abspath(C+'airconst.h')+'"')); build(d+'/p.h',d+'/tp'); planted+=1
            if not check(d+'/tp')[0]: bad.append('fault not noticed: '+a)
    for b in bad: print('FAIL',b)
    print(f'test_airreads: {len(YES)+len(NO)} shaders, {reads} reads turned, {planted} planted faults:','FAIL' if bad else 'PASS'); sys.exit(bool(bad))
if __name__=='__main__': main()
