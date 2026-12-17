#!/usr/bin/env python3
"""Verify acknowledged RT writes, deletes and OPTIMIZE survive SIGKILL and replay."""
import sys, os, subprocess, time, pathlib, tempfile, shutil
from importlib import import_module
directory = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(directory))
m = import_module('issue-397-replace-atomicity')
m.PORT = 19308
binary = shutil.which(sys.argv[1] if len(sys.argv) > 1 else 'searchd')
if binary is None:
    raise RuntimeError('searchd not found')
env = dict(os.environ, MANTICORE_RT_COW_VISIBILITY='1')
with tempfile.TemporaryDirectory(prefix='cow-recovery-') as path:
    root = pathlib.Path(path)
    (root/'data').mkdir()
    (root/'binlog').mkdir()
    conf = root/'manticore.conf'
    conf.write_text(f'''searchd {{
 listen = 127.0.0.1:19308:http
 listen = 127.0.0.1:19306:mysql
 data_dir = {root}/data
 binlog_path = {root}/binlog
 binlog_flush = 1
 log = {root}/searchd.log
 pid_file = {root}/searchd.pid
 watchdog = 0
 threads = 8
}}
''')
    proc = None
    def start():
        global proc
        proc = subprocess.Popen([str(binary), '--config', str(conf), '--nodetach'], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(200):
            if proc.poll() is not None:
                raise RuntimeError((root/'searchd.log').read_text())
            try:
                c=m.connect()
                m.sql(c,'SHOW TABLES')
                return c
            except (OSError, RuntimeError):
                c.close()
                time.sleep(.05)
        raise RuntimeError('searchd did not start')
    def crash(c):
        c.close()
        proc.kill()
        proc.wait(timeout=10)
        return start()
    def verify(c, expected):
        rows=m.sql(c,'SELECT id,generation,body FROM crash397 ORDER BY id ASC LIMIT 10000 OPTION max_matches=10000')['data']
        assert [(int(r['id']),int(r['generation']),r['body']) for r in rows] == [(i,g,f'needle {g}') for i,g in sorted(expected.items())], rows[:5]
        print(f'verified {len(rows)} rows after restart',flush=True)
    try:
        c=start()
        table='crash397'
        m.sql(c, f"CREATE TABLE {table} (body text, generation integer) rt_mem_limit='128M' optimize_cutoff='1000000' diskchunk_flush_write_timeout='-1'")
        n=2048
        m.replace(c,table,n,0)
        m.sql(c,f'FLUSH RAMCHUNK {table}')
        m.replace(c,table,n,1)
        c=crash(c)
        verify(c,{i:1 for i in range(1,n+1)})
        m.sql(c,f'FLUSH RAMCHUNK {table}')
        m.replace(c,table,n,2)
        m.sql(c,f'DELETE FROM {table} WHERE id <= 1000')
        c=crash(c)
        verify(c,{i:2 for i in range(1001,n+1)})
        m.sql(c,f'FLUSH RAMCHUNK {table}')
        m.replace(c,table,n,3)
        m.sql(c,f'FLUSH RAMCHUNK {table}')
        m.sql(c,f'OPTIMIZE TABLE {table} OPTION sync=1, cutoff=1')
        m.sql(c,f'DELETE FROM {table} WHERE id > 1000')
        c=crash(c)
        verify(c,{i:3 for i in range(1,1001)})
        m.sql(c,f'DROP TABLE {table}')
        c=crash(c)
        assert not m.sql(c,'SHOW TABLES')['data']
        print('DROP recovery OK',flush=True)
        c.close()
    except BaseException:
        if (root/'searchd.log').exists():
            print((root/'searchd.log').read_text()[-8000:],file=sys.stderr)
        raise
    finally:
        if proc is not None and proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=15)
