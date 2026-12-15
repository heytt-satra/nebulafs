"""One policy loop per cluster. Every move is an idempotent server-side RPC."""
import argparse
import json
import os
from pathlib import Path
import sys
import time

import grpc
import nebula_pb2 as p
import nebula_pb2_grpc as rpc

MIB=1048576
DEFAULT=Path(__file__).with_name("policy.json")
TIERS=("hot","warm","cold")

def choose(item,used,free,policy,now):
    age=max(0,(now-item.born)/1e9)
    idle=max(0,(now-item.last)/1e9)
    rate=item.reads*3600/max(60,age)
    ratio=item.hits/max(1,item.reads+item.hits)
    def full(t):
        cap=policy["capacity_mib"][t]*MIB
        return (free[t]<policy["reserve_mib"]*MIB+MIB or
                (cap and used[t]+MIB>cap*policy["high_watermark"]))
    tier=item.tier
    pinned=policy["pin"].get(item.hash)
    if pinned:
        if pinned not in TIERS:raise ValueError("invalid pin")
        return pinned if not full(pinned) else tier
    if tier=="hot" and full("hot"):
        return "warm" if not full("warm") else "cold" if not full("cold") else tier
    if tier=="warm" and full("warm") and not full("cold"):return "cold"
    if age<policy["minimum_residence_s"]:return tier
    if idle>=policy["archive_after_s"] and not full("cold"):return "cold"
    if idle>=policy["warm_after_s"]:
        return "warm" if tier=="hot" and not full("warm") else tier
    demand=rate>=policy["hot_reads_per_hour"] or item.latency_us>=policy["slow_us"]
    if demand and ratio<=policy["max_cache_hit_rate"] and not full("hot"):return "hot"
    if tier=="cold" and item.reads and not full("warm"):return "warm"
    if tier=="hot" and ratio>policy["max_cache_hit_rate"] and not full("warm"):return "warm"
    return tier

def inventory(stub,headers):
    after=""
    while True:
        page=stub.List(p.Request(after=after),metadata=headers,timeout=5)
        yield page
        if len(page.items)<256:break
        after=page.items[-1].hash

def cycle(endpoint,policy,key,dry=False,cooldown=None):
    now=time.time_ns()
    moved=0
    headers=(("x-nebula-key",key),)
    cooldown={} if cooldown is None else cooldown
    with grpc.insecure_channel(endpoint) as ch:
        stub=rpc.ChunksStub(ch)
        for page in inventory(stub,headers):
            used,free=dict(page.used),dict(page.free)
            for item in sorted(page.items,key=lambda s:(s.last,s.hash)):
                k=(endpoint,item.hash)
                if now-cooldown.get(k,0)<policy["minimum_residence_s"]*1e9:continue
                target=choose(item,used,free,policy,now)
                if target==item.tier:continue
                if not dry:
                    stub.Move(p.Chunk(hash=item.hash,tier=target),metadata=headers,timeout=10)
                    cooldown[k]=now
                print(json.dumps(dict(server=endpoint,hash=item.hash,source=item.tier,
                                      target=target,dry_run=dry)),flush=True)
                used[item.tier]-=item.bytes
                used[target]+=MIB
                free[target]=max(0,free[target]-MIB)
                moved+=1
                if moved>=policy["max_moves"]:return moved
    return moved

def main():
    parser=argparse.ArgumentParser()
    parser.add_argument("--policy",type=Path,default=DEFAULT)
    parser.add_argument("--once",action="store_true")
    parser.add_argument("--dry-run",action="store_true")
    args=parser.parse_args()
    cooldown={}
    while True:
        policy=json.loads(args.policy.read_text())
        failed=False
        for endpoint in os.environ["DISKS"].split(","):
            try:cycle(endpoint.split("=")[-1],policy,os.environ["NEBULA_KEY"],args.dry_run,cooldown)
            except grpc.RpcError as e:
                print(endpoint,e.code(),file=sys.stderr,flush=True)
                failed=True
        if args.once:return int(failed)
        time.sleep(max(1,policy["interval_s"]))

if __name__=="__main__":sys.exit(main())
