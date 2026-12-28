#!/usr/bin/env python3
"""Exercise table and global quota refusal with a stable, oversized RAM publication.

The quota is intentionally much smaller than current RAM; no concurrent
writers are needed to make a SELECT fail. A flush makes the same data
available again without changing the limit. Verify stored rows and restart.
"""
import argparse, importlib.util, json, os, pathlib, subprocess, time

spec=importlib.util.spec_from_file_location("repeat_load",pathlib.Path(__file__).with_name("issue397-cow-repeat-load.py"))
load=importlib.util.module_from_spec(spec)
spec.loader.exec_module(load)

def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("--binary",required=True)
    ap.add_argument("--label",required=True)
    ap.add_argument("--scope",choices=("table","global"),required=True)
    ap.add_argument("--port",type=int,default=19308)
    a=ap.parse_args()
    work=pathlib.Path(a.label).resolve()
    work.mkdir()
    (work/"data").mkdir()
    conf=work/"searchd.conf"
    conf.write_text(f"""searchd {{
 listen = 127.0.0.1:{a.port}:http
 listen = 127.0.0.1:{a.port-2}:mysql41
 data_dir = {work}/data
 log = {work}/searchd.log
 pid_file = {work}/searchd.pid
 watchdog = 0
 threads = 8
}}
""")
    budget=32768
    env=dict(os.environ,MANTICORE_RT_COW_VISIBILITY="1",MANTICORE_RT_COW_WAIT_MS="100",
        MANTICORE_RT_COW_TABLE_BUDGET_BYTES=str(budget if a.scope=="table" else 0),
        MANTICORE_RT_COW_GLOBAL_BUDGET_BYTES=str(budget if a.scope=="global" else 0),
        MANTICORE_RT_COW_WRITER_WAIT_MS="250")
    events=open(work/"events.jsonl","w",buffering=1)
    def emit(kind,**kw):
        s=json.dumps(dict(kind=kind,scope=a.scope,**kw),sort_keys=True)
        print(s,flush=True);events.write(s+"\n")
    proc=None
    c=load.connect(a.port)
    def start(name):
        nonlocal proc,c
        c.close()
        with open(work/name,"w") as out:
            proc=subprocess.Popen([str(pathlib.Path(a.binary).resolve()),"--config",str(conf),"--nodetach"],env=env,stdout=out,stderr=subprocess.STDOUT)
        c=load.connect(a.port)
        for _ in range(150):
            if proc.poll() is not None:raise RuntimeError("daemon exited")
            try:load.sql(c,"SHOW TABLES");return
            except Exception:c.close();time.sleep(.1)
        raise RuntimeError("daemon startup timed out")
    def shutdown():
        nonlocal proc
        c.close()
        proc.terminate()
        try:assert proc.wait(timeout=45)==0,"unclean shutdown"
        except subprocess.TimeoutExpired:proc.kill();proc.wait();raise
        proc=None
    def status():
        s=load.metrics(c,"stress",proc.pid)
        assert s["visibility_reservation_limit"]==(budget if a.scope=="table" else 0),s
        assert s["visibility_global_reservation_limit"]==(budget if a.scope=="global" else 0),s
        return s
    n=5000
    q=f"SELECT id,body,generation,bucket FROM stress ORDER BY id ASC LIMIT {n} OPTION cutoff=0,max_matches={n}"
    def check():
        rows=load.sql(c,q)["data"]
        assert len(rows)==n,len(rows)
        for i,r in enumerate(rows,1):
            assert (int(r["id"]),r["body"],int(r["generation"]),int(r["bucket"]))==(i,load.payload(i,0),0,0),(i,r)
    try:
        start("stdout.log")
        load.sql(c,"CREATE TABLE stress (body text,generation integer,bucket integer) rt_mem_limit='128M' optimize_cutoff='1000000' diskchunk_flush_write_timeout='-1'")
        load.replace(c,0,n,0,insert=True)
        before=status()
        assert before["visibility_retained_bytes"]<=4096,before
        assert before["visibility_reserved_bytes"]==0,before
        assert before["disk_chunks"]==0,before
        emit("before",metrics=before)
        for i in range(3):
            t=time.monotonic()
            try:load.sql(c,q)
            except RuntimeError as e:
                assert "snapshot reservation budget" in str(e),str(e)
                c.close()
                emit("explicit_quota_rejection",attempt=i+1,seconds=round(time.monotonic()-t,3),error=str(e))
            else:raise AssertionError("oversized snapshot unexpectedly admitted")
        after=status()
        assert after["visibility_reservation_rejects"]-before["visibility_reservation_rejects"]==3,after
        assert after["visibility_admission_timeouts"]-before["visibility_admission_timeouts"]==3,after
        assert after["visibility_admission_waiters"]==0,after
        assert after["visibility_reserved_bytes"]==0 and after["visibility_global_reserved_bytes"]==0,after
        load.sql(c,"FLUSH RAMCHUNK stress")
        check()
        recovered=status()
        assert recovered["visibility_reserved_bytes"]==0 and recovered["visibility_global_reserved_bytes"]==0,recovered
        emit("recovered_after_flush",metrics=recovered)
        shutdown()
        start("restart-stdout.log")
        check()
        emit("restart_verified",documents=n,metrics=status())
        shutdown()
    finally:
        if proc is not None:
            c.close();proc.terminate()
            try:proc.wait(timeout=45)
            except subprocess.TimeoutExpired:proc.kill();proc.wait()
        events.close()
if __name__=="__main__":main()
