# layers.py DIR FORM: replaces the plain 3x3 layers in DIR (made by to_msl.py) by the compact program of layers.h. Every number is read out of the step itself and checked.
# Letters of FORM after the digit: n the halving and doubling layers, b the blocks from registers, s five more of the small layers and finer portions, v step 54 (warp.h), k step 176 from registers,
# r the first steps of the two pictures side by side, p one program for all steps that differ only in addresses. t the steps 151, 152 and 190 with fewer reads (picture.h). d (plan.py) leaves out the clearing nobody needs.
# d, s, r and p need the list of steps plan.py writes afterwards (redstone.plan).
import re,sys,os
D,FORM=sys.argv[1:3]; P=os.path.dirname(os.path.abspath(__file__)); H=open(os.path.join(os.path.dirname(os.path.abspath(__file__)),'layers.h')).read()
STEPS=[4,6,12,14,22,59,88,*range(92,107,2),117,*range(121,143,3),154]
SHARED=[*range(26,48,3),*range(63,78,2)] if 'n' in FORM else []   # AMD splits the blocks read over 4 or 2 groups of lanes and adds up; so does xn_layer_split
STEPS+=SHARED
SPLIT={n:4 if n<48 else 2 for n in SHARED}; CHANGE={}   # step: (groups in z, lanes groups in a group)
if 's' in FORM: SPLIT.update({22:2,**{n:3 for n in range(121,143,3)}}); CHANGE.update({22:(6,2),59:(4,1),**{n:(3,3) for n in range(121,143,3)}})
def base(var):
    m=re.search(r'\b'+var+r' = (_\d+) >> 2u;',b); return re.search(r'\b'+m[1]+r' = (.*);',b)[1]
for n in STEPS:
    f=f'{D}/mlfi_4k_pass{n}.metal'; t=open(f).read(); b=t[t.rindex('kernel void'):]
    one=lambda p,s=b: (lambda r:(r[0] if len(r)==1 else sys.exit(f'step {n}: {p} {r}')))(list(dict.fromkeys(re.findall(p,s))))
    gx,gz=one(r'gl_WorkGroupID \* uint3\((16|32)u, 1u, (\d+)u\)'); gx,gz=int(gx),int(gz); kout=gz//16
    def table(e):    # the four distances used in an address: a.x*b.x + a.y*b.y ...
        a=re.search(r'\((_\d+)\.x \* (_\d+)\.x\)',e); v=re.search(r'\buint4 '+a[1]+r' = (_\d+);',b); v=v[1] if v else a[1]
        return [int(x) for x in re.search(r'uint4 '+v+r' = uint4\((\d+)u, (\d+)u, (\d+)u, (\d+)u\);',b).groups()]
    end=lambda e:int(re.search(r'\+ (\d+)u$',e)[1]) if re.search(r'\+ (\d+)u$',e) else 0
    loads=[base(v) for v in re.findall(r'xn_load_half1\w*\(xn_lane, &ScratchBuffer\._m0\[(_\d+)\]',b)]
    muls=[base(v) for v in re.findall(r'xn_mul_half0\w*\(xn_lane, &InitializerBuffer\._m0\[(_\d+)\]',b)]
    bias=[base(v) for v in re.findall(r'xn_load_float2\w*\(xn_lane, &InitializerBuffer\._m0\[(_\d+)\]',b)]
    store=[base(v) for v in re.findall(r'xn_store_half1\w*\(xn_lane, &ScratchBuffer\._m0\[(_\d+)\]',b)]
    ins={(end(e),*table(e)) for e in loads}; outs={(end(e),*table(e)) for e in store}; assert len(ins)==1 and len(outs)==1,(n,ins,outs)
    (i,ix,iy,iz,_),(o,ox,oy,oz,_)=ins.pop(),outs.pop(); iz,oz=[32 if z==2 else z for z in (iz,oz)]
    wt={(end(e),*map(int,re.search(r'\((\d+)u \* _\d+\.x\) \+ \((\d+)u \* _\d+\.y\)\) \+ \((\d+)u \* _\d+\.z\)\) \+ \((\d+)u \* _\d+\.w\)',e).groups())) for e in muls}; assert len(wt)==1,(n,wt)
    w,wx,wy,wz,ww=wt.pop(); assert (wx,wy,wz)==(512,1536,4608) and ww%4608==0,(n,wx,wy,wz,ww)
    kin=ww//4608; bias={end(e) for e in bias}; assert len(bias)==1
    rows=gx//16; add=len(loads)-len(muls); assert len(muls)==(9*rows if n in SHARED else 9*kin*kout*rows),(n,len(muls),kin,kout,rows)
    if add not in (0,1): sys.exit(f'step {n}: {add} loads too many')
    below='0.2f' if '0.20000000298' in b else '0.0f'; assert below=='0.2f' or re.search(r'max\(',b),n
    size=one(r'xn::edge\([^;]*tensorSizes\[(\d+)\]'); d=one(r'xn::edge\([^;]*, (_\d+)\.z, 1u\)'); depth=re.search(r'uint4 '+d+r' = uint4\(\d+u, \d+u, (\d+)u',b)[1]
    out='#include <metal_stdlib>\n#include <metal_tensor>\nusing namespace metal;\n#define XN_FORM '+FORM[0]+'\n#define XN_FRESH '+str(int('f' in FORM))+'\n'+H
    out+=f'''kernel void mlfi_4k_pass{n}(device uint *w [[buffer(0)]], device uint *s [[buffer(1)]], constant uint4 *sizes [[buffer(3)]], uint3 g [[threadgroup_position_in_grid]], uint lane [[thread_index_in_simdgroup]], uint which [[simdgroup_index_in_threadgroup]]) {{
    const Layer l = {{{i}, {ix}, {iy}, {iz}, {o}, {ox}, {oy}, {oz}, {w}, {bias.pop()}, {size}, {depth}, {str(bool(add)).lower()}, {below}}};
    xn_layer<{gx}, {kin}, {kout}>(l, w, s, sizes, g, lane);
}}
'''
    if n==59 and 's' in FORM: assert kout==4; out=out.replace(f'xn_layer<{gx}, {kin}, 4>',f'xn_layer<{gx}, {kin}, 1>')
    if n in SPLIT:
        split=SPLIT[n]; assert kout==1 and kin%split==0; out=out.replace('kernel void',open(P+'/scale.h').read()+'kernel void',1)
        out=out.replace('    const Layer l',f'    threadgroup float4 part[{(split-1)*gx//8*32}];\n    const Layer l',1)
        out=re.sub(r'xn_layer<\d+, \d+, 1>\(l, w, s, sizes, g, lane\);',f'xn_layer_split<{gx}, {kin}, {split}>(l, w, s, sizes, part, g, lane, which);',out)
    open(f,'w').write(out); print(n,'wide',gx,'reads',kin,'makes',kout,'adds' if add else '',below)
for n in (*range(158,165,2),*range(168,175,2),*range(178,185,2)):
    f=f'{D}/mlfi_4k_pass{n}.metal'; t=open(f).read(); b=t[t.rindex('kernel void'):]
    end=lambda e:int(re.search(r'\+ (\d{5,})u$',e)[1]) if re.search(r'\+ (\d{5,})u$',e) else 0
    uniq=lambda l:list(dict.fromkeys(l))
    gz=int(re.search(r'gl_WorkGroupID \* uint3\(16u, 1u, (\d+)u\)',b)[1]); C=gz//16
    loads=uniq(end(base(v)) for v in re.findall(r'xn_load_f81\w*\(xn_lane, &ScratchBuffer\._m0\[(_\d+)\]',b)); store=uniq(end(base(v)) for v in re.findall(r'xn_store_f81\w*\(xn_lane, &ScratchBuffer\._m0\[(_\d+)\]',b))
    bias=uniq(end(base(v)) for v in re.findall(r'xn_load_float2\w*\(xn_lane, &InitializerBuffer\._m0\[(_\d+)\]',b)); conv=uniq(end(base(v)) for v in re.findall(r'xn_mul_f80\w*\(xn_lane, &InitializerBuffer\._m0\[(_\d+)\]',b))
    tabs=[end(base(v)) for v in re.findall(r'\.at = &InitializerBuffer\._m0\[(_\d+)\]',b)]
    assert len(loads)==len(store)==len(conv)==1 and len(bias)==3 and len(tabs)==2,(n,loads,store,conv,bias,tabs)
    st=set(re.findall(r'uint4\((16)u, (\d{4,})u, (\d+)u, \d+u\)',b)); assert len(st)==1; x,y,z=map(int,st.pop())
    muls=len(re.findall(r'= xn_mul_f80',b)); E=2*C; CONV={3:1,4:2}[C]; assert muls==9*CONV*CONV+2*C*E,(n,muls)
    assert (bias[1]-tabs[0],bias[2]-tabs[1])==(256*C*E,256*C*E) and bias[0]-conv[0]==2304*CONV*CONV,(n,bias,tabs,conv)
    size=re.search(r'xn::edge\([^;]*tensorSizes\[(\d+)\]',b)[1]; d=re.search(r'xn::edge\([^;]*, (_\d+)\.z, 1u\)',b)[1]; depth=re.search(r'uint4 '+d+r' = uint4\(\d+u, \d+u, (\d+)u',b)[1]
    open(f,'w').write('#include <metal_stdlib>\n#include <metal_tensor>\nusing namespace metal;\n#define XN_FORM '+FORM[0]+'\n#define XN_FRESH '+str(int('f' in FORM))+'\n'+H+f'''kernel void mlfi_4k_pass{n}(device uint *w [[buffer(0)]], device uint *s [[buffer(1)]], constant uint4 *sizes [[buffer(3)]], uint3 g [[threadgroup_position_in_grid]], uint lane [[thread_index_in_simdgroup]]) {{
    const Block l = {{{loads[0]}, {x}, {y}, {z}, {store[0]}, {conv[0]}, {bias[0]}, {tabs[0]}, {bias[1]}, {tabs[1]}, {bias[2]}, {size}, {depth}}};
    xn_block<16, {C}, {CONV}, {E}>(l, w, s, sizes, g, lane);
}}
'''); print(n,'block',C,CONV,E)
# The layers that halve or double a table (scale.h). wide, blocks read, blocks made, 8-bit in, 8-bit out, place and distances read, place and distances made, weights, bias, under 0
SCALE={156:('down',32,2,3,0,1,(25027392,32,30784,16684928),(0,16,7712,2097664),10373120,10385408,1),
 166:('down',32,3,4,1,1,(0,16,7712,2097664),(6292992,16,4128,565536),10434816,10447104,1),
 57:('down',32,2,4,0,0,(6082576,64,16512,32),(9611568,32,4160,307840),5905408,5921792,.2),
 86:('down',32,2,3,0,0,(9611568,64,30848,32),(18557488,32,8256,1205376),8499584,8511872,.2),
 115:('down',32,2,2,0,0,(19138864,64,30848,32),(6150320,64,16512,32),9964672,9972864,.2),
 119:('down',32,2,3,0,0,(8561072,64,16512,32),(6150320,32,4160,307840),9991552,10003840,.2),
 108:('up',16,6,1,0,0,(9202736,32,4160,307840),(11049776,32,8256,1205376),9921280,9958144,.2),
 145:('up',16,3,1,0,0,(6150320,32,4160,307840),(7073840,64,16512,32),10337920,10350208,.2),
 186:('up',16,3,1,1,0,(6292992,16,7712,2097664),(12585984,32,30784,16684928),10641536,10647680,1)}
if 's' in FORM: SCALE.update({24:('down',16,6,1,0,0,(5859936,32,2112,80256),(5032080,32,1088,21760),282368,429824,.2),
 50:('up',16,12,1,0,0,(5032080,32,1088,21760),(5293200,32,2112,80256),5745152,5892608,.2),
 61:('down',16,4,1,0,0,(5032080,32,4160,307840),(6263440,32,2112,80256),5996032,6061568,.2),
 79:('up',16,8,1,0,0,(5674128,32,2112,80256),(6316176,32,4160,307840),8425472,8491008,.2),
 90:('down',16,3,1,0,0,(7355696,32,8256,1205376),(10971824,32,4160,307840),8553856,8590720,.2)})
def write(n,body):
    open(f'{D}/mlfi_4k_pass{n}.metal','w').write('#include <metal_stdlib>\n#include <metal_tensor>\nusing namespace metal;\n#define XN_FORM 0\n#define XN_FRESH 0\n'+H+open(P+'/scale.h').read()+open(P+'/blocks.h').read()+
        f'kernel void mlfi_4k_pass{n}(device uint *w [[buffer(0)]], device uint *s [[buffer(1)]], constant uint4 *sizes [[buffer(3)]], uint3 g [[threadgroup_position_in_grid]], uint lane [[thread_index_in_simdgroup]]) {{\n'+body+'}\n')
BLOCK,BW=('xn_block2',32 if 'w' in FORM else 16) if 'b' in FORM else ('xn_block',16)
if BLOCK=='xn_block2':   # the blocks with every table in its own registers (blocks.h)
    for n in (*range(158,165,2),*range(168,175,2),*range(178,185,2)):
        f=f'{D}/mlfi_4k_pass{n}.metal'; t=open(f).read(); assert t.count('xn_block<16, ')==1
        t=t.replace('xn_block<16, ',f'xn_block2<{BW}, ').replace('kernel void',open(P+'/scale.h').read()+open(P+'/blocks.h').read()+'kernel void',1); open(f,'w').write(t)
if 'n' in FORM:
    for n,(way,wide,kin,kout,a8,b8,i,o,w,bias,below) in SCALE.items():
        t=open(f'{D}/mlfi_4k_pass{n}.metal').read(); b=t[t.rindex('kernel void'):]
        for v in (i[0],o[0],w,bias): assert not v or f'{v}u' in b,(n,v)
        assert f'gl_WorkGroupID * uint3({wide}u, 1u, {16*kout}u)' in b,n
        size=re.search(r'xn::edge\([^;]*tensorSizes\[(\d+)\]',b)[1]; d=re.search(r'xn::edge\([^;]*, (_\d+)\.z, [12]u\)',b)[1]; depth=re.search(r'uint4 '+d+r' = uint4\(\d+u, \d+u, (\d+)u',b)[1]
        write(n,f'    const Scale l = {{{", ".join(map(str,(*i,*o,w,bias,size,depth)))}, {float(below)}f}};\n    xn_{way}<{wide}, {kin}, {kout}, {"true" if a8 else "false"}, {"true" if b8 else "false"}>(l, w, s, sizes, g, lane);\n'); print(n,way,kin,kout,depth)
    write(176,f'''    const Block l = {{6292992, 16, 4128, 565536, 0, 10553344, 10562560, 10562688, 10570880, 10571392, 10579584, 79, 64}};
    const Scale m = {{0, 0, 0, 0, 8555136, 16, 7712, 2097664, 10579840, 10592128, 84, 48, 1.0f}};
{"    xn_block2<16, 4, 2, 8, true>(l, w, s, sizes, g, lane, &m);" if 'k' in FORM else "    half4 pix[4][2]; xn_block<16, 4, 2, 8, true>(l, w, s, sizes, g, lane, &pix[0][0]); xn_up_from<16, 4, 3, true, true, 3>(m, pix, 0u, w, s, sizes, g.xy * uint2(16, 1), 0u, lane);"}
'''); print(176,'block and up')
    write(188,'    xn_shares(12585984, 32, 30784, 16684928, 0, 12, 11544, 10647808, 10657024, 90, 960, w, s, sizes, g, lane);\n'); print(188,'shares')
if 'v' in FORM: open(f'{D}/mlfi_4k_pass54.metal','w').write('#include <metal_stdlib>\nusing namespace metal;\n'+open(P+'/warp.h').read()); print(54,'warp')
if 't' in FORM:
    for n in (151,152,190): open(f'{D}/mlfi_4k_pass{n}.metal','w').write(f'#include <metal_stdlib>\nusing namespace metal;\n#define XN_STEP {n}\n'+open(P+'/picture.h').read()); print(n,'fewer reads')
import json
MOVED={}
if 'r' in FORM:   # the second picture's two tables lie elsewhere, so that its steps need not wait for the first one's
    A,B=40000000,42410752; MOVED={str(n):{5032080:A,7442832:B} for n in range(10,17)}
    for n in (10,11,12,13,14,15,16):
        f=f'{D}/mlfi_4k_pass{n}.metal'; t=open(f).read(); k=t.index('kernel void'); h,b=t[:k],t[k:]; c=0
        for old,new in ((5032080,A),(7442832,B)): b,x=re.subn(rf'(?<!2u, )\b{old}(?=u?\b(?! \*))',str(new),b); c+=x   # places, not distances
        open(f,'w').write(h+b); print(n,'elsewhere',c)
OWNER={}; NAMES=[]
if 'p' in FORM:
    group={}
    for n in range(191):
        t=open(f'{D}/mlfi_4k_pass{n}.metal').read(); m=re.findall(r'    const (Layer|Block|Scale) (\w+) = \{(.*)\};\n',t)
        if len(m)==1: group.setdefault(' '.join(v for v in m[0][2].split(', ') if not v.isdigit())+'|'+re.sub(r'const (Layer|Block|Scale) l = \{.*\};','LIST',t).replace(f'mlfi_4k_pass{n}(','NAME('),[]).append((n,m[0][0],m[0][2].split(', ')))
    for t,l in group.items():
        if len(l)<2: continue
        same=[len({x[2][i] for x in l})==1 for i in range(len(l[0][2]))]
        vary=[i for i,ok in enumerate(same) if not ok]; name=f'mlfi_shared_{len(NAMES)}'; NAMES.append(name); assert len(vary)<=16
        now=[v if same[i] else f'q[{vary.index(i)}]' for i,v in enumerate(l[0][2])]
        t=t[t.index('|')+1:].replace('NAME(',name+'(constant uint *q [[buffer(4)]], ').replace('LIST',f'const {l[0][1]} l = {{{", ".join(now)}}};')
        open(f'{D}/{name}.metal','w').write(t)
        for n,_,v in l: OWNER[n]=(len(NAMES)-1,[int(v[i]) for i in vary]); os.remove(f'{D}/mlfi_4k_pass{n}.metal'); os.path.exists(f'{D}/mlfi_4k_pass{n}.air') and os.remove(f'{D}/mlfi_4k_pass{n}.air')
        print(name,[x[0] for x in l],'differ in',len(vary))
json.dump({'form':FORM,'change':CHANGE,'moved':MOVED,'owner':OWNER,'names':NAMES},open(f'{D}/form.json','w'))
