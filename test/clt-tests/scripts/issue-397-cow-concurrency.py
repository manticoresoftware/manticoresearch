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



def run_update_alter_case():
    """Independent UPDATE, REPLACE, ALTER and stored-field reads."""
    table, size, rounds = "issue397_update_alter", 128, 40
    control = connect()
    stop = threading.Event()
    ready = threading.Barrier(5, timeout=30)

    def write_with_schema_retry(conn, query):
        # A DDL transaction may invalidate a concurrent write before commit.
        # This is expected, unlike a partially visible committed generation.
        for attempt in range(20):
            try:
                return sql(conn, query)
            except RuntimeError as error:
                if "table was altered during txn!" not in str(error) or attempt == 19:
                    raise
                conn.close()  # error replies may close the HTTP connection
                stop.wait(.01)

    def replace(conn, generation, bucket):
        values = ",".join(f"({i},'needle {generation}',{generation},{bucket},0)"
                          for i in range(bucket * size + 1, (bucket + 1) * size + 1))
        assert write_with_schema_retry(conn, f"REPLACE INTO {table} (id,body,generation,bucket,flag) VALUES {values}")["total"] == size

    def writer():
        conn = connect()
        try:
            ready.wait()
            for generation in range(1, rounds + 1):
                replace(conn, generation, 0)
        finally:
            conn.close()

    def updater():
        conn = connect()
        try:
            ready.wait()
            for flag in range(1, rounds + 1):
                write_with_schema_retry(conn, f"UPDATE {table} SET flag={flag} WHERE bucket=1")
        finally:
            conn.close()

    def alter():
        conn = connect()
        try:
            ready.wait()
            for _ in range(6):
                sql(conn, f"ALTER TABLE {table} ADD COLUMN extra text")
                sql(conn, f"ALTER TABLE {table} DROP COLUMN extra")
        finally:
            conn.close()

    def reader(fullscan):
        conn = connect()
        count = 0
        try:
            ready.wait()
            where = "" if fullscan else "WHERE MATCH('needle')"
            while not stop.is_set():
                rows = sql(conn, f"SELECT id,body,generation,bucket,flag FROM {table} {where}"
                                 f" ORDER BY id ASC LIMIT {2*size} OPTION cutoff=0,ranker=none")["data"]
                assert len(rows) == 2*size, rows[:2]
                for i, row in enumerate(rows, 1):
                    assert int(row["id"]) == i and row["body"] == f"needle {row['generation']}", row
                    assert int(row["bucket"]) == (i-1)//size, row
                assert len({row["generation"] for row in rows[:size]}) == 1, rows[:2]
                assert all(int(row["generation"]) == 0 for row in rows[size:]), rows[size:size+2]
                assert all(0 <= int(row["flag"]) <= rounds for row in rows[size:])
                count += 1
            return count
        finally:
            conn.close()

    try:
        sql(control, f"DROP TABLE IF EXISTS {table}")
        sql(control, f"CREATE TABLE {table} (body text, generation integer, bucket integer, flag integer)"
                     " rt_mem_limit='128M' optimize_cutoff='1000000' diskchunk_flush_write_timeout='-1'")
        replace(control, 0, 0)
        replace(control, 0, 1)
        sql(control, f"FLUSH RAMCHUNK {table}")
        with concurrent.futures.ThreadPoolExecutor(max_workers=5) as pool:
            readers = [pool.submit(reader, b) for b in (False, True)]
            changes = [pool.submit(fn) for fn in (writer, updater, alter)]
            try:
                for task in changes:
                    task.result()
            finally:
                stop.set()
            assert all(task.result() > 0 for task in readers)
        rows = sql(control, f"SELECT bucket,COUNT(*) AS n,MIN(generation) AS lo,MAX(generation) AS hi,"
                            f" MIN(flag) AS fl,MAX(flag) AS fh FROM {table} GROUP BY bucket ORDER BY bucket ASC")["data"]
        assert [(int(row["n"]),int(row["lo"]),int(row["hi"]),int(row["fl"]),int(row["fh"])) for row in rows] == [
            (size,rounds,rounds,0,0),(size,0,0,rounds,rounds)], rows
        print(f"{table}: OK", flush=True)
    finally:
        try:
            sql(control, f"DROP TABLE IF EXISTS {table}")
        finally:
            control.close()



def run_cache_case():
    """Reuse a cached disk result, then never reuse it across a visibility change."""
    table = "issue397_cache"
    control = connect()
    try:
        sql(control, f"DROP TABLE IF EXISTS {table}")
        sql(control, f"CREATE TABLE {table} (body text, generation integer)")
        rows = ",".join(f"({i},'needle',0)" for i in range(1, 129))
        sql(control, f"INSERT INTO {table} (id,body,generation) VALUES {rows}")
        sql(control, f"FLUSH RAMCHUNK {table}")
        sql(control, "SET GLOBAL qcache_max_bytes=16777216")
        sql(control, "SET GLOBAL qcache_thresh_msec=0")

        def hits():
            return int(list(sql(control, "SHOW STATUS LIKE 'qcache_hits'")["data"][0].values())[1])

        def read(ids):
            before = hits()
            for _ in range(3):
                rows = sql(control, f"SELECT id FROM {table} WHERE MATCH('needle')"
                                    " ORDER BY id ASC LIMIT 200 OPTION threads_ex='1+1'")["data"]
                assert [int(row["id"]) for row in rows] == ids, rows
            assert hits() > before, "query cache did not serve the unchanged visibility version"

        read(list(range(1, 129)))
        sql(control, f"REPLACE INTO {table} (id,body,generation) VALUES (1,'gone',1)")
        sql(control, f"DELETE FROM {table} WHERE id=2")
        read(list(range(3, 129)))
        sql(control, f"FLUSH RAMCHUNK {table}")
        # The old disk chunk has dead rows. Precalculated secondary-index
        # counts must not include them, even when no RAM segments remain.
        rows = sql(control, f"SELECT COUNT(*) AS n FROM {table} WHERE generation=0")["data"]
        assert int(rows[0]["n"]) == 126, rows
        read(list(range(3, 129)))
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
    run_update_alter_case()
    run_cache_case()
