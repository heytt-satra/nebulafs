# NebulaFS

A Linux C++20 distributed filesystem with a RocksDB namespace and immutable, SHA-256 addressed chunks.

## Build journal

1. Define a gRPC contract for inode operations and chunk storage. Use 1 MiB chunk indexes so a seek does not transfer the rest of a file.
2. Commit directory entries, inode allocation and cross-directory rename in synchronous RocksDB batches. Serialize namespace operations, retain detached inode IDs for open handles and reject directory cycles.
3. Assign short read leases and exclusive fenced write leases. A commit must present both the current fence and generation. Check the committed map after killing and restarting the server.
4. Store object bytes under content hashes. Sync files and parent directories before acknowledging. Re-read and verify the destination before retiring the source on a tier change. Compress cold archive objects with Zstandard.

Run `PYTHONPATH=build /usr/bin/python3 tests/services.py build` after the CMake build to exercise the real service processes.
