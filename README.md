# NebulaFS

**A mountable, distributed Linux filesystem for reproducible data workloads.** C++20 · libfuse3 · gRPC · RocksDB · v0.1.0

A Linux application opens ordinary files. A user-space client translates byte ranges to 1 MiB chunks, caches clean content in memory and on disk, and publishes updated file maps through fenced metadata transactions. Three storage servers hold two copies of each chunk by default. A Python scheduler moves objects between hot, warm and compressed archive paths.

[Mount on Linux](#mount-on-linux) · [Build journal](#build-journal) · [Consistency](#consistency-and-failure-contract) · [Benchmarks](#measured-results) · [Deployment and operations](deploy/README.md)

## Mount on Linux

Use a trusted test host. This release was exercised on Ubuntu 24.04 x86-64 under WSL2. Each native client needs /dev/fuse. The local backend needs Docker Engine and Compose v2. Run the commands from a Linux checkout of this repository. Keep the checkout and generated credentials private.

### 1. Install prerequisites

```sh
test -c /dev/fuse
docker compose version
sudo apt-get update
sudo apt-get install -y g++ cmake ninja-build pkg-config libssl-dev \
  libgrpc++-dev libprotobuf-dev protobuf-compiler-grpc librocksdb-dev \
  libfuse3-dev fuse3 libzstd-dev libcpp-httplib-dev python3-grpcio \
  python3-protobuf openssl curl fio
```

### 2. Build and test the service binaries

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j 3
ctest --test-dir build --output-on-failure
python3 tests/mounted.py build
python3 tests/integrity.py build
python3 tests/migration.py build
```

CTest runs the isolated service and WAL tests. The three Python commands run separate real FUSE tests. They use temporary databases, ports starting at 27800, and private cache directories. Set TEST_PORT to change the base. If your OS restricts unprivileged FUSE, use a dedicated Linux test VM with mount rights.

### 3. Start the storage cluster

```sh
sh scripts/init.sh
docker build -t nebulafs:local .
ROOT_UID=$(id -u) docker compose up -d --no-build --pull never --wait
```

The init script generates NEBULA_KEY in .env. Keep it out of source control. The root inode owner is only set when the metadata database is first created. The local ports bind to loopback. The default Compose profile runs five services. The optional clients profile adds three Linux containers with separate FUSE mounts and caches.

**Using release artifacts** Extract the source ZIP. With the shared libraries installed, you can replace compilation with `mkdir -p build && tar -xzf /path/to/nebulafs-0.1.0-ubuntu24-amd64.tar.gz -C build`. This archive contains the executables and generated Python RPC bindings. It does not include CMake test registration. Replace the Docker build with `docker load -i /path/to/nebulafs-0.1.0-linux-amd64.tar.gz`. Verify the downloads against NEBULAFS-SHA256SUMS first.

### 4. Mount and use it

```sh
sudo sh scripts/install-client.sh build
sudo mount -t nebulafs nebula /mnt/nebula
findmnt -T /mnt/nebula
printf 'symbol,price_ticks\nDEMO,10001\n' > /mnt/nebula/dataset.csv
ls -l /mnt/nebula
cat /mnt/nebula/dataset.csv
printf 'experiment\n' > experiment.dat
cp experiment.dat /mnt/nebula/
cmp experiment.dat /mnt/nebula/experiment.dat
curl -fsS http://127.0.0.1:19701/metrics
```

The installer puts the binary in /usr/local/bin, the mount helper in /sbin and root-only settings in /etc/nebulafs/client.env. It preserves an existing config. The helper starts the client in a separate session and logs to /var/log/nebulafs.log. Unmount with `sudo umount /mnt/nebula`. This manual mount does not survive a reboot. See the [runbook](deploy/README.md) for remote clients, restart commands and rollback.

### 5. Exercise three clients

```sh
docker compose --profile clients up -d --no-build --pull never --wait
sh scripts/cluster-smoke.sh
docker compose exec -T client2 ls -l /mnt/nebula
python3 tests/partition.py
```

The client profile requires /dev/fuse and SYS_ADMIN for each mount container. Run only on an isolated, trusted host. The partition test uses the local Docker socket and intentionally disconnects only the disposable client3 container from nebulafs_default while data is dirty. It reconnects the container and checks the old committed file through two clients. Do not run this drill against a shared cluster.

## Architecture

```mermaid
flowchart LR
  A[Linux applications] --> V[VFS and FUSE]
  V --> C[NebulaFS client]
  C --> R[RAM and SSD caches]
  C -->|inode and lease RPCs| M[Metadata server]
  M --> W[(RocksDB and WAL)]
  C -->|hash-addressed I/O| S[Three chunk servers]
  P[Python scheduler] -->|inventory and move| S
  S --> H[Hot path]
  S --> B[Warm path]
  S --> Z[Compressed archive]
  C --> T[Prometheus endpoint]
```

| Component | Technologies and responsibilities |
|---|---|
| [Linux client](src/mount.cpp) | C++20, libfuse3 high-level API, Linux VFS, POSIX modes and UID/GID, direct file I/O, inode-backed handles, directory snapshots |
| [Metadata service](src/meta.cpp) | gRPC C++, Protocol Buffers, RocksDB WAL and WriteBatch, namespace, generations, lease fencing, advisory locks |
| [Data service](src/disk.cpp) | SHA-256 via OpenSSL, durable local files, fdatasync, atomic rename, directory fsync, Zstandard cold archive |
| [Caching and write-back](src/cache.hpp) | std::jthread, mutexes, condition variables, memory and disk budgets, LRU, aging LFU, bounded read-ahead, replica fallback |
| [File I/O](src/client.hpp) | Sparse offsets, partial chunk edits, delayed publication, fsync, flush and lock renewal |
| [Tier scheduler](scheduler/tier.py) | Python 3, generated gRPC stubs, JSON policy, live per-server inventories and migration |
| [Monitoring](deploy/README.md) | cpp-httplib Prometheus text endpoint, counters, capacity and recovery procedures |
| [Toolchain](CMakeLists.txt) | GCC 13, CMake, Ninja, protoc, grpc_cpp_plugin, grpc_python_plugin, CTest, Python, fio and IOR mdtest |
| [Deployment](compose.yaml) | Docker multi-stage image, Compose, Kubernetes, kubeconform, optional self-hosted GitHub Actions |

### Cache and placement

A sparse file maps chunk indexes to SHA-256 digests. A missing entry reads as zeroes. Rendezvous hashing ranks stable logical disk IDs for each digest. Clients can use different DNS names while retaining identical IDs and replication settings. Changing the ID set without redistribution can make old chunks unreachable.

The client uses direct I/O for FUSE file data. Linux's page cache can still accelerate the local cache files and server files. This prevents a separate kernel file-data cache from silently outliving an inode lease. Metadata, entry and negative-entry timeouts are zero. On a clean read the client tries RAM, then a verified disk hit, then the selected replicas. A bad SSD entry is evicted. Every remote response is checked against the inode digest. Reusing chunks across file versions is safe because their names identify their content.

LRU evicts the oldest access. LFU selects the lowest frequency and uses recency for ties, periodically halving counts. Both budgets track payload bytes. At the midpoint of a chunk the client can queue its successor. The queue holds at most four entries. Concurrent speculative and foreground requests use shared fill locks to avoid duplicate network fetches. Linux cache paths are private to one client and protected by an exclusive directory lock.

| Client setting | Default or example | Meaning |
|---|---|---|
| META | 127.0.0.1:17700 | Metadata endpoint used by the installed helper |
| DISKS | a=127.0.0.1:17701,b=127.0.0.1:17702,c=127.0.0.1:17703 | Stable logical IDs and reachable endpoints |
| REPLICAS | 2 | Distinct synchronous copies required for each new chunk |
| CACHE_DIR | /var/cache/nebulafs | Helper cache directory. Place on an SSD or NVMe filesystem |
| RAM_MIB, SSD_MIB | 64, 512 | Separate clean data budgets. Zero disables that level |
| POLICY | lru | lru or lfu. Change the configuration and remount |
| READ_AHEAD | 1 | Set to 0 for random-access comparisons |
| WRITEBACK_MS | 60 | Delay capped at 2000 ms. Zero requests immediate publication |
| METRICS_PORT | 19701 | Host helper endpoint. Standalone binary defaults to disabled |

The scheduler considers time since access, age, remote reads per hour, client hit reports, smoothed fetch latency, free bytes, configured capacity, cooldown and hash pins. It selects hot, warm or Zstandard-compressed cold storage. The data server verifies a synced destination before retiring the source. An in-flight read and a move serialize on that disk. Configure [policy.json](scheduler/policy.json) for your workload. Default Compose paths share one physical volume per disk. Mount separate devices to study hardware differences.

## Consistency and failure contract

| Operation | Guarantee and boundary |
|---|---|
| Creation and rename | One serialized metadata transaction updates the affected parents and inodes. Replacement preserves open file handles. Directory listings use a per-open snapshot. RENAME_NOREPLACE is supported. |
| Read-after-write | A local handle can read dirty bytes immediately. A new remote read waits for the writer to publish or expire. A successful fsync or flush exposes the new generation. Reads already in flight can complete on the previous snapshot. |
| Invalidation | A read lease lasts 40 ms server-side. Clients use a conservative 35 ms measured from request start. An exclusive writer waits for readers and prevents new read leases. Changed generations replace cached chunk maps. |
| Concurrent writes | One writer fence per inode and an expected generation protect publication. Operations on the same local inode serialize. Delayed writes flush after the timer, eight dirty chunks, synchronous I/O, fsync or close. Multi-call application updates require locking or atomic file replacement. |
| File locking | flock and POSIX byte-range locks use separate namespaces. Shared and exclusive locks are advisory. The client attempts renewal every three seconds. Leases expire after 12 seconds. A partitioned process must reopen and reacquire locks before relying on them again. |
| Durability | Every new chunk must be synced on both chosen disks before the metadata server synchronously commits the updated map and size. Directory mutations sync immediately. An ambiguous transport failure after metadata submission requires checking the visible version before retrying. |
| Client crash | Dirty client memory may be lost. The last committed map remains readable when the eight-second writer lease expires. There is no promise to replay unflushed writes. Late commits with an expired fence fail. |
| Server crash | The single namespace service reopens RocksDB, drains short reader leases and starts an advisory-lock grace period. It has no automatic failover. Surviving replicas can satisfy reads after one copy is lost. |

## Build journal

1. Define the [wire contract](proto/nebula.proto) for directory entries, inodes, object digests, lease fences, locks and storage inventories. Generate both languages directly with protoc.
2. Build the RocksDB namespace with stable IDs, directory cycle checks, atomic rename and a persisted next-inode counter. Kill the server and verify the reopened inode mapping.
3. Implement digest-addressed storage with synced temporary files and directory renames. Verify the same object after archival, promotion and re-reading.
4. Add the Linux mount and real syscall tests. Give each directory stream a snapshot so readdir handles omitted FUSE paths correctly. Check ls, cp, cat, sparse writes, replacement and file mode enforcement.
5. Implement two bounded clean caches, speculative reads and write-back. Race writers on two mounts and test cross-client generation changes, locks, SSD pressure and a dirty-client crash.
6. Add telemetry and tier scheduling. Move both copies during uncached reads, then kill the primary. Deliberately corrupt a persistent cache entry and each remote copy in turn.
7. Run identical LRU and LFU traces. The first sequential run revealed overlapping demand and prefetch downloads. Coordinate fills by digest, then repeat the workload and retain raw measurements.
8. Package the services and mount helper. Use three container mount namespaces, disconnect a live writer, verify its fsync failure and reconnect. Time the network cut directly through the Docker Engine API to avoid CLI startup races.
9. Publish a point-in-time quote tape, validate the server-side Kubernetes objects, and package source, native binaries and a Docker image. The private repository's commit history records the milestones.

## Measured results

One local Ubuntu 24.04 WSL2 host, release build, two replicas, loopback gRPC and synthetic data. These are single-run observations. The runs did not use independent physical SSD, HDD and archive devices. The deterministic sequential workload generates and hashes data during writes, includes fsync and checks both reads against the original SHA-256. The reader had a 16 MiB RAM budget and 1200 MiB disk cache. Linux page cache was left enabled.

| File | Write incl. sync | First read | Repeat read |
|---|---:|---:|---:|
| 1 KiB | 22.122 ms | 4.875 ms | 2.774 ms |
| 1 MiB | 48.912 ms | 10.420 ms | 3.493 ms |
| 1 GiB | 30.527 s | 6.332 s | 3.241 s |

The 1 GiB pass measured 33.54 MiB/s writing, 161.73 MiB/s on first read and 315.90 MiB/s on repeat. The larger deterministic file shares its first block with the 1 MiB input. The three file sizes transferred 1,073,742,848 remote payload bytes in total after coordinating cache fills.

| Same 108-open trace | Foreground misses | Remote data | p50 | p99 |
|---|---:|---:|---:|---:|
| LRU | 74 | 74 MiB | 9.241 ms | 15.924 ms |
| Aging LFU | 68 | 68 MiB | 7.692 ms | 19.844 ms |

The trace alternates two frequent files with a scan of ten other files. Each policy starts with a fresh cache, 2 MiB RAM, 4 MiB disk and read-ahead disabled. LFU reduced network traffic on this trace. LRU recorded a lower p99. Either result can change with the access pattern.

- fio measured 258.5 IOPS with 8.85 ms p99 completion latency for a single synchronous 4 KiB random reader over 16 MiB for five seconds.
- mdtest 4.0.0 measured 81.3 creates/s, 325.3 stats/s, 165.6 open-close operations/s and 133.0 removals/s on 64 empty files with one task.
- The dirty-client drill recovered the previous version in approximately eight seconds. The policy drill checked exact bytes during migration with both client caches disabled.

Reproduce from the checkout with the mdtest binary built from IOR 4.0.0. Use a fresh working directory for the IOR source.

```sh
sudo apt-get install -y git autoconf automake libtool libopenmpi-dev openmpi-bin
git clone --depth 1 --branch 4.0.0 https://github.com/hpc/ior.git ../ior-nebula
(cd ../ior-nebula && ./bootstrap && ./configure && make -j 3)
MDTEST="$(realpath ../ior-nebula/src/mdtest)" python3 tests/benchmark.py build
```

Use BENCH=sizes, BENCH=policy or BENCH=tools to select one group. See [raw samples](docs/benchmark.jsonl) and [benchmark source](tests/benchmark.py).

## Quant research example

Run `python3 examples/tape.py /mnt/nebula/market-demo`. The [example](examples/tape.py) stores signed integer price ticks and separate exchange and observation timestamps in fixed-width records. It publishes a payload by SHA-256, syncs the file, then atomically replaces CURRENT and syncs the directory. A reader can retain the previous manifest to replay the same bytes after publication. An as-of cutoff excludes observations received later, including older exchange events. The example verifies digests, duplicate sequences and late arrivals. Availability timestamps must come from a trustworthy feed.

## Scope and release limits

- This is a research prototype with a single metadata server, a fixed disk set, trusted mount clients and plaintext authenticated RPCs. Linux default_permissions enforces UID/GID modes on mounted access. A holder of the cluster key is trusted by the backend. Use private networks and synthetic data.
- There is no general-purpose POSIX conformance claim. Hard links, symlinks, ACLs, xattrs, mmap-based workflows, separate atime tracking and online membership changes are outside this release. Statfs reports the namespace backing filesystem. It does not calculate replicated free space.
- Large inode maps and directory entries travel in single messages, bounded by the 32 MiB RPC frame. The largest tested file was 1 GiB. No 100 GB dataset result is claimed.
- Detached inodes and unreachable objects are retained. Automated garbage collection, proactive replica repair, highly available metadata, cross-host partition certification and a full backup-restore drill remain open.
- Local Linux mounts, three container clients, native and container service tests, and Kubernetes schema checks were exercised. All clients shared one physical machine. No paid cluster was provisioned. See [operations, permissions and cost controls](deploy/README.md).
