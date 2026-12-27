import sys, struct
sys.path.insert(0, 'tools')
from nso import Nso
import capstone
n = Nso('Dump/0100F2C0115B6000/exefs/main')
img = bytes(n.image)
rel = {}
try:
    for r in n.relocs:
        rel[r[0]] = r
except Exception as e:
    print('relocs', e)
def q(a):
    v = struct.unpack_from('<Q', img, a)[0]
    if v == 0 and a in rel: return rel[a][-1]
    return v
vt = int(sys.argv[1], 16); cnt = int(sys.argv[2]); pat = sys.argv[3] if len(sys.argv) > 3 else None
md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
for i in range(cnt):
    f = q(vt + 8 * i)
    if not (0 < f < n.text[1]): print(i, hex(f), '(not code)'); continue
    lines = []
    for ins in md.disasm(img[f:f + 0x600], f):
        lines.append(f'  {ins.address:x}: {ins.mnemonic} {ins.op_str}')
        if ins.mnemonic == 'ret' or (ins.mnemonic == 'b' and len(lines) > 2): break
    hit = [l for l in lines if pat and pat in l]
    print(i, hex(f), len(lines), 'ins', ('HIT ' + ' | '.join(hit[:4])) if hit else '')
