#!/usr/bin/env python3
"""Check multi-table admission, including partial success with missing sources.

Two disjoint sets of ids, each fitting the global cap independently.
No writer or retired data. A result must be complete or fail the whole
query with an admission error. A partial result is not acceptable even
with a warning, because the client cannot treat missing rows as absent.
"""
import argparse, importlib.util, json, os, pathlib, subprocess, time
spec=importlib.util.spec_from_file_location("repeat_load",pathlib.Path(__file__).with_name("issue397-cow-repeat-load.py"))
load=importlib.util.module_from_spec(spec);spec.loader.exec_module(load)
def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("--binary",required=True);ap.add_argument("--label",required=True)
    ap.add_argument("--global-cap",type=int,default=1536*1024)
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
    env=dict(os.environ,MANTICORE_RT_COW_VISIBILITY="1",MANTICORE_RT_COW_WAIT_MS="0",
             MANTICORE_RT_COW_TABLE_BUDGET_BYTES="0",MANTICORE_RT_COW_GLOBAL_BUDGET_BYTES=str(a.global_cap))
    c=load.connect(a.port)
    with (root/"stdout.log").open("w") as out:
        proc=subprocess.Popen([str(pathlib.Path(a.binary).resolve()),"--config",str(conf),"--nodetach"],env=env,stdout=out,stderr=subprocess.STDOUT)
    n=5000;tables=["stress0","stress1"];violations=0
    def q(table,size):
        return f"SELECT id,body,generation,bucket FROM {table} ORDER BY id ASC LIMIT {size} OPTION cutoff=0,max_matches={size}"
    def verify(rows,beg,count):
        assert len(rows)==count,len(rows)
        for i,r in enumerate(rows,beg):
            assert (int(r["id"]),int(r["bucket"]),int(r["generation"]),r["body"])==(i,(i-1)//n,0,load.payload(i,0)),(i,r)
    def counters():
        return {t:{k:v for k,v in load.status(c,t).items() if k.startswith("visibility_")} for t in tables}
    def emit(**kw):
        line=json.dumps(kw,sort_keys=True);print(line,flush=True)
        with (root/"events.jsonl").open("a") as f:f.write(line+"\n")
    try:
        for _ in range(150):
            if proc.poll() is not None:raise RuntimeError("daemon exited")
            try:load.sql(c,"SHOW TABLES");break
            except Exception:c.close();time.sleep(.1)
        else:raise RuntimeError("startup timeout")
        for i,t in enumerate(tables):
            load.sql(c,f"CREATE TABLE {t} (body text,generation integer,bucket integer) rt_mem_limit='128M' optimize_cutoff='1000000' diskchunk_flush_write_timeout='-1'")
            load.replace(c,i,n,0,insert=True,table=t)
            verify(load.sql(c,q(t,n))["data"],i*n+1,n)
        before=counters()
        assert all(v["visibility_global_reservation_limit"]==a.global_cap and v["visibility_retained_bytes"]==0 for v in before.values()),before
        for i in range(5):
            try:r=load.sql(c,q(",".join(tables),2*n))
            except RuntimeError as e:
                assert a.global_cap and "snapshot reservation budget" in str(e),e
                c.close();emit(kind="explicit_query_failure",attempt=i+1,error=str(e))
                continue
            rows=r["data"]
            if len(rows)==2*n:verify(rows,1,2*n)
            else:
                violations+=1
            emit(kind="multi_source_response",attempt=i+1,global_cap=a.global_cap,rows=len(rows),total=r.get("total"),
                 error=r.get("error"),warning=r.get("warning"),first_id=rows[0]["id"] if rows else None,last_id=rows[-1]["id"] if rows else None)
        for i in range(5):
            try:r=load.sql(c,"SELECT COUNT(*) AS n FROM stress0,stress1")
            except RuntimeError as e:
                assert a.global_cap and "snapshot reservation budget" in str(e),e
                c.close();emit(kind="explicit_count_failure",attempt=i+1,error=str(e));continue
            count=int(r["data"][0]["n"])
            if count!=2*n:violations+=1
            emit(kind="multi_source_count",attempt=i+1,expected=2*n,count=count,error=r.get("error"),warning=r.get("warning"))
        after=counters()
        emit(kind="counters",before=before,after=after,incomplete_successes=violations)
        for i,t in enumerate(tables):
            verify(load.sql(c,q(t,n))["data"],i*n+1,n)
            load.sql(c,f"FLUSH RAMCHUNK {t}")
        verify(load.sql(c,q(",".join(tables),2*n))["data"],1,2*n)
        emit(kind="complete_after_flush",rows=2*n)
        assert violations==0,f"{violations} incomplete multi-table answers returned as success"
    finally:
        c.close();proc.terminate()
        try:proc.wait(timeout=45)
        except subprocess.TimeoutExpired:proc.kill();proc.wait()
if __name__=="__main__":main()
