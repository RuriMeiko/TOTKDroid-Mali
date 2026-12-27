import sys
sys.path.insert(0, 'tools')
from nso import Nso
import capstone
n = Nso('Dump/0100F2C0115B6000/exefs/main'); img = bytes(n.image)
md = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
pats = sys.argv[2].split('|')
for line in open(sys.argv[1]):
    pc = int(line.split()[0], 16)
    ins = list(md.disasm(img[pc:pc + 4 * int(sys.argv[3])], pc))
    hits = [f'{i.address:x}: {i.mnemonic} {i.op_str}' for i in ins if any(p in f'{i.mnemonic} {i.op_str}' for p in pats)]
    if hits: print(hex(pc), ' | '.join(hits[:6]))
