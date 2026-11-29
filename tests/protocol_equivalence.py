"""Compare protocol responses, transaction state and restarts with the general JSON input path."""
from pathlib import Path
import argparse
import hashlib
import itertools
import json
import tempfile

from session import Client


def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("binary",type=Path)
    ap.add_argument("output",type=Path)
    ap.add_argument("--reference",type=Path)
    args=ap.parse_args()
    exe=args.binary.resolve()
    scan="SELECT id,s FROM t ORDER BY id"
    def message(i,sql,**fields):
        return json.dumps(dict(id=i,op="execute",sql=sql,**fields),ensure_ascii=False,separators=(",",":")).encode()
    def raw(client,packet):
        client.proc.stdin.write(packet+b"\n")
        client.proc.stdin.flush()
        response=client.proc.stdout.readline()
        assert response
        return response
    with tempfile.TemporaryDirectory() as path:
        root=Path(path)
        configurations=[(exe,{}),(exe,{"MV_GENERAL_JSON":"1"}),(exe,{"MV_PLAIN_MIN_BYTES":"4096"})]
        if args.reference: configurations.append((args.reference.resolve(),{}))
        clients=[Client(binary,root/str(i),env) for i,(binary,env) in enumerate(configurations)]
        packets=hashlib.sha256();checks=0
        def compare(packet):
            nonlocal checks
            packets.update(packet+b"\n")
            responses=[raw(c,packet) for c in clients]
            assert all(x==responses[0] for x in responses), (packet[:100],responses)
            checks+=1
            return json.loads(responses[0])
        compare(message(0,"CREATE TABLE t (id BIGINT PRIMARY KEY,s VARCHAR(4096))"))
        insert=message(1,"INSERT INTO t VALUES (41,'steady')")
        for suffix in (b"{}",b"\x0b",b","):
            answer=compare(insert+suffix)
            assert answer["id"] is None and answer["error"]["code"]=="invalid_request"
            assert compare(message(2,scan))["rows"]==[]
        assert compare(insert+b" \t\r")["ok"]
        # The former general parser treated a raw NUL as end-of-input.
        nul_packet=message(1,scan)+b"\x00"
        nul_out=[json.loads(raw(c,nul_packet)) for c in clients]
        assert all(v["id"] is None and v["error"]["code"]=="invalid_request" for v in nul_out[:3])
        if args.reference and nul_out[3]["ok"]: assert nul_out[3]["rows"]==[[41,"steady"]]
        for mode,code in ((None,"invalid_request"),("bad","invalid_mode")):
            assert compare(message(3,"DELETE FROM t",search_mode=mode))["error"]["code"]==code
        duplicate=br'{"id":6,"op":"execute","sql":"DELETE FROM t","s\u0071l":"SELECT id,s FROM t ORDER BY id","extra":{"sql":"DELETE FROM t"}}'
        assert compare(duplicate)["rows"]==[[41,"steady"]]
        flip=br'{"id":6,"op":"execute","sql":"DELETE FROM t","sql":"SELECT id,s FROM t ORDER BY id"}'
        assert compare(flip)["rows"]==[[41,"steady"]]
        fields=[b'"id":23',b'"op":"execute"',b'"sql":"SELECT id FROM t"',b'"search_mode":"ann"']
        for pair in itertools.permutations(fields):
            assert compare(b" \t{ "+b" , ".join(pair)+b" }\r")["rows"]==[[41]]
        ordinary=message(23,scan)
        for n in (4095,4096,4097,10000):
            assert compare(ordinary+b" "*(n-len(ordinary)))["rows"]==[[41,"steady"]]
            assert compare(duplicate+b" "*(n-len(duplicate)))["rows"]==[[41,"steady"]]
        for value in (None,True,0,-1,1.0,"1",[3],{"index":2},2**53+1,2**63-1,2**63,2**64-1,-2**63):
            result=compare(message(value,scan))
            assert result["id"]==value and type(result["id"]) is type(value)
        for wire_id in (b"-0",b"0.0",b"1e2",b"01",b"+1",b"1e",b"--1"):
            compare(b'{"id":'+wire_id+b',"op":"execute","sql":"SELECT id FROM t"}')
        assert compare(b'{"op":"execute","sql":"DELETE FROM t"}')["error"]["code"]=="invalid_request"
        for pad in range(34):
            prefix=b'{"id":7,"op":"execute","sql":"' + b" "*pad
            for quoted in (b"SELECT id FROM t",br"SELECT id\u0020FROM t",b"SELECT id FROM t\x7f"):
                compare(prefix+quoted+b'"}')
            for broken in (br"\x",b"\x08"):
                assert not compare(prefix+broken+b'"}')["ok"]
            # Error messages from malformed UTF-8 must themselves be valid JSON.
            bad=prefix+b"\x80"+b'"}'
            new_outputs=[raw(c,bad) for c in clients[:3]]
            assert all(out==new_outputs[0] for out in new_outputs)
            assert json.loads(new_outputs[0])["error"]["code"]=="invalid_request"
        unicode_sql="INSERT INTO t VALUES (50,'中文'),(51,'a\"b'),(52,'a\\\\b')"
        assert compare(message(8,unicode_sql))["affected_rows"]==3
        assert compare(message(9,"BEGIN"))["ok"]
        assert compare(message(10,"DELETE FROM t"))["affected_rows"]==4
        assert compare(message(11,"ROLLBACK"))["ok"]
        before=compare(message(12,scan))["rows"]
        assert len(before)==4 and before[0]==[41,"steady"]
        for c in clients:
            c.stop()
            c.start()
        assert compare(message(13,scan))["rows"]==before
        for c in clients:c.stop()
    result=dict(passed=True,queries=checks,paths=len(configurations),input_sha256=packets.hexdigest(),
                malformed_raw_nul=[{"id":v["id"],"ok":v["ok"]} for v in nul_out],
                invalid_encoding_recoveries=34,
                binary_sha256=hashlib.sha256(exe.read_bytes()).hexdigest(),
                reference_sha256=hashlib.sha256(args.reference.read_bytes()).hexdigest() if args.reference else None)
    args.output.write_text(json.dumps(result,indent=2)+"\n")
    print(checks,"byte-identical protocol responses on",len(configurations),"paths")


if __name__=="__main__":
    main()
