import hashlib
import json
import os
from pathlib import Path
import sys
import threading
import time
import grpc
from cluster import Cluster,BUILD
sys.path[:0]=[str(BUILD),str(Path(__file__).resolve().parents[1]/"scheduler")]
import tier
import nebula_pb2 as p
import nebula_pb2_grpc as rpc

policy=json.loads(tier.DEFAULT.read_text())
now=time.time_ns()
s=p.Stat(hash="a"*64,tier="warm",bytes=100,reads=20,born=now-3600*10**9,last=now)
free={t:10**12 for t in tier.TIERS}
used={t:0 for t in tier.TIERS}
def decide():return tier.choose(s,used,free,policy,now)
assert decide()=="hot"
s.hits=1000
assert decide()=="warm"
s.hits=0;s.reads=1;s.latency_us=6000
assert decide()=="hot"
s.tier="hot";free["hot"]=0
assert decide()=="warm"
s.tier="warm";s.last=now-90000*10**9
assert decide()=="cold"
print("PASS policy frequency, cache hits, latency, pressure and idle age")
with Cluster() as c:
    c.mount(0)
    c.mount(1,RAM_MIB="0",SSD_MIB="0",READ_AHEAD="0")
    a,b,_=c.mounts
    data=os.urandom(1048576)
    h=hashlib.sha256(data).hexdigest()
    (a/"live").write_bytes(data)
    stop=threading.Event()
    checks=[]
    failures=[]
    def read_loop():
        try:
            while not stop.is_set():
                assert (b/"live").read_bytes()==data
                checks.append(time.monotonic())
        except BaseException as e:failures.append(e)
    reader=threading.Thread(target=read_loop)
    reader.start()
    policy.update(minimum_residence_s=0,archive_after_s=0)
    try:
        for target in ("cold","warm","hot"):
            if target!="cold":policy["pin"]={h:target}
            moved=sum(tier.cycle(s,policy,c.env["NEBULA_KEY"]) for s in c.env["DISKS"].split(","))
            assert moved==2,moved
            time.sleep(.1)
    finally:
        stop.set()
        reader.join()
    assert not failures and len(checks)>1,(failures,len(checks))
    print(f"PASS {len(checks)} exact reads while migrating replicated object")
    # Remove the highest-scored read replica, then require remote fallback.
    owners=sorted(c.env["DISKS"].split(","),key=lambda s:hashlib.sha256((h+"@"+s).encode()).digest(),reverse=True)
    i=c.env["DISKS"].split(",").index(owners[0])+1
    c.procs[f"s{i}"].kill()
    c.procs[f"s{i}"].wait()
    assert (b/"live").read_bytes()==data and c.metrics(1)["fallbacks"]>0
    print("PASS remote fallback after primary loss")
