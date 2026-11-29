"""Make reproducible SQL and an independent float64 exhaustive oracle outside the database."""
import argparse
import gzip
import hashlib
import json
import struct
from pathlib import Path
import numpy as np


def main():
    p=argparse.ArgumentParser()
    p.add_argument("output", type=Path)
    p.add_argument("--rows",type=int,default=10000)
    p.add_argument("--queries",type=int,default=1000)
    p.add_argument("--dim",type=int,default=128)
    p.add_argument("--seed",type=int,default=20261129)
    p.add_argument("--continuous",action="store_true",help="generate general binary32 coordinates from a uniform distribution")
    a=p.parse_args()
    rng=np.random.default_rng(a.seed)
    # Dyadic components are exact float32. Decimal SQL text round-trips without introducing an oracle dependency.
    if a.continuous:
        raw=rng.uniform(-8,8,(a.rows,a.dim)).astype(np.float32)
        qraw=rng.uniform(-8,8,(a.queries,a.dim)).astype(np.float32)
        scale=1
    else:
        raw=rng.integers(-1024,1025,(a.rows,a.dim),dtype=np.int16)
        qraw=rng.integers(-1024,1025,(a.queries,a.dim),dtype=np.int16)
        scale=128
    raw[1]=raw[0]; raw[3]=raw[2]; qraw[0]=raw[0]
    buckets=rng.integers(0,12,a.rows)
    buckets[:4]=0
    x=raw.astype(np.float64)/scale
    x32=x.astype("<f4")
    def literal(row):
        return "["+",".join(format(float(a)/scale,".9g") for a in row)+"]"
    batches=[]; checksum=hashlib.sha256()
    for k in range(0,a.rows,100):
        values=[]
        for i in range(k,min(k+100,a.rows)):
            bucket=int(buckets[i]); tag="r"+str(i%37)
            values.append(f"({i},{bucket},'{tag}','{literal(raw[i])}')")
            checksum.update(struct.pack("<qq",i,bucket)+tag.encode()+b"\0"+x32[i].tobytes())
        batches.append("INSERT INTO items VALUES "+",".join(values))
    ids=np.arange(a.rows)
    all_queries=[]; truth=[]
    for i,v in enumerate(qraw):
        target=i%2==1
        group=(i//2)%12
        indices=ids[buckets==group] if target else ids
        q=v.astype(np.float64)/scale
        dif=x[indices]-q
        distances=np.einsum("ij,ij->i",dif,dif)
        nearby=np.lexsort((indices,distances))[:10]
        filt=f" WHERE bucket={group}" if target else ""
        all_queries.append(f"SELECT id,L2_DISTANCE(v,'{literal(v)}') AS d FROM items{filt} ORDER BY d LIMIT 10")
        truth.append([[int(indices[j]),float(np.sqrt(distances[j]))] for j in nearby])
    data=dict(seed=a.seed,rows=a.rows,queries=a.queries,dim=a.dim,k=10,
              create=f"CREATE TABLE items (id BIGINT PRIMARY KEY,bucket BIGINT,tag VARCHAR(24),v VECTOR({a.dim}))",
              index="CREATE VECTOR INDEX vector_idx ON items(v)",batches=batches,sql=all_queries,
              truth=truth,stored_sha256=checksum.hexdigest())
    blob=json.dumps(data,separators=(",",":"),allow_nan=False).encode()
    a.output.write_bytes(gzip.compress(blob,compresslevel=4,mtime=0))
    print(a.output.name,a.rows,a.queries, hashlib.sha256(a.output.read_bytes()).hexdigest())
if __name__=="__main__":
    main()

