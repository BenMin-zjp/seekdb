"""Independent edge cases for the Linux executable, including real process kills."""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import signal
import subprocess
import tempfile
from session import Client


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("binary", type=Path)
    ap.add_argument("output", type=Path)
    args = ap.parse_args()
    binary = args.binary.resolve()
    checks = {}
    with tempfile.TemporaryDirectory() as tmp:
        c = Client(binary, tmp)
        c.sql("CREATE TABLE a (v VECTOR(2), tag VARCHAR(2), id BIGINT PRIMARY KEY)")
        c.sql("INSERT INTO a VALUES ('[3e38,0]','猫🌙',9223372036854775807),"
              "('[-3e38,0]','甲',-9223372036854775808),('[0,0]','甲',0)")
        vals = c.sql("SELECT id,L2_DISTANCE(v,'[-3e38,0]') AS d FROM a ORDER BY d")["rows"]
        assert [x[0] for x in vals] == [-2**63,0,2**63-1] and math.isclose(vals[-1][1],6e38,rel_tol=1e-6)
        checks["float32_extremes_int64"] = vals
        for value in ["[NaN,0]", "[Infinity,0]", "[1e42,0]", "[1]", "[0,0,0]", "[1,]", "[0,1]garbage","[+-1,0]"]:
            c.sql(f"INSERT INTO a VALUES ('{value}','甲',10)",error=True)
        c.sql("INSERT INTO a VALUES ('[0,0]','猫🌙月',9)",error="value_too_long")
        c.sql("INSERT INTO a VALUES ('[0,0]','甲',9223372036854775808)",error="invalid_integer")
        c.sql("INSERT INTO a VALUES ('[0,0]','甲',+-10)",error="invalid_integer")
        checks["rejected_bad_vectors_strings_bigint"] = 11
        c.sql("CREATE VECTOR INDEX ax ON a(v)")
        c.sql("BEGIN")
        c.sql("UPDATE a SET v='[1,0]' WHERE id=0")
        c.sql("INSERT INTO a VALUES ('[2,0]','甲',7),('[0,0]','甲',0)",error="duplicate_key")
        q="SELECT id,L2_DISTANCE(v,'[1,0]') AS d FROM a WHERE tag='甲' ORDER BY d LIMIT 9"
        assert c.sql(q,"ann")["rows"][0] == [0,0.0]
        c.sql("COMMIT")
        c.sql("BEGIN")
        c.sql("DELETE FROM a WHERE tag='甲'")
        assert c.sql(q)["rows"] == []
        c.stop(kill=True); c.start()
        rows=c.sql(q)["rows"]
        assert [r[0] for r in rows] == [0,-2**63] and rows[0][1]==0
        c.stop(kill=True); c.start()
        assert c.sql(q,"ann")["rows"]==rows
        checks["committed_vector_and_uncommitted_delete_after_two_kills"] = rows
        c.sql("BEGIN")
        c.sql("CREATE TABLE transient (id BIGINT PRIMARY KEY)")
        c.sql("INSERT INTO transient VALUES (3)")
        c.sql("ROLLBACK")
        c.sql("SELECT * FROM transient",error="unknown_table")
        c.sql("INSERT INTO a VALUES ('[1,0]','甲',12); garbage",error=True)
        assert c.sql("SELECT id FROM a WHERE id=12")["rows"] == []
        checks["ddl_rollback_and_trailing_sql_atomicity"] = True
        c.sql("CREATE TABLE quotes (id BIGINT PRIMARY KEY, note VARCHAR(32))")
        c.sql("INSERT INTO quotes VALUES (1,'it''s here'),(2,'')")
        assert c.sql("SELECT note FROM quotes ORDER BY id")["rows"]==[["it's here"],[""]]
        checks["escaped_and_empty_sql_strings"] = True
        c.sql("CREATE TABLE ties (id BIGINT PRIMARY KEY, c VARCHAR(6), v VECTOR(2))")
        c.sql("INSERT INTO ties VALUES (20,'no','[0,0]'),(21,'no','[0,0]'),"
              "(8,'keep','[1,0]'),(3,'keep','[-1,0]'),(50,'no','[0,0]')")
        q="SELECT id,L2_DISTANCE(v,'[0,0]') AS d FROM ties WHERE c='keep' ORDER BY d LIMIT 12"
        expected=[[3,1.0],[8,1.0]]
        for mode in ["exact","ann"]:
            assert c.sql(q,mode)["rows"]==expected
            assert c.sql(q.replace("'keep'","'absent'"),mode)["rows"]==[]
        c.stop()
        c=Client(binary,tmp,{"MV_CACHE_BYTES":"1"})
        assert c.sql(q)["rows"]==expected
        checks["filter_ties_K_exceeds_matches_cache_and_disk"] = expected
        c.sql("CREATE TABLE race (id BIGINT PRIMARY KEY)")
        for i in range(8):
            c.sql("BEGIN")
            base=i*10
            c.sql(f"INSERT INTO race VALUES ({base}),({base+1})")
            c.send("COMMIT")
            c.stop(kill=True); c.start()
            result=c.sql(f"SELECT id FROM race WHERE id>={base} ORDER BY id")["rows"]
            assert result in [[],[[base],[base+1]]],result
        checks["commit_without_response_all_or_none"] = 8
        c.stop()
    args.output.write_text(json.dumps({"binary_sha256":hashlib.sha256(binary.read_bytes()).hexdigest(),
                                       "checks":checks},ensure_ascii=False,indent=2)+"\n")
    print("PASS",len(checks), "groups")
if __name__ == "__main__":
    main()

