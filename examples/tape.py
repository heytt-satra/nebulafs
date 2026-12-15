"""A version-pinned, point-in-time quote tape. No floating point price conversions."""
import argparse
import hashlib
import json
import os
import pathlib
import struct
import uuid

# exchange timestamp, observation timestamp, sequence, signed price in ticks
RECORD=struct.Struct("<QQQq")

def sync_write(path,data):
    with path.open("xb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())

def publish(root,rows):
    root.mkdir(exist_ok=True)
    # Sequence disambiguates simultaneous observations.
    records=sorted(rows,key=lambda r:(r[1],r[2]))
    if len({r[2] for r in records})!=len(records):
        raise ValueError("duplicate sequence number")
    if any(event>seen for event,seen,_,_ in records):
        raise ValueError("observation precedes exchange timestamp")
    payload=b"".join(RECORD.pack(*row) for row in records)
    digest=hashlib.sha256(payload).hexdigest()
    version=root/digest
    if not version.exists():
        try:sync_write(version,payload)
        except FileExistsError:pass
    if hashlib.sha256(version.read_bytes()).hexdigest()!=digest:
        raise ValueError("snapshot collision or incomplete publication")
    manifest={"sha256":digest,"rows":len(rows),"format":"quote-le-v1"}
    temp=root/("pending-"+uuid.uuid4().hex)
    sync_write(temp,json.dumps(manifest,sort_keys=True).encode())
    os.replace(temp,root/"CURRENT")
    fd=os.open(root,os.O_RDONLY|os.O_DIRECTORY)
    try:os.fsync(fd)
    finally:os.close(fd)
    return manifest

def replay(root,manifest,as_of):
    h=manifest["sha256"]
    if len(h)!=64 or any(x not in "0123456789abcdef" for x in h):
        raise ValueError("bad digest")
    data=(root/h).read_bytes()
    if manifest["format"]!="quote-le-v1" or len(data)!=RECORD.size*manifest["rows"] or hashlib.sha256(data).hexdigest()!=h:
        raise ValueError("corrupt snapshot")
    for row in RECORD.iter_unpack(data):
        if row[1]>as_of:break
        yield row

if __name__=="__main__":
    parser=argparse.ArgumentParser()
    parser.add_argument("path",type=pathlib.Path)
    root=parser.parse_args().path
    rows=[(100,109,1,19998),(102,103,2,20001)]
    v1=publish(root,rows)
    publish(root,rows+[(110,111,3,20006)])
    assert list(replay(root,v1,105))==[rows[1]]
    assert len(list(replay(root,v1,120)))==2
    current=json.loads((root/"CURRENT").read_bytes())
    assert len(list(replay(root,current,120)))==3
    print("PASS no look-ahead, atomic CURRENT, pinned replay",v1["sha256"])
