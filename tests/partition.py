"""Disconnect only the disposable third Compose client during a dirty write."""
import json
import socket
import http.client
import subprocess
import time
import uuid

def docker(*args):
    return subprocess.check_output(["docker",*args],text=True).strip()

def execute(client,*args):
    return docker("compose","exec","-T",client,*args)

client=docker("compose","ps","-q","client3")
assert client
state=json.loads(docker("inspect",client))[0]
assert state["Config"]["Labels"]["com.docker.compose.service"]=="client3"
nets=list(state["NetworkSettings"]["Networks"])
assert nets==["nebulafs_default"],nets
network=nets[0]
network_id=state["NetworkSettings"]["Networks"][network]["NetworkID"]
def network_action(action):
    # Avoid starting a second CLI during the short write-back window.
    conn=http.client.HTTPConnection("localhost",timeout=15)
    conn.sock=socket.socket(socket.AF_UNIX,socket.SOCK_STREAM)
    conn.sock.settimeout(15)
    conn.sock.connect("/var/run/docker.sock")
    try:
        conn.request("POST",f"/networks/{network_id}/{action}",
                     json.dumps({"Container":client}),{"Content-Type":"application/json"})
        resp=conn.getresponse()
        detail=resp.read()
        if resp.status!=200:raise RuntimeError((resp.status,detail))
    finally:conn.close()
name=uuid.uuid4().hex
path="/mnt/nebula/"+name
execute("client1","python3","-c","import pathlib,sys;pathlib.Path(sys.argv[1]).write_bytes(b'committed')",path)
script="""
import os,sys,time,pathlib
f=open(sys.argv[1],"r+b",buffering=0)
f.write(b"partial")
print("dirty",flush=True)
if sys.stdin.readline().strip()!="sync":os._exit(2)
try:os.fsync(f.fileno())
except OSError as e:
    print("fsync failed as expected",e,flush=True)
    os._exit(0)
os._exit(1)
"""
p=subprocess.Popen(["docker","exec","-i",client,"python3","-c",script,path],
                   stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True)
assert p.stdout.readline().strip()=="dirty"
start=time.monotonic()
network_action("disconnect")
try:
    print(f"Disconnected after {(time.monotonic()-start)*1000:.1f} ms",flush=True)
    out,_=p.communicate("sync\n",timeout=30)
    print(out,flush=True)
    assert p.returncode==0 and "fsync failed" in out,"write had already committed"
finally:
    network_action("connect")
assert execute("client2","cat",path)=="committed"
assert execute("client3","cat",path)=="committed"
execute("client1","unlink",path)
print("PASS interrupted fsync, reconnect and last committed data")
