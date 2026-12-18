#!/usr/bin/env python3
"""Render endurance JSONL as a CI summary; retain all samples in the artifact."""
import json
import pathlib
import sys

path = pathlib.Path(sys.argv[1])
print(f"## {path.parent.name}")
if not path.exists():
    print("No measurements emitted (see setup/workload logs).")
    sys.exit(0)

events = [json.loads(line) for line in path.read_text().splitlines() if line.strip()]
success = next((event for event in reversed(events) if event["kind"] == "success"), None)
restart = next((event for event in reversed(events) if event["kind"] == "restart_verified"), None)
baseline = next((event for event in events if event["kind"] == "baseline"), {})
last = success or next((event for event in reversed(events) if "stats" in event), {})
samples = [event for event in events if event["kind"] == "sample"]
stats = last.get("stats", {})
readers = [v for k,v in stats.items() if k.startswith(("aggregate", "stored"))]
writers = [v for k,v in stats.items() if k.startswith("write")]
compactions = stats.get("flush_optimize", {})
reads = sum(v["ok"] for v in readers)
rejected = sum(v["rejected"] for v in readers)
print(f"- Result: {'PASSED incl. full restart verification' if success and restart else 'INCOMPLETE or FAILED'}")
print(f"- Initial documents: {baseline.get('documents', 0):,}")
print(f"- Elapsed: {last.get('elapsed', 0):.1f} s")
print(f"- Replaced rows: {sum(v['rows'] for v in writers):,}")
print(f"- Successful reads: {reads:,}; rejected reads: {rejected:,} ({100*rejected/max(1,reads+rejected):.3f}%)")
print(f"- Rejected writes: {sum(v['rejected'] for v in writers):,}")
print(f"- Verified stored-field rows: {sum(v['rows'] for k,v in stats.items() if k.startswith('stored')):,}")
print(f"- Concurrent OPTIMIZE successes/cutoff misses: {compactions.get('ok',0)}/{compactions.get('rejected',0)}")
print(f"- Peak RSS: {max((e.get('metrics',{}).get('VmHWM',0) for e in events),default=0)/1024:.1f} MiB")
print(f"- Peak sampled retained memory: {max((e.get('metrics',{}).get('visibility_retained_bytes',0) for e in events),default=0)/2**20:.2f} MiB")
print(f"- Final retained memory: {last.get('metrics',{}).get('visibility_retained_bytes','n/a')} bytes")
print(f"- Qcache hits: {last.get('metrics',{}).get('qcache_hits','n/a')}")
print(f"- Full restart verified: {restart.get('documents',0) if restart else 0:,} documents")
print()
print("| Role | Successful | Rejected | Median ms | p95 ms | Max ms |")
print("|---|---:|---:|---:|---:|---:|")
for k,v in sorted(stats.items()):
    print(f"| {k} | {v['ok']} | {v['rejected']} | {v.get('p50_ms','-')} | {v.get('p95_ms','-')} | {v.get('max_ms','-')} |")
drains=[e for e in events if e['kind'] in ('phase_compacted','idle_complete')]
if drains:
    print()
    print("| Phase | Stage | RSS MiB | Anon RSS MiB | Retained bytes | Disk chunks |")
    print("|---|---|---:|---:|---:|---:|")
    for event in drains:
        m=event["metrics"]
        print(f"| {event['phase']} | {event['kind']} | {m['VmRSS']/1024:.1f} | {m['RssAnon']/1024:.1f} | {m['visibility_retained_bytes']} | {m['disk_chunks']} |")
if samples:
    print()
    print("All 15-second throughput/latency/RSS samples are in events.jsonl.")
