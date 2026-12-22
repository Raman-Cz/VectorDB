# Throwaway review model of DESIGN.md draft 2 (sections 4 to 8, 12). Not product code.
import random, sys, time, re
from collections import Counter
TEXT = dict(                      # my reading of the text as written
  rot_sync_old=True, rot_sync_new=True,        # section 5, rotation 1 and 2
  log_in_manifest=True,                        # oldest live log + first group
  hdr_evidence='any',                          # rule 5: 'any' valid header | 'epoch' only a header of the same epoch | 'no'
  open_sync_old=True,                          # section 7 step 7 follows rotation step 1 and syncs the old logs
  group_epoch='header',                        # rule 3 compares the epoch with: 'header' of the file | 'manifest'
  flush_carry=True, merge_carry=True,          # publishing step 2
  marks='all',                                 # manifest marks: 'all' | 'le_fseq'
  pub_log_sync='marks_files',                  # publishing step 4: 'marks_files' (highest seq in marks and rows) | 'all' | 'no'
  fseq='flush',                                # 'flush' | 'effect'
  schema='at_L', recheck=True, set_full=True, numbers='folder',
  flush_order=True, jobs=1,                    # one job at a time in the merge queue
  first_manifest=True, republish='as_read',    # 'as_read' | 'known_now' | 'no'
  orphans='after',                             # orphans are deleted after the republish
  parent_sync='created',                       # 'created': only when the engine made the folder | 'no_manifest'
  coll_num='seq',                              # 'seq' (never reused) | 'from_schemas' (highest in the manifest + 1)
  field_by='name',                             # sections carry the field 'name' | 'uid'
  rewrite_schema='now',                        # merge and purge drop fields and collections by the schema 'now' | 'flushed'
  purge_seq='step1', purge_check=True,         # 'step1' | 'now'
  stop_on_write_fail=True,                     # API.md: read_only
  backup='empty_log',                          # section 12 | 'copy_logs'
  log_evidence=False,                          # manifest stores the highest synced group
  worker_cleans=True, restore=True,
)
class Crash(Exception): pass
class Refuse(Exception): pass
class SyncFail(Crash): pass
class WriteFail(Crash): pass
class NoSpace(Exception): pass
F=dict(TEXT)
class Node:
    __slots__=('kind','data','dur','hdr','hdur','first','g')
    def __init__(s,kind): s.kind=kind; s.data=None; s.dur=False; s.hdr=None; s.hdur=False; s.first=None; s.g=[]
class Disk:
    def __init__(s,R): s.R=R; s.now={}; s.dn={}; s.pend=[]; s.ops=0; s.crash_at=None; s.T=None; s.fail=0.; s.wfail=0.; s.space=0.; s.cspace=0.; s.C=Counter(); s.folder=False; s.fdur=False
    def tick(s,w):
        s.ops+=1
        if s.T is not None: s.T.append('      disk: '+w)
        if s.crash_at is not None and s.ops>=s.crash_at: s.crash_at=None; raise Crash(w)
    def create(s,name,kind):
        if name in s.now and name!='MANIFEST.tmp':
            if F['numbers']!='manifest': raise Refuse('file number used twice: '+name)
            s.tick('create (empties the old file) '+name); n=s.now[name]; n.__init__(kind); return n
        s.tick('create '+name)
        if name in s.now: n=s.now[name]; n.__init__(kind); return n
        n=Node(kind); s.now[name]=n; s.pend.append(('set',name,n)); return n
    def put(s,name,n,data,worker=False):
        if worker and s.R.random()<s.space: s.C['disk full in worker']+=1; n.data=data; s.tick('write '+name+' FAILS, disk full'); raise NoSpace(name)
        n.data=data; n.dur=False; s.tick('write '+name)
    def sync(s,name):
        s.tick('sync '+name); n=s.now[name]
        if s.R.random()<s.fail:
            s.C['failed sync']+=1; f=lambda v: v if v else (True if s.R.random()<.5 else 'L')
            n.dur=f(n.dur); n.hdur=f(n.hdur)
            for x in n.g: x[1]=f(x[1])
            raise SyncFail('FAILED SYNC of '+name)
        n.dur=n.dur or True; n.hdur=n.hdur or True
        for x in n.g: x[1]=x[1] or True
    def app(s,op):
        if op[0]=='set': s.dn[op[1]]=op[2]
        elif op[0]=='del': s.dn.pop(op[1],None)
        else: s.dn.pop(op[1],None); s.dn[op[2]]=op[3]
    def sync_dir(s):
        s.tick('sync folder'); bad=s.R.random()<s.fail
        for op in s.pend:
            if bad and s.R.random()<.5: continue
            s.app(op)
        s.pend=[]
        if bad: s.C['failed folder sync']+=1; raise SyncFail('FAILED SYNC of the folder')
    def rename(s,a,b): s.tick(f'rename {a} to {b}'); n=s.now.pop(a); s.now[b]=n; s.pend.append(('ren',a,b,n))
    def unlink(s,name): s.tick('delete '+name); s.now.pop(name); s.pend.append(('del',name))
    def power(s):
        lost=[]
        if s.folder and not s.fdur and s.R.random()<.5:
            s.folder=False; s.now={}; s.dn={}; s.pend=[]
            if s.T is not None: s.T.append('      POWER CUT, lost: the database folder itself')
            return
        s.fdur=s.folder
        for op in s.pend:
            if s.R.random()<.5: s.app(op)
            else: lost.append({'set':'name ','del':'deletion of ','ren':'rename '}[op[0]]+op[1])
        seen=set()
        for name,n in s.dn.items():
            if id(n) in seen: continue
            seen.add(id(n))
            if n.kind=='wal':
                if n.hdr is not None and (n.hdur=='L' or (not n.hdur and s.R.random()<.5)): n.hdr=None; lost.append('header of '+name)
                n.hdur=True
                for x in n.g:
                    if x[1] is not True:
                        if x[1]=='L' or s.R.random()<.5:
                            if x[0]: lost.append(f"group {x[0]['no']} in {name}")
                            x[0]=None
                        x[1]=True
                if s.R.random()<.5:
                    while n.g and n.g[-1][0] is None: n.g.pop()
            else:
                if n.dur=='L' or (not n.dur and s.R.random()<.5): n.data=None; lost.append('content of '+name)
                n.dur=True
        s.now=dict(s.dn); s.pend=[]
        if s.T is not None: s.T.append('      POWER CUT, lost: '+(', '.join(lost) or 'nothing'))
def wal(n): return f'{n:03d}.wal'
def fnum(f): return int(f[:3]) if f[:3].isdigit() else None

class Seg:
    __slots__=('coll','file','rows','marks','graph')
    def __init__(s,coll,file,rows,marks=None,graph=None): s.coll=coll; s.file=file; s.rows=rows; s.marks=marks or {}; s.graph=graph
    # rows: (id, seq, vec, vuid, meta); marks: {row number: deleted_seq}
class Eng:
    def __init__(s,d): s.d=d; s.mem=[]; s.segs=[]; s.sch={}; s.seq=0; s.jobs=[]; s.fl=[]; s.pending=[]; s.info=[]; s.purged=None; s.bk=False; s.bkres=None; s.broken=None
    # ------------------------------------------------ section 7
    def open(s):
        d=s.d
        if not d.folder: d.tick('create the folder'); d.folder=True; d.fdur=False; d.tick('sync the parent folder'); d.fdur=True
        if 'MANIFEST' not in d.now:
            if any(fnum(f) is not None for f in d.now): raise Refuse('no manifest, but data files exist')
            if F['parent_sync']=='no_manifest': d.tick('sync the parent folder'); d.fdur=True
            m=dict(gen=0,epoch=0,next=1,fseq=0,sch={},log=None,first=1,segs=[],ps=0,pc=0,ev=0)
            if F['first_manifest']: s.write_manifest(m)
        else:
            m=d.now['MANIFEST'].data
            if m is None: raise Refuse('manifest damaged')
        s.m=m; s.fseq=m['fseq']; s.sch=dict(m['sch']); s.seq=s.fseq; s.epoch=m['epoch']+1; s.ps=m['ps']; s.pc=m['pc']
        s.cnt=max([v[0] for v in s.sch.values()] or [0])
        for coll,f,gr,marks in m['segs']:
            if f not in d.now or d.now[f].data is None: raise Refuse('listed file missing or damaged: '+f)
            if gr and (gr not in d.now or d.now[gr].data is None): s.info.append('graph lost'); gr=None
            s.segs.append(Seg(coll,f,d.now[f].data,{i:0 for i in marks},gr))
        nums=[fnum(f) for f in d.now if fnum(f) is not None]
        s.next=m['next'] if F['numbers']=='manifest' else max([m['next']-1]+nums)+1
        s.mem=[dict(rows=[],log=None,first=None,top=s.fseq,sch=None)]
        gs=s.read_log(m); s.gno=gs[-1]['no'] if gs else m['first']-1          # step 4
        for g in gs:
            for i,r in enumerate(g['reqs']):
                q=g['seq']+i
                if q<=s.fseq: continue
                s.apply(r,q,True); s.seq=q
        logs=sorted(f for f in d.now if f.endswith('.wal'))
        oldlive=[f for f in logs if F['log_in_manifest'] and m['log'] and fnum(f)>=m['log']] if F['log_in_manifest'] else logs
        m2=dict(m); m2['epoch']=s.epoch; m2['gen']+=1; m2['next']=s.next                       # step 5
        if F['republish']!='no':
            if F['republish']=='known_now':
                for f in oldlive: d.sync(f)
                m2['segs']=[(g.coll,g.file,g.graph,sorted(g.marks)) for g in s.segs]
            s.write_manifest(m2)
        s.m=m2; keep=set(f for x in m2['segs'] for f in x[1:3] if f)
        def clean():
            for f in sorted(d.now):
                if fnum(f) is not None and f not in keep and not f.endswith('.wal'): d.unlink(f)
        if F['orphans']=='after': clean()
        L=s.seq; mem=s.mem[0]; s.mem=[]                                                        # step 6
        for name,(num,fu) in sorted(s.sch.items()):
            rows=[(r[1],r[2],*s.fit(r[3],r[4],fu),r[5]) for r in mem['rows'] if r[0]==num and r[6] is None]
            if rows: f=s.num('seg'); n=d.create(f,'o'); d.put(f,n,rows); d.sync(f); s.segs.append(Seg(num,f,rows))
        if F['open_sync_old']:                                                                 # step 7
            for f in oldlive:
                if d.now[f].hdr is not None: d.sync(f)
        s.newlog(True); s.fseq=L; s.schL=dict(s.sch); s.synced=s.gno; s.synced_seq=L; s.last_seq_written=L
        s.mem=[dict(rows=[],log=s.log,first=s.gno+1,top=L,sch=None)]
        s.publish()
        for f in sorted(d.now):                                                                # step 8
            if f.endswith('.wal') and fnum(f)<s.log: d.unlink(f)
        d.sync_dir()
    def write_manifest(s,m):
        d=s.d; n=d.create('MANIFEST.tmp','o'); s.full('MANIFEST.tmp'); d.put('MANIFEST.tmp',n,m); d.sync('MANIFEST.tmp'); d.rename('MANIFEST.tmp','MANIFEST'); d.sync_dir()
    # ------------------------------------------------ section 5, reading
    def read_log(s,m):
        d=s.d; files=sorted(f for f in d.now if f.endswith('.wal'))
        if F['log_in_manifest']:
            if m['log'] is None: return []
            files=[f for f in files if fnum(f)>=m['log']]
            if wal(m['log']) not in files: raise Refuse('oldest live log is missing')
        out=[]; exp=m['first'] if F['log_in_manifest'] else None; ep=None
        for i,f in enumerate(files):
            n=d.now[f]
            if n.hdr is None:
                if any(x[0] for x in n.g): raise Refuse('bad header, valid group')
                continue
            want=n.hdr if F['group_epoch']=='header' else m['epoch']
            if exp is None: exp=n.first
            if F['hdr_evidence']!='no' and n.first>exp and (F['hdr_evidence']=='any' or n.hdr==ep): raise Refuse(f'header of {f} proves that group {exp} was safe')
            for j,x in enumerate(n.g):
                g=x[0]
                if g and g['no']==exp and g['ep']==want: out.append(g); exp+=1; ep=n.hdr; continue
                B=exp
                ok=lambda y: y is not None and (F['group_epoch']=='header' or y['ep']==want)
                if any(ok(y[0]) and y[0]['dur']>=B for y in n.g[j:]): raise Refuse(f'a later group proves that group {B} was safe')
                for h in files[i+1:]:
                    k=d.now[h]
                    if k.hdr is not None and F['hdr_evidence']!='no' and k.first>B and (F['hdr_evidence']=='any' or k.hdr==n.hdr): raise Refuse(f'header of {h} proves that group {B} was safe')
                    if any(ok(y[0]) and y[0]['dur']>=B for y in k.g): raise Refuse(f'a later group proves that group {B} was safe')
                if F['log_evidence'] and m['ev']>=B: raise Refuse(f'the manifest proves that group {B} was safe')
                return out
            ep=n.hdr
        if F['log_evidence'] and exp is not None and m['ev']>=exp: raise Refuse(f'the manifest proves that group {exp} was safe')
        return out
    # ------------------------------------------------ state
    def num(s,ext): n=f'{s.next:03d}.{ext}'; s.next+=1; return n
    def fit(s,vec,vu,fu):                       # keep a vector only if its field still exists
        if F['field_by']=='uid': return (vec,vu) if vu==fu and vec is not None else (None,None)
        return (vec,vu) if fu is not None and vec is not None else (None,None)
    def find(s,num,i):
        for m in reversed(s.mem):
            for r in m['rows']:
                if r[0]==num and r[1]==i and r[6] is None: return ('m',r)
        for g in s.segs:
            if g.coll==num:
                for k,r in enumerate(g.rows):
                    if r[0]==i and k not in g.marks: return ('s',g,k)
    def mark(s,num,i,q):
        a=s.find(num,i)
        if a is None: return None
        if a[0]=='m': a[1][6]=q; return (a[1][3],a[1][4])
        a[1].marks[a[2]]=q; r=a[1].rows[a[2]]; return (r[2],r[3])
    def valid(s,r,sch):
        k=r[0]
        if k=='create': return r[1] not in sch
        if r[1] not in sch: return False
        fu=sch[r[1]][1]
        if k=='put': return r[3] is None or fu is not None
        if k=='addf': return fu is None
        if k=='dropf': return fu is not None
        return True
    def apply(s,r,q,replay=False):
        if not s.valid(r,s.sch):
            if replay: raise Refuse(f'cannot replay {r} at seq {q}')
            return False
        k,c=r[0],r[1]; s.mem[-1]['top']=q
        if k=='create': s.cnt+=1; s.sch[c]=(q if F['coll_num']=='seq' else s.cnt, q)
        elif k=='drop': del s.sch[c]
        elif k=='addf': s.sch[c]=(s.sch[c][0],q)
        elif k=='dropf': s.sch[c]=(s.sch[c][0],None)
        else:
            num,fu=s.sch[c]; old=s.mark(num,r[2],q)
            if k=='put': s.mem[-1]['rows'].append([num,r[2],q,r[3],fu if r[3] is not None else None,r[4],None])
            elif k=='set':
                if old is None:
                    if replay: raise Refuse(f'set at seq {q} needs an old row that is gone')
                    return False
                s.mem[-1]['rows'].append([num,r[2],q,*s.fit(old[0],old[1],fu),r[3],None])
        return True
    def view(s):
        out={}
        for c,(num,fu) in s.sch.items():
            o=[]
            for m in s.mem:
                for r in m['rows']:
                    if r[0]==num and r[6] is None: o.append((r[1],s.fit(r[3],r[4],fu)[0],r[5]))
            for g in s.segs:
                if g.coll==num:
                    for k,r in enumerate(g.rows):
                        if k not in g.marks: o.append((r[0],s.fit(r[2],r[3],fu)[0],r[4]))
            out[c]=(fu is not None,sorted(o,key=str))
        return out
    # ------------------------------------------------ section 4
    def commit(s,reqs,level):
        sch=dict(s.sch); lg=[]; ro=[]
        for r in reqs:
            if not s.valid(r, sch if F['recheck'] else s.sch): continue
            if r[0]=='set':
                a=s.find(s.sch[r[1]][0],r[2]) if r[1] in s.sch else None
                if a is None or lg: continue            # a request that reads old data starts its own group
                if F['set_full']:
                    o=a[1][3:5] if a[0]=='m' else a[1].rows[a[2]][2:4]; r=('put',r[1],r[2],s.fit(o[0],o[1],sch[r[1]][1])[0],r[3])
            if r[0]=='create': sch[r[1]]=(-1,-1)
            if r[0]=='drop': sch.pop(r[1],None)
            if r[0]=='addf' and r[1] in sch: sch[r[1]]=(sch[r[1]][0],-1)
            if r[0]=='dropf' and r[1] in sch: sch[r[1]]=(sch[r[1]][0],None)
            lg.append(r)
        if not lg: return []
        s.write_group(lg)
        if level=='disk': s.synclog()
        for r in lg:
            s.seq+=1
            if s.apply(r,s.seq): ro.append((s.seq,r))
        s.pending=[]
        return ro
    def write_group(s,lg):
        n=s.d.now[wal(s.log)]; s.gno+=1; dur=min(s.synced,(s.broken or 10**9)-1)
        what=f'seq {s.seq+1} to {s.seq+len(lg)}' if lg else 'seal'
        if s.d.R.random()<s.d.wfail:
            s.d.C['failed log write']+=1; n.g.append([None,False]); s.d.tick(f'write group {s.gno} FAILS'); s.broken=s.broken or s.gno
            raise WriteFail('failed write of the log')
        s.pending=[(s.seq+1+i,r) for i,r in enumerate(lg)]
        n.g.append([dict(no=s.gno,ep=s.epoch,seq=s.seq+1,dur=dur,reqs=list(lg)),False]); s.last_seq_written=s.seq+len(lg)
        s.d.tick(f'write group {s.gno} ({what}, durable_group {dur}) to {wal(s.log)}')
    def synclog(s): g=s.gno; q=s.last_seq_written; s.d.sync(wal(s.log)); s.synced=g; s.synced_seq=q
    def seal(s): s.synclog(); s.pending=[]; s.write_group([]); s.synclog()
    def full(s,f):
        if getattr(s,'serving',False) and s.d.R.random()<s.d.cspace: s.d.C['disk full in committer']+=1; s.d.tick('write '+f+' FAILS, disk full'); s.d.unlink(f); raise NoSpace(f)
    def newlog(s,sync):
        f=s.num('wal'); n=s.d.create(f,'wal'); s.full(f); s.log=fnum(f); n.hdr=s.epoch; n.first=s.gno+1; s.d.tick(f'write header of {f} (first group {n.first})')
        if sync: s.d.sync(f); s.d.sync_dir()
    # ------------------------------------------------ section 6, publishing (committer)
    def publish(s):
        try: s.publish2(); return True
        except NoSpace:
            if F['restore']: s.segs,s.mem,s.fseq,s.schL,s.ps,s.pc=s.save; 
            return False
    def keep(s): s.save=(list(s.segs),list(s.mem),s.fseq,dict(s.schL),s.ps,s.pc)
    def publish2(s):
        d=s.d; d.sync_dir()                                                                    # step 3
        need=max([v for g in s.segs for v in g.marks.values()]+[r[1] for g in s.segs for r in g.rows]+[0])
        if F['pub_log_sync']=='all' or (F['pub_log_sync']=='marks_files' and need>s.synced_seq): s.synclog()   # step 4
        old=s.m; fs=s.fseq if F['fseq']=='flush' else max(s.fseq,need)
        mk=lambda g: sorted(k for k,v in g.marks.items() if F['marks']=='all' or v<=s.fseq)
        m=dict(gen=old['gen']+1,epoch=s.epoch,next=s.next,fseq=fs,sch=dict(s.schL if F['schema']=='at_L' else s.sch),log=s.mem[0]['log'],first=s.mem[0]['first'],
               segs=[(g.coll,g.file,g.graph,mk(g)) for g in s.segs],ps=s.ps,pc=s.pc,ev=s.synced)
        s.write_manifest(m); s.m=m                                                             # step 5
        new=set(f for x in m['segs'] for f in x[1:3] if f)                                     # step 6
        gone=[f for x in old['segs'] for f in x[1:3] if f and f not in new and f in d.now]
        gone+=[f for f in sorted(d.now) if f.endswith('.wal') and fnum(f)<m['log'] and s.serving] if hasattr(s,'serving') else []
        for f in gone: d.unlink(f)
        if gone: d.sync_dir()                                                                  # step 7
    # ------------------------------------------------ section 8, flush
    def fl_seal(s,force=False):
        if len(s.mem)>=3 or s.mem[-1]['top']<=(s.mem[-2]['top'] if len(s.mem)>1 else s.fseq): return False
        if F['rot_sync_old'] and s.synced<s.gno: s.synclog()
        try: s.newlog(F['rot_sync_new'])
        except NoSpace: return False
        s.mem[-1]['sch']=dict(s.sch); s.mem.append(dict(rows=[],log=s.log,first=s.gno+1,top=s.seq,sch=None)); return True
    def fl_write(s):
        todo=[m for m in s.mem[:-1] if not any(f['m'] is m for f in s.fl)]
        if not todo or (s.fl and F['flush_order']): return False
        m=todo[0]; L=m['top']; f=dict(m=m,new=[]); s.fl.append(f)
        try:
            for c,(num,fu) in sorted(m['sch'].items()):
                src=[r for r in m['rows'] if r[0]==num and (r[6] is None or r[6]>L)]
                if src:
                    rows=[(r[1],r[2],*s.fit(r[3],r[4],fu),r[5]) for r in src]
                    x=s.num('seg'); n=s.d.create(x,'o'); f['cur']=x; s.d.put(x,n,rows,True); s.d.sync(x); f['new'].append((Seg(num,x,rows),src))
        except NoSpace: s.fl.remove(f); s.clean([f['cur']]+[a.file for a,_ in f['new']])
        return True
    def clean(s,files):
        for x in files:
            if F['worker_cleans'] and x in s.d.now: s.d.unlink(x)
    def fl_publish(s):
        if not s.fl: return False
        f=s.fl.pop(0 if F['flush_order'] else s.d.R.randrange(len(s.fl))); m=f['m']
        s.keep()
        for g,src in f['new']:
            if F['flush_carry']: g.marks={k:r[6] for k,r in enumerate(src) if r[6] is not None}
            s.segs.append(g)
        s.mem.remove(m); s.fseq=max(s.fseq,m['top']); s.schL=dict(m['sch'])
        if not s.publish(): s.clean([g.file for g,_ in f['new']]); return True
        if s.bk: s.bk=False; s.backup()
        return True
    def backup(s):                                                                             # section 12
        d=s.d; b=Disk(random.Random(1)); b.folder=b.fdur=True; m=dict(s.m)
        if F['backup']=='copy_logs': s.synclog()
        for x in m['segs']:
            for f in x[1:3]:
                if f: n=Node('o'); n.data=d.now[f].data; n.dur=True; b.now[f]=n
        for f in [f for f in d.now if f.endswith('.wal') and fnum(f)>=m['log']]:
            o=d.now[f]; n=Node('wal'); n.hdr=o.hdr; n.first=o.first; n.hdur=True
            if F['backup']=='copy_logs': n.g=[[x[0],True] for x in o.g]
            elif fnum(f)!=m['log']: continue
            b.now[f]=n
        n=Node('o'); n.data=m; n.dur=True; b.now['MANIFEST']=n; b.dn=dict(b.now)
        e=Eng(b)
        try: e.open(); s.bkres=(norm(e.view()),s.fseq)
        except Refuse as x: s.bkres=(str(x),s.fseq)
    # ------------------------------------------------ merge queue: merge, graph, purge
    def cur(s): return s.sch if F['rewrite_schema']=='now' else s.schL
    def collect(s,src):                                                                        # rows that are not marked at the start
        fu={v[0]:v[1] for v in s.cur().values()}; rows=[]; frm=[]
        for g in src:
            for k,r in enumerate(g.rows):
                if k not in g.marks: rows.append((r[0],r[1],*s.fit(r[2],r[3],fu.get(g.coll)),r[4])); frm.append((g,k))
        return rows,frm
    def job_start(s,kind):
        if len(s.jobs)>=F['jobs'] : return False
        live={v[0] for v in s.cur().values()}
        if kind=='merge':
            c=[g for g in s.segs if g.coll in live]
            if not c: return False
            g=s.d.R.choice(c); src=[x for x in c if x.coll==g.coll][:s.d.R.choice([1,2,2,3])]; rows,frm=s.collect(src)
            s.jobs.append(dict(k='merge',src=src,rows=rows,frm=frm,file=None,st=0)); return True
        if kind=='graph':
            c=[g for g in s.segs if not g.graph and g.coll in live]
            if not c: return False
            s.jobs.append(dict(k='graph',g=s.d.R.choice(c),st=0)); return True
        P=s.seq; s.jobs.append(dict(k='purge',P=P,st=0,parts=None)); s.fl_seal(); return True
    def job_step(s):
        if not s.jobs: return False
        j=s.d.R.choice(s.jobs); d=s.d
        try:
            if j['k']=='merge':
                if j['st']==0:
                    j['st']=1
                    if j['rows']: f=j['file']=s.num('seg'); n=d.create(f,'o'); d.put(f,n,j['rows'],True); d.sync(f)
                    return 'merge writes'
                s.jobs.remove(j)
                if any(g not in s.segs for g in j['src']): return 'merge dropped'
                s.keep(); s.install([(j['src'],j['rows'],j['frm'],j['file'])])
                if not s.publish(): s.clean([j['file']]); return 'publish: disk full'
                return 'merge publishes'
            if j['k']=='graph':
                g=j['g']
                if j['st']==0:
                    j['st']=1; f=j['file']=s.num('graph'); n=d.create(f,'o'); d.put(f,n,[r[2] for r in g.rows],True); d.sync(f); return 'graph writes'
                s.jobs.remove(j)
                if g not in s.segs: return 'graph dropped'
                s.keep(); g.graph=j['file']
                if not s.publish(): g.graph=None; s.clean([j['file']]); return 'publish: disk full'
                return 'graph publishes'
            if j['st']==0:                                        # step 1: wait until the flush is published
                if s.fseq<j['P']: s.fl_seal(); return False
                live={v[0]:v[1] for v in s.cur().values()}; j['parts']=[]; j['gone']=[g for g in s.segs if g.coll not in live]
                for g in s.segs:                                  # step 2
                    if g.coll in live and (g.marks or any(r[2] is not None and s.fit(r[2],r[3],live[g.coll])[0] is None for r in g.rows)):
                        rows,frm=s.collect([g]); f=None
                        if rows: f=s.num('seg'); j['parts'].append(([g],rows,frm,f)); n=d.create(f,'o'); d.put(f,n,rows,True); d.sync(f)
                        else: j['parts'].append(([g],rows,frm,None))
                j['st']=1; return 'purge writes'
            if j['st']==1:                                        # step 3
                s.keep(); j['parts']=[p for p in j['parts'] if p[0][0] in s.segs]
                s.install(j['parts']); s.segs=[g for g in s.segs if g not in j['gone']]
                if F['purge_seq']=='now': j['P']=max(j['P'],s.fseq)
                s.ps=j['P']
                if not s.publish(): s.jobs.remove(j); s.clean([p[3] for p in j['parts'] if p[3]]); return 'publish: disk full'
                d.sync_dir(); j['st']=2; return 'purge publishes "started"'
            if F['purge_check']:                                  # step 5
                listed=set(f for x in s.m['segs'] for f in x[1:3] if f)
                bad=[f for f in d.now if f[-3:] in ('seg','aph') and f not in listed]
                if bad: s.info.append('purge check waits'); return False
            s.keep(); s.jobs.remove(j); s.pc=j['P']
            if not s.publish(): return 'publish: disk full'
            s.purged=j['P']; return 'purge publishes "complete"'
        except NoSpace:
            if j in s.jobs: s.jobs.remove(j)
            s.clean([j.get('file')] if j['k']!='purge' else [p[3] for p in j['parts'] if p[3]]); return 'worker: disk full'
    def install(s,parts):
        for src,rows,frm,f in parts:
            i=min(s.segs.index(g) for g in src); s.segs=[g for g in s.segs if g not in src]
            if f:
                mk={k:g.marks[o] for k,(g,o) in enumerate(frm) if o in g.marks} if F['merge_carry'] else {}
                s.segs.insert(i,Seg(src[0].coll,f,rows,mk))
# ================================================ reference, checker, driver
def ref(st,r):
    st=dict(st); k,c=r[0],r[1]
    if k=='create': st[c]=(True,{}); return st
    if k=='drop': st.pop(c); return st
    f,rows=st[c]; rows=dict(rows)
    if k=='addf': f=True
    elif k=='dropf': f=False; rows={i:(None,v[1]) for i,v in rows.items()}
    elif k=='put': rows[r[2]]=(r[3],r[4])
    elif k=='del': rows.pop(r[2],None)
    elif k=='set': rows[r[2]]=(rows[r[2]][0],r[3])
    st[c]=(f,rows); return st
def norm(v): return {c:(f,sorted(o,key=str) if isinstance(o,list) else sorted(((i,*x) for i,x in o.items()),key=str)) for c,(f,o) in sorted(v.items())}
def dead_bytes(d,hist,P):                    # is there a file with a value that was dead at seq P?
    st={}; born=set()
    for q,r,_ in hist:
        if q>P: break
        st=ref(st,r)
        if r[0]=='put': born|={r[3],r[4]}
        if r[0]=='set': born|={r[3]}
    live={x for f,rows in st.values() for v in rows.values() for x in v}; dead=born-live-{None}
    for f,n in d.now.items():
        if f.endswith('.seg') and n.data: vals={x for r in n.data for x in (r[2],r[4])}
        elif f.endswith('.graph') and n.data: vals=set(n.data)
        elif f.endswith('.wal'): vals={x for g in n.g if g[0] for r in g[0]['reqs'] if r[0] in ('put','set') for x in r[3:]}
        else: continue
        if vals&dead: return f'{f} still holds value {sorted(vals&dead)[0]}, dead at seq {P}'
def trial(seed,W,trace=False):
    R=random.Random(seed); d=Disk(R); T=[] if trace else None; d.T=T; C=d.C; stamp=100; crashes=0
    log=(lambda x:T.append(x)) if trace else (lambda x:None)
    fail=R.choice([0,0,W['fail']]); d.wfail=R.choice([0,0,W['wfail']]); wf=d.wfail; d.wfail=0; d.space=R.choice([0,0,W['space']]); d.cspace=R.choice([0,0,W.get('cspace',0)])
    hist=[]; st={}
    def reopen(power,again):
        nonlocal crashes
        while True:
            e=Eng(d); e.serving=False
            if R.random()<again: d.crash_at=d.ops+R.randint(1,26)
            else: d.crash_at=None
            try: e.open(); d.crash_at=None; e.serving=True; return e,power
            except Crash as y:
                C['crash in open']+=1; p=R.random()<W['power']; power=power or p; log(f'  CRASH DURING OPEN at "{y}" ({"power cut" if p else "process killed"})')
                if p: d.power()
    try:
        w=d.wfail; d.fail=0; e,_=reopen(False,W['newfolder']); log('  open')
        for c in 'ab'[:W['colls']]:
            for x in e.commit([('create',c)],'disk'): hist.append([*x,'disk']); st=ref(st,x[1])
        d.fail=fail; d.wfail=wf; n=R.randint(2,W['len'])
        for step in range(n+1):
            crash=R.random()<W['pcrash'] or step==n
            if crash: d.crash_at=d.ops+R.randint(1,W['deep'])
            act=R.choices(['commit','flush','job','timer','backup'],W['act'])[0]
            try:
                if act=='commit':
                    lvl=R.choice(['disk','os']); rq=[]
                    for _ in range(R.choice([1,1,1,2])):
                        stamp+=2; c=R.choice('ab'[:W['colls']]); i=R.choice('xyz'[:W['ids']]); k=R.choices(['put','del','set','drop','create','dropf','addf'],W['req'])[0]
                        fu=e.sch.get(c,(0,1))[1]
                        rq.append(dict(put=('put',c,i,stamp if fu is not None else None,stamp+1),set=('set',c,i,stamp+1)).get(k) or (('del',c,i) if k=='del' else (k,c)))
                    log(f'  {lvl} write {rq}'); 
                    if len(e.mem)==3 and e.mem[-1]['top']>e.mem[-2]['top'] and R.random()<.5: log('    writers wait'); d.crash_at=None; 
                    else:
                        ok=e.commit(rq,lvl)
                        for q,r in ok: hist.append([q,r,lvl]); st=ref(st,r)
                        if ok and lvl=='disk':
                            for h in hist: h[2]='disk'
                elif act=='timer': log('  idle: sync, seal, sync'); e.seal(); [h.__setitem__(2,'disk') for h in hist]
                elif act=='backup': log('  backup starts: flush'); e.bk=True; e.fl_seal()
                elif act=='flush':
                    o=(['p']*2 if e.fl else [])+(['w']*2 if len(e.mem)-1>len(e.fl) else [])+['s']; o=R.choice(o)
                    log('  '+dict(p='flush publishes',w='flush worker writes',s='flush seals the memtable, rotates the log')[o])
                    if dict(p=e.fl_publish,w=e.fl_write,s=e.fl_seal)[o](): C['flush '+o]+=1
                    else: log('    nothing to do')
                else:
                    if len(e.jobs)<F['jobs'] and (not e.jobs or R.random()<.5):
                        k=R.choices(['merge','graph','purge'],W['jobs'])[0]; log(f'  {k} starts')
                        if e.job_start(k): C[k+' starts']+=1
                        else: log('    nothing to do')
                    else:
                        log('  job step'); r=e.job_step()
                        if r: C[r]+=1; log('    = '+r)
                for x in e.info: C[x]+=1
                e.info=[]
                if e.bkres:
                    got,L=e.bkres; e.bkres=None; C['backup checked']+=1; states=[{}]
                    for h in hist: states.append(ref(states[-1],h[1]))
                    if got not in [norm(states[k]) for k in range(len(hist)+1) if k==0 or hist[k-1][0]>=0] : return 'backup is wrong',f'the opened copy has {got}, no prefix of the requests gives this. Now: {norm(st)}',T,C
                if e.purged is not None:
                    x=dead_bytes(d,hist,e.purged); e.purged=None; C['purge checked']+=1
                    if x: return 'purge report is false',x,T,C
                if norm(e.view())!=norm(st): return 'wrong answer while running',f'engine {norm(e.view())} expected {norm(st)}',T,C
                if crash: d.crash_at=None; raise Crash('between operations')
            except Crash as x:
                crashes+=1; d.crash_at=None
                if isinstance(x,WriteFail) and not F['stop_on_write_fail'] and not crash: log('  the log write failed, the engine continues'); e.pending=[]; continue
                have={h[0] for h in hist}
                hist+=[[q,r,'unknown'] for q,r in e.pending if q not in have]
                p=R.random()<W['power']; log(f'  STOP at "{x}", then {"power cut" if p else "process killed"}')
                if p: d.power()
                e,power=reopen(p,W['again']); C['reopen after power cut' if power else 'reopen after kill']+=1
                need=0
                for i,h in enumerate(hist):
                    if h[2]=='disk' or (h[2]=='os' and not power): need=i+1
                k=sum(h[0]<=e.seq for h in hist); s2={}
                for h in hist[:k]:
                    try: s2=ref(s2,h[1])
                    except KeyError: pass
                got=norm(e.view()); log(f'  reopened, epoch {e.epoch}, seq {e.seq}: {got}')
                for y in e.info: C[y]+=1
                if 'graph lost' in e.info: return 'graph lost after a plain crash','',T,C
                e.info=[]
                if k<need: return 'confirmed write lost',f'recovered up to seq {e.seq}, but seq {hist[need-1][0]} was confirmed',T,C
                if got!=norm(s2): return 'wrong state after reopen',f'{got}, but the first {k} requests give {norm(s2)}',T,C
                hist=[[h[0],h[1],'disk'] for h in hist[:k]]; st=s2
                if e.pc:
                    y=dead_bytes(d,hist,e.pc)
                    if y: return 'purge report is false after reopen',y,T,C
    except Refuse as x: return 'refuses to open after a plain crash',str(x),T,C
    except KeyError as x: return 'the engine needs a file that it deleted',str(x),T,C
    return None,None,T,C
BASE=dict(req=[10,4,4,0,0,0,0],act=[10,8,8,1,1],jobs=[5,1,2],colls=1,ids=3,len=22,pcrash=.07,deep=14,power=.6,again=.35,newfolder=.3,fail=.02,wfail=.03,space=.05,cspace=.03)
SCHEMA=dict(BASE,req=[10,3,3,1.2,2.4,1.2,2.4],colls=2,ids=2)
CROSS=dict(BASE,act=[10,10,12,1,.5],jobs=[8,1,2],ids=2,len=30,pcrash=.03,again=.2)
PURGE=dict(BASE,req=[8,6,3,0,0,0,0],act=[8,9,16,.5,.2],jobs=[5,0,6],ids=2,len=34,pcrash=.02,again=.1,fail=0,wfail=0,space=.0)
def run(name,ch,W,secs,off=0,show=True,maxshow=9):
    global F; keep=dict(F); F.update(ch); c=Counter(); best={}; cov=Counter(); t0=time.time(); n=0; s=off
    while time.time()-t0<secs:
        r,why,_,cv=trial(s,W); cov+=cv; n+=1
        if r:
            c[r]+=1; k=(r,re.sub(r'\d+','N',why)[:40] if 'refuses' in r else ''); L=len(trial(s,W,True)[2])
            if k not in best or L<best[k][0]: best[k]=(L,s)
        s+=1
    print(f'{name:40s} runs {n:6d} failures {sum(c.values()):5d} {dict(c)}',flush=True)
    if show:
        for k,(L,sd) in list(best.items())[:maxshow]:
            r,why,T,_=trial(sd,W,True); print(f'  >>> seed {sd}: {r}: {why}'); print('\n'.join('  '+x for x in T))
    F=keep; return cov,c
