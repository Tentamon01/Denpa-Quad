"""Disassembles the whole program of a game once and keeps the result for the other tools: python tools/mkins.py [game]  -> build/g<game>ins.pkl"""
import capstone, os, pickle, sys
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__))); import limit; limit.apply()
game = sys.argv[1] if len(sys.argv) > 1 else '1'
md = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_ARM); md.skipdata = True
ins = [(i.address, i.mnemonic, i.op_str) for i in md.disasm(open(f'extracted/{game}/code.bin', 'rb').read(), 0x100000)]
pickle.dump(ins, open(f'build/g{game}ins.pkl', 'wb')); print(len(ins), 'instructions')
