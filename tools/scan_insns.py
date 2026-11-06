# Linear-sweep scan of XBE code sections for fs: accesses, privileged and port/IO instructions, hardware addresses
import sys, struct, collections, capstone
d=open(sys.argv[1],'rb').read()
u32=lambda o: struct.unpack_from('<I',d,o)[0]
base=u32(0x104)
md=capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32); md.skipdata=True
PRIV={'cli','sti','hlt','in','out','insb','insd','outsb','outsd','wbinvd','invd','rdmsr','wrmsr','lgdt','lidt','sgdt','sidt','invlpg','iretd','cpuid','rdtsc','int','int3','into','ud2','lldt','ltr'}
for i in range(u32(0x11C)):
    o=u32(0x120)-base+i*56
    fl,va,vs,ra,rs,na=struct.unpack_from('<IIIIII',d,o)
    nm=d[u32(o+20)-base:][:16].split(b'\0')[0].decode() if False else None
    nmoff=na-base
    # name pointer is a VA inside header -> header is mapped 1:1
    nm=d[nmoff:nmoff+16].split(b'\0')[0].decode()
    if not fl & 4: continue  # executable flag
    fs=collections.Counter(); priv=collections.Counter(); hw=collections.Counter(); ex={}
    for ins in md.disasm(d[ra:ra+rs], va):
        if ins.mnemonic=='.byte': continue
        s=ins.op_str
        if 'fs:' in s:
            k=ins.mnemonic+' '+s; fs[k]+=1; ex.setdefault(k,ins.address)
        if ins.mnemonic in PRIV: priv[ins.mnemonic]+=1; ex.setdefault(ins.mnemonic,ins.address)
        for tok in ('0xfd0','0xfe8','0xfec','0xfef','0xff0'):
            if tok in s: hw[s]+=1; ex.setdefault(s,ins.address)
    print(f'== {nm} va={va:08X} size={rs:X}')
    for k,c in fs.most_common(): print(f'   fs  {c:5d}  {k}   @{ex[k]:08X}')
    for k,c in priv.most_common(): print(f'   prv {c:5d}  {k}   @{ex[k]:08X}')
    for k,c in hw.most_common(12): print(f'   hw  {c:5d}  {k}   @{ex[k]:08X}')
