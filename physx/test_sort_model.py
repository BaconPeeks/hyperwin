# Lockstep (lowest instruction first) model of one 32-lane warp, for the instructions radixSortSingleWarp
# uses. Runs the real kernel body from a user's own PTX and compares it with a stable sort.
import re,sys,random,glob
def parse(path):
    t=open(path).read()
    m=re.search(r'\.entry\s+([\w$]*radixSortSingleWarp[\w$]*)\s*\([^)]*\)[^{]*\{',t)
    if not m: return None
    body=t[m.end():t.index('\n}',m.end())]
    shared={}; off=0
    for name,size in re.findall(r'\.shared\s+\.align\s+\d+\s+\.b8\s+([\w$]+)\[(\d+)\]',body):
        shared[name]=off; off+=int(size)
    code=[]; labels={}
    for line in body.split('\n'):
        line=line.strip()
        if not line or line.startswith(('.reg','.shared')): continue
        lm=re.match(r'^([\w$]+):\s*$',line)
        if lm: labels[lm[1]]=len(code); continue
        g=re.match(r'^@(!?)(%\w+)\s+(.*)$',line)
        guard=(g[2],bool(g[1])) if g else None
        if g: line=g[3]
        op,_,rest=line.rstrip(';').partition('\t') if '\t' in line else line.rstrip(';').partition(' ')
        args=[a.strip() for a in rest.split(',')] if rest else []
        code.append((guard,op,args))
    return code,labels,shared
def run(prog,keys,values,block):
    code,labels,shared=prog
    n=len(keys); mem={'k':list(keys),'v':list(values)}; sh=[0]*128
    regs=[{} for _ in range(block)]; pc=[0]*block
    params={'_param_0':('k',0),'_param_1':('v',0),'_param_2':n}
    def val(t,a):
        if a=='%tid.x': return t
        if a.startswith('%'): return regs[t].get(a,0)
        if a in shared: return ('s',shared[a])
        return int(a,0)
    def add(a,b):
        if isinstance(a,tuple): return (a[0],a[1]+b)
        if isinstance(b,tuple): return (b[0],b[1]+a)
        return (a+b)&0xffffffff
    def addr(t,a):
        a=a.strip('[]'); base,_,off=a.partition('+')
        return add(val(t,base),int(off or 0))
    steps=0
    while any(p<len(code) for p in pc):
        i=min(pc); lanes=[t for t in range(block) if pc[t]==i]; guard,op,args=code[i]
        steps+=1; assert steps<100000
        on=[t for t in lanes if guard is None or bool(regs[t].get(guard[0],0))!=guard[1]]
        nxt={t:i+1 for t in lanes}
        base=op.split('.')[0]
        if base=='bra':
            for t in on: nxt[t]=labels[args[0]]
        elif base=='ret':
            for t in on: nxt[t]=len(code)
        elif base=='ld':
            if '.param' in op:
                for t in on: regs[t][args[0]]=params[[k for k in params if k in args[1]][0]]
            else:
                got=[]
                for t in on:
                    s,o=addr(t,args[1]); got.append(sh[o//4] if s=='s' else mem[s][o//4])
                for t,g in zip(on,got): regs[t][args[0]]=g
        elif base=='st':
            for t in on:
                s,o=addr(t,args[0]); v=val(t,args[1])
                if s=='s': sh[o//4]=v
                else: mem[s][o//4]=v
        elif base in ('mov','cvta','cvt'):
            for t in on: regs[t][args[0]]=val(t,args[1])
        elif base=='add':
            for t in on: regs[t][args[0]]=add(val(t,args[1]),val(t,args[2]))
        elif base=='shl':
            for t in on: regs[t][args[0]]=(val(t,args[1])<<val(t,args[2]))&0xffffffff
        elif base=='and':
            for t in on: regs[t][args[0]]=int(bool(val(t,args[1])) and bool(val(t,args[2])))
        elif base=='setp':
            c=op.split('.')[1]; f={'lt':int.__lt__,'le':int.__le__,'gt':int.__gt__,'ge':int.__ge__,'eq':int.__eq__,'ne':int.__ne__}[c]
            for t in on: regs[t][args[0]]=int(f(val(t,args[1]),val(t,args[2])))
        else: raise SystemExit('unmodelled '+op)
        for t in lanes: pc[t]=nxt[t]
    return mem['k'],mem['v']
def trials(count):
    random.seed(1)
    for c in range(count):
        n=1+c%32
        span=[2,4,17,1<<32][c//32%4]
        keys=[random.randrange(span) for _ in range(n)]
        yield keys,[1000+i for i in range(n)]
for path in sys.argv[1:]:
    p=parse(path)
    if not p: continue
    wrong=total=0
    for keys,values in trials(1280):
        want=sorted(zip(keys,values),key=lambda kv:kv[0])
        k,v=run(p,keys,values,len(keys))
        total+=1; wrong+= list(zip(k,v))!=want
    print(path.split('ptx/')[-1],"wrong",wrong,"of",total)
