"""Verify large-table mutation/rollback and terminate an actual recovery before ready."""
from pathlib import Path
import argparse
import json
import os
import selectors
import signal
import subprocess
import tempfile
import time
from session import Client

p=argparse.ArgumentParser()
p.add_argument("binary",type=Path);p.add_argument("output",type=Path)
args=p.parse_args()
binary=args.binary.resolve()
res=dict(rows=4096,text_bytes_per_row=16384,address_limit_MiB=48)
try:
    with tempfile.TemporaryDirectory(prefix="mv-spill-") as d:
        c=Client(binary,d,address_limit=48<<20)
        c.sql("CREATE TABLE big (id BIGINT PRIMARY KEY, payload VARCHAR(16384), flag BIGINT)")
        payload="a"*16384
        for i in range(0,4096,16):
            c.sql("INSERT INTO big VALUES "+",".join(f"({j},'{payload}',0)" for j in range(i,i+16)))
        c.stop(); c.start()
        res["journal_before_update_bytes"]=(Path(d)/"records.mv").stat().st_size
        res["modified"]=c.sql("UPDATE big SET flag=1")["affected_rows"]
        assert res["modified"]==4096
        c.sql("BEGIN")
        assert c.sql("DELETE FROM big WHERE flag=1")["affected_rows"]==4096
        c.sql("ROLLBACK")
        c.stop(kill=True)
        proc=subprocess.Popen([str(binary),"--data-dir",d],stdin=subprocess.PIPE,stdout=subprocess.PIPE)
        sel=selectors.DefaultSelector()
        sel.register(proc.stdout,selectors.EVENT_READ)
        killed=False
        try:
            for _ in range(20000):
                if sel.select(0): break
                stats=Path(f"/proc/{proc.pid}/io").read_text()
                reads=int(next(l.split()[1] for l in stats.splitlines() if l.startswith("rchar:")))
                if reads>=65536:
                    os.kill(proc.pid,signal.SIGSTOP)
                    _,status=os.waitpid(proc.pid,os.WUNTRACED)
                    if os.WIFSTOPPED(status) and not sel.select(0):
                        proc.kill();proc.wait();killed=True;res["recovery_read_bytes_at_stop"]=reads
                    break
        finally:
            if proc.poll() is None:proc.kill();proc.wait()
            proc.stdin.close();proc.stdout.close();sel.close()
        assert killed,"failed to observe a stop during recovery before ready"
        c.start()
        assert c.sql("SELECT id FROM big WHERE flag=1 ORDER BY id DESC LIMIT 1")["rows"]==[[4095]]
        assert c.sql("SELECT id FROM big WHERE flag=0 LIMIT 1")["rows"]==[]
        assert len(c.sql("SELECT id FROM big WHERE flag=1")["rows"])==4096
        c.sql("UPDATE big SET payload='"+"a"*16383+"b' WHERE id=0")
        ordered=c.sql("SELECT id FROM big ORDER BY payload")["rows"]
        assert [v[0] for v in ordered]==list(range(1,4096))+[0]
        res["long_text_sort_checked"]=len(ordered)
        c.stop()
        res["passed"]=True
except Exception as ex:
    res.update(passed=False,error=str(ex))
args.output.write_text(json.dumps(res,indent=2)+"\n")
print(json.dumps(res),flush=True)
raise SystemExit(0 if res["passed"] else 1)
