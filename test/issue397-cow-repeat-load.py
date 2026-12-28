#!/usr/bin/env python3
"""Sustained COW issue #397 validation with real RT queries and compaction.

Run on Linux with a built searchd in a fresh working directory, e.g.:
  python3 test/issue397-cow-endurance.py --binary build/src/searchd --restart-check
The script starts its own daemon and writes JSONL results in --label.
"""
import argparse, collections, http.client, json, os, re, hashlib
import pathlib, random, statistics, subprocess, threading, time, traceback

def connect(port, timeout=180):
    return http.client.HTTPConnection("127.0.0.1",port,timeout=timeout)

def sql(conn, query):
    conn.request("POST","/sql?mode=raw",body=query,
                 headers={"Content-Type":"application/x-www-form-urlencoded"})
    response=conn.getresponse()
    raw=response.read()
    try: result=json.loads(raw)
    except Exception as e: raise RuntimeError(f"invalid HTTP result {response.status}: {raw[:300]!r}") from e
    if response.status!=200 or not isinstance(result,list) or len(result)!=1 or result[0].get("error"):
        raise RuntimeError(f"{query[:120]} -> {raw[:500]!r}")
    return result[0]

def payload(docid,generation):
    return f"needle {generation} doc{docid} " + ("abcdefghijklmnopqrstuvwxyz0123456789" * 3)

def replace(conn,bucket,size,generation,insert=False,table="stress"):
    a=bucket*size+1
    vals=",".join(f"({i},'{payload(i,generation)}',{generation},{bucket})" for i in range(a,a+size))
    query=("INSERT" if insert else "REPLACE")+f" INTO {table} (id,body,generation,bucket) VALUES "+vals
    r=sql(conn,query)
    assert int(r["total"])==size,r

def status(conn,table):
    rows=sql(conn,f"SHOW TABLE {table} STATUS")["data"]
    ans={}
    for row in rows:
        vals=list(row.values())
        if len(vals)==2:
            try: ans[str(vals[0])]=int(vals[1])
            except (ValueError,TypeError): ans[str(vals[0])]=vals[1]
    return ans

def mem(pid):
    out={}
    for line in pathlib.Path(f"/proc/{pid}/status").read_text().splitlines():
        k,_,v=line.partition(":")
        if k in ("VmRSS","VmHWM","RssAnon","RssFile","VmSize","Threads"):
            out[k]=int(v.strip().split()[0])
    return out

def metrics(conn,table,pid):
    s=status(conn,table)
    ks=["ram_bytes_retired","visibility_bytes","visibility_retained_bytes","visibility_retired_docstore_bytes","visibility_retention_limit","visibility_rejected_snapshots","ram_bytes","disk_bytes","ram_chunk","disk_chunks","indexed_documents"]
    result={**{k:s.get(k) for k in ks if k in s},**{k:v for k,v in s.items() if k.startswith("visibility_")},**mem(pid)}
    for used,limit in (("visibility_reserved_bytes","visibility_reservation_limit"),("visibility_global_reserved_bytes","visibility_global_reservation_limit")):
        if result.get(limit,0):
            assert 0<=result[used]<=result[limit],result
    return result

def main():
    ap=argparse.ArgumentParser()
    ap.add_argument("--binary",required=True);ap.add_argument("--duration",type=int,default=600)
    ap.add_argument("--buckets",type=int,default=200);ap.add_argument("--bucket-size",type=int,default=5000)
    ap.add_argument("--mem-limit",default="64M");ap.add_argument("--port",type=int,default=19308)
    ap.add_argument("--slow-buckets",type=int,default=10);ap.add_argument("--optimize-every",type=int,default=30)
    ap.add_argument("--label",default="cow-endurance");ap.add_argument("--writers",type=int,default=2)
    ap.add_argument("--sample-interval",type=float,default=10);ap.add_argument("--restart-check",action="store_true")
    ap.add_argument("--cycles",type=int,default=1)
    ap.add_argument("--idle-seconds",type=int,default=0)
    ap.add_argument("--query-cache",action="store_true")
    ap.add_argument("--cow",choices=("0","1"),required=True)
    ap.add_argument("--optimize-timeout",type=int,default=900)
    ap.add_argument("--optimize-slo",type=int,default=180)
    ap.add_argument("--read-retry-ms",type=int,default=0,help="experiment: bounded retry of only snapshot retention errors before exposing the rejection")
    ap.add_argument("--retry-max-backoff-ms",type=int,default=40)
    ap.add_argument("--threads",type=int,default=8)
    ap.add_argument("--freeze-rejected-buckets",action="store_true",
                    help="pressure tests only: preserve up to 4 rejected transactions per writer for final verification")
    a=ap.parse_args()
    if a.read_retry_ms<0 or a.retry_max_backoff_ms<5: ap.error("invalid retry settings")
    if a.optimize_timeout<=a.optimize_slo or a.optimize_slo<=0: ap.error("invalid optimize timeout")
    if a.cycles<1 or a.idle_seconds<0 or a.duration-a.cycles*a.idle_seconds<=a.cycles*a.optimize_every:
        ap.error("each active phase must be longer than the optimize interval")
    if not (0 < a.writers <= a.buckets and 0 < a.slow_buckets <= a.buckets and a.bucket_size > 0 and a.duration > a.optimize_every > 0 and a.sample_interval > 0):
        ap.error("invalid workload parameters")
    work=pathlib.Path(a.label).resolve();work.mkdir(); (work/"data").mkdir()
    conf=work/"searchd.conf"
    conf.write_text(f"""searchd {{
 listen = 127.0.0.1:{a.port}:http
 listen = 127.0.0.1:{a.port-2}:mysql41
 data_dir = {work}/data
 log = {work}/searchd.log
 pid_file = {work}/searchd.pid
 watchdog = 0
 threads = {a.threads}
}}
""")
    events=open(work/"events.jsonl","w",buffering=1)
    lock=threading.Lock()
    def emit(kind,**kw):
        line=json.dumps(dict(kind=kind,unix=time.time(),**kw),sort_keys=True)
        with lock:
            events.write(line+"\n"); print(line,flush=True)
    proc=subprocess.Popen([str(pathlib.Path(a.binary).resolve()),"--config",str(conf),"--nodetach"],
                          env=dict(os.environ,MANTICORE_RT_COW_VISIBILITY=a.cow),
                          stdout=open(work/"stdout.log","w"),stderr=subprocess.STDOUT)
    stop=threading.Event(); stats=collections.defaultdict(lambda:{"ok":0,"rejected":0,"times":[],"failed_times":[],"rows":0,"mismatches":0})
    active_optimize={"start":None,"slo_reported":False,"seq":0}
    admissions=collections.defaultdict(lambda:{"attempts":0,"first_rejected":0,"server_rejected":0,
        "recovered":0,"expired":0,"wait_ms":[],"failed_ms":[]})
    memory_peak=collections.defaultdict(int)
    def mismatch(role,error):
        if a.cow=="1":raise error
        # The original visibility race is expected in the legacy control.
        # Do not stop the compaction experiment because of it; count and sample it.
        with lock:
            stats[role]["mismatches"]+=1
            n=stats[role]["mismatches"]
        if n<=3: emit("legacy_read_mismatch",role=role,error=str(error)[:500])
    def optimize_age():
        with lock:
            begin=active_optimize["start"]
            age=round(time.monotonic()-begin,2) if begin is not None else 0
            seq=active_optimize["seq"]
            crossed=begin is not None and age>=a.optimize_slo and not active_optimize["slo_reported"]
            if crossed: active_optimize["slo_reported"]=True
        if crossed: emit("optimize_slo_exceeded",seq=seq,seconds=age)
        return age
    errs=[]; control=connect(a.port); expected=[0]*a.buckets; rejection_details=[]
    next_generation=[i+1 for i in range(a.writers)]
    frozen_buckets={}
    previous_sample={}
    def interval_stats():
        result={}
        with lock:
            for k,v in stats.items():
                prev=previous_sample.get(k,{"ok":0,"rejected":0,"rows":0})
                r={x:v[x]-prev[x] for x in ("ok","rejected","rows")}
                times=sorted(v["times"][prev["ok"]:])
                if times:
                    r["p50_ms"]=round(statistics.median(times),2)
                    r["p95_ms"]=round(times[int(.95*(len(times)-1))],2)
                previous_sample[k]={x:v[x] for x in ("ok","rejected","rows")}
                result[k]=r
        return result
    def qcache_metrics():
        if not a.query_cache: return {}
        return {str(list(r.values())[0]):int(list(r.values())[1]) for r in sql(control,"SHOW STATUS LIKE 'qcache%'")["data"] if str(list(r.values())[0]) in ("qcache_hits","qcache_cached_queries","qcache_used_bytes")}

    def record(role,ms,rows=0,rejected=False):
        with lock:
            x=stats[role]
            if rejected:
                x["rejected"]+=1
                x["failed_times"].append(ms)
            else:
                x["ok"]+=1;x["times"].append(ms);x["rows"]+=rows
    def guarded(role,fn):
        try: fn()
        except Exception as e:
            with lock: errs.append((role,str(e),traceback.format_exc()))
            stop.set()
            emit("failure",role=role,error=str(e),traceback=traceback.format_exc())
    def retention(e):
        if "RT snapshot retention limit exceeded" not in str(e): return False
        with lock:
            match=re.search(r"(\d+) bytes retained, limit (\d+)",str(e))
            if match:
                retained,limit=map(int,match.groups())
                rejection_details.append((retained,limit))
        return True
    # Diagnostic only: simulate waiting before acquiring a fresh snapshot. No
    # server code or budget changes. The same logical SELECT is retried ONLY
    # on the explicit admission-control error (before any rows are returned).
    # Never hold or reuse an acquired snapshot, never retry other SQL failures.
    def read_with_retry(c,q,role):
        started=time.monotonic(); deadline=started+a.read_retry_ms/1000
        rejected=False; attempt=0; delay=.005; slept=0.
        rng=random.Random(time.monotonic_ns())
        while True:
            attempt+=1
            with lock: admissions[role]["attempts"]+=1
            try:
                rows=sql(c,q)["data"]
                with lock:
                    if rejected:
                        admissions[role]["recovered"]+=1
                        admissions[role]["wait_ms"].append(slept*1000)
                return rows
            except RuntimeError as e:
                if not retention(e): raise
                c.close()
                with lock:
                    admissions[role]["server_rejected"]+=1
                    if not rejected: admissions[role]["first_rejected"]+=1
                rejected=True
                remaining=deadline-time.monotonic()
                if remaining<=0 or stop.is_set():
                    with lock:
                        admissions[role]["expired"]+=1
                        admissions[role]["failed_ms"].append((time.monotonic()-started)*1000)
                    return None
                pause=min(remaining,delay*rng.uniform(.75,1.25))
                t=time.monotonic()
                cancelled=stop.wait(pause)
                slept+=time.monotonic()-t
                delay=min(a.retry_max_backoff_ms/1000,delay*2)
                if cancelled or time.monotonic()>=deadline:
                    with lock:
                        admissions[role]["expired"]+=1
                        admissions[role]["failed_ms"].append((time.monotonic()-started)*1000)
                    return None
    def distribution(values):
        v=sorted(values)
        return {"n":len(v), "p50":round(statistics.median(v),2), "p95":round(v[int(.95*(len(v)-1))],2),
                "p99":round(v[int(.99*(len(v)-1))],2),"max":round(v[-1],2)} if v else {"n":0}
    def admission_stats():
        with lock:
            return {role:{**{k:v for k,v in a.items() if not isinstance(v,list)},
                          "wait_ms":distribution(a["wait_ms"]),"failed_ms":distribution(a["failed_ms"])}
                    for role,a in admissions.items()}
    def snapshot_stats():
        with lock:
            result={}
            for k,v in stats.items():
                times=sorted(v["times"])
                result[k]={x:v[x] for x in ("ok","rejected","rows","mismatches")}
                if times: result[k].update(p50_ms=round(statistics.median(times),2),p95_ms=round(times[int(.95*(len(times)-1))],2),p99_ms=round(times[int(.99*(len(times)-1))],2),max_ms=round(times[-1],2))
                if v["failed_times"]: result[k]["failed_ms"]=distribution(v["failed_times"])
            return result
    def writer(worker):
        c=connect(a.port); gen=next_generation[worker]; rng=random.Random(worker+1201+gen)
        try:
            while not stop.is_set():
                choices=[b for b in range(worker,a.buckets,a.writers) if b not in frozen_buckets]
                assert choices, "no writable buckets left"
                bucket=rng.choice(choices)
                start=time.monotonic()
                try: replace(c,bucket,a.bucket_size,gen)
                except RuntimeError as e:
                    pressure="RT snapshot writer pressure limit exceeded before commit" in str(e)
                    if not retention(e) and not pressure: raise
                    if pressure and a.freeze_rejected_buckets:
                        with lock:
                            if sum(1 for b in frozen_buckets if b%a.writers==worker)<4:
                                frozen_buckets[bucket]={"prior":expected[bucket],"rejected_generation":gen}
                        if bucket in frozen_buckets:
                            emit("frozen_rejected_write",bucket=bucket,**frozen_buckets[bucket])
                    record(f"write{worker}",(time.monotonic()-start)*1000,rejected=True); c.close(); stop.wait(.02);continue
                with lock: expected[bucket]=gen
                record(f"write{worker}",(time.monotonic()-start)*1000,a.bucket_size)
                gen+=a.writers
                next_generation[worker]=gen
                stop.wait(.04)
        finally: c.close()
    def read_aggregate(fullscan):
        c=connect(a.port);role="aggregate_fullscan" if fullscan else "aggregate_match"
        try:
            where="" if fullscan else "WHERE MATCH('needle')"
            q=f"SELECT bucket,COUNT(*) AS n,MIN(generation) AS lo,MAX(generation) AS hi FROM stress {where} GROUP BY bucket ORDER BY bucket ASC LIMIT {a.buckets} OPTION cutoff=0,ranker=none,max_matches={a.buckets}"
            while not stop.is_set():
                start=time.monotonic()
                rows=read_with_retry(c,q,role)
                if rows is None:
                    record(role,(time.monotonic()-start)*1000,rejected=True);stop.wait(.05);continue
                try:
                    assert len(rows)==a.buckets,(role,len(rows),rows[:4])
                    for i,r in enumerate(rows):
                        assert int(r["bucket"])==i and int(r["n"])==a.bucket_size and r["lo"]==r["hi"],(role,i,r)
                except AssertionError as e:mismatch(role,e)
                record(role,(time.monotonic()-start)*1000,len(rows))
        finally:c.close()
    def read_stored(slow):
        c=connect(a.port);role="stored_slow" if slow else "stored"
        rng=random.Random(789 if slow else 456)
        buckets=a.slow_buckets if slow else 1; size=buckets*a.bucket_size
        try:
            while not stop.is_set():
                first=rng.randrange(0,a.buckets-buckets+1)
                start=time.monotonic()
                match="MATCH('needle') AND " if a.query_cache and not slow else ""
                ranker="" if match else ",ranker=none"
                q=f"SELECT id,body,generation,bucket FROM stress WHERE {match}bucket>={first} AND bucket<{first+buckets} ORDER BY id ASC LIMIT {size} OPTION cutoff=0,max_matches={size}{ranker}"
                rows=read_with_retry(c,q,role)
                if rows is None:
                    record(role,(time.monotonic()-start)*1000,rejected=True);stop.wait(.05);continue
                try:
                    assert len(rows)==size,(role,first,len(rows),size)
                    gens={}
                    for i,r in enumerate(rows,first*a.bucket_size+1):
                        b=int(r["bucket"]);g=int(r["generation"])
                        assert (int(r["id"])==i and b==(i-1)//a.bucket_size and r["body"]==payload(i,g)),(role,i,r)
                        assert gens.setdefault(b,g)==g,(role,b,g,gens[b])
                except AssertionError as e:mismatch(role,e)
                record(role,(time.monotonic()-start)*1000,len(rows))
        finally:c.close()
    def compact():
        c=connect(a.port,timeout=a.optimize_timeout)
        try:
            while not stop.wait(a.optimize_every):
                t=time.monotonic();sql(c,"FLUSH RAMCHUNK stress")
                begin=time.monotonic()
                with lock:
                    active_optimize["seq"]+=1
                    seq=active_optimize["seq"]
                    active_optimize["start"]=begin
                    active_optimize["slo_reported"]=False
                emit("optimize_started",seq=seq,flush_ms=round((begin-t)*1000,2))
                outcome="success"
                try:
                    sql(c,"OPTIMIZE TABLE stress OPTION sync=1,cutoff=4")
                except RuntimeError as e:
                    if not re.search(r"OPTIMIZE TABLE did not reach the requested cutoff 4, got \d+ disk chunks",str(e)):
                        outcome="error"
                        raise
                    outcome="cutoff_miss"
                    emit("concurrent_optimize_cutoff",seq=seq,error=str(e))
                    record("flush_optimize",0,rejected=True)
                    c.close()
                except Exception:
                    outcome="error"
                    raise
                finally:
                    duration=time.monotonic()-begin
                    with lock: active_optimize["start"]=None
                    emit("optimize_finished",seq=seq,seconds=round(duration,3),outcome=outcome,
                         exceeded_slo=duration>=a.optimize_slo,while_writing=not stop.is_set())
                if outcome=="success":record("flush_optimize",(time.monotonic()-t)*1000)
        finally:c.close()
    try:
        for _ in range(100):
            try: sql(control,"SHOW TABLES");break
            except Exception:control.close();time.sleep(.1)
        else:raise RuntimeError("daemon failed to start")
        sql(control,"DROP TABLE IF EXISTS stress")
        sql(control,"CREATE TABLE stress (body text,generation integer,bucket integer) "
                    f"rt_mem_limit='{a.mem_limit}' optimize_cutoff='1000000' diskchunk_flush_write_timeout='-1'")
        init=time.monotonic()
        for b in range(a.buckets):
            for attempt in range(101):
                try:
                    replace(control,b,a.bucket_size,0,insert=True)
                    break
                except RuntimeError as e:
                    # Only an explicit reversible pressure error is retried,
                    # only during initialization of the tight-budget scenario.
                    # INSERT (not REPLACE) detects a wrongly committed refusal.
                    if not a.freeze_rejected_buckets or "RT snapshot writer pressure limit exceeded before commit" not in str(e) or attempt==100:
                        raise
                    control.close()
                    emit("initialization_writer_pressure",bucket=b,attempt=attempt+1)
                    time.sleep(.02)
            if (b+1)%50==0:emit("initialize",documents=(b+1)*a.bucket_size)
        sql(control,"FLUSH RAMCHUNK stress");sql(control,"OPTIMIZE TABLE stress OPTION sync=1,cutoff=1")
        if a.query_cache:
            sql(control,"SET GLOBAL qcache_max_bytes=16777216")
            sql(control,"SET GLOBAL qcache_thresh_msec=0")
            sql(control,"SET GLOBAL qcache_ttl_sec=180")
            hits=qcache_metrics().get("qcache_hits",0)
            for _ in range(3):
                rows=sql(control,"SELECT id FROM stress WHERE MATCH('needle') AND bucket=0 ORDER BY id ASC "
                         f"LIMIT {a.bucket_size} OPTION threads_ex='1+1',max_matches={a.bucket_size}")["data"]
                assert len(rows)==a.bucket_size and all(int(r["id"])==i for i,r in enumerate(rows,1)),rows[:3]
            assert qcache_metrics().get("qcache_hits",0)>hits,"query cache did not serve an unchanged visibility version"
            emit("qcache_warmup_verified",metrics=qcache_metrics())
        baseline=metrics(control,"stress",proc.pid)
        if a.cow=="1":assert baseline.get("visibility_retention_limit",0)>0,baseline
        emit("baseline",documents=a.buckets*a.bucket_size,seconds=round(time.monotonic()-init,2),metrics=baseline,parameters=vars(a))
        roles=[(f"write{i}",lambda i=i:writer(i)) for i in range(a.writers)]+[
            ("aggregate_fullscan",lambda:read_aggregate(True)),("aggregate_match",lambda:read_aggregate(False)),
            ("stored",lambda:read_stored(False)),("stored_slow",lambda:read_stored(True)),("flush_optimize",compact)]
        def verify_rows(rows):
            assert len(rows)==a.buckets,("bucket count",len(rows))
            for i,r in enumerate(rows):
                assert int(r["bucket"])==i and int(r["n"])==a.bucket_size and int(r["lo"])==expected[i] and int(r["hi"])==expected[i],(i,expected[i],r)
        def check_generations():
            rows=sql(control,f"SELECT bucket,COUNT(*) AS n,MIN(generation) AS lo,MAX(generation) AS hi FROM stress GROUP BY bucket ORDER BY bucket ASC LIMIT {a.buckets} OPTION cutoff=0,max_matches={a.buckets}")["data"]
            verify_rows(rows)
        def emit_sample(kind,phase,**kw):
            m={**metrics(control,"stress",proc.pid),**qcache_metrics()}
            for k in ("visibility_retained_bytes","ram_bytes_retired","visibility_retired_docstore_bytes","visibility_bytes","visibility_reserved_bytes","visibility_global_reserved_bytes","VmRSS","VmHWM"):
                memory_peak[k]=max(memory_peak[k],m.get(k,0))
            emit(kind,phase=phase,elapsed=round(time.monotonic()-start,2),
                 metrics=m,
                 stats=snapshot_stats(),interval=interval_stats(),optimize_inflight_seconds=optimize_age(),**kw)
        start=time.monotonic()
        active_seconds=(a.duration-a.cycles*a.idle_seconds)/a.cycles
        for phase in range(1,a.cycles+1):
            stop.clear()
            workers=[threading.Thread(target=guarded,args=(role,fn),name=role,daemon=True) for role,fn in roles]
            phase_start=time.monotonic()
            emit("phase_start",phase=phase,active_seconds=active_seconds)
            for w in workers:w.start()
            while not stop.wait(max(0,min(a.sample_interval,active_seconds-(time.monotonic()-phase_start)))):
                elapsed=time.monotonic()-phase_start
                emit_sample("sample",phase,phase_elapsed=round(elapsed,2))
                if elapsed>=active_seconds:break
            stop.set()
            emit("stop_writes_and_readers",phase=phase,optimize_inflight_seconds=optimize_age())
            for w in workers[:-1]:w.join(timeout=240)
            assert all(not w.is_alive() for w in workers[:-1]),"reader/writer drain timeout"
            t_drain=time.monotonic()
            while workers[-1].is_alive() and time.monotonic()-t_drain<240:
                workers[-1].join(timeout=5)
                if workers[-1].is_alive():emit_sample("optimize_draining",phase)
            assert not workers[-1].is_alive(),"optimize did not finish within 240s after stopping writes"
            if errs:raise RuntimeError(f"workload failed: {errs[0]}")
            emit_sample("drained",phase)
            drain_start=time.monotonic()
            sql(control,"FLUSH RAMCHUNK stress")
            sql(control,"OPTIMIZE TABLE stress OPTION sync=1,cutoff=1")
            emit("quiescent_optimize_finished",phase=phase,seconds=round(time.monotonic()-drain_start,3))
            check_generations()
            time.sleep(3)
            final=metrics(control,"stress",proc.pid)
            assert final.get("visibility_retained_bytes",0)<=4096,final
            assert final.get("visibility_reserved_bytes",0)==0,final
            assert final.get("visibility_global_reserved_bytes",0)==0,final
            assert final.get("disk_chunks")==1,final
            emit_sample("phase_compacted",phase)
            if a.idle_seconds:
                idle_start=time.monotonic()
                while time.monotonic()-idle_start<a.idle_seconds:
                    time.sleep(max(0,min(a.sample_interval,a.idle_seconds-(time.monotonic()-idle_start))))
                    emit_sample("idle",phase,idle_elapsed=round(time.monotonic()-idle_start,2))
                    m=metrics(control,"stress",proc.pid)
                    assert m.get("visibility_retained_bytes",0)<=4096,m
                check_generations()
                emit_sample("idle_complete",phase)
        elapsed=time.monotonic()-start
        final=metrics(control,"stress",proc.pid)
        digest=hashlib.sha256(json.dumps(expected).encode()).hexdigest()
        results=snapshot_stats()
        assert all(results.get(k,{}).get("ok",0)>0 for k,_ in roles if k!="flush_optimize"),results
        assert results.get("flush_optimize",{}).get("ok",0)+results.get("flush_optimize",{}).get("rejected",0)>0,results
        emit("success",elapsed=round(elapsed,2),metrics={**final,**qcache_metrics()},stats=results,generation_digest=digest,
             frozen_rejected_writes=frozen_buckets,
             rejection_peak_bytes=max((r[0] for r in rejection_details),default=0),rejection_examples=rejection_details[:5],
             memory_peak_sampled=dict(memory_peak),admission=admission_stats())
        if a.restart_check:
            control.close(); proc.terminate(); assert proc.wait(timeout=45)==0,"unclean shutdown"
            proc=subprocess.Popen([str(pathlib.Path(a.binary).resolve()),"--config",str(conf),"--nodetach"],
                env=dict(os.environ,MANTICORE_RT_COW_VISIBILITY=a.cow),
                stdout=open(work/"restart-stdout.log","w"),stderr=subprocess.STDOUT)
            control=connect(a.port)
            for _ in range(100):
                try: sql(control,"SHOW TABLES");break
                except Exception:control.close();time.sleep(.1)
            else:raise RuntimeError("restart failed")
            rows=sql(control,f"SELECT bucket,COUNT(*) AS n,MIN(generation) AS lo,MAX(generation) AS hi FROM stress GROUP BY bucket ORDER BY bucket ASC LIMIT {a.buckets} OPTION cutoff=0,max_matches={a.buckets}")["data"]
            verify_rows(rows)
            # Force stored-field validation for all buckets after recovery.
            for b,g in enumerate(expected):
                n=a.bucket_size
                rows=sql(control,f"SELECT id,body,generation,bucket FROM stress WHERE bucket={b} ORDER BY id ASC LIMIT {n} OPTION cutoff=0,max_matches={n}")["data"]
                assert len(rows)==n,(b,len(rows))
                for i,r in enumerate(rows,b*n+1):
                    assert (int(r["id"]),int(r["generation"]),r["body"])==(i,g,payload(i,g)),(i,g,r)
            for b,info in frozen_buckets.items():
                assert expected[b]==info["prior"],(b,info,expected[b])
            emit("restart_verified",documents=a.buckets*a.bucket_size,generation_digest=digest,
                 frozen_rejected_writes_verified=len(frozen_buckets),metrics=metrics(control,"stress",proc.pid))
    finally:
        stop.set();control.close()
        proc.terminate()
        try:proc.wait(timeout=45)
        except subprocess.TimeoutExpired:proc.kill();proc.wait()
        events.close()

if __name__=="__main__": main()
