#!/usr/bin/env python3
"""Independent writers, deletes, readers and compaction of one RT table."""
import concurrent.futures
import json
from importlib import import_module
import threading

m = import_module("issue-397-replace-atomicity")
sql, connect = m.sql, m.connect


def run_case(multiple_writers):
    table = "issue397_multi" if multiple_writers else "issue397_delete"
    size, rounds = 1024, 40
    writers = 2 if multiple_writers else 1
    control = connect()
    stop = threading.Event()
    ready = threading.Barrier(4 + writers, timeout=30)

    def replace(conn, generation, bucket):
        values = ",".join(f"({i},'needle',{generation},{bucket})"
                          for i in range(bucket * size + 1, (bucket + 1) * size + 1))
        result = sql(conn, f"REPLACE INTO {table} (id,body,generation,bucket) VALUES {values}")
        assert result["total"] == size, result

    def write(bucket):
        conn = connect()
        try:
            ready.wait()
            for generation in range(1, rounds + 1):
                if not multiple_writers:
                    sql(conn, f"DELETE FROM {table} WHERE bucket=0")
                replace(conn, generation, bucket)
        finally:
            conn.close()

    def compact():
        conn = connect()
        try:
            ready.wait()
            for _ in range(8):
                if stop.is_set():
                    break
                sql(conn, f"FLUSH RAMCHUNK {table}")
                sql(conn, f"OPTIMIZE TABLE {table} OPTION sync=1, cutoff=1")
                stop.wait(.03)
        finally:
            conn.close()

    def read(fullscan):
        conn = connect()
        count = 0
        try:
            ready.wait()
            while not stop.is_set():
                where = "" if fullscan else "WHERE MATCH('needle')"
                rows = sql(conn, f"SELECT bucket, COUNT(*) AS n, MIN(generation) AS lo,"
                                 f" MAX(generation) AS hi FROM {table} {where}"
                                 " GROUP BY bucket OPTION cutoff=0, ranker=none")["data"]
                # Each transaction publishes one whole bucket. The separate
                # DELETE transaction may legitimately leave that bucket empty.
                assert len(rows) == writers if multiple_writers else len(rows) <= 1, rows
                for row in rows:
                    assert int(row["n"]) == size and row["lo"] == row["hi"], rows
                count += 1
            return count
        finally:
            conn.close()

    try:
        sql(control, f"DROP TABLE IF EXISTS {table}")
        sql(control, f"CREATE TABLE {table} (body text, generation integer, bucket integer)"
                     " rt_mem_limit='128M' optimize_cutoff='1000000'"
                     " diskchunk_flush_write_timeout='-1'")
        for bucket in range(writers):
            replace(control, 0, bucket)
        sql(control, f"FLUSH RAMCHUNK {table}")
        with concurrent.futures.ThreadPoolExecutor(max_workers=4 + writers) as pool:
            readers = [pool.submit(read, i % 2 == 0) for i in range(3)]
            changes = [pool.submit(write, bucket) for bucket in range(writers)]
            compaction = pool.submit(compact)
            try:
                for task in changes:
                    task.result()
            finally:
                stop.set()
            compaction.result()
            assert all(task.result() > 0 for task in readers)
        assert sql(control, f"SELECT COUNT(*) AS n FROM {table}")["data"][0]["n"] == size * writers
        sql(control, f"DELETE FROM {table} WHERE bucket=0")
        assert sql(control, f"SELECT COUNT(*) AS n FROM {table}")["data"][0]["n"] == size * (writers - 1)
        print(f"{table}: OK", flush=True)
    finally:
        try:
            sql(control, f"DROP TABLE IF EXISTS {table}")
        finally:
            control.close()


def run_facet_case():
    """Fast COUNT(*) and its facet must use the same publication."""
    table, size = "issue397_facet", 1024
    control = connect()
    stop = threading.Event()
    ready = threading.Barrier(5, timeout=30)

    def read():
        conn = connect()
        count, bad = 0, None
        try:
            ready.wait()
            while not stop.is_set():
                conn.request("POST", "/sql?mode=raw",
                             body=f"SELECT COUNT(*) AS n FROM {table} FACET generation",
                             headers={"Content-Type": "application/x-www-form-urlencoded"})
                response = conn.getresponse()
                data = json.loads(response.read())
                assert response.status == 200 and isinstance(data, list) and len(data) == 2, data
                assert all(not result.get("error") for result in data), data
                head = int(data[0]["data"][0]["n"])
                facet = sum(int(row["count(*)"]) for row in data[1]["data"])
                if (head != facet or head not in (0, size)) and bad is None:
                    bad = (head, facet)
                count += 1
            return count, bad
        finally:
            conn.close()

    try:
        sql(control, f"DROP TABLE IF EXISTS {table}")
        sql(control, f"CREATE TABLE {table} (body text, generation integer)"
                     " rt_mem_limit='128M' diskchunk_flush_write_timeout='-1'")
        m.replace(control, table, size, 0)
        sql(control, f"FLUSH RAMCHUNK {table}")
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            readers = [pool.submit(read) for _ in range(4)]
            try:
                ready.wait()
                for generation in range(1, 101):
                    sql(control, f"DELETE FROM {table} WHERE id>0")
                    m.replace(control, table, size, generation)
            finally:
                stop.set()
            observations = [task.result() for task in readers]
        assert all(count > 0 and mismatch is None for count, mismatch in observations), observations
        print(f"{table}: OK", flush=True)
    finally:
        try:
            sql(control, f"DROP TABLE IF EXISTS {table}")
        finally:
            control.close()


if __name__ == "__main__":
    run_case(True)
    run_case(False)
    run_facet_case()
