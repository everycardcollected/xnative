# pick.py vk picked: finds the network's 191 steps among AMD's programs by name, writes their text and a list "name file".
# pick.py --tables picked live: adds the size of each step's group to AMD's tables (WxH.table -> WxH.bin, exec_redstone.m Table).
import glob,re,os,struct,subprocess,sys
if sys.argv[1]=='--tables':
    src,live=sys.argv[2:4]; loc=b''
    for i in range(191):
        t=open(f'{src}/mlfi_4k_pass{i}.txt').read(); loc+=struct.pack('<4I',*map(int,re.search(r'LocalSize (\d+) (\d+) (\d+)',t).groups()),0)
    for f in glob.glob(live+'/*.table'):
        d=open(f,'rb').read(); assert len(d)==(92+191)*16
        open(f[:-6]+'.bin','wb').write(d+loc); os.remove(f)
    sys.exit()
src,out=sys.argv[1:3]; os.makedirs(out,exist_ok=True); got={}
for f in sorted(glob.glob(src+'/*.spv')):
    if b'mlfi_4k_pass' not in open(f,'rb').read(): continue
    t=subprocess.run(['spirv-dis','--no-color',f],capture_output=True,text=True,check=True).stdout
    m=re.search(r'OpEntryPoint GLCompute %\S+ "(mlfi_4k_pass\d+)"',t)
    if m: got[m[1]]=f; open(f'{out}/{m[1]}.txt','w').write(t)
assert len(got)==191,len(got)
open(out+'/list.txt','w').write(''.join(f'{k} {v}\n' for k,v in got.items()))
