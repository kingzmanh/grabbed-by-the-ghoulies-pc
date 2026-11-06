# Dump XBE header: sections, libraries, entry point, kernel imports
import sys, struct
d = open(sys.argv[1],'rb').read()
assert d[:4]==b'XBEH'
base, = struct.unpack_from('<I',d,0x104)
def u32(o): return struct.unpack_from('<I',d,o)[0]
secs=[]
def va2off(va):
    for va0,vs,ra,rs in secs:
        if va0<=va<va0+rs: return ra+va-va0
    return va-base
for i in range(u32(0x11C)):
    o=u32(0x120)-base+i*56
    fl,va,vs,ra,rs,na=struct.unpack_from('<IIIIII',d,o); secs.append((va,vs,ra,rs))
hdr_size, img_size, img_hdr_size = u32(0x108), u32(0x10C), u32(0x110)
cert = u32(0x118); nsec=u32(0x11C); secaddr=u32(0x120)
entry_enc = u32(0x128); tls=u32(0x12C); stack=u32(0x130)
nlib=u32(0x160); libaddr=u32(0x164); kthunk_enc=u32(0x158)
for name,ek,kk in (('retail',0xA8FC57AB,0x5B6D40B6),('debug',0x94859D4B,0xEFB1F152)):
    e=entry_enc^ek; k=kthunk_enc^kk
    if base <= e < base+img_size: print(f'{name}: entry={e:08X} kthunk={k:08X}'); entry,kth=e,k
print(f'base={base:08X} imgsize={img_size:X} stack={stack:X} tls={tls:08X}')
title = d[va2off(cert)+0xC:va2off(cert)+0xC+80].decode('utf-16le').rstrip('\0')
print('title:', title, 'titleid=%08X'%u32(va2off(cert)+8))
for i in range(nsec):
    o=va2off(secaddr)+i*56
    fl,va,vs,ra,rs,na=struct.unpack_from('<IIIIII',d,o)
    nm=d[va2off(na):va2off(na)+16].split(b'\0')[0].decode()
    print(f'  sec {nm:10s} va={va:08X} vsize={vs:08X} raw={ra:08X} rsize={rs:08X} flags={fl:X}')
for i in range(nlib):
    o=va2off(libaddr)+i*16
    nm=d[o:o+8].split(b'\0')[0].decode(); maj,mn,bld,fl=struct.unpack_from('<HHHH',d,o+8)
    print(f'  lib {nm:10s} {maj}.{mn}.{bld} flags={fl:X}')
o=va2off(kth); imps=[]
while True:
    v=u32(o); 
    if v==0: break
    imps.append(v&0x7FFFFFFF); o+=4
print('kernel imports (%d):'%len(imps), imps)
