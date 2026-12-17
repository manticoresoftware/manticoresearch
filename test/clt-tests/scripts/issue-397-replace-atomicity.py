#!/usr/bin/env python3
"""Issue #397: SELECT must not observe an intermediate state of REPLACE."""

import concurrent.futures
import http.client
import json
import threading
import time


HOST = "127.0.0.1"
PORT = 9308
READERS = 4


def sql(conn, query):
    conn.request("POST", "/sql?mode=raw", body=query,
                 headers={"Content-Type": "application/x-www-form-urlencoded"})
    response = conn.getresponse()
    body = response.read()
    result = json.loads(body)
    if (response.status != 200 or not isinstance(result, list)
            or len(result) != 1 or result[0].get("error")):
        raise RuntimeError(f"SQL failed: {query[:160]!r}: {body[:500]!r}")
    return result[0]


def connect():
    return http.client.HTTPConnection(HOST, PORT, timeout=30)


def replace(conn, table, size, generation):
    values = ",".join(f"({doc_id}, 'needle {generation}', {generation})"
                      for doc_id in range(1, size + 1))
    result = sql(conn, f"REPLACE INTO {table} (id, body, generation) VALUES {values}")
    if result["total"] != size:
        raise RuntimeError(f"REPLACE affected {result['total']} rows, expected {size}")


def snapshot(conn, table, count_only=False, fullscan=False):
    columns = "COUNT(*) AS n" if count_only else (
        "COUNT(*) AS n, MIN(generation) AS lo, MAX(generation) AS hi")
    where = "" if fullscan else "WHERE MATCH('needle') "
    result = sql(conn, f"SELECT {columns} FROM {table} {where}"
                       "OPTION max_matches=10000, cutoff=0, ranker=none")
    rows = result["data"]
    if len(rows) != 1:
        raise RuntimeError(f"Unexpected aggregate result: {rows!r}")
    return rows[0]


def valid(row, size, count_only=False):
    return not row.get("stored_mismatch") and int(row["n"]) == size and (
        count_only or int(row["lo"]) == int(row["hi"]))


def verify_committed(conn, table, size, generation):
    row = snapshot(conn, table)
    if (not valid(row, size) or int(row["lo"]) != generation):
        raise RuntimeError(f"Invalid committed state: expected {size} rows at "
                           f"generation {generation}, got {row!r}")


def stored_snapshot(conn, table, size, fullscan):
    where = "" if fullscan else "WHERE MATCH('needle')"
    rows = sql(conn, f"SELECT id, generation, body FROM {table} {where} "
                     f"ORDER BY id ASC LIMIT {size} OPTION max_matches=10000, cutoff=0, ranker=none")["data"]
    generations = {int(row["generation"]) for row in rows}
    if len(rows) != size or len(generations) != 1 or any(
            int(row["id"]) != i or row["body"] != f"needle {row['generation']}"
            for i, row in enumerate(rows, 1)):
        return {"n": len(rows), "lo": min(generations, default=-1),
                "hi": max(generations, default=-1), "stored_mismatch": True,
                "sample": rows[:2]}
    generation = generations.pop()
    return {"n": len(rows), "lo": generation, "hi": generation}


def run_case(name, size, rounds, disk=False, stored=False):
    table = f"issue397_{name}"
    with_connection = connect()
    stop = threading.Event()
    ready = threading.Barrier(READERS + 1, timeout=30)
    begun = threading.Event()

    def reader(count_only, fullscan):
        conn = connect()
        checked = 0
        bad = None
        try:
            # Ensure every reader can execute its query before starting writes.
            row = (stored_snapshot(conn, table, size, fullscan) if stored
                   else snapshot(conn, table, count_only, fullscan))
            if not valid(row, size, count_only):
                raise RuntimeError(f"Invalid initial state: {row!r}")
            ready.wait()
            if not begun.wait(timeout=30):
                raise RuntimeError("Writer did not start")
            while not stop.is_set():
                row = (stored_snapshot(conn, table, size, fullscan) if stored
                   else snapshot(conn, table, count_only, fullscan))
                checked += 1
                if not valid(row, size, count_only) and bad is None:
                    bad = row
            return checked, bad
        finally:
            conn.close()

    try:
        sql(with_connection, f"DROP TABLE IF EXISTS {table}")
        sql(with_connection, f"CREATE TABLE {table} (body text, generation integer) "
                             "rt_mem_limit='128M' optimize_cutoff='1000000' "
                             "diskchunk_flush_write_timeout='-1'")
        replace(with_connection, table, size, 0)
        if disk:
            sql(with_connection, f"FLUSH RAMCHUNK {table}")
        verify_committed(with_connection, table, size, 0)
        with concurrent.futures.ThreadPoolExecutor(max_workers=READERS) as pool:
            readers = [pool.submit(reader, i % 2 == 0, i >= 2) for i in range(READERS)]
            try:
                ready.wait()
                begun.set()
                for generation in range(1, rounds + 1):
                    replace(with_connection, table, size, generation)
                    if disk:
                        # The next REPLACE must kill the previous generation in a disk chunk.
                        sql(with_connection, f"FLUSH RAMCHUNK {table}")
            finally:
                stop.set()
                begun.set()
            observations = [future.result() for future in readers]
        verify_committed(with_connection, table, size, rounds)
        if any(checked == 0 for checked, _ in observations):
            raise RuntimeError(f"{name}: a reader did not execute during writer load")
        failures = [bad for _, bad in observations if bad is not None]
        if failures:
            print(f"{name}: NON_ATOMIC_REPLACE: expected {size} rows from one generation; "
                  f"observed {failures!r} ({sum(n for n, _ in observations)} concurrent SELECTs, "
                  f"{rounds} REPLACEs)", flush=True)
            return False
        print(f"{name}: OK", flush=True)
        return True
    finally:
        try:
            sql(with_connection, f"DROP TABLE IF EXISTS {table}")
        finally:
            with_connection.close()


def run_freeze_case():
    """A disk REPLACE waiting for UNFREEZE must not block readers."""
    table = "issue397_freeze"
    control = connect()
    writer = connect()
    reader = http.client.HTTPConnection(HOST, PORT, timeout=5)
    frozen = False
    try:
        sql(control, f"DROP TABLE IF EXISTS {table}")
        sql(control, f"CREATE TABLE {table} (body text, generation integer)")
        replace(control, table, 1, 0)
        sql(control, f"FLUSH RAMCHUNK {table}")
        sql(control, f"FREEZE {table}")
        frozen = True
        with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
            request = pool.submit(replace, writer, table, 1, 1)
            try:
                try:
                    request.result(timeout=0.25)
                except concurrent.futures.TimeoutError:
                    pass
                else:
                    raise RuntimeError("REPLACE unexpectedly completed while disk chunk was frozen")
                verify_committed(reader, table, 1, 0)
                if request.done():
                    raise RuntimeError("REPLACE completed before UNFREEZE")
            finally:
                sql(control, f"UNFREEZE {table}")
                frozen = False
            request.result(timeout=30)
        verify_committed(control, table, 1, 1)
        print("freeze: OK", flush=True)
        return True
    finally:
        if frozen:
            sql(control, f"UNFREEZE {table}")
        try:
            sql(control, f"DROP TABLE IF EXISTS {table}")
        finally:
            control.close()
            writer.close()
            reader.close()


def main():
    # The original one-row reproducer, plus larger batches in RAM and on disk.
    # Run all cases even after detecting a visibility violation.
    results = [
        run_case("single", 1, 2000),
        run_case("ram_batch", 4096, 80),
        run_case("disk_batch", 4096, 20, disk=True),
        run_case("stored_ram", 512, 100, stored=True),
        run_case("stored_disk", 512, 25, disk=True, stored=True),
        run_freeze_case(),
    ]
    if not all(results):
        raise SystemExit(1)


if __name__ == "__main__":
    main()
