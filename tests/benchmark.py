"""Run one paired benchmark configuration on Linux. Each phase owns its data directory and process."""
import argparse
import gzip
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import struct
import subprocess
import tempfile
import time
import uuid
from session import Client

PLANS={"base":{"MV_NO_FLAT":"1","MV_FULL_SORT":"1","MV_NO_POSTINGS":"1","MV_SCALAR":"1","MV_SLOW_QUOTE":"1"},
       "heap":{"MV_NO_FLAT":"1"},"flat_sort":{"MV_FULL_SORT":"1"},
       "flat_no_postings":{"MV_NO_POSTINGS":"1"},"full":{},
       "no_vector_cache":{"MV_NO_FLAT":"1"},"scalar":{"MV_SCALAR":"1"},
       "slow_quote":{"MV_SLOW_QUOTE":"1"},"previous":{"MV_SCALAR":"1","MV_SLOW_QUOTE":"1"},
       "copied_vectors":{"MV_NO_MAPPING":"1"},"reproject":{"MV_NO_PROJECT_REUSE":"1"},
       "copied_reproject":{"MV_NO_MAPPING":"1","MV_NO_PROJECT_REUSE":"1"},
       "general_json":{"MV_GENERAL_JSON":"1"},"always_plain":{"MV_PLAIN_MIN_BYTES":"0"}}


def packet(i,sql):
    return (json.dumps(dict(id=i,op="execute",search_mode="exact",sql=sql),separators=(",",":"))+"\n").encode()


def exchange(c, wire):
    c.proc.stdin.write(wire); c.proc.stdin.flush()
    line=c.proc.stdout.readline()
    if not line:
        raise RuntimeError("process ended in measured interval")
    return line


def io_values(text):
    rows={}
    for line in text.splitlines():
        words=line.split()
        rows[words[0]]=dict((key,int(v)) for key,v in (w.split("=") for w in words[1:]))
    return rows


def writeback_status(cg,dev):
    out=io_values((cg/"io.stat").read_text()).get(dev,{})
    return out.get("rbytes",0)+out.get("wbytes",0)


def proc_usage(proc):
    info=dict(x.split(":",1) for x in Path(f"/proc/{proc.pid}/io").read_text().splitlines())
    mem=dict(x.split(":",1) for x in Path(f"/proc/{proc.pid}/status").read_text().splitlines())
    return dict(B=int(info["read_bytes"])+int(info["write_bytes"]),M=int(mem["VmHWM"].split()[0])*1024,
                method="process_io_and_VmHWM_proxy")


def group(parent):
    if not parent:
        return None
    cg=Path(parent)/("mv-rehearsal-"+uuid.uuid4().hex)
    cg.mkdir()
    try:
        for name,value in [("memory.max",str(2<<30)),("memory.swap.max","0"),("cpu.max","200000 100000")]:
            (cg/name).write_text(value)
    except BaseException:
        cg.rmdir(); raise
    return cg


def roundtrip(c,fixture):
    h=hashlib.sha256()
    for begin in range(0,fixture["rows"],500):
        response=c.sql(f"SELECT id,bucket,tag,v FROM items WHERE id>={begin} AND id<{begin+500} ORDER BY id")
        for i,b,s,vec in response["rows"]:
            h.update(struct.pack("<qq",i,b)+s.encode()+b"\0"+struct.pack("<"+"f"*len(vec),*vec))
    assert h.hexdigest()==fixture["stored_sha256"],(h.hexdigest(),fixture["stored_sha256"])
    return h.hexdigest()


def phase(name,args,f,fixture_wires):
    with tempfile.TemporaryDirectory(prefix="mv-bench-",dir=args.temp) as data:
        di=os.stat(data).st_dev
        dev=f"{os.major(di)}:{os.minor(di)}"
        cg=group(args.cgroup)
        env=dict(PLANS[args.plan])
        c=None
        samples={}
        def sample_memory(label):
            if args.memory_breakdown and cg is not None:
                stat=dict(line.split() for line in (cg/"memory.stat").read_text().splitlines())
                samples[label]=dict(current=int((cg/"memory.current").read_text()),
                                    peak=int((cg/"memory.peak").read_text()),anon=int(stat["anon"]),file=int(stat["file"]))
        try:
            c=Client(args.binary,data,env,cg)
            c.sql(f["create"])
            if name=="query":
                for sql in f["batches"]: c.sql(sql)
                sample_memory("after_load")
                c.sql(f["index"])
                sample_memory("after_index")
                for sql in f["sql"][:8]: c.sql(sql)
                sample_memory("after_warmup")
            wires=fixture_wires[name]
            sections=[int(" WHERE " in sql) for sql in f["sql"]] if name=="query" and args.split_query_time else None
            start=time.perf_counter()
            if sections is None:
                observed=[exchange(c,w) for w in wires]
                elapsed=time.perf_counter()-start
            else:
                per_kind=[0.0,0.0];observed=[];previous=start
                for index,wire in zip(sections,wires):
                    observed.append(exchange(c,wire))
                    now=time.perf_counter()
                    per_kind[index]+=now-previous
                    previous=now
                elapsed=previous-start
            res=dict(T=elapsed)
            if sections is not None:
                res["unfiltered_T"],res["filtered_T"]=per_kind
            res["requests_at_least_4096"]=sum(len(w)-1>=4096 for w in wires)
            if samples:
                sample_memory("after_query")
                res["memory_samples"]=samples
            if cg is None: res.update(proc_usage(c.proc))
            c.stop()
            if cg is not None:
                res.update(B=writeback_status(cg,dev),M=int((cg/"memory.peak").read_text()),
                           method="cgroup_v2_device_io_and_memory_peak",device=dev)
                if res["B"]==0: raise RuntimeError("no attributed data-device writeback")
            # Independent correctness work starts after the measured process has left its cgroup.
            decoded=[json.loads(v) for v in observed]
            assert all(v.get("id")==i+1 and v.get("ok") is True for i,v in enumerate(decoded))
            if name=="write":
                assert all(v["affected_rows"]==min(100,f["rows"]-100*i) for i,v in enumerate(decoded))
                c=Client(args.binary,data,env)
                res["stored_sha256"]=roundtrip(c,f); c.stop()
            else:
                recalls=[[],[]]
                for i,(v,target) in enumerate(zip(decoded,f["truth"])):
                    got=v["rows"]; assert v["columns"]==["id","d"] and len(got)==len(target)
                    expected_ids=[row[0] for row in target]; actual_ids=[row[0] for row in got]
                    assert actual_ids==expected_ids,(i,actual_ids,expected_ids)
                    assert all(math.isclose(a[1],b[1],rel_tol=1e-5,abs_tol=1e-5) for a,b in zip(got,target))
                    if expected_ids:
                        recalls[i%2].append(len(set(actual_ids)&set(expected_ids))/len(expected_ids))
                res["recall_unfiltered"],res["recall_filtered"]=[sum(s)/len(s) for s in recalls]
            return res
        finally:
            if c is not None and c.proc.poll() is None: c.stop(kill=True)
            if cg is not None: cg.rmdir()


def main():
    p=argparse.ArgumentParser()
    p.add_argument("binary",type=Path)
    p.add_argument("fixture",type=Path)
    p.add_argument("output",type=Path)
    p.add_argument("--plan",choices=PLANS,default="full")
    p.add_argument("--cgroup")
    p.add_argument("--temp")
    p.add_argument("--memory-breakdown",action="store_true")
    p.add_argument("--split-query-time",action="store_true",help="time the filtered and unfiltered portions of the query batch")
    a=p.parse_args(); a.binary=a.binary.resolve()
    if a.cgroup=="delegated":
        suffix=Path("/proc/self/cgroup").read_text().strip().split("::")[-1].lstrip("/")
        if not suffix.endswith(".service"):
            raise RuntimeError("start in a delegated transient systemd service")
        parent=Path("/sys/fs/cgroup")/suffix
        driver=parent/"driver"
        driver.mkdir(exist_ok=True)
        (driver/"cgroup.procs").write_text(str(os.getpid()))
        (parent/"cgroup.subtree_control").write_text("+cpu +memory +io")
        a.cgroup=str(parent)
    fixture_bytes=a.fixture.read_bytes();f=json.loads(gzip.decompress(fixture_bytes))
    wires={"write":[packet(i+1,s) for i,s in enumerate(f["batches"])],
           "query":[packet(i+1,s) for i,s in enumerate(f["sql"])]}
    res=dict(plan=a.plan,host=platform.node(),kernel=platform.release(),seed=f["seed"],
             rows=f["rows"],queries=f["queries"],dimension=f["dim"],k=f["k"],
             job=os.environ.get("SLURM_JOB_ID"),affinity=sorted(os.sched_getaffinity(0)),
             binary_sha256=hashlib.sha256(a.binary.read_bytes()).hexdigest(),
             fixture_sha256=hashlib.sha256(fixture_bytes).hexdigest())
    dispatch=subprocess.run([str(a.binary),"--kernel"],env=dict(os.environ,**PLANS[a.plan]),
                            stdout=subprocess.PIPE)
    res["distance_kernel"]=dispatch.stdout.decode().strip() if dispatch.returncode==0 else "previous-scalar"
    for name in ["write","query"]:
        res[name]=phase(name,a,f,wires)
    a.output.write_text(json.dumps(res,indent=2)+"\n")
    print(a.plan,f["seed"],round(res["write"]["T"],4),round(res["query"]["T"],4),res["query"]["method"],flush=True)
if __name__=="__main__":
    main()

