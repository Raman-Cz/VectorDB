"""Does a scan over 8-bit codes with stored error bounds always give the exact top 10, and how many rows must be checked in full?
Row x (minus the mean) is stored as code c, scale s and error e = |x - s*c|. For any query q:
|q.x - q'.(s*c)| <= |q| * e + |q - q'| * |s*c|   (Cauchy-Schwarz), where q' is the query as codes."""
import numpy as np, sys
rng=np.random.default_rng(3); N=100_000; K=10; Q=100
def glove():
    out=[]
    with open(sys.argv[1],encoding="utf8") as f:
        for i,l in enumerate(f):
            if i==N+Q: break
            out.append(np.array(l.rstrip().split(" ")[1:],dtype=np.float32))
    return np.stack(out)
g=glove(); perm=rng.permutation(len(g)); g=g[perm]
rot=np.linalg.qr(rng.standard_normal((768,50)))[0].T.astype(np.float32)
unit=lambda a:a/np.linalg.norm(a,axis=1,keepdims=True)
def enc(x):
    s=np.abs(x).max(1)/127; s[s==0]=1; c=np.rint(x/s[:,None]).astype(np.int8)
    d=c*s[:,None]; return d.astype(np.float32),np.linalg.norm(x.astype(np.float64)-d,axis=1)
def run(name,a,metric,center=True):
    if metric=="cosine": a=unit(a)
    x,q=a[:N],a[N:N+Q]
    mu=x.mean(0) if center else np.zeros(x.shape[1],np.float32)
    xc=x-mu; xd,xe=enc(xc); xn=np.linalg.norm(xd,axis=1)
    qq=(q-mu) if metric=="l2" else q; qd,qe=enc(qq); qn=np.linalg.norm(qq,axis=1)
    est=qd@xd.T; err=qn[:,None]*xe[None]+qe[:,None]*xn[None]+1e-5*qn[:,None]*(xn[None]+xe[None])
    if metric=="l2":
        n2=(xc.astype(np.float64)**2).sum(1); true=2*(qq.astype(np.float64)@xc.astype(np.float64).T)-n2
        mid=2*est-n2; err=2*err
    else: true=qq.astype(np.float64)@xc.astype(np.float64).T; mid=est
    cand=[];ok=0;naive=0
    for i in range(Q):
        kth=np.partition(mid[i]-err[i],-K)[-K]; c=np.flatnonzero(mid[i]+err[i]>=kth); cand.append(len(c))
        t=np.partition(true[i],-K)[-K]; best=c[np.argsort(-true[i][c])[:K]]; ok+=np.sum(true[i][best]>=t)
        nv=np.argpartition(-mid[i],20)[:20]; nv=nv[np.argsort(-true[i][nv])[:K]]; naive+=np.sum(true[i][nv]>=t)
    print(f"{name:44s} {metric:6s} bound: recall {ok/(Q*K):.3f}, full checks median {int(np.median(cand)):6d} max {max(cand):6d} | best 20 codes only: {naive/(Q*K):.3f}")
g768=g@rot
run("GloVe 50",g,"cosine"); run("GloVe 768",g768,"cosine"); run("GloVe 768",g768,"l2"); run("GloVe 768, natural lengths",g768,"dot")
h=g768.copy(); h[:,0]+=30*np.abs(g768).std(); run("768, one position 30x",h,"cosine"); 
h=g768.copy(); h[:,0]*=0; h[:,0]=rng.standard_normal(len(h))*30*g768.std(); run("768, one position 30x and varying",h,"cosine")
run("GloVe 50, 100 added",g+100,"l2")
city=np.column_stack([12.97+rng.standard_normal(N+Q)*.05,77.59+rng.standard_normal(N+Q)*.05]).astype(np.float32); run("city points",city,"l2")
l=g768*np.exp(rng.standard_normal(len(g768)))[:,None].astype(np.float32); run("768, lengths vary a lot",l,"dot")
