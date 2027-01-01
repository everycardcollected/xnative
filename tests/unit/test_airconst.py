"""test_airconst.py: airconst.h on small libraries made here with Apple's tools: the same pointers and reads as constmem.h finds in the text, the same text after it, and nothing where nothing may change."""
import os,re,subprocess,sys,tempfile
C='src/gpuc/compile/'; CC=['clang','-O1','-g','-Wall','-Wextra','-Werror','-Wno-unused-function','-Wno-unused-variable','-Wno-unused-parameter','-fsanitize=address,undefined','-fno-sanitize-recover=all']
HEAD='''target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-macosx26.0.0"
define void @main0(i8 addrspace(2)* %t, i32 addrspace(1)* %out, i32 %i) {
'''
TAIL='''  ret void
}
!air.kernel = !{!0}
!air.version = !{!5}
!air.language_version = !{!6}
!0 = !{void (i8 addrspace(2)*, i32 addrspace(1)*, i32)* @main0, !1, !2}
!1 = !{}
!2 = !{!3, !4, !7}
!3 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4096, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"T", !"air.arg_name", !"t"}
!4 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"o"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"i"}
!5 = !{i32 2, i32 8, i32 0}
!6 = !{!"Metal", i32 4, i32 0, i32 0}
'''
def entry(at): return f'  %e = getelementptr i8, i8 addrspace(2)* %t, i64 {at}\n  %c = bitcast i8 addrspace(2)* %e to i32 addrspace(1)* addrspace(2)*\n'
P=entry(48)+'  %p = load i32 addrspace(1)*, i32 addrspace(1)* addrspace(2)* %c, align 8\n'
S='  store i32 %v, i32 addrspace(1)* %out, align 4\n'
R='  %g = getelementptr inbounds i32, i32 addrspace(1)* %p, i64 3\n  %v = load i32, i32 addrspace(1)* %g, align 4\n'
def dyn(start,step=24,extra=None):
    x='%m' if extra is None else '%a'
    return (f'  %w = getelementptr i8, i8 addrspace(2)* %t, i64 {start}\n  %wc = bitcast i8 addrspace(2)* %w to i32 addrspace(2)*\n  %h = load i32, i32 addrspace(2)* %wc, align 4\n  %m = mul i32 %h, {step}\n'
      +('' if extra is None else f'  %a = add i32 %m, {extra}\n')+f'  %s = sext i32 {x} to i64\n  %e = getelementptr i8, i8 addrspace(2)* %t, i64 %s\n  %c = bitcast i8 addrspace(2)* %e to i32 addrspace(1)* addrspace(2)*\n  %p = load i32 addrspace(1)*, i32 addrspace(1)* addrspace(2)* %c, align 8\n')
YES={'two reads':P+R+'  %u = load i32, i32 addrspace(1)* %p, align 4\n  %z = add i32 %u, %v\n'+S.replace('%v,','%z,'),
 'through casts':P+'  %b = bitcast i32 addrspace(1)* %p to <4 x float> addrspace(1)*\n  %g = getelementptr <4 x float>, <4 x float> addrspace(1)* %b, i64 2, i64 1\n  %q = load float, float addrspace(1)* %g, align 4\n  %v = bitcast float %q to i32\n'+S,
 'the own start and a step':dyn(428,24,48)+R+S,
 'two pointers from one place':P+R+'  %p2 = load i32 addrspace(1)*, i32 addrspace(1)* addrspace(2)* %c, align 8\n  %v2 = load i32, i32 addrspace(1)* %p2, align 4\n  %z = xor i32 %v, %v2\n'+S.replace('%v,','%z,'),
 'one stays, one goes':P+R+entry(24).replace('%e','%e2').replace('%c','%c2')+'  %p2 = load i32 addrspace(1)*, i32 addrspace(1)* addrspace(2)* %c2, align 8\n  %v2 = load i32, i32 addrspace(1)* %p2, align 4\n  %z = xor i32 %v, %v2\n'+S.replace('%v,','%z,')}
NO={'the own start, an entry of another kind':dyn(428)+R+S,'another kind':P.replace('48','24')+R+S,'inside an entry':P.replace('48','52')+R+S,'behind the last':P.replace('48','240')+R+S,'another word than the start':dyn(424,24,48)+R+S,'another step':dyn(428,40,48)+R+S,'a step inside an entry':dyn(428,24,52)+R+S,
 'a store':P+'  store i32 1, i32 addrspace(1)* %p, align 4\n','a store behind a step':P+R+S+'  store i32 1, i32 addrspace(1)* %g, align 4\n','the pointer is stored':P+R+S+'  %oo = ptrtoint i32 addrspace(1)* %p to i32\n  store i32 %oo, i32 addrspace(1)* %out, align 4\n',
 'a place from run time':P+'  %g = getelementptr i32, i32 addrspace(1)* %p, i32 %i\n  %v = load i32, i32 addrspace(1)* %g, align 4\n'+S,'volatile':P+'  %v = load volatile i32, i32 addrspace(1)* %p, align 4\n'+S,'atomic':P+'  %v = load atomic i32, i32 addrspace(1)* %p monotonic, align 4\n'+S,
 'a choice':P+'  %q = icmp eq i32 %i, 0\n  %g = select i1 %q, i32 addrspace(1)* %p, i32 addrspace(1)* %out\n  %v = load i32, i32 addrspace(1)* %g, align 4\n'+S,'a comparison':P+R+S+'  %q = icmp eq i32 addrspace(1)* %p, null\n  %k = zext i1 %q to i32\n  store i32 %k, i32 addrspace(1)* %out, align 4\n','nobody reads it':P}
# the cast serves a pointer that must stay as well: constmem.h makes a cast of its own, airconst.h leaves both
LESS={'a place cast for two':P+R+S+'  %p2 = load volatile i32 addrspace(1)*, i32 addrspace(1)* addrspace(2)* %c, align 8\n  store i32 2, i32 addrspace(1)* %p2, align 4\n'}
def sh(*a): return subprocess.run(a,capture_output=True,text=True,errors='replace')
def fold(t):   # constmem.h's own casts, taken together with the one before them; names as numbers
    body=t[t.index('define '):]; out=[]; new={}
    for m in re.finditer(r'  %cm\.(\d+) = bitcast .* (%[\w.]+) to (.*)\n',body): new[m[2]]=(m[1],m[3])
    for l in body.split('\n'):
        if re.match(r'  %cm\.',l): continue
        m=re.match(r'  (%[\w.]+) = bitcast (.*) to .*',l)
        if m and m[1] in new: l=f'  {m[1]} = bitcast {m[2]} to {new[m[1]][1]}'
        out.append(l)
    b=re.sub(r'%cm\.(\d+)',lambda m:next(k for k,x in new.items() if x[0]==m[1]),'\n'.join(out)); n={}
    return re.sub(r'%(?!struct\.|class\.|union\.)([\w.$-]+)',lambda m:'%'+str(n.setdefault(m[1],len(n))),b[:b.index('\n}')])
def main():
    bad=[]; planted=0
    with tempfile.TemporaryDirectory(dir=os.path.dirname(os.path.abspath(__file__))) as d:
        def build(h,to): 
            r=sh(*CC,'-std=c2x','-I'+os.path.dirname(h),'-I'+C,'tests/unit/test_airconst.c','-o',to)
            if r.returncode: print(r.stderr[:2000]); sys.exit(1)
        build(C+'airconst.h',d+'/t'); r=sh(*CC,'-std=gnu11','tests/unit/test_constmem.c','-o',d+'/c')
        if r.returncode: print(r.stderr[:2000]); sys.exit(1)
        libs={}
        for i,(k,b) in enumerate({**YES,**NO,**LESS}.items()):
            f=f'{d}/{i}'; open(f+'.ll','w').write(HEAD+b+TAIL); r=sh('xcrun','metal-as',f+'.ll','-o',f+'.air'); r2=sh('xcrun','metallib',f+'.air','-o',f+'.lib')
            if r.returncode or r2.returncode: print('FAIL the test itself:',k,r.stderr[:300],r2.stderr[:300]); sys.exit(1)
            libs[k]=f; open(f+'.txt','w').write(sh('xcrun','metal-objdump','-d',f+'.lib').stdout)
        def check(prog,quick):
            w=[]
            for k,f in libs.items():
                if os.path.exists(f+'.new'): os.remove(f+'.new')
                r=sh(prog,f+'.lib','ddcd',f+'.new',*([] if quick else ['broken'])); got=r.stdout.split(',')[0].strip()
                if r.returncode: w.append(k+': '+r.stderr[:300]); continue
                t=sh(d+'/c',f+'.txt','1,1,0,1').stdout.strip()
                if k in YES:
                    if got!=t or not os.path.exists(f+'.new'): w.append(f'{k}: {got}, constmem.h {t}'); continue
                    x=sh('xcrun','metal-objdump','-d',f+'.new').stdout
                    if 'define ' not in x: w.append(k+': Apple\'s reader refuses it'); continue
                    x,y=fold(x),fold(open(f+'.txt.const').read())
                    if x!=y: w.append(f'{k}: another text: '+str([(p,q) for p,q in zip(x.split(chr(10)),y.split(chr(10))) if p!=q][:2]))
                elif got!='pointers 0 reads 0' or 'CHANGED' in r.stdout or os.path.exists(f+'.new'): w.append(f'{k}: {got}, wanted none')
                elif k in NO and t!=got: w.append(f'{k}: constmem.h {t}')
            return w
        bad+=check(d+'/t',False)
        s=open(C+'airconst.h').read()
        for a,b in (('!kinds[e]','kinds[e] > 9u'),('off % 24u || ',''),('x != 24u','0'),('x != 428u','0'),('if (q->nt != 4u || q->t[3].v) return 0;',''),('if (!aConNumber(k, (uint32_t)q->t[j].v, &x)) return 0;',';'),("else return 0;\n    if (mark[i])","else continue;\n    if (mark[i])"),
                    ('if (!all) for','if (!all && 0) for'),('++*pointers; *reads','*pointers += 2; *reads'),('  aConFinish(&c);',' '),('p[2] = {aCutTy(&c, (uint32_t)k.in[i]->t[1].v)->op[0], 2}','p[2] = {aCutTy(&c, (uint32_t)k.in[i]->t[1].v)->op[0], 1}')):
            if s.count(a)!=1: bad.append('fault not planted: '+a); continue
            os.makedirs(d+'/p',exist_ok=True); open(d+'/p/airconst.h','w').write(s.replace(a,b).replace('"aircut.h"','"'+os.path.abspath(C+'aircut.h')+'"')); build(d+'/p/airconst.h',d+'/tp'); planted+=1
            if not check(d+'/tp',True): bad.append('fault not noticed: '+a)
    for b in bad: print('FAIL',b)
    print(f'test_airconst: {len(YES)+len(NO)+len(LESS)} libraries, {planted} planted faults:','FAIL' if bad else 'PASS'); sys.exit(bool(bad))
if __name__=='__main__': main()
