# Find code in TOTK 1.4.3 main that forms an address (ADRP + ADD/LDR/STR imm) equal to the given main offsets.
import sys, struct
sys.path.insert(0, 'tools')
from nso import Nso
n = Nso('Dump/0100F2C0115B6000/exefs/main')
img = bytes(n.image)
t0, tlen = n.text if isinstance(n.text, tuple) else (0, n.rodata[0] if isinstance(n.rodata, tuple) else 0x2000000)
targets = {int(a, 16) for a in sys.argv[1:]}
def sx(v, b): return v - (1 << b) if v & (1 << (b - 1)) else v
end = t0 + tlen
for pc in range(t0, end, 4):
    w = struct.unpack_from('<I', img, pc)[0]
    if (w & 0x9f000000) != 0x90000000: continue
    rd = w & 31
    imm = sx(((w >> 5) & 0x7ffff) << 2 | ((w >> 29) & 3), 21) << 12
    page = (pc & ~0xfff) + imm
    for k in range(1, 9):
        q = pc + 4 * k
        if q >= end: break
        v = struct.unpack_from('<I', img, q)[0]
        rn = (v >> 5) & 31
        if rn != rd: continue
        off = None
        if (v & 0xff800000) == 0x91000000: off = (v >> 10) & 0xfff  # add imm
        elif (v & 0x3b000000) == 0x39000000:  # ldr/str unsigned imm
            size = v >> 30
            if (v >> 26) & 1: size = size | (((v >> 23) & 1) << 2)
            off = ((v >> 10) & 0xfff) << size
        if off is not None and page + off in targets:
            print(hex(pc), hex(q), hex(page + off))
