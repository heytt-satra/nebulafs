"""FUSE cache poisoning, server-side corruption and fail-closed reads."""
from cluster import Cluster
import hashlib
import os
import pathlib
import subprocess
import sys
import errno

with Cluster() as c:
    c.mount(0)
    c.mount(1,RAM_MIB="0",READ_AHEAD="0")
    c.mount(2,RAM_MIB="0",SSD_MIB="0",READ_AHEAD="0")
    a,b,d=c.mounts
    payload=os.urandom(99815)
    h=hashlib.sha256(payload).hexdigest()
    (a/"ticks").write_bytes(payload)
    assert (b/"ticks").read_bytes()==payload
    c.umount(1)
    (c.base/"cache1"/h).write_bytes(b"poison")
    c.mount(1,RAM_MIB="0",READ_AHEAD="0")
    assert (b/"ticks").read_bytes()==payload
    assert c.metrics(1)["corrupt"]>=1
    print("PASS damaged persistent cache entry rejected and refilled")
    owners=sorted(range(1,4),key=lambda i:hashlib.sha256((h+"@"+c.address(i)).encode()).digest(),reverse=True)
    for i in owners[:2]:
        path=c.base/f"s{i}"/"hot"/h
        assert path.read_bytes()==payload
        path.write_bytes(b"bad")
        if i==owners[0]:
            assert (d/"ticks").read_bytes()==payload
            assert c.metrics(2)["fallbacks"]>=1
    try:(d/"ticks").read_bytes()
    except OSError as e:assert e.errno==errno.EIO,e
    else:raise AssertionError("two corrupt replicas should fail")
    print("PASS one corrupt replica tolerated, two return EIO")
    script=pathlib.Path(__file__).resolve().parents[1]/"examples"/"tape.py"
    subprocess.run([sys.executable,script,a/"research"],check=True)
    assert (b/"research/CURRENT").is_file()
