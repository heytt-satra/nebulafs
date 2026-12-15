import concurrent.futures
import errno
import fcntl
import os
import stat
import time
from cluster import Cluster,until

def locked(fn):
    try:fn()
    except OSError as e:
        assert e.errno in [errno.EAGAIN,errno.EACCES],e
        return
    raise AssertionError("conflicting lock was accepted")

with Cluster() as c:
    for i in range(3):c.mount(i,WRITEBACK_MS="1800" if i==2 else "60")
    a,b,d=c.mounts
    print("PASS three Linux FUSE mounts",flush=True)
    (a/"books").mkdir()
    (a/"books/x").write_bytes(b"0123456789")
    assert os.listdir(b)==["books"] and os.listdir(d/"books")==["x"]
    import subprocess
    assert subprocess.check_output(["ls","-1",b/"books"])==b"x\n"
    subprocess.run(["cp",d/"books/x",a/"mirror"],check=True)
    assert subprocess.check_output(["cat",b/"mirror"])==b"0123456789"
    (a/"mirror").unlink()
    (b/"books/x").chmod(0o640)
    assert stat.S_IMODE((d/"books/x").stat().st_mode)==0o640
    (b/"books/x").rename(b/"quotes")
    assert not (a/"books/x").exists()
    (a/"books").rmdir()
    with (a/"quotes").open("rb",buffering=0) as reader:
        assert reader.read()==b"0123456789"
        with (b/"quotes").open("r+b",buffering=0) as writer:
            writer.write(b"XYZ")
            os.fsync(writer.fileno())
            reader.seek(0)
            assert reader.read()==b"XYZ3456789"
        assert c.metrics(0)["invalidations"]>=1
        (b/"next").write_bytes(b"new")
        os.replace(b/"next",b/"quotes")
        reader.seek(0)
        assert reader.read()==b"XYZ3456789" and (d/"quotes").read_bytes()==b"new"
    print("PASS permissions, replacement, open inode and generation invalidation",flush=True)
    def patch(pair):
        root,offset=pair
        with (root/"quotes").open("r+b",buffering=0) as f:
            os.pwrite(f.fileno(),b"ABCDE",offset)
            os.fsync(f.fileno())
    with concurrent.futures.ThreadPoolExecutor(2) as pool:
        list(pool.map(patch,[(a,0),(b,5)]))
    assert (d/"quotes").read_bytes()==b"ABCDEABCDE"
    with (a/"quotes").open("r+b") as x,(b/"quotes").open("r+b") as y:
        fcntl.flock(x,fcntl.LOCK_EX)
        locked(lambda:fcntl.flock(y,fcntl.LOCK_EX|fcntl.LOCK_NB))
        fcntl.flock(x,fcntl.LOCK_UN)
        fcntl.flock(y,fcntl.LOCK_EX|fcntl.LOCK_NB)
        fcntl.flock(y,fcntl.LOCK_UN)
        fcntl.lockf(x,fcntl.LOCK_EX,4,0)
        locked(lambda:fcntl.lockf(y,fcntl.LOCK_EX|fcntl.LOCK_NB,2,1))
        fcntl.lockf(y,fcntl.LOCK_EX|fcntl.LOCK_NB,3,5)
    print("PASS concurrent writers, flock and POSIX byte-range locking",flush=True)
    with (a/"sparse").open("wb",buffering=0) as f:
        f.seek(2**20+7)
        f.write(b"abc")
        f.truncate(2**20+8)
        f.truncate(2**20+12)
    assert (b/"sparse").read_bytes()==bytes(2**20+7)+b"a"+bytes(4)
    data=os.urandom(7*2**20+73)
    (a/"pressure").write_bytes(data)
    assert (b/"pressure").read_bytes()==data
    m=c.metrics(1)
    assert m["ssd_bytes"]<=4*2**20 and m["evictions"]>0 and m["ram_bytes"]<=2*2**20,m
    print("PASS sparse truncate, SSD pressure and eviction",flush=True)
    f=(d/"quotes").open("r+b",buffering=0)
    f.write(b"lost")
    assert c.metrics(2)["dirty_bytes"]>0
    c.procs["c2"].kill()
    c.procs["c2"].wait()
    try:f.close()
    except OSError as e:assert e.errno in (errno.ENOTCONN,errno.EIO)
    c.umount(2)
    t=time.monotonic()
    assert (a/"quotes").read_bytes()==b"ABCDEABCDE"
    print(f"PASS dirty client crash. Committed version visible after {time.monotonic()-t:.3f}s",flush=True)
    c.mount(2)
    assert (d/"quotes").read_bytes()==b"ABCDEABCDE"
