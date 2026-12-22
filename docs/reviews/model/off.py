import m,sys,io,contextlib
from multiprocessing import Pool
from fixed import FIX
B,S,C=m.BASE,m.SCHEMA,m.CROSS
J=[('rotation: old log not synced',dict(rot_sync_old=False),B),('rotation: header and name not synced',dict(rot_sync_new=False),B),
('manifest does not name the live log',dict(log_in_manifest=False),B),('flush does not copy late marks',dict(flush_carry=False),C),
('merge does not copy late marks',dict(merge_carry=False),C),('publish: log not synced',dict(pub_log_sync='no'),C),
('publish: log synced up to marks and rows (TEXT)',dict(pub_log_sync='marks_files'),C),('flushed_seq moves at a merge',dict(fseq='effect'),C),
('manifest has the newest schemas',dict(schema='now'),S),('no second check by the committer',dict(recheck=False),S),
('set is logged without the vector',dict(set_full=False),C),('file numbers from the manifest only',dict(numbers='manifest'),B),
('flushes out of order',dict(flush_order=False),C),('two jobs in the merge queue',dict(jobs=2),C),
('no empty manifest first',dict(first_manifest=False),B),('open: no republish before orphans go',dict(republish='no'),C),
('open: republish with replayed marks',dict(republish='known_now'),C),('parent synced only for a created folder (TEXT)',dict(parent_sync='created'),B),
('collection number from the schemas',dict(coll_num='from_schemas'),S),('fields known by name (TEXT)',dict(field_by='name'),S),
('any header is proof (TEXT)',dict(hdr_evidence='any'),B),('any header is proof, old logs not synced at open',dict(hdr_evidence='any',open_sync_old=False),B),
('old logs not synced at open, header rule fixed',dict(open_sync_old=False),B),('group epoch compared with the manifest',dict(group_epoch='manifest'),B),
('engine continues after a failed log write',dict(stop_on_write_fail=False),dict(B,wfail=.06)),('purge reports the flushed_seq of step 3',dict(purge_seq='now'),C),
('purge without the file check',dict(purge_check=False),C),('purge without check, worker leaves its file',dict(purge_check=False,worker_cleans=False),dict(C,space=.2)),
('backup with an empty log (TEXT)',dict(backup='empty_log'),B),('manifest holds only marks up to flushed_seq',dict(marks='le_fseq'),C),
('merge and purge use the flushed schema',dict(rewrite_schema='flushed'),S),('purge heavy, all rules',{},m.PURGE),('purge heavy, two jobs',dict(jobs=2),m.PURGE),('purge heavy, two jobs, no check',dict(jobs=2,purge_check=False),m.PURGE),
('purge heavy, no check, worker leaves file',dict(purge_check=False,worker_cleans=False),dict(m.PURGE,space=.25)),('purge heavy, check, worker leaves file',dict(worker_cleans=False),dict(m.PURGE,space=.25)),
('no empty manifest and no republish',dict(first_manifest=False,republish='no'),B),
('hot: many crashes in open',{},dict(S,again=.8,len=8,pcrash=.2)),
('disk full in the committer, base',{},dict(B,cspace=.15,space=.15)),('disk full in the committer, cross',{},dict(C,cspace=.15,space=.15)),('disk full in the committer, state not restored',dict(restore=False),dict(C,cspace=.15,space=.15)),
('hot: many failed syncs',{},dict(C,fail=.1,wfail=.05)),]
def one(a):
    i,sec=a; nm,ch,W=J[i]; m.F.clear(); m.F.update(m.TEXT); m.F.update(FIX); m.F.update(ch); o=io.StringIO()
    with contextlib.redirect_stdout(o): cov,_=m.run(nm,{},W,sec,9000000)
    open(f'off_{i:02d}.txt','w').write(o.getvalue()+str(dict(cov))); return o.getvalue().split('\n')[0]
if __name__=='__main__':
    sec=float(sys.argv[1]); ids=[int(x) for x in sys.argv[2:]] or range(len(J))
    with Pool(4) as p:
        for r in p.imap(one,[(i,sec) for i in ids]): print(r,flush=True)
