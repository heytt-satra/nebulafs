"""Disconnect only the disposable third Compose client during a dirty write."""
import json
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
name=uuid.uuid4().hex
path="/mnt/nebula/"+name
marker="/tmp/"+name
execute("client1","python3","-c","import pathlib,sys;pathlib.Path(sys.argv[1]).write_bytes(b'committed')",path)
script="""
import os,sys,time,pathlib
f=open(sys.argv[1],"r+b",buffering=0)
f.write(b"partial")
print("dirty",flush=True)
for i in range(100):
    if pathlib.Path(sys.argv[2]).exists():break
    time.sleep(.05)
try:os.fsync(f.fileno())
except OSError as e:
    print("fsync failed as expected",e,flush=True)
    os._exit(0)
os._exit(1)
"""
p=subprocess.Popen(["docker","exec",client,"python3","-c",script,path,marker],stdout=subprocess.PIPE,text=True)
assert p.stdout.readline().strip()=="dirty"
docker("network","disconnect",network,client)
try:
    docker("exec",client,"touch",marker)
    assert p.wait(timeout=30)==0,p.stdout.read()
finally:
    docker("network","connect",network,client)
assert execute("client2","cat",path)=="committed"
assert execute("client3","cat",path)=="committed"
execute("client1","unlink",path)
print("PASS interrupted fsync, reconnect and last committed data")
