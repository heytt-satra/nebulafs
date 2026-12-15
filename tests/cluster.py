"""Disposable Linux processes, real FUSE mounts, no global configuration."""
import os
import pathlib
import secrets
import subprocess
import sys
import tempfile
import time
import urllib.request

BUILD = pathlib.Path(sys.argv[1]).resolve()
BASE = int(os.getenv("TEST_PORT", "27800"))

def until(fn, seconds=15):
    end=time.monotonic()+seconds
    while time.monotonic()<end:
        try:
            if fn(): return
        except OSError: pass
        time.sleep(.05)
    raise TimeoutError(str(fn))

class Cluster:
    def __init__(self):
        self.tmp=tempfile.TemporaryDirectory(prefix="nebula-test-")
        self.base=pathlib.Path(self.tmp.name)
        self.procs={}
        self.address=lambda i:f"127.0.0.1:{BASE+i}"
        self.env=dict(os.environ,NEBULA_KEY=secrets.token_hex(24),META=self.address(0),
                      DISKS=",".join(self.address(i) for i in range(1,4)),
                      ROOT_UID=str(os.getuid()),PYTHONPATH=str(BUILD))
        self.mounts=[self.base/f"mnt{i}" for i in range(3)]
        for p in self.mounts:p.mkdir()
    def start(self,name,cmd,**params):
        d=self.base/name
        d.mkdir(exist_ok=True)
        with (d/"log").open("ab") as log:
            self.procs[name]=subprocess.Popen(cmd,env=dict(self.env,**params),cwd=d,stdout=log,stderr=log)
    def servers(self):
        import socket
        for i in range(4):
            self.start(f"s{i}",[BUILD/("nebula-meta" if not i else "nebula-disk")],LISTEN=self.address(i))
        def ready(i):
            with socket.create_connection(("127.0.0.1",BASE+i),timeout=.5): return True
        for i in range(4):until(lambda:ready(i))
    def mount(self,i,**kw):
        p=self.mounts[i]
        params=dict(RAM_MIB="2",SSD_MIB="4",METRICS_PORT=str(BASE+10+i),CACHE_DIR=str(self.base/f"cache{i}"))
        params.update(kw)
        self.start(f"c{i}",[BUILD/"nebulafs",p],**params)
        def mounted():
            if self.procs[f"c{i}"].poll() is not None: raise RuntimeError("mount exited")
            return os.path.ismount(p)
        until(mounted)
    def metrics(self,i):
        with urllib.request.urlopen("http://"+self.address(10+i)+"/metrics",timeout=4) as resp:
            return {k.removeprefix("nebulafs_"):int(v) for k,v in map(str.split,resp.read().decode().splitlines())}
    def umount(self,i):
        proc=self.procs.pop(f"c{i}",None)
        if proc is None:return
        subprocess.run(["fusermount3","-uz",self.mounts[i]],check=True)
        try:proc.wait(timeout=5)
        except subprocess.TimeoutExpired:proc.kill();proc.wait()
    def __enter__(self):
        try:self.servers()
        except BaseException:
            self.__exit__(True,None,None)
            raise
        return self
    def __exit__(self,err,*args):
        if err:
            for log in self.base.glob("*/log"):
                print(log,log.read_text(errors="replace")[-1200:])
        for i in range(3):
            try:self.umount(i)
            except subprocess.CalledProcessError:pass
        for p in self.procs.values():
            p.kill()
            p.wait()
        if not any(os.path.ismount(m) for m in self.mounts):self.tmp.cleanup()
