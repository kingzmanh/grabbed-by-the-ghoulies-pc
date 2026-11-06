# Map direct calls/jmps from game .text into XDK library sections, annotate with known symbols
import sys, struct, collections, re
d=open(sys.argv[1],'rb').read(); symf=sys.argv[2]
u32=lambda o: struct.unpack_from('<I',d,o)[0]
base=u32(0x104); secs=[]
for i in range(u32(0x11C)):
    o=u32(0x120)-base+i*56
    fl,va,vs,ra,rs,na=struct.unpack_from('<IIIIII',d,o)
    secs.append((d[na-base:na-base+16].split(b'\0')[0].decode(),va,vs,ra,rs))
def secof(a):
    for n,va,vs,ra,rs in secs:
        if va<=a<va+vs: return n
sym={}
for l in open(symf):
    m=re.match(r'(\S+) = 0x([0-9a-f]+)',l)
    if m: sym[int(m.group(2),16)]=m.group(1)
LIB={'D3D','D3DX','XGRPH','DSOUND','XACTENG','XPP','WMADEC'}
n,va,vs,ra,rs=secs[0]
code=d[ra:ra+rs]; tgt=collections.Counter()
for i in range(len(code)-5):
    if code[i] in (0xE8,0xE9):
        t=(va+i+5+struct.unpack_from('<i',code,i+1)[0])&0xFFFFFFFF
        s=secof(t)
        if s in LIB: tgt[t]+=1
named=0
rows=[]
for t,c in sorted(tgt.items()):
    if c<2 and t not in sym: continue  # likely false positive from data
    nm=sym.get(t,'?'); named+= nm!='?'
    rows.append(f'{t:08X} {secof(t):8s} {c:4d} {nm}')
print('\n'.join(rows)); print(f'# {len(rows)} targets, {named} named', file=sys.stderr)
