#!/usr/bin/env python3
"""Issue #397: a replica also publishes complete REPLACE batches."""
import concurrent.futures
import http.client
from importlib import import_module
import threading
import time

m = import_module("issue-397-replace-atomicity")
TABLE = "issue397_replica"
CLUSTER = "issue397"
SIZE = 512
ROUNDS = 40
PORTS = (1308, 2308)


def connect(port):
    return http.client.HTTPConnection("127.0.0.1", port, timeout=30)


def wait_generation(conn, generation):
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        row = m.snapshot(conn, TABLE, fullscan=True)
        if m.valid(row, SIZE) and int(row["lo"]) == generation:
            return
        time.sleep(.05)
    raise AssertionError(f"replica did not reach generation {generation}: {row}")


def main():
    controls = [connect(port) for port in PORTS]
    stop = threading.Event()
    barrier = threading.Barrier(5, timeout=30)

    def reader(port, fullscan):
        conn = connect(port)
        checked = 0
        try:
            wait_generation(conn, 0)
            barrier.wait()
            while not stop.is_set():
                row = m.stored_snapshot(conn, TABLE, SIZE, fullscan)
                assert m.valid(row, SIZE), (port, row)
                checked += 1
            return checked
        finally:
            conn.close()

    try:
        m.sql(controls[0], f"CREATE TABLE {TABLE} (body text, generation integer)"
                           " rt_mem_limit='128M' optimize_cutoff='1000000'")
        m.sql(controls[0], f"ALTER CLUSTER {CLUSTER} ADD {TABLE}")
        m.replace(controls[0], f"{CLUSTER}:{TABLE}", SIZE, 0)
        for control in controls:
            wait_generation(control, 0)
            m.sql(control, f"FLUSH RAMCHUNK {TABLE}")
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            tasks = [pool.submit(reader, port, fullscan) for port in PORTS for fullscan in (False, True)]
            try:
                barrier.wait()
                for generation in range(1, ROUNDS+1):
                    control = controls[generation % len(controls)]
                    # Avoid certification conflicts unrelated to visibility
                    # when the next writer has not applied the prior batch.
                    wait_generation(control, generation-1)
                    m.replace(control, f"{CLUSTER}:{TABLE}", SIZE, generation)
            finally:
                stop.set()
            assert all(task.result() > 0 for task in tasks)
        for control in controls:
            wait_generation(control, ROUNDS)
            row = m.stored_snapshot(control, TABLE, SIZE, False)
            assert m.valid(row, SIZE) and int(row["lo"]) == ROUNDS, row
        print("issue397_replication: OK", flush=True)
    finally:
        for control in controls:
            control.close()


if __name__ == "__main__":
    main()
