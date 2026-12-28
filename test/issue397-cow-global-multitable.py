#!/usr/bin/env python3
"""Global reservation budget across two independent RT tables; no writers.

Only the global quota is enabled. Each table individually fits in it, but
two simultaneous RAM snapshots do not. Test actual server admission, not
only a synthetic atomic counter. All successful SELECTs must be complete.
"""
import argparse, concurrent.futures, importlib.util, json, os, pathlib, subprocess, threading, time

spec=importlib.util.spec_from_file_location("repeat_load",pathlib.Path(__file__).with_name("issue397-cow-repeat-load.py"))
load=importlib.util.module_from_spec(spec);spec.loader.exec_module(load)

def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("--binary",required=True);ap.add_argument("--label",required=True)
    ap.add_argument("--port",type=int,default=19338)
    a=ap.parse_args()
    root=pathlib.Path(a.label).resolve();root.mkdir();(root/"data").mkdir()
    conf=root/"searchd.conf"
    conf.write_text(f"""searchd {{
 listen = 127.0.0.1:{a.port}:http
 listen = 127.0.0.1:{a.port-2}:mysql41
 data_dir = {root}/data
 log = {root}/searchd.log
 pid_file = {root}/searchd.pid
 watchdog = 0
 threads = 8
}}
""")
    cap=1536*1024;n=5000
    env=dict(os.environ,MANTICORE_RT_COW_VISIBILITY="1",MANTICORE_RT_COW_WAIT_MS="0",
             MANTICORE_RT_COW_TABLE_BUDGET_BYTES="0",MANTICORE_RT_COW_GLOBAL_BUDGET_BYTES=str(cap))
    proc=None;c=load.connect(a.port)
    def start(name):
        nonlocal proc,c
        c.close()
        with (root/name).open("w") as out:
            proc=subprocess.Popen([str(pathlib.Path(a.binary).resolve()),"--config",str(conf),"--nodetach"],env=env,stdout=out,stderr=subprocess.STDOUT)
        c=load.connect(a.port)
        for _ in range(150):
            if proc.poll() is not None:raise RuntimeError("daemon exited")
            try:load.sql(c,"SHOW TABLES");return
            except Exception:c.close();time.sleep(.1)
        raise RuntimeError("startup timeout")
    def shutdown():
        nonlocal proc
        c.close();proc.terminate()
        try:assert proc.wait(timeout=45)==0
        except subprocess.TimeoutExpired:proc.kill();proc.wait();raise
        proc=None
    def read(conn,table,bucket):
        rows=load.sql(conn,f"SELECT id,body,generation,bucket FROM {table} ORDER BY id ASC LIMIT {n} OPTION cutoff=0,max_matches={n}")["data"]
        assert len(rows)==n,(table,len(rows))
        for i,r in enumerate(rows,bucket*n+1):
            assert (int(r["id"]),int(r["bucket"]),int(r["generation"]),r["body"])==(i,bucket,0,load.payload(i,0)),(table,i,r)
    tables=[f"stress{i}" for i in (0,1)]
    def status(table):
        r=load.metrics(c,table,proc.pid)
        assert r["visibility_global_reservation_limit"]==cap and r["visibility_reservation_limit"]==0,r
        assert r["visibility_retained_bytes"]<=4096,r
        return r
    def emit(**kw):
        line=json.dumps(kw,sort_keys=True)
        print(line,flush=True)
        with (root/"results.jsonl").open("a") as log:log.write(line+"\n")
    try:
        start("stdout.log")
        for i,t in enumerate(tables):
            load.sql(c,f"CREATE TABLE {t} (body text,generation integer,bucket integer) rt_mem_limit='128M' optimize_cutoff='1000000' diskchunk_flush_write_timeout='-1'")
            load.replace(c,i,n,0,insert=True,table=t)
            read(c,t,i) # each table individually fits
        baseline=[status(t) for t in tables]
        assert all(r["disk_chunks"]==0 and r["visibility_global_reserved_bytes"]==0 for r in baseline),baseline
        barrier=threading.Barrier(16)
        def worker(i):
            k=i%2;conn=load.connect(a.port);ok=reject=0
            try:
                for _ in range(8):
                    barrier.wait(timeout=15)
                    try:read(conn,tables[k],k);ok+=1
                    except RuntimeError as e:
                        assert "snapshot reservation budget" in str(e),str(e)
                        reject+=1;conn.close()
                return k,ok,reject
            except BaseException:barrier.abort();raise
            finally:conn.close()
        peak=0
        with concurrent.futures.ThreadPoolExecutor(max_workers=16) as ex:
            fs=[ex.submit(worker,i) for i in range(16)]
            while not all(f.done() for f in fs):
                peak=max(peak,status(tables[0])["visibility_global_reserved_bytes"])
                time.sleep(.002)
            counts=[f.result() for f in fs]
        final=[status(t) for t in tables]
        assert all(r["visibility_reserved_bytes"]==0 and r["visibility_global_reserved_bytes"]==0 for r in final),final
        rejected=sum(x[2] for x in counts);ok=sum(x[1] for x in counts)
        assert ok>0 and rejected>0 and ok+rejected==128,(ok,rejected)
        counter_delta=sum(f["visibility_reservation_rejects"]-b["visibility_reservation_rejects"] for f,b in zip(final,baseline))
        assert counter_delta==rejected,(counter_delta,rejected,final)
        emit(kind="concurrent_global_quota",ok=ok,rejected=rejected,by_table={t:{"ok":sum(x[1] for x in counts if x[0]==i),"rejected":sum(x[2] for x in counts if x[0]==i)} for i,t in enumerate(tables)},sampled_peak=peak,global_cap=cap,final=final)
        for i,t in enumerate(tables):read(c,t,i);load.sql(c,f"FLUSH RAMCHUNK {t}")
        shutdown();start("restart-stdout.log")
        for i,t in enumerate(tables):read(c,t,i)
        emit(kind="restart_verified",documents=2*n)
        shutdown()
    finally:
        if proc is not None:
            c.close();proc.terminate()
            try:proc.wait(timeout=45)
            except subprocess.TimeoutExpired:proc.kill();proc.wait()
if __name__=="__main__":main()
