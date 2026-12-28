#!/usr/bin/env python3
"""Summarize independent paired blocks, without pooling heterogeneous CPUs."""
import json,pathlib,statistics,sys
root=pathlib.Path(sys.argv[1])
reports=[json.loads(p.read_text()) for p in sorted(root.rglob("summary.json"))]
repeat=sorted([r for r in reports if r["metadata"]["suite"]=="repeat"],key=lambda r:r["metadata"]["block"])
print("## Matched repeated tests")
print("| Block | CPU model | Mode | SELECT refused (%) | SELECT ok/s | Write rows/s | Retained peak MiB | RSS peak MiB | OPTIMIZE max (s) / cutoff misses / >180 s |")
print("|---|---|---|---:|---:|---:|---:|---:|---|")
for r in reports:
    meta=r["metadata"]
    for name,v in r["cases"].items():
        if "error" in v:
            print(f"| {meta['suite']}/{meta['block']} | {', '.join(meta['cpu_models'])} | {name} | ERROR | | | | | {v['error']} |")
            continue
        d=v["active_seconds"];m=v["sampled_peak"]
        print(f"| {meta['suite']}/{meta['block']} | {', '.join(meta['cpu_models'])} | {name} | {v['select_rejection_pct']:.4f} | {v['select_ok']/d:.1f} | {v['write_rows']/d:.1f} | {m.get('visibility_retained_bytes',0)/1048576:.2f} | {m.get('VmRSS',0)/1024:.1f} | {v['optimize_max_s']:.1f} / {v['optimize_cutoff_misses']} / {v['optimize_over_180s']} |")
print("\n## Within-block ratios to no-wait (median and range across blocks)")
print("| Mode | SELECT rejection %, median [range] | Successful SELECT/s ratio | Write rows/s ratio | p95 stored retrieval ratio |")
print("|---|---|---|---|---|")
def stat(v):
    return f"{statistics.median(v):.3f} [{min(v):.3f}, {max(v):.3f}]" if v else "N/A"
for name in ("no-wait","wait-250","wait-1000","wait-250-budget","wait-1000-budget"):
    rows=[(r["cases"][name],r["cases"]["no-wait"]) for r in repeat if name in r["cases"] and "no-wait" in r["cases"] and "error" not in r["cases"][name] and "error" not in r["cases"]["no-wait"]]
    print(f"| {name} | {stat([v['select_rejection_pct'] for v,b in rows])} | {stat([(v['select_ok']/v['active_seconds'])/(b['select_ok']/b['active_seconds']) for v,b in rows])} | {stat([(v['write_rows']/v['active_seconds'])/(b['write_rows']/b['active_seconds']) for v,b in rows])} | {stat([v['roles']['stored']['p95_ms']/b['roles']['stored']['p95_ms'] for v,b in rows])} |")
print("\n## Pressure coverage / integrity")
for r in reports:
    if r["metadata"]["suite"]=="pressure":print(json.dumps(r.get("pressure_coverage",{}),sort_keys=True))
for r in reports:
    for name,v in r["cases"].items():
        if "error" not in v:print(f"- {r['metadata']['suite']}/{r['metadata']['block']} {name}: restarted {v['restart_verified']} documents, legacy read mismatches={v['read_mismatches']}, frozen rejected transactions verified={v['frozen_rejected_writes_verified']}; post-stop in-flight OPTIMIZE drain {v['optimize_inflight_drain_s']:.2f}s, quiescent FLUSH+OPTIMIZE {v['quiescent_max_s']:.2f}s.")
expected={("repeat",0),("repeat",1),("repeat",2),("pressure",0),("optimize",0)}
actual={(r["metadata"]["suite"],r["metadata"]["block"]) for r in reports}
assert expected==actual,(expected,actual)
assert len(set(r["metadata"]["binary_sha256"] for r in reports))==1,"mixed binaries"
assert all(len(r["metadata"]["cpu_affinity"])==4 for r in reports),"wrong resource controls"
assert all("error" not in v for r in reports for v in r["cases"].values()),"incomplete cases"
assert all(all(n>0 for n in r.get("pressure_coverage",{}).values()) and len(r.get("pressure_coverage",{}))==4 for r in reports if r["metadata"]["suite"]=="pressure"),"pressure paths not exercised"
# Do not mark the performance validation successful if any COW pass still
# exceeds the agreed latency threshold. Cutoff misses during writes are
# reported separately; the load script requires successful quiescent compaction.
slow=[(r['metadata']['suite'],r['metadata']['block'],name,v['optimize_max_s'])
      for r in reports for name,v in r['cases'].items()
      if name!='legacy' and v['optimize_over_180s']>0]
assert not slow, f'COW OPTIMIZE exceeded 180s: {slow}'
