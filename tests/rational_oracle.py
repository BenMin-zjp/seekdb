"""Exact rational distances for mixed exponent vectors, both search modes and both CPU paths."""
from pathlib import Path
from fractions import Fraction
import hashlib
import json
import os
import random
import struct
import sys
import tempfile
from session import Client

exe=Path(sys.argv[1]).resolve()
rng=random.Random(77319)
def f32(n):
    return struct.unpack("f",struct.pack("f",n))[0]
def vec(v):
    return "'["+",".join(repr(x) for x in v)+"]'"

rows=[([f32(rng.choice([-1,1])*2.0**rng.randrange(-140,125)) for _ in range(13)],i%3) for i in range(45)]
rows.extend([(list(reversed(rows[0][0])),0),(rows[0][0][:],0)])
qs=[[0.0]*13,rows[1][0],rows[44][0]]+[row for row,_ in rows[3:10]]
truth=[[sorted((sum((Fraction(x)-Fraction(y))**2 for x,y in zip(row,q)),i) for i,(row,g) in enumerate(rows)
              if group is None or group==g)[:11] for group in [None,0,1]] for q in qs]
n=0
with tempfile.TemporaryDirectory() as d:
    engine=Client(exe,d)
    engine.sql("CREATE TABLE t (id BIGINT PRIMARY KEY,g BIGINT,v VECTOR(13))")
    engine.sql("INSERT INTO t VALUES "+",".join(f"({i},{g},{vec(row)})" for i,(row,g) in enumerate(rows)))
    engine.stop()
    for env in [{},{"MV_SCALAR":"1"},{"MV_CACHE_BYTES":"1"},{"MV_FULL_SORT":"1"}]:
        c=Client(exe,d,env)
        for j,q in enumerate(qs):
            for k,g in enumerate([None,0,1]):
                filt="" if g is None else f" WHERE g={g}"
                sql="SELECT id FROM t"+filt+f" ORDER BY L2_DISTANCE(v,{vec(q)}) LIMIT 11"
                expected=[[i] for _,i in truth[j][k]]
                for mode in ["exact","ann"]:
                    got=c.sql(sql,mode)["rows"]
                    assert expected==got,(env,j,k,expected,got)
                    n+=1
        c.stop()
result=dict(passed=True,queries=n,binary_sha256=hashlib.sha256(exe.read_bytes()).hexdigest(),
            oracle="Fraction over independently rounded binary32 inputs",dimension=13,seed=77319)
Path(sys.argv[2]).write_text(json.dumps(result,indent=2)+"\n")
print(json.dumps(result))
