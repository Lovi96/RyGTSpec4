"""sweepsum.py [id...]: for each run of sweep/: pictures a second while shaders load and once they are there, the card's load, warnings"""
import sys, re, glob, os
D='C:/gt7-collect/tour/sweep/'
def run(i):
    L=open(D+i+'.err',errors='replace').read().split('\n'); sec=[]; k=None
    for n,l in enumerate(L): # one entry a second: pictures, (compiled, loaded, left out) or None
        if 'GT7 race starts' in l: k=len(sec)
        m=re.search(r'pictures in each second:([\d ]+)',l)
        if m:
            p=[int(x) for x in m[1].split()]; s=[None]*len(p)
            for q in L[n+1:n+3]:
                w=re.search(r'left out:(.*)',q)
                if w and 'each second' in q: s=[tuple(int(v) for v in x.split('/')) if '/' in x else None for x in w[1].split()][:len(p)]
            s+= [None]*(len(p)-len(s)); sec+=list(zip(p,s))
    if k is None: return None
    r=sec[k:]; st=next((j for j,(p,_) in enumerate(r) if p>=30 and all(q[0]>=30 for q in r[j:j+4])),len(r)); r=r[st:]
    hooked=any('compiled/from the store' in l for l in L)
    last=max([j for j,(p,s) in enumerate(r) if s and (s[0] or s[2]>5)],default=-1)
    a=[p for p,_ in r[:last+1]]; b=[p for p,_ in r[last+1:]]
    g=[[float(x) for x in l.split(',')] for l in open(D+i+'.gpu') if l.count(',')==2] if os.path.exists(D+i+'.gpu') else []; g=g[-20:]
    f=lambda v:'%3ds mean %4.1f least %2d'%(len(v),sum(v)/len(v),min(v)) if v else '-'
    warn=[w for w in ('device was lost','FATAL','did not finish') if any(w in l for l in L)]
    lo=sum(p<85 for p in b)
    return '%-12s %s loading: %-24s settled: %-24s below 85: %2ds  new %4d  card %s %s'%(i,'' if hooked else '(no hook)',f(a),f(b),lo,sum(s[0] for _,s in r if s),'%.0f %% %.0f W %.1f GB'%(sum(x[0] for x in g)/len(g),sum(x[1] for x in g)/len(g),max(x[2] for x in g)/1000) if g else '-',' '.join(warn))
ids=sys.argv[1:] or sorted((os.path.basename(f)[:-4] for f in glob.glob(D+'*.err')),key=lambda i:os.path.getmtime(D+i+'.err'))
for i in ids: print(run(i) or i+' no race')
