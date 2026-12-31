# Fills in our own bodies for the matrix placeholders and writes one Metal file per step.
# Matrices are 16x16, spread over the 32 lanes of a SIMD group: lane%16 is the column,
# rows are 8*(lane/16)+i. First form: plain shuffles (the reference).
import re,sys,glob,os
# usage: to_msl.py folder-with-low-and-msl out-folder matrix_header.h
src,out=sys.argv[1:3]; os.makedirs(out,exist_ok=True)
H=open(os.path.join(os.path.dirname(os.path.abspath(__file__)),sys.argv[3])).read()
def params(a): return [x.split()[-1] for x in re.split(r',(?![^<]*>)',a)]
def fix(t,mat):
    t=re.sub(r'const device (type_(?:RW)?ByteAddressBuffer)','device \\1',t)
    for a,b in (('buffer(128)','buffer(1)'),('buffer(256)','buffer(2)'),('buffer(257)','buffer(3)'),('sampler(320)','sampler(0)'),('texture(128)','texture(8)'),('texture(129)','texture(9)'),('texture(130)','texture(10)')): t=t.replace('[['+a+']]','[['+b+']]')
    t=re.sub(r'(rw_prediction\.write\(float4\(_\d+, )0\.0\)',r'\g<1>1.0)',t)   # the picture is opaque
    if not mat: return t
    def body(m):
        head,name,args=m[1],m[2],m[3]; p=params(args); k=re.match(r'xn_(load|store|mul|conv|add)_((?:float|half|f8|to|_)*(?:float2|half0|half1|f80|f81|_to_|_)*)',name)
        op=k[1]
        types=re.findall(r'(float2|half1|half0|f81|f80)',name)
        args='uint xn_lane, '+args
        if op=='load': b=f'return xn::load_{"left_" if types[0][-1]=="0" and sys.argv[3]!="matrix_fast.h" else ""}{types[0][:-1]}(xn_lane, {p[0]}, {p[1]}, {p[2]});'
        elif op=='store':
            args=args.replace('const device uint*','device uint*'); b=f'xn::store_{types[0][:-1]}(xn_lane, {p[0]}, {p[1]}, {p[2]}, {p[3]});'
        elif op=='mul' and sys.argv[3]=='matrix_fast.h':
            q=re.split(r', (?![^<]*>)',args); q[1]='device uint* '+p[0]; args=', '.join(q)
            b=f'return xn::mul_{types[0][:-1]}(xn_lane, {p[0]}, {p[1]}, {p[2]});'
        elif op=='mul': b=f'return xn::mul(xn_lane, {p[0]}, {p[1]}, {p[2]});'
        elif op=='add': b=f'{{ spvUnsafeArray<float, 8> r; for (int i = 0; i < 8; i++) r[i] = {p[0]}[i] + {p[1]}[i]; return r; }}'
        else:
            a,z=types[0][:-1],types[1][:-1]; b=f'return xn::{a}_to_{z}({p[0]});'
        return f'{head}{name}({args})\n{{\n    {b}\n}}'
    t=re.sub(r'((?:spvUnsafeArray<\w+, 8>|void) )(xn_\w+)\(([^\n]*)\)\n\{\n[^}]*\}',body,t)
    k=t.index('\nkernel void'); a,b=t[:k],t[k:]
    b=re.sub(r'\b(xn_(?:load|store|mul|conv|add)_\w+)\(',r'\1(xn_lane, ',b)
    b=re.sub(r'(\[\[threads?_position_in_\w+\]\])\)',r'\1, uint xn_lane [[thread_index_in_simdgroup]])',b,count=1)
    assert 'xn_lane [[' in b
    b=re.sub(r'const device (uint\* )',r'device \1',b)
    if sys.argv[3]=='matrix_fast.h': b=weights(edges(b))
    m=re.search(r'\nstatic inline __attribute__\(\(always_inline\)\)\n[^\n]* xn_',a); a=a[:m.start()]+'\n'+H+a[m.start():]
    return a+b
# Hands the multiplications the place of the weights instead of the loaded weights, and drops those loads.
def weights(b):
    at={}
    def load(m):
        n=m[5]; v=re.fullmatch(r'(_\d+) >> 2u',n)   # the distance of two rows, in words
        if v:
            c=re.search(r'\b'+v[1]+r' = (_\d+)\.(\w);',b); n=re.search(r'\b'+c[1]+r' = uint4\((\d+)u, (\d+)u, (\d+)u, (\d+)u\);',b)['xyzw'.index(c[2])+1]; n=str(int(n)>>2)+'u'
        assert n in ('8u','4u','16u') and (m[3]=='half')==(n=='8u'),m[0]
        at[m[2]]=m[3],m[4],n; return ''
    b=re.sub(r'\n *(spvUnsafeArray<half, 8> )?(_\d+) = xn_load_(half|f8)0_\w+\(xn_lane, (&InitializerBuffer\._m0\[\w+\]), 0u, ([^;]*)\);',load,b)
    tables=set()   # twelve steps gather their weights in a table first: it holds the places as well
    def keep(m):
        if m[3] not in at: return m[0]
        assert at[m[3]][2]!='16u'; tables.add(m[1]); return f'{m[1]}{m[2]}.at = {at[m[3]][1]};'
    b=re.sub(r'\b(_\d+)((?:\[[^\n=;]*\])+)\.m_matrix = CooperativeMatrix\{ (_\d+) \};',keep,b)
    for n in tables:
        b,k=re.subn(r'(\n[^\n;]*)\bAmdWaveMatrix\b([^\n;]* '+n+';)',r'\1xn::Place\2',b); assert k==1,(n,k)
        b=re.sub(r'\n *(?:spvUnsafeArray<half, 8> )?_\d+ = '+n+r'\[[^\n;]*\]\.m_matrix\.m_matrix;','',b)
        b=re.sub(r'(xn_mul_(?:half|f8)0_\w+\(xn_lane, '+n+r'\[[^\n;,]*\])\.m_matrix\.m_matrix, ',r'\1.at, ',b)
        assert not re.search(r'\b'+n+r'\b[^\n;]*?\]\.m_matrix',b.replace(', _',';_')),n
    def mul(m): k,p,n=at[m[3]]; assert k==m[2]; return ('xn::mul_f8_64(xn_lane, ' if n=='16u' else m[1]+'(xn_lane, ')+p+', '
    b=re.sub(r'(xn_mul_(half|f8)0_\w+)\(xn_lane, (_\d+), ',mul,b)
    gone=set(at)   # copies of a load nobody reads any more
    while gone:
        now=set()
        def drop(m):
            if m[3] in gone:
                if m[1]: now.add(m[2])
                return ''
            return m[0]
        b=re.sub(r'\n *(spvUnsafeArray<half, 8> )?(_\d+) = (_\d+);',drop,b); gone=now
    assert 'xn_load_half0' not in b and 'xn_load_f80' not in b
    for n in at: assert not re.search(r'\b'+n+r'\b',b),n
    return b
# The one place where AMD's code looks at which numbers a lane holds: replaced by xn::edge, which knows the turned order.
def edges(b):
    out=[]; at=0
    for m in re.finditer(r'\n( *)do\n\1\{\n( +_\d+ = gl_LocalInvocationID\.x;\n)? +uint (_\d+) = (?:gl_LocalInvocationID\.x|_\d+) % 16u;',b):
        end=re.compile(r'\n'+m[1]+r'\} while\(false\);').search(b,m.end()); x=b[m.start():end.end()]
        assert m.start()>=at
        c=re.search(r'uint2\((_\d+)\.x \+ (?:'+m[3]+r'|\((\d)u \* '+m[3]+r'\)), \1\.y\)',x); base,step=c[1],c[2] or '1'   # 2: every other pixel (the steps that enlarge)
        size=re.search(r'if \(any\(_\d+ >= ([^\n]*)\)\)\n',x)[1]
        depth=re.search(r'if \(\(([^\n]*) % 16u\) == 0u\)\n',x)[1]
        mats=set(re.findall(r'(_\d+(?:\[[^\n=]*\])?)\.m_matrix = ',x)); assert len(mats)==1,mats
        assert f'({base}.z + 16u) > {depth}' in x and x.count('gl_LocalInvocationID')<=2,x
        out+=[b[at:m.start()],'\n'+(m[2] or '')+f'{m[1]}xn::edge(xn_lane, {mats.pop()}.m_matrix, {base}, {size}, {depth}, {step}u);']; at=end.end()
    b=''.join(out)+b[at:]
    left=[l for l in b.split('\n') if 'gl_LocalInvocationID' in l.replace('gl_LocalInvocationID.z','') and not l.startswith('kernel') and not re.fullmatch(r' *(uint3 )?_\d+ = gl_LocalInvocationID(\.x)?;',l)]
    for l in left[:]:   # a copy of which only the group's part is used
        n=re.search(r'int3 (_\d+) = int3\(gl_LocalInvocationID\);',l)
        if n and not re.search(n[1]+r'(?!\.z)\b(?! = )',b): left.remove(l)
    assert not left,left
    return b
for f in sorted(glob.glob(src+'/low/mlfi_4k_pass*.metal'))+sorted(glob.glob(src+'/msl/mlfi_4k_pass*.metal')):
    t=open(f).read(); mat='/low/' in f
    b=os.path.basename(f)
    open(os.path.join(out,b),'w').write(fix(t,mat))
