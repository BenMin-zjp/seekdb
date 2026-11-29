"""Exact integer rank checks at row, coordinate-block and heap boundaries."""
import hashlib
import json
import math
import sys
import tempfile
from pathlib import Path
from session import Client

def units(v):
    num, den=float(v).as_integer_ratio()
    return num*((1<<149)//den)

def literal(vec):return "'["+",".join(format(v,".17g") for v in vec)+"]'"

def exercise(exe,env):
    tiny=math.ldexp(1.0,-149); keys=[-110,-109,-108,-73,73,101,102,103,104]
    count=0
    with tempfile.TemporaryDirectory() as dirname:
        c=Client(exe,dirname,env)
        for dim in (1,7,8,9,31,32,33,63,64,65,127,128,129):
            table="t"+str(dim); c.sql(f"CREATE TABLE {table} (s VARCHAR(50),v VECTOR({dim}),id BIGINT PRIMARY KEY)")
            zero=[0.]*dim; candidate={}
            for i,key in enumerate(keys):
                v=[4.+i]*dim
                if key in (-73,73):
                    v=zero.copy();v[0]=1.
                    if dim>1 and key==-73:v[-1]=tiny
                if key==101 and dim>1:v=[0.]*(dim-1)+[3.]
                candidate[key]=v
            def check(rows,k,target):
                order=f"L2_DISTANCE(v,{literal(target)})"
                got=c.sql(f"SELECT id,{order} AS d FROM {table} ORDER BY d LIMIT {k}")["rows"]
                ranked=sorted((sum((units(x)-units(y))**2 for x,y in zip(v,target)),key) for key,v in rows.items())[:k]
                assert [r[0] for r in got]==[key for _,key in ranked],(dim,k,got,ranked)
                assert all(math.isclose(float(v[1]),math.ldexp(math.sqrt(sq),-149),rel_tol=1e-12,abs_tol=1e-300) for v,(sq,_) in zip(got,ranked))
            seen={}
            for i,key in enumerate(keys):
                check(seen,3,zero);count+=1
                v=candidate[key];c.sql(f"INSERT INTO {table} VALUES ('{'a'*(i%7)}',{literal(v)},{key})");seen[key]=v
            c.sql(f"CREATE VECTOR INDEX idx{dim} ON {table}(v)")
            for k in (0,1,3,4,9,12):
                for target in (zero,[1. if i==dim-1 else 0. for i in range(dim)]):
                    check(seen,k,target);count+=1
            if dim>1:
                c.sql(f"UPDATE {table} SET v={literal(seen[73])} WHERE id=-73");seen[-73]=seen[73]
                check(seen,1,zero);count+=1
                c.stop();c.start();check(seen,1,zero);count+=1
        c.stop()
    return count
def mixed_blocks(exe,env):
    dim=33;rows={};count=0;extreme=float.fromhex("0x1.fffffep127");tiny=math.ldexp(1.,-149)
    with tempfile.TemporaryDirectory() as tmp:
        c=Client(exe,tmp,env);c.sql(f"CREATE TABLE m (id BIGINT PRIMARY KEY,g BIGINT,v VECTOR({dim}))")
        for key in range(141):
            shift=(-3 if key<64 else -6)
            v=[math.ldexp(float((i*3+key)%97-48),shift) for i in range(dim)]
            if key in (62,65):v=[1.]+[0.]*(dim-1)
            if key==130:v=[extreme]+[tiny]*(dim-1)
            if key==137:v=[-extreme]+[0.]*(dim-1)
            rows[key]=v;c.sql(f"INSERT INTO m VALUES ({key},{key%4},{literal(v)})")
        c.sql("CREATE VECTOR INDEX grid_index ON m(v)")
        def verify():
            n=0
            for target in ([0.]*dim,[1.]+[0.]*(dim-1),[0.03125]*dim,[tiny]*dim,[-extreme]+[0.]*(dim-1)):
                for where in (False,True):
                    expr=f"L2_DISTANCE(v,{literal(target)})"
                    chosen=sorted((sum((units(x)-units(y))**2 for x,y in zip(v,target)),k) for k,v in rows.items() if not where or k%4==1)[:10]
                    actual=c.sql(f"SELECT id,{expr} AS d FROM m"+(" WHERE g=1" if where else "")+" ORDER BY d LIMIT 10")["rows"]
                    assert [r[0] for r in actual]==[k for _,k in chosen]
                    assert all(math.isclose(r[1],math.ldexp(math.sqrt(val),-149),rel_tol=1e-12,abs_tol=1e-300) for r,(val,_) in zip(actual,chosen))
                    n+=1
            return n
        count+=verify();old=rows[4];outlier=[tiny,extreme]+[0.]*(dim-2)
        c.sql("BEGIN");c.sql(f"UPDATE m SET v={literal(outlier)} WHERE id=4");rows[4]=outlier;count+=verify()
        c.sql("ROLLBACK");rows[4]=old;count+=verify()
        c.sql(f"UPDATE m SET v={literal(outlier)} WHERE id=4");rows[4]=outlier
        c.stop();c.start();count+=verify();c.sql("DELETE FROM m WHERE id=4");del rows[4];count+=verify();c.stop()
    return count

if __name__=="__main__":
    exe=Path(sys.argv[1]).resolve()
    variants={"off":{"MV_NO_FP_SCREEN":"1"},"enabled":{},
              "copied":{"MV_NO_MAPPING":"1"},"scalar":{"MV_SCALAR":"1"},"budget":{"MV_CACHE_BYTES":"64"}}
    counts={k:exercise(exe,dict(v,MV_CERT_VERIFY_ALL="1")) for k,v in variants.items()}
    for k,v in variants.items(): counts[k]+=mixed_blocks(exe,dict(v,MV_CERT_VERIFY_ALL="1"))
    Path(sys.argv[2]).write_text(json.dumps(dict(passed=True,queries=counts,binary_sha256=hashlib.sha256(exe.read_bytes()).hexdigest()))+"\n")
