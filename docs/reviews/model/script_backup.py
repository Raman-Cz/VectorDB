import m,random
from fixed import FIX
m.F.clear(); m.F.update(m.TEXT)
d=m.Disk(random.Random(1)); e=m.Eng(d); e.serving=False; e.open(); e.serving=True
e.commit([('create','a')],'disk'); e.commit([('put','a','X','old vector','old')],'disk'); e.fl_seal(); e.fl_write(); e.fl_publish()   # X is in a segment
e.commit([('put','a','Y',1,1)],'disk'); e.bk=True; e.fl_seal()                                          # backup starts: flush
e.commit([('put','a','X','new vector','new')],'disk')                                                    # X is replaced while the flush runs
e.fl_write(); e.fl_publish()
print('live database :',m.norm(e.view())); print('restored copy :',e.bkres[0])
