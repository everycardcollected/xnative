# plan.py PLAIN DIR FORM OUT TABLE...: writes OUT/redstone.plan, the order in which exec_redstone.m runs the steps in DIR (layers.py has left form.json there).
# PLAIN: AMD's steps before layers.py, TABLE: the .bin of every picture size. With d in FORM the clearing steps go that nobody needs, worked out here word by word:
# after a step that makes a table AMD clears the cells around it, for the 3x3 layers that look one cell over the edge. But 16 of these steps are empty, some tables are only
# read inside, and where two tables take turns in the same memory the cells around them are still clear from the time before. Nothing is taken for granted at the start.
import re,sys,json,struct,site
sys.path.append(site.getusersitepackages())
import numpy as np
PLAIN,DIR,FORM,OUT=sys.argv[1:5]; TABLES=sys.argv[5:]; N=191; WORDS=0x37b1240//4+4096
J=json.load(open(f'{DIR}/form.json')); MOVED={int(n):{int(a):b for a,b in m.items()} for n,m in J['moved'].items()}; CHANGE={int(n):v for n,v in J['change'].items()}; OWNER={int(n):v for n,v in J['owner'].items()}
txt=[(lambda t:t[t.find('kernel void'):])(open(f'{PLAIN}/mlfi_4k_pass{n}.metal').read()) for n in range(N)]
def table(f): d=open(f,'rb').read(); u=np.frombuffer(d,np.uint32).reshape(-1,4); assert len(u)==92+2*N; return u[:92],u[92:92+N],u[92+N:]
move=lambda n,at:MOVED.get(n,{}).get(at,at)
beside=[bool(g[3]) for g in table(TABLES[0])[1]]; assert all([bool(g[3]) for g in table(f)[1]]==beside for f in TABLES)
CLEAR={}
for n in range(N):   # what a clearing step writes: cells of the table's edge, from its own program
    b=txt[n]
    if not beside[n] or 'tensorSizes' not in b: assert not beside[n] or '_m0' not in b; continue
    cap=tuple(map(int,re.search(r'min\(\(uint2\((\d+)u, (\d+)u\) - CsTensorSizes\.tensorSizes\[(\d+)\]\.xy\), uint2\((\d+)u, (\d+)u\)\)',b).groups()))
    e=re.search(r'_\d+ = int\(\(*(.*)\);\n\s*break;\n\s*\} while\(false\);\n\s*if \((_\d+) < 0\)',b); by=[int(x) for x in re.findall(r'(\d+)u \* _\d+\.[xyzw]',e[1])]; base=re.search(r'\+ (\d+)u$',e[1])
    env,off={},[]
    for l in b[b.rindex('if ('):].split('\n'):
        l=re.sub(r'(\d)u\b',r'\1',l.strip().rstrip(';'))
        if m:=re.match(r'uint (_\d+) = (.*)$',l): env[m[1]]=eval(m[2].replace('uint',''),{e[2]:0},env)
        elif m:=re.match(r'ScratchBuffer\._m0\[(.*)\] = 0$',l): off.append(eval(m[1],{},env))
    assert len(off)==b.count('ScratchBuffer._m0[') and off; CLEAR[n]=(cap,by,int(base[1]) if base else 0,np.array(off))
def cells(n,sizes,what):
    (cx,cy,si,px,py),by,base,off=CLEAR[n]; w,h=map(int,sizes[si][:2]); base=move(n,base)
    W,H=(w+1+min(cx-w,px),h+1+min(cy-h,py)) if what=='cleared' else (w+2,h+2); x,y=np.meshgrid(np.arange(W),np.arange(H))
    inside=(x>0)&(y>0)&(x<=w)&(y<=h); keep=inside if what=='inside' else ~inside; x,y=x[keep],y[keep]
    return (((x*by[0]+y*by[1]+base)//4)[:,None]+off[None,:]).ravel()
def kind(n):   # how the layer's weights lie says how far it looks; the steps without weights (0, 18, 54, 83, 112, 149, 151, 152, 190) hold every place inside the table themselves
    b=txt[n]
    if '512u, 1536u, 4608u' in b or '256u, 256u, 256u' in b or re.search(r'\((512|256)u \* _\d+\.x\) \+ \((1536|768)u',b): return 3
    if re.search(r'512u, 1024u|256u, 512u',b): return 2
    assert n in (0,18,54,83,112,149,151,152,190),n; return 1
def reads(n):
    D=dict(re.findall(r'\bu?int (_\d+) = (.*);',txt[n])); r=set()
    for m in re.finditer(r'xn_load_(?:half1|f81)\w*\(xn_lane, &ScratchBuffer\._m0\[(_\d+)\]',txt[n]):
        e=D[m[1]].replace(' >> 2u',''); e=D.get(e,e); r.add(int((re.findall(r'\+ (\d+)u?\)*$',e) or [0])[0]))
    assert r or kind(n)==1,n; return sorted(move(n,a) for a in r)
LEADS=[n for n in range(N) if not beside[n]]; HOW={n:kind(n) for n in LEADS}; READS={n:reads(n) for n in LEADS if HOW[n]>1}
ORDER=LEADS
if 'r' in FORM: ORDER=[0,2,10,4,12,6,14,8,16]+[n for n in LEADS if n>16]; assert sorted(ORDER)==LEADS
TOGETHER={10,12,14,16} if 'r' in FORM else set()   # beside the one before
own=lambda n:[m for m in range(n+1,next((l for l in LEADS if l>n),N))]
def needed(f):
    sizes,_,_=table(f); need=set(); inside={n:cells(n,sizes,'inside') for n in CLEAR}; cleared={n:cells(n,sizes,'cleared') for n in CLEAR}; ring={n:cells(n,sizes,'ring') for n in CLEAR}
    for m in (*inside.values(),*cleared.values(),*ring.values()): assert m.max()<WORDS
    while True:
        zero=np.zeros(WORDS,bool); again=False; last={}; i=0
        while i<len(ORDER) and not again:
            now=[ORDER[i]]
            while i+len(now)<len(ORDER) and ORDER[i+len(now)] in TOGETHER: now.append(ORDER[i+len(now)])
            for n in now:
                for at in READS.get(n,()):
                    if at not in last: assert HOW[n]==2 and n in (2,10),(n,at); continue   # the first table, read from its middle numbers on; its size is even
                    t=last[at]; odd=any(int(v)&1 for v in sizes[CLEAR[t][0][2]][:2])
                    tight=CLEAR[t][1][0]%16!=0   # pixels of 18 numbers with no room between: whoever loads 32 of them at the last pixel also gets the first ones outside, and counts them times nothing. That is
                    # only nothing while they are numbers, so they stay clear
                    if (HOW[n]==3 or odd or tight) and not zero[ring[t]].all():
                        assert t not in need,(n,t); need.add(t); again=True
            if again: break
            made=[b for n in now for b in own(n) if b in CLEAR]
            for b in made: zero[inside[b]]=False; last[move(b,CLEAR[b][2])]=b
            for b in made:
                if b in need: zero[cleared[b]]=True
            i+=len(now)
        if not again: return sorted(need)
if 'd' in FORM:
    kept={tuple(needed(f)) for f in TABLES}; assert len(kept)==1,kept; kept=set(kept.pop())
else: kept={n for n in range(N) if beside[n]}
run=[]; i=0
while i<len(ORDER):
    now=[ORDER[i]]
    while i+len(now)<len(ORDER) and ORDER[i+len(now)] in TOGETHER: now.append(ORDER[i+len(now)])
    run+=[(m,int(j>0)) for j,m in enumerate(now+[b for n in now for b in own(n) if b in kept])]; i+=len(now)
# the file: how many runs, then for each (step, beside the one before), then for each step (shared program or none, groups in z or 0, lane groups or 0, 16 numbers)
out=[0x31504e58,len(run)]+[v for r in run for v in r]+[0]*(2*(N-len(run)))
for n in range(N):
    o,v=OWNER.get(n,(0xffffffff,[])); z,k=CHANGE.get(n,(0,0)); out+=[o,z,k,int('t' in FORM)]+v+[0]*(16-len(v))
open(f'{OUT}/redstone.plan','wb').write(struct.pack(f'<{len(out)}I',*out)); print(len(run),'steps, clearing kept',sorted(kept) if len(kept)<40 else len(kept),'programs',N-len(OWNER)+len(J['names']))
