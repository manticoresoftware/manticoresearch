#!/usr/bin/env python3
import json, sys, pathlib
p=pathlib.Path(sys.argv[1])/'events.jsonl'
if not p.is_file():
    print("No results"); sys.exit(1)
ev=[json.loads(l) for l in p.read_text().splitlines()]
s=next((e for e in ev if e['kind']=='success'),None)
if not s:
    print("No successful completion"); sys.exit(1)
r=[v for k,v in s['stats'].items() if k.startswith('aggregate') or k.startswith('stored')]
w=[v for k,v in s['stats'].items() if k.startswith('write')]
attempts=sum(v['attempts'] for v in s['admission'].values())
server=sum(v['server_rejected'] for v in s['admission'].values())
ok=sum(v['ok'] for v in r); failed=sum(v['rejected'] for v in r)
first=sum(v['first_rejected'] for v in s['admission'].values())
recovered=sum(v['recovered'] for v in s['admission'].values())
assert first==recovered+failed and attempts==ok+server
stats=dict(ok=ok,failed=failed,logical_rejection_pct=round(100*failed/(failed+ok),4),
   first_rejected=first,recovered=recovered,server_attempts=attempts,server_rejections=server,
   write_rows=sum(v['rows'] for v in w),write_rejections=sum(v['rejected'] for v in w),
   peak_during_rejection_bytes=s['rejection_peak_bytes'],sampled_memory_peak=s['memory_peak_sampled'],
   retained_end_bytes=s['metrics']['visibility_retained_bytes'],
   server_admission_counters={k:v for k,v in s['metrics'].items() if k.startswith("visibility_")},
   restart_verified=any(e['kind']=='restart_verified' for e in ev),
   roles={k:dict(**v,admission=s['admission'][k]) for k,v in s['stats'].items() if k in s['admission']},
   opt=[{k:e[k] for k in ('seconds','outcome','exceeded_slo')} for e in ev if e['kind']=='optimize_finished'])
print("## Retention admission result\n\n```json")
print(json.dumps(stats,indent=2))
print("```")
assert stats['restart_verified'] and stats['retained_end_bytes']<=4096
