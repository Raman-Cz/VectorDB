# The lead's variants on top of the reviewer's model. Usage: v.py <variant> <workload> <seconds> <first seed>
import sys
import m
FIX=dict(pub_log_sync='all',backup='copy_logs',parent_sync='no_manifest',hdr_evidence='epoch',field_by='uid',log_evidence=True)
O=dict(drop_at_flush=True, backup_flush=False, counter='at_L', clean_dropped=True, clean_parts=True)
variant,wl,secs,off=sys.argv[1],sys.argv[2],float(sys.argv[3]),int(sys.argv[4])
E=m.Eng
# --- numbers from one counter, stored as it was at flushed_seq
o_open,o_write,o_apply,o_seal,o_pub2=E.open,E.write_manifest,E.apply,E.fl_seal,E.publish2
def write_manifest(s,mm):
    if 'nc' not in mm: mm['nc']=s.cntL if O['counter']=='at_L' else s.cnt
    o_write(s,mm)
def apply(s,r,q,replay=False):
    if not getattr(s,'cnt_ready',False):
        s.cnt=s.cntL=s.m.get('nc',0) if O['counter']!='schemas' else s.cnt; s.cnt_ready=True
    ok=o_apply(s,r,q,replay)
    if ok and r[0]=='create': s.cnt+=0 if m.F['coll_num']!='seq' else 1; s.sch[r[1]]=(s.cnt,s.cnt)
    if ok and r[0]=='addf': s.cnt+=1; s.sch[r[1]]=(s.sch[r[1]][0],s.cnt)
    return ok
def open_(s):
    s.cnt=s.cntL=0; o_nl=s.newlog
    def newlog(sync):               # step 7 runs after replay: the state is complete, so L is now
        if not getattr(s,'serving',False):
            if not getattr(s,'cnt_ready',False): s.cnt=s.m.get('nc',0); s.cnt_ready=True
            s.cntL=s.cnt
        o_nl(sync)
    s.newlog=newlog; o_open(s)
def fl_seal(s,force=False):
    c=s.cnt; r=o_seal(s,force)
    if r: s.mem[-2]['cnt']=c
    return r
def fl_publish(s):
    if not s.fl: return False
    f=s.fl.pop(0); mm=f['m']; s.keep(); oldc=s.cntL
    for g,src in f['new']:
        g.marks={k:r[6] for k,r in enumerate(src) if r[6] is not None}; s.segs.append(g)
    s.mem.remove(mm); s.fseq=max(s.fseq,mm['top']); s.schL=dict(mm['sch']); s.cntL=mm['cnt']
    if O['drop_at_flush']:
        live={v[0] for v in (s.sch if O['drop_at_flush']=='now' else s.schL).values()}; n=len(s.segs); s.segs=[g for g in s.segs if g.coll in live]
        s.d.C['flush leaves out a dropped collection']+=n!=len(s.segs)
    if not s.publish(): s.cntL=oldc; s.clean([g.file for g,_ in f['new']]); return True
    if s.bk: s.bk=False; s.backup()
    return True
o_step=E.job_step
def job_step(s):
    j=s.jobs[0] if s.jobs else None
    if j and j['k']=='purge' and j['st']==1 and O['clean_parts']:
        lost=[p[3] for p in j['parts'] if p[3] and p[0][0] not in s.segs]; s.d.C['purge part discarded']+=len(lost); s.clean(lost)
    r=o_step(s)
    if s.jobs and s.jobs[0]['k']=='purge' and s.jobs[0]['st']==2 and not s.fl and r is False:
        listed=set(f for x in s.m['segs'] for f in x[1:3] if f)
        bad=[f for f in s.d.now if f[-3:] in ('seg','aph') and f not in listed]
        if bad: s.bkres=(f'NOT A BACKUP: the purge can never end, nobody owns {bad}',s.fseq)
    if r in('merge dropped','graph dropped') and O['clean_dropped'] and j.get('file'): s.clean([j['file']])
    return r
o_backup=E.backup
def backup(s):
    o_backup(s); want=m.norm(s.view())
    if s.bkres[0]!=want: s.bkres=(f'copy {s.bkres[0]} but now {want}',s.fseq)
E.write_manifest,E.apply,E.open,E.fl_seal,E.fl_publish,E.job_step,E.backup=write_manifest,apply,open_,fl_seal,fl_publish,job_step,backup
if variant=='mine' or variant.startswith('mine,'):
    if ',' in variant: O.update(eval('dict('+variant.split(',',1)[1]+')'))
if variant.startswith('break:'): m.F.update(FIX); ch=eval('dict('+variant[6:]+')'); O.update({k:v for k,v in ch.items() if k in O}); FIX.update({k:v for k,v in ch.items() if k not in O})
m.F.update(FIX)
if not O['backup_flush']:         # a backup starts at any moment, without a flush
    src=open(m.__file__).read(); a="log('  backup starts: flush'); e.bk=True; e.fl_seal()"; assert src.count(a)==1
    ns=m.__dict__; body=src[src.index('def trial('):src.index('BASE=dict(')].replace(a,"log('  backup'); e.backup()"); exec(body,ns)
W=dict(base=m.BASE,schema=dict(m.SCHEMA,act=[10,8,8,1,2]),cross=m.CROSS,drops=dict(m.SCHEMA,req=[10,2,2,2.5,3,0,0],act=[10,12,14,.5,.5],jobs=[8,2,3],len=34,pcrash=.02,again=.1),purge=dict(m.PURGE,req=[8,6,3,.6,1,.6,1],colls=2))[wl]
cov,c=m.run(f'{variant} | {wl} | seeds from {off}',{},W,secs,off,True,int(sys.argv[5]) if len(sys.argv)>5 else 1)
print('   ',{k:v for k,v in cov.items() if any(w in k for w in('leaves','part','backup','purge ','dropped','crash','reopen','graph lost','full'))})
