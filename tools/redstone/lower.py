# Turns AMD's matrix instructions (16x16, spread over 32 lanes, 8 numbers each) into plain
# arrays and calls to placeholder functions, so that SPIRV-Cross can write Metal text.
# The placeholders get their bodies in to_msl.py.
import re,sys
def lower(t):
    L=t.splitlines(); types={}; f8=None
    for l in L:
        m=re.match(r'\s*(%\S+) = OpTypeFloat 8 ',l)
        if m: f8=m.group(1)
        m=re.match(r'\s*(%\S+) = OpTypeCooperativeMatrixKHR (\S+) \S+ \S+ \S+ %uint_(\d)',l)
        if m: types[m.group(1)]=('f8' if m.group(2)==f8 else m.group(2)[1:],m.group(3))
    if not types: return None
    half=(re.search(r'(%\S+) = OpTypeFloat 16\s*$',t,re.M) or [0,'%xhalf'])[1]
    void=re.search(r'(%\S+) = OpTypeVoid',t)[1]
    funcs={};out=[]
    nm=lambda T:'%s%s'%types[T]
    def fn(name,ret,args):
        k=name+'__'+'_'.join(a.strip('%') for a in args)
        funcs.setdefault((name,ret,tuple(args)),'%xn_'+re.sub(r'\W','_',k)); return funcs[(name,ret,tuple(args))]
    n=0; caps=('Float8CooperativeMatrixEXT','CooperativeMatrixKHR','CooperativeMatrixConversionsNV','Float8EXT')
    # result types of all ids
    rt=dict(re.findall(r'^\s*(%\S+) = Op\w+ (%\S+)',t,re.M))
    need=[]
    for l in L:
        s=l.split()
        if not s: continue
        if s[0]=='OpCapability' and s[1] in caps: continue
        if s[0]=='OpExtension' and ('float8' in l or 'cooperative' in l): continue
        if '= OpTypeFloat 8 ' in l: continue
        if '= OpTypeCooperativeMatrixKHR' in l:
            T=s[0]; e='%float' if types[T][0]=='float' else half
            if e=='%xhalf' and '%xhalf' not in need: need.append('%xhalf'); out.append('%xhalf = OpTypeFloat 16')
            out.append(f'{T} = OpTypeArray {e} %uint_8'); continue
        if 'OpCooperativeMatrixLengthKHR' in l:
            out.append(f'{s[0]} = OpCopyObject {s[3]} %uint_8'); continue
        if 'OpCooperativeMatrixLoadKHR' in l:
            T,p,lay,st=s[3],s[4],s[5],s[6]
            f=fn('load_'+nm(T),T,[rt[p],rt.get(lay,'%uint'),rt.get(st,'%uint')]); out.append(f'{s[0]} = OpFunctionCall {T} {f} {p} {lay} {st}'); continue
        if s[0]=='OpCooperativeMatrixStoreKHR':
            p,v,lay,st=s[1:5]; f=fn('store_'+nm(rt[v]),void,[rt[p],rt[v],rt.get(lay,'%uint'),rt.get(st,'%uint')]); n+=1
            out.append(f'%xc{n} = OpFunctionCall {void} {f} {p} {v} {lay} {st}'); continue
        if 'OpCooperativeMatrixMulAddKHR' in l:
            T=s[3];a=s[4:7]; f=fn('mul_'+'_'.join(nm(rt[x]) for x in a),T,[rt[x] for x in a]); out.append(f'{s[0]} = OpFunctionCall {T} {f} '+' '.join(a)); continue
        if '=' in l and len(s)>3 and s[3] in types:
            T=s[3]; op=s[2]
            if op=='OpFConvert': f=fn(f'conv_{nm(rt[s[4]])}_to_{nm(T)}',T,[rt[s[4]]]); out.append(f'{s[0]} = OpFunctionCall {T} {f} {s[4]}'); continue
            if op=='OpFAdd': f=fn('add_'+nm(T),T,[rt[s[4]],rt[s[5]]]); out.append(f'{s[0]} = OpFunctionCall {T} {f} {s[4]} {s[5]}'); continue
            if op=='OpCompositeConstruct': out.append(f'{s[0]} = OpCompositeConstruct {T} '+' '.join([s[4]]*8)); continue
            if op not in('OpCompositeExtract','OpLoad','OpUndef','OpTypeFunction','OpTypeStruct','OpPhi'): raise SystemExit('unknown '+l)
        if s[0]=='OpMemoryModel': l='OpMemoryModel Logical GLSL450'
        if s[0]=='OpCapability' and s[1]=='VulkanMemoryModel': continue
        out.append(l)
    # drop memory-model operands that only the Vulkan model knows
    out=[re.sub(r' (NonPrivatePointer|MakePointerAvailable|MakePointerVisible)(\|(NonPrivatePointer|MakePointerAvailable|MakePointerVisible))*( %\S+)*$','',l) if re.search('OpLoad|OpStore',l) else l for l in out]
    defs=[];ftypes=[];i=0
    names=[]
    for (name,ret,args),f in funcs.items():
        i+=1; ftypes.append(f'%xft{i} = OpTypeFunction {ret} '+' '.join(args)); names.append(f'OpName {f} "{f[1:]}"')
        d=[f'{f} = OpFunction {ret} DontInline %xft{i}']+[f'%xp{i}_{j} = OpFunctionParameter {a}' for j,a in enumerate(args)]+[f'%xl{i} = OpLabel']
        d+=['OpReturn'] if ret==void else [f'%xu{i} = OpUndef {ret}',f'OpReturnValue %xu{i}']
        defs+=d+['OpFunctionEnd']
    k=next(i for i,l in enumerate(out) if '= OpFunction ' in l)
    seen={re.sub(r'^\s*\S+ = ','',l).strip():l.split()[0] for l in out if '= OpTypeFunction' in l}
    fix={}
    ft2=[]
    for l in ftypes:
        body=l.split(' = ',1)[1]
        if body in seen: fix[l.split()[0]]=seen[body]
        else: seen[body]=l.split()[0]; ft2.append(l)
    defs=[re.sub(r'%xft\d+$',lambda m:fix.get(m[0],m[0]),l) for l in defs]
    e=next(i for i,l in enumerate(out) if 'OpName' in l or 'OpDecorate' in l)
    if not re.search(r'%uint_8 = ',t):
        a=next(i for i,l in enumerate(out) if '= OpTypeInt 32 0' in l); out.insert(a+1,'%uint_8 = OpConstant %uint 8'); k+=1
    else: # move the constant and the element types in front of the arrays
        c=[i for i,l in enumerate(out) if re.match(r'\s*%uint_8 = ',l)][0]; x=out.pop(c)
        a=next(i for i,l in enumerate(out) if '= OpTypeInt 32 0' in l); out.insert(a+1,x)
    # the element types have to stand in front of the arrays made of them
    for pat in (r'\s*%\S+ = OpTypeFloat 16\s*$',r'\s*%float = OpTypeFloat 32\s*$'):
        c=[i for i,l in enumerate(out) if re.match(pat,l)]
        if c:
            x=out.pop(c[0]); a=next(i for i,l in enumerate(out) if '= OpTypeInt 32 0' in l); out.insert(a,x)
    out=out[:e]+names+out[e:k]+ft2+out[k:]+defs
    return '\n'.join(out)+'\n'
if __name__=='__main__':
    src,dst=sys.argv[1:3]
    r=lower(open(src).read())
    if r is None: sys.exit(3)
    open(dst,'w').write(r)
