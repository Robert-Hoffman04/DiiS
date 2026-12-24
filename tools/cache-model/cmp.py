import sys,re,subprocess
# cmp.py simout wiitag
import os;ROOT=os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)),'../..'))
sys.path.insert(0,ROOT+'/tools/benchmark')
H=ROOT+'/hw-runs/run14_autotest/hw_results/'
hdr=[l for l in open(H+'sm64g/perfzones.log') if l.startswith('frame,wall')][0]
t='/tmp/cmp_%s.log'%sys.argv[2]; open(t,'w').write(hdr+''.join(l for l in open(H+sys.argv[2]+'/perfzones.log') if not l.startswith('frame,wall')))
o=subprocess.run([sys.executable,ROOT+'/tools/benchmark/pztable.py','x='+t,'--blocks','6'],capture_output=True,text=True).stdout
W={}
for l in o[o.index('Broadway'):].splitlines():
    p=[x.strip() for x in l.strip('|').split('|')]
    if len(p)<13: continue
    try: W[p[0]]=[float(x.rstrip('t')) if x!='-' else 0 for x in p[1:]]
    except ValueError: pass
print(f"{'zone':11s} {'ki/f wii':>8s} {'sim':>7s} | {'L1I':>11s} | {'L2I':>11s} | {'L1D':>11s} | {'L2D':>11s} | {'bmis':>11s} | {'istall/insn':>13s} | {'ldstall/insn':>13s}")
S={}
for l in open(sys.argv[1]):
    m=re.match(r'^(\w+) +([\d.]+) +([\d.]+) +([\d.]+) +([\d.]+) +([\d.]+) +([\d.]+) +([\d.]+) \| +([\d.]+) +([\d.]+)',l)
    if m: S[m[1]]=[float(x) for x in m.groups()[1:]]
tot=[0]*14
for z,w in sorted(W.items(),key=lambda k:-k[1][0]):
    if z not in S or w[0]<.1: continue
    s=S[z]; k=w[0]*w[1]
    v=[k,s[0],w[4],s[1],w[6],s[2],w[5],s[3],w[7],s[4],w[8],s[6],w[9]/100*w[2],s[7],w[10]/100*w[2],s[8]]
    print(f"{z:11s} {v[0]:8.0f} {v[1]:7.0f} | {v[2]:5.2f} {v[3]:5.2f} | {v[4]:5.2f} {v[5]:5.2f} | {v[6]:5.2f} {v[7]:5.2f} | {v[8]:5.2f} {v[9]:5.2f} | {v[10]:5.1f} {v[11]:5.1f} | {v[12]:6.3f} {v[13]:6.3f} | {v[14]:6.3f} {v[15]:6.3f}")
    for i in range(7): tot[2*i]+=v[2+2*i]*v[0]; tot[2*i+1]+=v[3+2*i]*v[1]
W0=sum(w[0]*w[1] for z,w in W.items() if z in S and w[0]>=.1); S0=sum(S[z][0] for z,w in W.items() if z in S and w[0]>=.1)
print('TOTAL ki',round(W0),round(S0),' '.join(f"{tot[2*i]/W0:.3f}/{tot[2*i+1]/S0:.3f}" for i in range(7)))
