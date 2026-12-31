# Lists and writes the shader programs held in AMD's two frame generation files.
import struct,sys,hashlib,os
src,out=sys.argv[1],sys.argv[2]
d=open(src,'rb').read(); os.makedirs(out,exist_ok=True)
n=0;seen={}
def put(off,b,ext):
    global n
    h=hashlib.sha256(b).hexdigest()[:12]
    if h in seen: return
    seen[h]=off;n+=1
    open(f'{out}/{off:08x}-{h}.{ext}','wb').write(b)
i=0
while (i:=d.find(b'DXBC',i))>=0:
    if i+32<=len(d):
        size,parts=struct.unpack_from('<II',d,i+24)
        if 32<size<=len(d)-i and parts<32: put(i,d[i:i+size],'dxil')
    i+=4
i=0
while 0<=(i:=d.find(b'\x03\x02\x23\x07',i))<=len(d)-8:
    ver=struct.unpack_from('<I',d,i+4)[0]
    if ver>>16==1 and i%4==0:
        j=i+20
        while j+4<=len(d):
            w=struct.unpack_from('<I',d,j)[0]; wc,op=w>>16,w&0xffff
            if wc==0 or op>7000: break
            j+=wc*4
            if op==56:
                if j+4>len(d): break
                nx=struct.unpack_from('<I',d,j)[0]
                if (nx&0xffff)!=54: break
        if j<=len(d): put(i,d[i:j],'spv')
    i+=4
print(src,n,'programs')
