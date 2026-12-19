#!/usr/bin/env python3
"""Report optimizer progress and the 180s SLO separately from result correctness."""
import datetime as dt
import json
import pathlib
import re
import statistics
import sys

root=pathlib.Path(sys.argv[1])
print(f"## {root.name}")
if not (root/"events.jsonl").exists():
    print("No measurements emitted.")
    sys.exit(0)
events=[json.loads(x) for x in (root/"events.jsonl").read_text().splitlines()]
success=next((e for e in reversed(events) if e["kind"]=="success"),None)
restart=next((e for e in reversed(events) if e["kind"]=="restart_verified"),None)
last=success or next((e for e in reversed(events) if "stats" in e),{})
stats=last.get("stats",{})
reads=[v for k,v in stats.items() if k.startswith(("aggregate","stored"))]
writes=[v for k,v in stats.items() if k.startswith("write")]
print(f"- Completed/restart verified: {bool(success)}/{bool(restart)}")
print(f"- Writes: {sum(v['rows'] for v in writes):,} rows; rejected writes: {sum(v['rejected'] for v in writes)}")
print(f"- Successful SQL read replies: {sum(v['ok'] for v in reads):,}; inconsistent legacy replies: {sum(v.get('mismatches',0) for v in reads):,}; retention rejections: {sum(v['rejected'] for v in reads):,}")
print(f"- Peak RSS: {max((e.get('metrics',{}).get('VmHWM',0) for e in events),default=0)/1024:.1f} MiB")
print(f"- Final retained COW memory: {last.get('metrics',{}).get('visibility_retained_bytes','n/a')}")
logs=[]
for line in (root/"searchd.log").read_text(errors="replace").splitlines():
    m=re.match(r"\[([^]]+)\] ",line)
    if not m:continue
    try:stamp=dt.datetime.strptime(m[1],"%a %b %d %H:%M:%S.%f %Y").replace(tzinfo=dt.timezone.utc).timestamp()
    except ValueError:continue
    if re.search(r"diskchunk \d+\(\d+\), segments",line):logs.append((stamp,"flush",line))
    elif "merged chunks" in line:logs.append((stamp,"merge",line))
starts={e["seq"]:e for e in events if e["kind"]=="optimize_started"}
ends={e["seq"]:e for e in events if e["kind"]=="optimize_finished"}
print()
print("| Attempt | Seconds | >180s | Completed while writing | Result | New chunks | Merges | Min remaining after merge | Publish p95 ms |")
print("|---:|---:|---|---|---|---:|---:|---:|---:|")
for seq,start in sorted(starts.items()):
    end=ends.get(seq)
    finish=end["unix"] if end else events[-1]["unix"]
    t=end["seconds"] if end else finish-start["unix"]
    window=[(kind,line) for stamp,kind,line in logs if start["unix"]<=stamp<=finish]
    merges=[line for kind,line in window if kind=="merge"]
    counts=[int(m[1]) for line in merges for m in [re.search(r"Remaining chunk count: (\d+)",line)] if m]
    pub=sorted(float(m[1])/(1000 if m[2]=="us" else 1) for line in merges for m in [re.search(r"; publish (\d+)(ms|us)\)",line)] if m)
    p95=round(pub[int(.95*(len(pub)-1))],2) if pub else "-"
    print(f"| {seq} | {t:.1f} | {t>=180} | {end.get('while_writing') if end else '-'} | {end.get('outcome') if end else 'incomplete'} | {sum(k=='flush' for k,_ in window)} | {len(merges)} | {min(counts) if counts else '-'} | {p95} |")
print()
print("A completed job is NOT a pass of the 180s latency SLO. Legacy visibility mismatches are deliberately counted without stopping the comparison; COW-on remains strict.")
