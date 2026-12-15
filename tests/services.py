"""Exercise the actual gRPC services, their WAL, lease fences and cold archive."""
import os, pathlib, subprocess, sys, tempfile, time, hashlib
import grpc
import nebula_pb2 as p
import nebula_pb2_grpc as rpc

build=pathlib.Path(sys.argv[1]).resolve()
key="test-service-secret-32-characters"
headers=(("x-nebula-key",key),)
with tempfile.TemporaryDirectory() as base:
    procs=[]
    def start(role,port):
        endpoint=f"127.0.0.1:{port}"
        env=dict(os.environ,NEBULA_KEY=key,LISTEN=endpoint)
        proc=subprocess.Popen([build/("nebula-"+role)],env=env,cwd=base)
        procs.append(proc)
        channel=grpc.insecure_channel(endpoint)
        grpc.channel_ready_future(channel).result(timeout=8)
        return channel
    try:
        meta=rpc.NamespaceStub(start("meta",27701))
        disk=rpc.ChunksStub(start("disk",27702))
        def apply(a,expected=0,**kw):
            r=meta.Apply(p.Op(action=a,**kw),metadata=headers,timeout=3)
            assert r.error==expected,(r.error,expected)
            return r
        O=p.Op
        apply(O.MKDIR,path="/a",mode=0o755)
        apply(O.MKDIR,path="/b",mode=0o700)
        f=apply(O.CREATE,path="/a/x",mode=0o640,uid=123).node
        apply(O.RENAME,path="/a/x",dest="/b/y")
        apply(O.STAT,2,path="/a/x")
        assert apply(O.STAT,path="/b/y").node.id==f.id
        apply(O.RENAME,22,path="/b",dest="/b/loop")
        apply(O.READ,ino=f.id)
        apply(O.BEGIN,11,ino=f.id,owner="a")
        time.sleep(.06)
        fence=apply(O.BEGIN,ino=f.id,owner="a").fence
        apply(O.BEGIN,11,ino=f.id,owner="b")
        apply(O.COMMIT,116,ino=f.id,owner="a",fence="stale",update=f)
        data=b"x"*1024
        h=hashlib.sha256(data).hexdigest()
        disk.Put(p.Chunk(hash=h,data=data),metadata=headers)
        for tier in ("cold","warm","hot"):
            disk.Move(p.Chunk(hash=h,tier=tier),metadata=headers)
            r=disk.Get(p.Chunk(hash=h),metadata=headers)
            assert r.tier==tier and r.data==data
        f.chunks[0]=h
        f.size=len(data)
        apply(O.COMMIT,ino=f.id,owner="a",fence=fence,update=f)
        procs[0].kill()
        procs[0].wait()
        meta=rpc.NamespaceStub(start("meta",27701))
        assert apply(O.STAT,path="/b/y").node.chunks[0]==h
        print("PASS dentry rename, reader exclusion, stale fencing, migration and WAL recovery")
    finally:
        for proc in procs:
            proc.kill()
            proc.wait()
