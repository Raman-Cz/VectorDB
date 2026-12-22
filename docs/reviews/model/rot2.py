# Damage after a clean, fully synced state. Allowed: refuse, same state, or (only for the last groups) a shorter prefix.
import m,random,time
from collections import Counter
from fixed import FIX
def go(name,ch,secs,close):
    m.F.clear(); m.F.update(m.TEXT); m.F.update(FIX); m.F.update(ch); C=Counter(); ex=None; t0=time.time(); s=0
    while time.time()-t0<secs:
        s+=1; R=random.Random(s); d=m.Disk(R); d.folder=d.fdur=True; e=m.Eng(d); e.serving=False; e.open(); e.serving=True; hist=[]; st={}; k=100; tr=[]
        for x in e.commit([('create','a')],'disk'): hist.append(x)
        for _ in range(R.randint(3,16)):
            a=R.choice('cccccfwpjj'); k+=2
            if a=='c':
                r=R.choice([('put','a',R.choice('xy'),k,k+1),('del','a',R.choice('xy'))]); hist+=e.commit([r],'disk'); tr.append(r)
            elif a=='f': e.fl_seal()
            elif a=='w': e.fl_write()
            elif a=='p': 
                if e.fl_publish(): tr.append('flush publishes')
            elif not e.jobs: e.job_start('merge') and tr.append('merge starts')
            else: x=e.job_step(); x and tr.append(x)
        if close: e.seal()
        d.sync_dir(); states=[{}]
        for h in hist: states.append(m.ref(states[-1],h[1]))
        want=m.norm(states[-1]); live=[f for f in d.now if f.endswith('.wal') and m.fnum(f)>=e.m['log']]
        allg=[(f,x) for f in sorted(live) for x in d.now[f].g]; kind=R.choice(['group','group','header','file'])
        if kind=='group':
            if not allg: continue
            f,x=R.choice(allg); last=x is allg[-1][1]; x[0]=None
        else:
            f=R.choice(live); last=f==max(live)
            if kind=='header': d.now[f].hdr=None
            else: del d.now[f]; d.dn.pop(f,None)
        E=m.Eng(d); E.serving=False
        try:
            E.open(); g=m.norm(E.view()); r='same state' if g==want else ('shorter prefix' if g in [m.norm(x) for x in states] else 'NOT A PREFIX')
            if r[0]=='N' and (ex is None or len(tr)<len(ex[0])): ex=(tr,g,want)
        except m.Refuse: r='refused'
        C[kind,'last' if last else 'not last',r]+=1
    print(name,'runs',s); [print('   ',*a,v) for a,v in sorted(C.items())]
    if ex: print('    example:',ex)
go('text, no seal (killed while busy)',{},14,False); go('text, closed with a seal',{},8,True); go('manifest stores the synced group, no seal',dict(log_evidence=True),14,False)
