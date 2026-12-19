"""How much of the code the title run executes is decompiled: python tools/coverage.py"""
import re, glob, sys
sys.path.insert(0, 'tools'); sys.argv = sys.argv[:1]
import closure as C
E = sorted({int(x, 16) for x in re.findall(r'(?m)^\s*(?:0x)?([0-9a-f]{6,8})\b', open('build/entries_title.txt').read())} & C.S)   # the file also lists jump targets inside functions
n = {e: C.info(e)[0] for e in E}; d = [e for e in E if e in C.dec]
print(f'functions {len(d)} of {len(E)}; instructions {sum(n[e] for e in d)} of {sum(n.values())} ({100*sum(n[e] for e in d)/sum(n.values()):.1f}%); decompiled in all {len(C.dec)}')
