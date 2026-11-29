"""Exercise mixed WAL formats, exact vector bits and bounded search snapshots."""
import argparse
import hashlib
import json
import math
from pathlib import Path
import random
import struct
import tempfile

from session import Client


def value(word):
    return struct.unpack(">f", struct.pack(">I", word))[0]


def bits(number):
    return struct.unpack(">I", struct.pack(">f", number))[0]


def units(word):
    exponent, fraction = (word >> 23) & 255, word & 0x7fffff
    magnitude = ((0x800000 | fraction) << (exponent - 1)) if exponent else fraction
    return -magnitude if word >> 31 else magnitude


def literal(words):
    return "'[" + ",".join(format(value(w), ".9g") for w in words) + "]'"


def random_words(dim):
    rng = random.Random(8057)
    words = [bits(rng.uniform(-4,4)) for _ in range(dim)]
    words[-1] |= 1
    return words


def values_sql(key, row):
    label, words, group, tail = row
    return f"('{label}',{literal(words)},{key},{group},'{tail}')"


def check_rank(client, table, rows, query, mode, group=None):
    order = f"L2_DISTANCE(v,{literal(query)})"
    where = "" if group is None else f" WHERE g={group}"
    actual = client.sql(f"SELECT id,{order} AS d FROM {table}{where} ORDER BY d LIMIT 7", mode)["rows"]
    q = list(map(units, query))
    ranked = sorted((sum((units(w)-a)**2 for w,a in zip(words,q)), key)
                    for key,(words,g) in rows.items() if group is None or g == group)[:7]
    assert [r[0] for r in actual] == [key for _,key in ranked], (mode, group, actual, ranked)
    for (_,distance), (square,_) in zip(actual, ranked):
        assert math.isclose(distance, math.ldexp(math.sqrt(square), -149), rel_tol=1e-12)


def check_rows(client, expected):
    rows = client.sql("SELECT id,label,v,g,tail FROM t ORDER BY id")["rows"]
    actual = {key:(label, list(map(bits, v)), g, tail) for key,label,v,g,tail in rows}
    assert actual == expected and [r[0] for r in rows] == sorted(expected), actual
    candidates = {k:(r[1],r[2]) for k,r in expected.items()}
    query = [0] * len(next(iter(expected.values()))[1])
    for mode in ("exact", "ann"):
        for group in (None, 1):
            check_rank(client, "t", candidates, query, mode, group)


def decode_payload(encoded, dim, op):
    if op == 2:
        return list(struct.unpack(f"={dim}I", encoded))
    result = []
    for i in range(0, dim, 2):
        pair = int.from_bytes(encoded[5*(i//2):5*(i//2)+5], "little")
        result.append((pair & 0xfffff) << 12)
        if i+1 < dim:
            result.append((pair >> 20) << 12)
        else:
            assert pair < 1 << 20
    return result


def inspect_journal(path, dim):
    data = path.read_bytes()
    pos, live, history = 0, {}, []
    while pos < len(data):
        size, = struct.unpack_from("=Q", data, pos)
        pos += 8
        end = pos + size
        while pos < end:
            op, table, key, count = struct.unpack_from("=BIqI", data, pos)
            pos += 17
            body = data[pos:pos+count]
            pos += count
            assert table == 0 and pos <= end
            if op == 3:
                del live[key]
            if op not in (2, 5):
                continue
            length, = struct.unpack_from("=I", body)
            label = body[4:4+length].decode()
            start = 4 + length
            n = dim*4 if op == 2 else (20*dim+7)//8
            words = decode_payload(body[start:start+n], dim, op)
            group, tail_len = struct.unpack_from("=qI", body, start+n)
            tail = body[start+n+12:]
            assert len(tail) == tail_len
            live[key] = (label, words, group, tail.decode())
            history.append((key, op))
        assert pos == end
        footer, = struct.unpack_from("=Q", data, pos)
        assert footer == size ^ 0x31676f4c4244564d
        pos += 8
    return live, history

def mixed_recovery(exe, reference, root):
    data = root / "mixed"
    journal = data / "records.mv"
    compact = [0x80000000, 0, 0x00001000, 0x00800000, 0x3f800000,
               0xff7ff000, 0x7f7ff000, 0xbf800000, 0x40000000]
    dirty = compact.copy()
    dirty[-1] |= 1  # Only the last component makes this entire row ineligible.
    extremes = [0x7f7fffff, 0xff7fffff, 1, 0x80000001, 0x007fffff,
                0x80000000, 0, 0x3f800001, 0xbf800001]
    off, on = {"MV_PACKED_WAL":"0"}, {"MV_PACKED_WAL":"1"}
    expected = {1:("legacy",compact,1,"a")}
    c = Client(reference or exe, data, off)
    c.sql("CREATE TABLE t (label VARCHAR(40),v VECTOR(9),id BIGINT PRIMARY KEY,g BIGINT,tail VARCHAR(40))")
    c.sql("INSERT INTO t VALUES " + values_sql(1, expected[1]))
    c.stop()
    c = Client(exe, data, on)
    expected.update({2:("packed",compact,1,"尾"), 3:("raw",dirty,2,"b"),
                     4:("extreme",extremes,1,"c"), 6:("random",random_words(9),2,"z")})
    c.sql("INSERT INTO t VALUES " + ",".join(values_sql(k, expected[k]) for k in (2,3,4,6)))
    c.sql("CREATE VECTOR INDEX idx ON t(v)")
    check_rows(c, expected)
    live, initial = inspect_journal(journal, 9)
    assert live == expected and initial == [(1,2),(2,5),(3,2),(4,2),(6,2)], initial

    changed = dict(expected)
    changed[2] = ("packed",dirty,1,"尾")
    changed[3] = ("raw",compact,2,"b")
    def swap():
        c.sql(f"UPDATE t SET v={literal(dirty)} WHERE id=2")
        c.sql(f"UPDATE t SET v={literal(compact)} WHERE id=3")
    c.sql("BEGIN")
    swap()
    good = values_sql(77, expected[2])
    c.sql("INSERT INTO t VALUES "+good+",('x','[1,]',78,1,'y')", error="invalid_vector")
    c.sql("INSERT INTO t VALUES "+good+","+values_sql(1,expected[1]), error="duplicate_key")
    check_rows(c, changed)
    c.sql("ROLLBACK")
    check_rows(c, expected)
    c.sql("BEGIN")
    swap()
    c.sql("COMMIT")
    expected = changed
    c.sql("BEGIN")
    c.sql("DELETE FROM t WHERE id=2")
    c.sql(f"UPDATE t SET v={literal(dirty)} WHERE id=3")
    c.stop(kill=True)
    c = Client(exe, data, off)
    check_rows(c, expected)
    expected[5] = ("off", compact, 1, "d")
    c.sql("INSERT INTO t VALUES "+values_sql(5,expected[5]))
    c.sql("BEGIN")
    c.sql("DELETE FROM t WHERE id=3")
    c.stop()
    c = Client(exe, data, on)
    check_rows(c, expected)
    live, history = inspect_journal(journal, 9)
    assert live == expected and history == initial+[(2,2),(3,5),(5,2)], history
    before = journal.read_bytes()
    c.sql("INSERT INTO t VALUES "+values_sql(77,("torn",compact,1,"e")))
    c.stop()
    frame = journal.read_bytes()[len(before):]
    assert frame[8] == 5
    for cut in (1, len(frame)//2, len(frame)-1):
        truncated = root / f"cut-{cut}"
        truncated.mkdir()
        file = truncated / "records.mv"
        file.write_bytes(before + frame[:cut])
        c = Client(exe, truncated, off)
        check_rows(c, expected)
        c.stop()
        assert file.read_bytes() == before
    return {"raw_puts":sum(op==2 for _,op in history), "compact_puts":sum(op==5 for _,op in history),
            "truncated_frames":3, "initial_writer":"reference" if reference else "candidate-disabled"}

def snapshot_routes(exe, root):
    directory = root / "budget"
    dim, count = 127, 80
    candidates = {}
    for key in range(count):
        v = [bits(((key+3*i) % 41-20)/8) for i in range(dim)]
        if key == count-1:
            v = random_words(dim)
        candidates[key] = (v,key % 2)
    c = Client(exe, directory, {"MV_PACKED_WAL":"1"})
    c.sql(f"CREATE TABLE m (id BIGINT PRIMARY KEY,v VECTOR({dim}),g BIGINT)")
    values = [f"({k},{literal(v)},{g})" for k,(v,g) in candidates.items()]
    c.sql("INSERT INTO m VALUES " + ",".join(values))
    c.sql("CREATE VECTOR INDEX midx ON m(v)")
    c.stop()
    mapped_budget = 32768
    journal_bytes = (directory / "records.mv").stat().st_size
    assert journal_bytes + count*13 + dim*4 <= mapped_budget < count*(dim*4+8)
    reports = {}
    variants = (("default", 8<<20, "0"), ("forced_copy",8<<20,"1"),
                ("mixed_mapping",mapped_budget,"0"), ("disk",64,"0"))
    for name,budget,no_map in variants:
        log = root / (name+".log")
        env = {"MV_PACKED_WAL":"0", "MV_WAL_STATS":"1", "MV_NO_MAPPING":no_map,
               "MV_CACHE_BYTES":str(budget), "MV_CERT_VERIFY_ALL":"1", "MV_NO_FLAT":"0"}
        with log.open("wb") as diagnostics:
            c = Client(exe, directory, env, stderr=diagnostics)
            for mode in ("exact","ann"):
                for group in (None,1):
                    check_rank(c, "m", candidates, candidates[0][0], mode, group)
            rows = c.sql("SELECT id,v,g FROM m ORDER BY id")["rows"]
            assert {k:(list(map(bits,v)),g) for k,v,g in rows} == candidates
            c.stop()
        lines = [s for s in log.read_text().splitlines() if s.startswith("MV_WAL_SNAPSHOT ")]
        assert len(lines) == 1, (name,lines)
        copied20,copied_raw,mapped20,mapped_raw,decoded = map(int,lines[0].split()[1:])
        if name in ("default","forced_copy"):
            assert (copied20,copied_raw,mapped20,mapped_raw,decoded) == (count-1,1,0,0,0)
        elif name == "mixed_mapping":
            assert (copied20,copied_raw,mapped20,mapped_raw) == (0,0,count-1,1) and decoded >= count-1
        else:
            assert not any((copied20,copied_raw,mapped20,mapped_raw,decoded))
        reports[name] = {"copied20":copied20, "copied_raw":copied_raw, "mapped20":mapped20,
                         "mapped_raw":mapped_raw, "mapped_decodes":decoded, "budget":budget}
    return reports


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--reference", type=Path, help="optional legacy ELF for initial journal creation")
    args = parser.parse_args()
    if not __debug__:
        parser.error("run with Python assertions enabled")
    exe = args.binary.resolve()
    reference = args.reference.resolve() if args.reference else None
    report = {"passed":False, "binary_sha256":hashlib.sha256(exe.read_bytes()).hexdigest()}
    if reference:
        report["reference_sha256"] = hashlib.sha256(reference.read_bytes()).hexdigest()
    try:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            report["mixed_recovery"] = mixed_recovery(exe, reference, root)
            report["snapshots"] = snapshot_routes(exe, root)
        report["passed"] = True
    except Exception as exc:
        report["error"] = f"{type(exc).__name__}: {exc}"
        raise
    finally:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(report,indent=2)+"\n",encoding="utf-8")
    print("PASS mixed WAL formats, recovery and four snapshot routes")


if __name__ == "__main__":
    main()
