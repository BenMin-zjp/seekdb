"""Two exact-order oracles independent of the engine's floating-point implementation."""
import json
import sys
import tempfile
from decimal import Decimal
from fractions import Fraction
from pathlib import Path
from session import Client

with tempfile.TemporaryDirectory() as path:
    c=Client(Path(sys.argv[1]).resolve(),path)
    mid=Decimal(1)+Decimal(2)**-24
    assert Decimal("1.0000000596046448")>mid
    c.sql("CREATE TABLE a (id BIGINT PRIMARY KEY,v VECTOR(1))")
    c.sql("INSERT INTO a VALUES (1,'[1]'),(2,'[1.0000000596046448]')")
    q="SELECT id,L2_DISTANCE(v,'[1.00000011920928955078125]') AS d FROM a ORDER BY d LIMIT 2"
    rounded=c.sql(q)["rows"]
    vectors=[[1,1,1,134217728],[134217728,1,1,1]]
    exact=[sum(Fraction(x)**2 for x in v) for v in vectors]
    assert exact[0]==exact[1]==18014398509481987
    c.sql("CREATE TABLE b (id BIGINT PRIMARY KEY,v VECTOR(4))")
    c.sql("INSERT INTO b VALUES (1,'[1,1,1,134217728]'),(2,'[134217728,1,1,1]')")
    prefix="SELECT id,L2_DISTANCE(v,'[0,0,0,0]') AS d FROM b ORDER BY d"
    ties={suffix:c.sql(prefix+suffix)["rows"] for suffix in [" LIMIT 1"," ASC"," DESC"]}
    c.stop()
    result=dict(decimal_expected=[2,1],decimal_observed=rounded,
                exact_squared_distance=str(exact[0]),ties=ties)
    result["passed"]=[r[0] for r in rounded]==[2,1] and rounded[0][1]==0 and all(rs[0][0]==1 for rs in ties.values())
    Path(sys.argv[2]).write_text(json.dumps(result,indent=2)+"\n")
    print(json.dumps(result))
    sys.exit(0 if result["passed"] else 1)
