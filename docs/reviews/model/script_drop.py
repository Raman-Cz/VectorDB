import m,random
from fixed import FIX
for what in ('drop','dropf'):
    bad=0
    for sync in ('marks_files','all'):
        bad=0
        for s in range(400):
            m.F.clear(); m.F.update(m.TEXT); m.F.update(FIX); m.F.update(pub_log_sync=sync)
            d=m.Disk(random.Random(s)); e=m.Eng(d); e.serving=False; e.open(); e.serving=True
            e.commit([('create','a')],'disk'); e.commit([('put','a','X','vector',1)],'disk'); e.fl_seal(); e.fl_write(); e.fl_publish()
            if what=='drop': e.job_start('purge'); e.commit([(what,'a')],'os')      # the drop comes after the purge's flush
            else: e.commit([(what,'a')],'os'); e.job_start('merge')
            for _ in range(2): e.job_step()
            d.power(); E=m.Eng(d); E.serving=False; E.open(); v=m.norm(E.view())
            bad+= v not in ({'a':(True,[('X','vector',1)])},{},{'a':(False,[('X',None,1)])})
        print(what,'log sync rule',sync,': wrong state in',bad,'of 400')
