"""Check unaligned, variable-length vector records, snapshot invalidation and projection reuse."""
import hashlib
import json
import math
import sys
import tempfile
from pathlib import Path

from session import Client


def vector_sql(values):
    return "'[" + ",".join(map(str, values)) + "]'"


def check_queries(client, table, data, dimension):
    first = [i % 5 - 2 for i in range(dimension)]
    second = [3 - i % 7 for i in range(dimension)]
    order = f"L2_DISTANCE(v,{vector_sql(first)})"
    other = f"L2_DISTANCE(v,{vector_sql(second)})"
    checks = 0
    predicates = [("", lambda row: True), (" WHERE g=1", lambda row: row[3] == 1),
                  (" WHERE prefix='ab'", lambda row: row[0] == "ab")]
    for where, matches in predicates:
        ranked = []
        for prefix, vector, key, group, tail in data.values():
            if matches((prefix, vector, key, group, tail)):
                square = sum((a-b)**2 for a, b in zip(vector, first))
                other_square = sum((a-b)**2 for a, b in zip(vector, second))
                ranked.append((square, key, math.sqrt(other_square), prefix, tail))
        target = sorted(ranked)[:7]
        for mode in ("exact", "ann"):
            result = client.sql(f"SELECT id,{order} AS d,{other} AS e,prefix,tail FROM {table}{where} ORDER BY d LIMIT 7",mode)
            assert result["columns"] == ["id", "d", "e", "prefix", "tail"]
            expected = [[key, math.sqrt(square), d2, prefix, tail] for square,key,d2,prefix,tail in target]
            assert result["rows"] == expected, (mode, dimension, where, [r[0] for r in result["rows"]])
            checks += 1
    return checks


def exercise(exe, dimension, env):
    key_to_row = {}
    def make_row(key, prefix, offset):
        vector = [(i*17 + offset) % 13 - 6 for i in range(dimension)]
        return (prefix, vector, key, offset % 3, f"tail{offset}")
    def insert(client, row):
        prefix, vector, key, group, tail = row
        client.sql(f"INSERT INTO t VALUES ('{prefix}',{vector_sql(vector)},{key},{group},'{tail}')")
    with tempfile.TemporaryDirectory() as directory:
        c = Client(exe, directory, env)
        c.sql(f"CREATE TABLE t (prefix VARCHAR(12000),v VECTOR({dimension}),id BIGINT PRIMARY KEY,g BIGINT,tail VARCHAR(80))")
        for i,key in enumerate([-(2**63),-5,2**63-1,7,9,13,17,24,31,42,49,58,73,81,92]):
            prefix = ["", "a", "ab", "abc", "长"*1800][i % 5]
            row = make_row(key, prefix, i % 8)
            key_to_row[key] = row
            insert(c,row)
        c.sql("CREATE VECTOR INDEX idx ON t(v)")
        total = check_queries(c, "t", key_to_row, dimension)
        c.sql("BEGIN")
        c.sql("DELETE FROM t WHERE id=7")
        temporary = make_row(7, "ab", 33)
        insert(c, temporary)
        total += check_queries(c, "t", key_to_row | {7:temporary}, dimension)
        c.sql("ROLLBACK")
        total += check_queries(c, "t", key_to_row, dimension)
        c.sql("DELETE FROM t WHERE id=7")
        insert(c, temporary)
        key_to_row[7] = temporary
        key_to_row[9] = ("abcde", [19]*dimension, 9, 1, "rewritten")
        c.sql(f"UPDATE t SET prefix='abcde',v={vector_sql([19]*dimension)},g=1,tail='rewritten' WHERE id=9")
        total += check_queries(c, "t", key_to_row, dimension)
        c.stop(kill=True)
        c = Client(exe, directory, env)
        total += check_queries(c, "t", key_to_row, dimension)
        c.stop()
        return total


if __name__ == "__main__":
    binary = Path(sys.argv[1]).resolve()
    queries = sum(exercise(binary, dim, env) for dim in (1,9,127,129)
                  for env in ({},{"MV_SCALAR":"1"},{"MV_NO_MAPPING":"1"},{"MV_CACHE_BYTES":"1"}))
    report = dict(passed=True, queries=queries, dimensions=[1,9,127,129],
                  oracle="exact integer sums, separate square roots and independent key ordering",
                  binary_sha256=hashlib.sha256(binary.read_bytes()).hexdigest())
    Path(sys.argv[2]).write_text(json.dumps(report,indent=2)+"\n")
    print(queries, "projection / mutation queries verified")
