#!/usr/bin/env python3
"""Diagnostic-only matched OPTIMIZE experiment; not an acceptance gate.

Reuse the pinned issue #397 workload unchanged (including restart/integrity
checks). Override only merge_chunks_per_job in its private daemon config.
Run each case serially on one CPU mask, varying order across three blocks.
"""
import argparse
import json
import os
import pathlib
import random
import re
import signal
import subprocess
import sys

# The workload starts its --binary with --config and --nodetach; exec the
# real artifact so its PID, exit code and restart handling stay unchanged.
if 'OPTIMIZE_PROBE_BINARY' in os.environ and '--config' in sys.argv:
    conf = pathlib.Path(sys.argv[sys.argv.index('--config') + 1])
    fan_in = int(os.environ['OPTIMIZE_PROBE_FAN_IN'])
    assert fan_in in (2, 8)
    source = conf.read_text()
    source = re.sub(r'^\s*merge_chunks_per_job\s*=.*\n', '', source, flags=re.M)
    source, n = re.subn(r'(?m)^searchd\s*\{', f'searchd {{\n merge_chunks_per_job = {fan_in}', source)
    assert n == 1, 'unexpected generated searchd config'
    conf.write_text(source)
    binary = os.environ['OPTIMIZE_PROBE_BINARY']
    os.execv(binary, [binary, *sys.argv[1:]])


def summarize(path, cow):
    events = [json.loads(line) for line in (path / 'events.jsonl').read_text().splitlines()]
    result = next(e for e in events if e['kind'] == 'success')
    restart = next(e for e in events if e['kind'] == 'restart_verified')
    assert result['generation_digest'] == restart['generation_digest']
    assert restart['documents'] == 500000
    roles = result['stats']
    reads = [v for k, v in roles.items() if k.startswith(('aggregate', 'stored'))]
    writes = [v for k, v in roles.items() if k.startswith('write')]
    ok = sum(v['ok'] for v in reads)
    refused = sum(v['rejected'] for v in reads)
    mismatch = sum(v['mismatches'] for v in reads)
    assert ok > 0 and sum(v['rows'] for v in writes) > 0
    assert sum(v['attempts'] for v in result['admission'].values()) == ok + refused
    assert sum(v['server_rejected'] for v in result['admission'].values()) == refused
    if cow:
        assert mismatch == 0
        for key in ('visibility_reserved_bytes', 'visibility_global_reserved_bytes'):
            assert result['metrics'][key] == 0
        assert result['metrics']['visibility_retained_bytes'] <= 4096
    ops = [e for e in events if e['kind'] == 'optimize_finished']
    in_load = [e for e in ops if e['while_writing']]
    assert ops, 'no optimize attempts'
    duration = next(e['active_seconds'] for e in events if e['kind'] == 'phase_start')
    samples = [e for e in events if e['kind'] == 'sample']
    # The samples surround each operation but are NOT an atomic observation
    # of the chunk count at the SQL return boundary.
    observations = []
    for e in ops:
        started = next(x for x in events if x['kind'] == 'optimize_started' and x['seq'] == e['seq'])
        previous = [s for s in samples if s['unix'] <= started['unix']]
        following = [s for s in samples if s['unix'] >= e['unix']]
        observations.append(dict(seq=e['seq'], seconds=e['seconds'], outcome=e['outcome'], while_writing=e['while_writing'],
            last_sample_chunks_before=previous[-1]['metrics']['disk_chunks'] if previous else None,
            first_sample_chunks_after=following[0]['metrics']['disk_chunks'] if following else None))
    log = (path/'searchd.log').read_text(errors='replace')
    return dict(select_ok=ok, select_refused=refused, select_rejection_pct=100*refused/(ok+refused),
        mismatches=mismatch, rows_per_s=sum(v['rows'] for v in writes)/duration, select_ok_per_s=ok/duration,
        stored_p95_ms=roles['stored']['p95_ms'], slow_stored_p95_ms=roles['stored_slow']['p95_ms'],
        writer_rejections=sum(v['rejected'] for v in writes),
        optimize_attempts=len(ops), optimize_under_load=len(in_load),
        cutoff_misses_under_load=sum(e['outcome']=='cutoff_miss' for e in in_load),
        cutoff_misses_all=sum(e['outcome']=='cutoff_miss' for e in ops),
        over_180s=sum(e['exceeded_slo'] for e in ops), max_optimize_s=max(e['seconds'] for e in ops),
        quiescent_s=max(e['seconds'] for e in events if e['kind']=='quiescent_optimize_finished'),
        max_disk_chunks=max(e['metrics']['disk_chunks'] for e in samples),
        rss_peak_kib=result['memory_peak_sampled']['VmRSS'], retained_peak_bytes=result['memory_peak_sampled']['visibility_retained_bytes'],
        flush_log_count=len(re.findall(r'rt: table stress: diskchunk .* saved in ',log)),
        merge_log_count=log.count('rt: table stress: merged chunks '),
        restart_documents=restart['documents'], operations=observations,
        cutoff_errors=[e['error'] for e in events if e['kind']=='concurrent_optimize_cutoff'])


def main():
    p=argparse.ArgumentParser()
    p.add_argument('--main', type=pathlib.Path, required=True)
    p.add_argument('--pr', type=pathlib.Path, required=True)
    p.add_argument('--workload', type=pathlib.Path, required=True)
    p.add_argument('--out', type=pathlib.Path, required=True)
    p.add_argument('--block', type=int, required=True)
    p.add_argument('--duration', type=int, default=210)
    a=p.parse_args()
    out=a.out.resolve(); out.mkdir()
    cpus=sorted(os.sched_getaffinity(0)); assert len(cpus)>=4
    os.sched_setaffinity(0,set(cpus[:4]))
    cases=[('main-2',a.main,0,2),('main-8',a.main,0,8),('pr-legacy-2',a.pr,0,2),('cow-2',a.pr,1,2),('cow-8',a.pr,1,8)]
    random.Random(397+a.block).shuffle(cases)
    report={'block':a.block,'cpu_affinity':sorted(os.sched_getaffinity(0)), 'order':[c[0] for c in cases], 'cases':{}}
    print(json.dumps(report),flush=True)
    wrapper=pathlib.Path(__file__).resolve()
    assert os.access(wrapper,os.X_OK), 'test wrapper must be executable'
    failed=[]
    for name,binary,cow,fan_in in cases:
        env=dict(os.environ,OPTIMIZE_PROBE_BINARY=str(binary.resolve()),OPTIMIZE_PROBE_FAN_IN=str(fan_in),
            MANTICORE_RT_COW_WAIT_MS='1000' if cow else '0',
            MANTICORE_RT_COW_TABLE_BUDGET_BYTES=str(32*1024*1024) if cow else '0',
            MANTICORE_RT_COW_GLOBAL_BUDGET_BYTES=str(64*1024*1024) if cow else '0',
            MANTICORE_RT_COW_WRITER_WAIT_MS='250' if cow else '0')
        cmd=[sys.executable,str(a.workload.resolve()),'--binary',str(wrapper),'--label',str(out/name),'--cow',str(cow),
             '--duration',str(a.duration),'--buckets','100','--bucket-size','5000','--slow-buckets','40','--mem-limit','8M',
             '--port','19308','--optimize-every','30','--sample-interval','1','--writers','2','--query-cache','--restart-check','--read-retry-ms','0']
        print('START',name,flush=True)
        try:
            with (out/f'{name}.log').open('w') as log:
                proc=subprocess.Popen(cmd,env=env,stdout=log,stderr=subprocess.STDOUT,start_new_session=True)
                try:
                    rc=proc.wait(timeout=a.duration+500)
                except subprocess.TimeoutExpired:
                    os.killpg(proc.pid,signal.SIGKILL); proc.wait(); raise
                assert rc==0, f'workload exited {rc}'
            result=summarize(out/name,cow)
            report['cases'][name]=result
            print('RESULT',name,json.dumps(result),flush=True)
        except Exception as e:
            failed.append(name); report['cases'][name]={'error':str(e)}
            print('FAILED',name,repr(e),flush=True)
        finally:
            (out/'summary.json').write_text(json.dumps(report,indent=2,sort_keys=True)+'\n')
    # Cutoff/SLO misses are measured, not hidden or reclassified as passed.
    # This job only gates experiment coverage and integrity, not OPTIMIZE readiness.
    if failed: raise SystemExit(f'Incomplete cases: {failed}')

if __name__=='__main__': main()
