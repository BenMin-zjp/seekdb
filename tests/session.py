import json
import os
import subprocess
from pathlib import Path


class Client:
    def __init__(self, exe, data, env=None, cg=None, address_limit=None, stderr=None):
        self.seq = 0
        self.exe, self.data = str(exe), str(data)
        self.env = dict(os.environ, **(env or {}))
        self.cg = cg
        self.address_limit = address_limit
        self.stderr = stderr
        self.start()

    def start(self):
        enter = None
        if self.cg or self.address_limit:
            def enter():
                if self.cg:
                    (self.cg / "cgroup.procs").write_text(str(os.getpid()))
                if self.address_limit:
                    import resource
                    resource.setrlimit(resource.RLIMIT_AS,(self.address_limit,self.address_limit))
        self.proc = subprocess.Popen([self.exe, "--data-dir", self.data],
                                     stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     env=self.env, preexec_fn=enter, stderr=self.stderr)
        assert json.loads(self.proc.stdout.readline()) == {"type": "ready"}

    def send(self, sql=None, mode="exact", shutdown=False):
        self.seq += 1
        req = dict(id=self.seq, op="shutdown" if shutdown else "execute")
        if not shutdown:
            req.update(sql=sql, search_mode=mode)
        self.proc.stdin.write(json.dumps(req, ensure_ascii=False).encode() + b"\n")
        self.proc.stdin.flush()

    def recv(self):
        line = self.proc.stdout.readline()
        if not line:
            raise RuntimeError("database exited before response: " + str(self.proc.poll()))
        v = json.loads(line)
        assert v["id"] == self.seq and type(v["ok"]) is bool
        return v

    def sql(self, sql, mode="exact", error=None):
        self.send(sql, mode)
        v = self.recv()
        if error is None:
            assert v["ok"], (sql[:100], v)
        else:
            assert not v["ok"] and (error is True or v["error"]["code"] == error), (sql[:100], v)
        return v

    def stop(self, kill=False):
        if self.proc.poll() is None:
            if kill:
                self.proc.kill()
            else:
                self.send(shutdown=True)
                assert self.recv()["ok"]
            status = self.proc.wait(timeout=15)
            if not kill:
                assert status == 0, status
        self.proc.stdin.close()
        self.proc.stdout.close()

