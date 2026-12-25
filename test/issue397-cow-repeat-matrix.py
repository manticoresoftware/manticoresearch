#!/usr/bin/env python3
"""Run matched COW performance blocks (one case at a time, one CPU mask).

Each block is a separate CI runner. Compare against its own no-wait control,
not against a pooled run on another machine. Deliberately classify OPTIMIZE
cutoff misses and >180s separately from result consistency.
"""
import argparse, hashlib, json, os, pathlib, platform, random, shutil, signal, subprocess, sys, time

MiB=1024*1024
SCENARIOS={
    "no-wait":dict(cow=1,wait=0,table=0,global_=0,writer_wait=250),
    "wait-250":dict(cow=1,wait=250,table=0,global_=0,writer_wait=250),
    "wait-1000":dict(cow=1,wait=1000,table=0,global_=0,writer_wait=250),
    "wait-250-budget":dict(cow=1,wait=250,table=32*MiB,global_=64*MiB,writer_wait=250),
    "wait-1000-budget":dict(cow=1,wait=1000,table=32*MiB,global_=64*MiB,writer_wait=250),
    "legacy":dict(cow=0,wait=0,table=0,global_=0,writer_wait=0),
    "tight-4m":dict(cow=1,wait=250,table=4*MiB,global_=8*MiB,writer_wait=250),
    "tight-4m-immediate":dict(cow=1,wait=250,table=4*MiB,global_=8*MiB,writer_wait=0),
}
def parse(path,cow):
    events=[json.loads(l) for l in (path/"events.jsonl").read_text().splitlines()]
    s=next(e for e in events if e["kind"]=="success")
    restart=next(e for e in events if e["kind"]=="restart_verified")
    r=[v for k,v in s["stats"].items() if k.startswith(("aggregate","stored"))]
    w=[v for k,v in s["stats"].items() if k.startswith("write")]
    ok=sum(v["ok"] for v in r)
    fail=sum(v["rejected"] for v in r)
    mismatches=sum(v["mismatches"] for v in r)
    assert ok and sum(x["rows"] for x in w)>0
    assert sum(v["attempts"] for v in s["admission"].values())==ok+fail  # no client retries
    assert sum(v["server_rejected"] for v in s["admission"].values())==fail
    assert s["generation_digest"]==restart["generation_digest"]
    if cow:
        assert mismatches==0
        assert s["metrics"]["visibility_retained_bytes"]<=4096,s["metrics"]
        assert s["metrics"]["visibility_reserved_bytes"]==0 and s["metrics"]["visibility_global_reserved_bytes"]==0,s["metrics"]
    opt=[e for e in events if e["kind"]=="optimize_finished"]
    assert opt, "no OPTIMIZE exercised"
    quiescent=[e["seconds"] for e in events if e["kind"]=="quiescent_optimize_finished"]
    assert quiescent
    stop=max(e["unix"] for e in events if e["kind"]=="stop_writes_and_readers")
    after_stop=[max(0,e["unix"]-stop) for e in opt if e["unix"]>=stop]
    return dict(select_ok=ok,select_failed=fail,select_rejection_pct=100*fail/(ok+fail),
        read_mismatches=mismatches,write_rows=sum(x["rows"] for x in w),
        write_rejected=sum(x["rejected"] for x in w),roles=s["stats"],
        counters={k:v for k,v in s["metrics"].items() if k.startswith("visibility_")},
        sampled_peak=s["memory_peak_sampled"],restart_verified=restart["documents"],
        frozen_rejected_writes_verified=restart.get("frozen_rejected_writes_verified",0),
        active_seconds=next(x["active_seconds"] for x in events if x["kind"]=="phase_start"),
        optimize_attempts=len(opt),optimize_cutoff_misses=sum(e["outcome"]=="cutoff_miss" for e in opt),
        optimize_over_180s=sum(e["exceeded_slo"] for e in opt),
        optimize_max_s=max(e["seconds"] for e in opt),
        optimize_inflight_drain_s=max(after_stop,default=0),quiescent_max_s=max(quiescent),
        optimize_operations=[{k:x[k] for k in ("seq","seconds","outcome","exceeded_slo","while_writing")} for x in opt])
def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("--binary",required=True)
    ap.add_argument("--out",required=True)
    ap.add_argument("--block",type=int,default=0)
    ap.add_argument("--suite",choices=("repeat","optimize","pressure"),required=True)
    ap.add_argument("--duration",type=int,default=600)
    ap.add_argument("--cpus",type=int,default=4)
    ap.add_argument("--port",type=int,default=19308)
    a=ap.parse_args()
    path=pathlib.Path(a.out).resolve();path.mkdir()
    binary=pathlib.Path(a.binary).resolve()
    cpus=sorted(os.sched_getaffinity(0))
    assert len(cpus)>=a.cpus,(cpus,a.cpus)
    os.sched_setaffinity(0,set(cpus[:a.cpus]))
    cpus=sorted(os.sched_getaffinity(0))
    cpuinfo=pathlib.Path("/proc/cpuinfo").read_text()
    models=sorted(set(l.split(":",1)[1].strip() for l in cpuinfo.splitlines() if l.startswith("model name")))
    if a.suite=="repeat":
        cases=["no-wait","wait-250","wait-1000","wait-250-budget","wait-1000-budget"]
        random.Random(397+a.block).shuffle(cases)
    elif a.suite=="optimize":
        cases=["legacy","wait-250"]
        if a.block%2:cases.reverse()
    else:cases=["tight-4m","tight-4m-immediate"]
    with binary.open("rb") as f:sha=hashlib.file_digest(f,"sha256").hexdigest() if hasattr(hashlib,"file_digest") else hashlib.sha256(f.read()).hexdigest()
    meta=dict(suite=a.suite,block=a.block,order=cases,cpu_affinity=cpus,cpu_models=models,platform=platform.platform(),
        binary_sha256=sha,version=subprocess.check_output([str(binary),"--version"],text=True).splitlines()[0],
        cpu_quota=(pathlib.Path("/sys/fs/cgroup/cpu.max").read_text().strip()
                   if pathlib.Path("/sys/fs/cgroup/cpu.max").exists() else "unavailable"),
        memory_total_kib=int(next(l.split()[1] for l in pathlib.Path("/proc/meminfo").read_text().splitlines() if l.startswith("MemTotal:"))))
    print(json.dumps(meta,sort_keys=True),flush=True)
    result=dict(metadata=meta,cases={})
    def save():
        (path/"summary.json").write_text(json.dumps(result,indent=2,sort_keys=True)+"\n")
    save()
    script=pathlib.Path(__file__).with_name("issue397-cow-repeat-load.py")
    for name in cases:
        c=SCENARIOS[name]
        env=dict(os.environ,MANTICORE_RT_COW_WAIT_MS=str(c["wait"]),MANTICORE_RT_COW_TABLE_BUDGET_BYTES=str(c["table"]),
            MANTICORE_RT_COW_GLOBAL_BUDGET_BYTES=str(c["global_"]),MANTICORE_RT_COW_WRITER_WAIT_MS=str(c["writer_wait"]))
        cmd=[sys.executable,str(script),"--binary",str(binary),"--label",str(path/name),"--cow",str(c["cow"]),
            "--duration",str(a.duration),"--buckets","100","--bucket-size","5000","--slow-buckets","40","--mem-limit","8M",
            "--port",str(a.port),"--optimize-every","15" if a.suite=="pressure" else "30","--sample-interval","1",
            "--writers","4" if a.suite=="pressure" else "2","--query-cache","--restart-check","--read-retry-ms","0"]
        if a.suite=="pressure":cmd+=["--freeze-rejected-buckets"]
        print("START",name,flush=True)
        try:
            with (path/f"{name}.log").open("w") as log:
                p=subprocess.Popen(cmd,env=env,stdout=log,stderr=subprocess.STDOUT,start_new_session=True)
                try:rc=p.wait(timeout=a.duration+500)
                except subprocess.TimeoutExpired:
                    os.killpg(p.pid,signal.SIGKILL);p.wait();raise
            assert rc==0,f"workload exited {rc}; see {name}.log"
            report=parse(path/name,c["cow"])
            result["cases"][name]=dict(config=c,**report)
            print("RESULT",name,json.dumps({k:v for k,v in report.items() if k not in ("roles","optimize_operations")},sort_keys=True),flush=True)
            # Successful restart already checked; no need to retain the on-disk data.
            shutil.rmtree(path/name/"data")
        except Exception as e:
            result["cases"][name]=dict(config=c,error=str(e))
            print("FAIL",name,repr(e),flush=True)
        finally:save()
        time.sleep(2)
    errors=[name for name,r in result["cases"].items() if "error" in r]
    if a.suite=="pressure" and not errors:
        counters=[x["counters"] for x in result["cases"].values()]
        coverage=dict(reservation_rejections=sum(x["visibility_reservation_rejects"] for x in counters),
          writer_waits=sum(x["visibility_writer_waits"] for x in counters),writer_rejections=sum(x["visibility_writer_rejects"] for x in counters),
          frozen_verified=sum(x["frozen_rejected_writes_verified"] for x in result["cases"].values()))
        result["pressure_coverage"]=coverage;save()
        print("PRESSURE COVERAGE",json.dumps(coverage),flush=True)
        # Absence of a hit is a coverage failure, not evidence that the
        # writer guard or quota works. Retain all reports for diagnosis.
        if any(n==0 for n in coverage.values()):errors.append("pressure coverage incomplete")
    if errors:raise SystemExit(f"Failed/incomplete cases: {errors}")
if __name__=="__main__":main()
