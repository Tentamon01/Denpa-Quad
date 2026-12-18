"""Disassemble guest code from an unpacked game: python tools/guestdis.py <game> <hex addr> [instructions] [--callers]
Reads extracted/<game>/code.bin (the game's own code; never committed). Needs capstone."""
import sys, struct, capstone
game, addr = sys.argv[1], int(sys.argv[2], 16)
n = int(sys.argv[3]) if len(sys.argv) > 3 and not sys.argv[3].startswith('-') else 40
d = open(f'extracted/{game}/code.bin', 'rb').read(); base = 0x100000
md = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_ARM); md.skipdata = True
if '--callers' in sys.argv:                                  # every bl/b that targets addr
    for i in md.disasm(d, base):
        if i.mnemonic.startswith(('bl', 'b')) and i.op_str == f'#0x{addr:x}': print(f'{i.address:08x} {i.mnemonic} {i.op_str}')
    sys.exit()
for i in md.disasm(d[addr - base: addr - base + 4 * n], addr): print(f'{i.address:08x} {i.mnemonic} {i.op_str}')
