import m,sys
W=dict(base=m.BASE,schema=m.SCHEMA,cross=m.CROSS)[sys.argv[1]]; ch=eval(sys.argv[3]) if len(sys.argv)>3 else {}
cov,_=m.run(f'text as written, {sys.argv[1]} {ch}',ch,W,float(sys.argv[2])); print(dict(cov))
