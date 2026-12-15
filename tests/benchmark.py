"""Run on a disposable seven-process cluster under Linux with /dev/fuse."""
import hashlib, json, math, os, random, subprocess, time
from cluster import Cluster

MiB=1<<20
def emit(**row):
    print(json.dumps(row,sort_keys=True),flush=True)

def timed(fn):
    start=time.perf_counter()
    result=fn()
    return result,time.perf_counter()-start

def large(c):
    a,b,_=c.mounts
    c.mount(0,RAM_MIB="8",SSD_MIB="32",WRITEBACK_MS="500")
    c.mount(1,RAM_MIB="16",SSD_MIB="1200")
    for n in (1024,MiB,1024*MiB):
        name=f"dataset-{n}"
        def write():
            rng=random.Random(20261215)
            check=hashlib.sha256()
            with (a/name).open("wb",buffering=0) as f:
                for pos in range(0,n,MiB):
                    chunk=rng.randbytes(min(n-pos,MiB))
                    check.update(chunk)
                    assert f.write(chunk)==len(chunk)
                os.fsync(f.fileno())
            return check.digest()
        def read():
            with (b/name).open("rb",buffering=0) as f:
                check=hashlib.sha256()
                while data:=f.read(MiB):check.update(data)
                return check.digest()
        digest,w=timed(write)
        cold,r=timed(read)
        hot,h=timed(read)
        assert digest==cold==hot
        emit(test="sequential",bytes=n,sha256=digest.hex(),write_s=round(w,6),
             first_read_s=round(r,6),repeat_read_s=round(h,6),
             write_MiB_s=round(n/MiB/w,3),read_MiB_s=round(n/MiB/r,3),repeat_MiB_s=round(n/MiB/h,3))
    emit(test="reader_counters",**c.metrics(1))
    c.umount(1)
    c.umount(0)

def policies(c):
    c.mount(0)
    a=c.mounts[0]
    payloads=[hashlib.shake_256(str(i).encode()).digest(MiB) for i in range(12)]
    for i,buf in enumerate(payloads):(a/f"k{i}").write_bytes(buf)
    trace=([0,1,0,1,0,1]+list(range(2,12))+[0,1])*6
    for i,policy in [(1,"lru"),(2,"lfu")]:
        c.mount(i,POLICY=policy,READ_AHEAD="0",RAM_MIB="2",SSD_MIB="4",CACHE_DIR=str(c.base/("trace-"+policy)))
        times=[]
        for k in trace:
            v,dt=timed((c.mounts[i]/f"k{k}").read_bytes)
            assert v==payloads[k]
            times.append(dt*1000)
        m=c.metrics(i)
        times.sort()
        emit(test="policy",policy=policy,opens=len(trace),p50_ms=round(times[math.ceil(.5*len(times))-1],3),
             p99_ms=round(times[math.ceil(.99*len(times))-1],3),**m)
        c.umount(i)
    c.umount(0)

def tools(c):
    c.mount(0)
    root=c.mounts[0]
    (root/"fio").write_bytes(random.Random(42).randbytes(16*MiB))
    result=subprocess.run(["fio","--name=randread","--filename="+str(root/"fio"),
        "--size=16M","--rw=randread","--bs=4k","--ioengine=sync","--iodepth=1","--numjobs=1",
        "--time_based=1","--runtime=5","--randseed=42","--output-format=json",
        "--fallocate=none","--create_on_open=0","--allow_file_create=0"],
        capture_output=True,text=True,check=True)
    job=json.loads(result.stdout)["jobs"][0]
    assert job["error"]==0
    read=job["read"]
    emit(test="fio",iops=read["iops"],bw_KiB_s=read["bw"],p99_us=read["clat_ns"]["percentile"]["99.000000"]/1000)
    md=subprocess.run([os.getenv("MDTEST","mdtest"),"-n","64","-i","1","-F","-d",str(root/"md")],
        capture_output=True,text=True)
    if md.returncode:raise RuntimeError(md.stdout+md.stderr)
    rates={parts[1]:float(parts[4]) for line in md.stdout.splitlines()
           if (parts:=line.split()) and parts[0]=="File" and len(parts)==6}
    assert len(rates)==4,md.stdout
    emit(test="mdtest",ops_s=rates)

with Cluster() as c:
    mode=os.getenv("BENCH","all")
    if mode in ("all","sizes"):large(c)
    if mode in ("all","policy"):policies(c)
    if mode in ("all","tools"):tools(c)
