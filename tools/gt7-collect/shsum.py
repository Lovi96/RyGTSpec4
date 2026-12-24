"""shsum.py <err log>: shaders built/loaded/draws left out from the race's start on, and by when 90 % were built"""
import re,sys
s=open(sys.argv[1],errors='ignore').read(); i=s.find('race starts'); pre=s[:i]; s=s[i:] if i>=0 else ''
def rows(t):
    o=[]
    for l in re.findall(r'shaders in each second, compiled/from the store/draws left out: ([^\n]*)',t):
        for c in l.split(): o.append((0,0,0) if c=='-' else tuple(int(x) for x in c.split('/')) if re.fullmatch(r'\d+/\d+/\d+',c) else (0,0,0))
    return o
r=rows(s); c=sum(x[0] for x in r); k=0; t=0
for t,x in enumerate(r):
    k+=x[0]
    if k>=.9*c: break
p=rows(pre)[-12:]
f=[float(x) for l in re.findall(r'pictures in each second: ([^\n]*)',s) for x in re.findall(r'\d+',l)]
print('race: %d compiled (90%% by second %d), %d loaded, %d draws left out in %d s; the 12 s before: %d compiled, %d loaded; pictures/s %.1f least %d'%(c,t,sum(x[1] for x in r),sum(x[2] for x in r),len(r),sum(x[0] for x in p),sum(x[1] for x in p),sum(f)/max(1,len(f)),min(f or [0])))
