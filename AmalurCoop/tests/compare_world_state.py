"""Compare per-second STATE lines from a host log and a client log (test-hook builds only)."""
import re,sys,collections
def read(p):
    t=collections.defaultdict(dict)
    for l in open(p,encoding='utf8',errors='replace'):
        m=re.search(r'STATE t=(\d+) key=(\w+) type=(\w+) hp=(\d+)/(\d+) gate=(-?\d) xyz=(\S+) clips=(\S*)',l)
        if m: t[m[2]][int(m[1])]=(int(m[4]),int(m[5]),m[6],tuple(map(float,m[7].split(','))),dict(x.split(':') for x in m[8].split(',') if x),m[3])
    return t
h,c=read(sys.argv[1]),read(sys.argv[2])
print('host keys',len(h),'client keys',len(c),'client-only',sorted(set(c)-set(h)),'host-only',sorted(set(h)-set(c)))
tot=collections.Counter()
for k in sorted(set(h)&set(c)):
    n=hp=0;d=[];cl=ct=0;mv=set()
    for t,v in c[k].items():
        near=min(h[k],key=lambda x:abs(x-t))
        if abs(near-t)>600: continue
        o=h[k][near];n+=1
        hp+=(o[0]>0)==(v[0]>0) and abs(o[0]-v[0])<=1
        d.append(sum((a-b)**2 for a,b in zip(o[3],v[3]))**.5);mv.add(tuple(round(x) for x in o[3]))
        if o[4] or v[4]: ct+=1;cl+=o[4].get('0')==v[4].get('0')
    if n:
        d.sort();print(k,c[k][max(c[k])][5],f'n={n} hpAgree={hp} dist median={d[len(d)//2]:.1f} max={d[-1]:.1f} baseClipAgree={cl}/{ct} hostPositions={len(mv)}')
        tot['n']+=n;tot['hp']+=hp;tot['clip']+=cl;tot['clipn']+=ct
print(dict(tot))
