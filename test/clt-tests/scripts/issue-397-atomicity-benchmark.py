#!/usr/bin/env python3
"""Local A/B benchmark for issue #397. Run against separately started searchd
instances with the same config; enable MANTICORE_RT_COW_VISIBILITY=1 only for B.
The table is recreated per scenario and the initial generation is flushed.
Outputs JSONL; all latencies are client-observed milliseconds.
"""

import argparse
import concurrent.futures
import http.client
import json
import math
import threading
import time


def sql(conn, query):
    conn.request("POST", "/sql?mode=raw", body=query,
                 headers={"Content-Type": "application/x-www-form-urlencoded"})
    response = conn.getresponse()
    payload = response.read()
    result = json.loads(payload)
    if (response.status != 200 or not isinstance(result, list)
            or len(result) != 1 or result[0].get("error")):
        raise RuntimeError(f"SQL failed: {query[:100]}: {payload[:500]!r}")
    return result[0]


TABLE = "issue397_bench"
SCENARIOS = (
    ("read_only", 4, 0, "light"),
    ("write_only", 0, 100, "light"),
    ("mixed_light", 4, 100, "light"),
    ("mixed_aggregate", 4, 100, "aggregate"),
)


def write_query(start, size, generation=1):
    values = ",".join(f"({i}, 'needle group{i % 16} search benchmark', {generation})"
                      for i in range(start, start + size))
    return f"REPLACE INTO {TABLE} (id, body, generation) VALUES {values}"


def stats(xs, seconds):
    if not xs:
        return None
    xs = sorted(xs)
    def pct(p):
        return round(xs[max(0, math.ceil(len(xs) * p) - 1)] * 1000, 3)
    return {"ops": len(xs), "ops_s": round(len(xs) / seconds, 1),
            "p50_ms": pct(.50), "p95_ms": pct(.95), "p99_ms": pct(.99)}


def run(args, scenario, readers, batch, query_type):
    def connect():
        return http.client.HTTPConnection(args.host, args.port, timeout=60)

    control = connect()
    try:
        sql(control, f"DROP TABLE IF EXISTS {TABLE}")
        sql(control, f"CREATE TABLE {TABLE} (body text, generation integer) "
                     "rt_mem_limit='256M' optimize_cutoff='1000000' "
                     "diskchunk_flush_write_timeout='-1'")
        for start in range(1, args.docs + 1, 1000):
            size = min(1000, args.docs - start + 1)
            assert sql(control, write_query(start, size, 0))["total"] == size
        sql(control, f"FLUSH RAMCHUNK {TABLE}")

        epochs = {}
        def begin():
            epochs["start"] = time.perf_counter() + args.warmup
            epochs["end"] = epochs["start"] + args.seconds

        barrier = threading.Barrier(readers + int(batch > 0), action=begin, timeout=60)
        def worker(is_writer, index):
            conn = connect()
            samples = []
            invalid = 0
            iter_no = 0
            try:
                # Precompute the write queries, cycling through the same ID ranges.
                if is_writer:
                    queries = [write_query(start, batch)
                               for start in range(1, args.docs - batch + 2, batch)]
                elif query_type == "light":
                    queries = [f"SELECT id FROM {TABLE} WHERE MATCH('group{i}') "
                               "LIMIT 20 OPTION ranker=none" for i in range(16)]
                else:
                    queries = [f"SELECT COUNT(*) AS n, SUM(generation) AS s FROM {TABLE} "
                               "WHERE MATCH('needle') OPTION cutoff=0, ranker=none"]
                barrier.wait()
                while True:
                    t0 = time.perf_counter()
                    if t0 >= epochs["end"]:
                        break
                    result = sql(conn, queries[(iter_no + index) % len(queries)])
                    t1 = time.perf_counter()
                    iter_no += 1
                    if is_writer:
                        ok = result["total"] == batch
                    elif query_type == "light":
                        ok = len(result["data"]) == 20
                    else:
                        ok = int(result["data"][0]["n"]) == args.docs
                    if t0 >= epochs["start"] and t1 <= epochs["end"]:
                        samples.append(t1 - t0)
                        invalid += not ok
                    if is_writer and not ok:
                        raise RuntimeError(f"REPLACE affected unexpected row count {result}")
                return samples, invalid
            finally:
                conn.close()

        with concurrent.futures.ThreadPoolExecutor(max_workers=readers + int(batch > 0)) as pool:
            rr = [pool.submit(worker, False, i) for i in range(readers)]
            ww = [pool.submit(worker, True, 0)] if batch else []
            r, w = ([f.result() for f in fs] for fs in (rr, ww))
        return {"scenario": scenario, "docs": args.docs, "readers": readers, "batch": batch,
                "read": stats([x for measures, _ in r for x in measures], args.seconds),
                "write": stats([x for measures, _ in w for x in measures], args.seconds),
                "invalid_reads": sum(bad for _, bad in r)}
    finally:
        try:
            sql(control, f"DROP TABLE IF EXISTS {TABLE}")
        finally:
            control.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=9308)
    parser.add_argument("--docs", type=int, default=100000)
    parser.add_argument("--seconds", type=float, default=8)
    parser.add_argument("--warmup", type=float, default=2)
    parser.add_argument("--repeat", type=int, default=3)
    parser.add_argument("--scenario", choices=[x[0] for x in SCENARIOS])
    args = parser.parse_args()
    if args.docs < 1000 or args.seconds <= 0 or args.warmup < 0 or args.repeat < 1:
        parser.error("docs >= 1000, seconds > 0, warmup >= 0, repeat >= 1 required")
    for trial in range(args.repeat):
        for scenario in SCENARIOS:
            if not args.scenario or scenario[0] == args.scenario:
                print(json.dumps({"trial": trial + 1, **run(args, *scenario)}), flush=True)


if __name__ == "__main__":
    main()
