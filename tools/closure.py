"""Undecompiled call closure of functions: python tools/closure.py <hex addr> ...  (uses build/g1ins.pkl, decomp/src/game1)"""
import pickle,bisect,re,glob,sys,os
sys.path.insert(0,'tools'); import limit; limit.apply()
ins=pickle.load(open('build/g1ins.pkl','rb')); addr=[a for a,_,_ in ins]
starts=sorted({int(o[1:],16) for a,m,o in ins if (m=='bl' or (len(m)==4 and m.startswith('bl'))) and o.startswith('#')}); S=set(starts)
dec=set()
for p in glob.glob('decomp/src/game1/*.cpp'):
    for m in re.finditer(r'GFUNC(?:_R5)?\(0x([0-9a-f]+)',open(p,encoding='utf-8').read()): dec.add(int(m.group(1),16))
def info(f):
    i=bisect.bisect_left(addr,f); n=bisect.bisect_right(starts,f); end=starts[n] if n<len(starts) else f+0x400
    body=ins[i:bisect.bisect_left(addr,end)]
    return len(body),sorted({int(o[1:],16) for a,m,o in body if (m=='bl' or (len(m)==4 and m.startswith('bl')) or m.startswith('b') and not m.startswith(('bx','bic','bfi','bfc','bkpt','blx'))) and o.startswith('#') and int(o[1:],16) in S})
def closure(f):
    seen={}; todo=[f]
    while todo:
        x=todo.pop()
        if x in seen or x in dec: continue
        n,c=info(x); seen[x]=n; todo+=c
    return seen
if __name__=='__main__':
    for h in sys.argv[1:]:
        f=int(h,16); c=closure(f); print(f"{f:06x}: {len(c)} functions, {sum(c.values())} insns")
