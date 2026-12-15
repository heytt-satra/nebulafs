# NebulaFS

A Linux C++20 distributed filesystem with a RocksDB namespace and immutable, SHA-256 addressed chunks.

## Build journal

1. Define a gRPC contract for inode operations and chunk storage. Use 1 MiB chunk indexes so a seek does not transfer the rest of a file.
2. Commit directory entries, inode allocation and cross-directory rename in synchronous RocksDB batches. Serialize namespace operations, retain detached inode IDs for open handles and reject directory cycles.
3. Assign short read leases and exclusive fenced write leases. A commit must present both the current fence and generation. Check the committed map after killing and restarting the server.
4. Store object bytes under content hashes. Sync files and parent directories before acknowledging. Re-read and verify the destination before retiring the source on a tier change. Compress cold archive objects with Zstandard.

Run `PYTHONPATH=build /usr/bin/python3 tests/services.py build` after the CMake build to exercise the real service processes.

5. Mount three independent libfuse3 clients. Let Linux enforce mode bits. Keep file handles tied to inode IDs across replacement. Test simultaneous disjoint writes, flock, POSIX byte locks, sparse extension, truncate and read-after-fsync invalidation through Linux system calls.
6. Bound clean memory and SSD caches separately. Compare content hashes on disk hits. Use LRU or aging LFU, bounded read-ahead and a delayed write-back worker. Publish only after both selected replicas sync. Kill a dirty client and verify the prior committed bytes after lease expiration. Run python3 tests/mounted.py build with /dev/fuse available.

7. Run the policy loop against per-disk inventories. Use access recency, frequency, cache hit ratio, measured storage latency, free space and operator pins. Verify cold demotion and promotion while an uncached client reads, then kill the primary and verify replica fallback. Run python3 tests/migration.py build.

8. Run tests/benchmark.py on a disposable cluster with fio and mdtest. Compare LRU and LFU on identical seeded inputs and record the raw samples in docs/benchmark.jsonl. The first large run revealed redundant simultaneous speculative and foreground reads. Coordinate cache fills by digest, start read-ahead at the midpoint and rerun the workload. Use stable logical disk IDs when names differ between clients.

9. Give opendir a stable snapshot so directory iteration still works when FUSE omits the path. Add real ls, cp and cat regression checks. Reject corrupt SSD hits, fall back to the second disk on corruption and fail closed when both copies fail SHA-256. Publish a point-in-time, integer-price quote tape with a checksummed immutable payload and atomic CURRENT file.

10. Build and ship the non-root backend and optional FUSE client containers. Install the Linux mount helper and test mount -t nebulafs nebula /mnt/nebula. Cross-check reads and writes on three container clients, cut the third client network during write-back and verify the last committed bytes after reconnection. Render and validate the Kubernetes resources and keep CI opt-in. See deploy/README.md for deployment and recovery.
11. Time the disconnection from the dirty-write signal. Use the local Docker Engine socket to cut only client3 before the timer flushes. Verify an fsync error and the last committed file after reconnection.
