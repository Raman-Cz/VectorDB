import m,sys
FIX=dict(pub_log_sync='all',backup='copy_logs',parent_sync='no_manifest',hdr_evidence='epoch',field_by='uid',log_evidence=True)
if __name__=='__main__':
    W=dict(base=m.BASE,schema=m.SCHEMA,cross=m.CROSS)[sys.argv[1]]; off=int(sys.argv[3]); ch=dict(FIX,**(eval(sys.argv[4]) if len(sys.argv)>4 else {}))
    m.F.update(ch); cov,_=m.run(f'fixed, {sys.argv[1]}, seeds from {off} {sys.argv[4:]}',{},W,float(sys.argv[2]),off); print(dict(cov))
