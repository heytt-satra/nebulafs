# Deployment and recovery

## Local topology

The default Compose project is called nebulafs. It starts one namespace server, three disk servers and one scheduler. The optional clients profile starts three FUSE containers. All persistent service state lives in named volumes. Only gRPC ports 17700 through 17703 are published, bound to host loopback. The helper binds the native client's Prometheus endpoint to 127.0.0.1:19701.

Run these commands from the repository root on a Linux host with the Docker daemon, Compose v2, OpenSSL and /dev/fuse. The client containers need the FUSE character device and SYS_ADMIN to mount inside their own namespaces. Only run this profile on an isolated development host. The backend runs as UID 10001 with a read-only root filesystem and all Linux capabilities dropped.

```sh
sh scripts/init.sh
docker build -t nebulafs:local .
docker compose --profile clients up -d --no-build --pull never --wait
sh scripts/cluster-smoke.sh
docker compose exec -T client1 ls -la /mnt/nebula
docker compose --profile clients ps
```

Use the [native instructions](../README.md#mount-on-linux) to connect the host or a separate Linux machine. A native helper mount is separate from the three container mounts. Use a new volume set for a fresh namespace. Changing ROOT_UID affects only the initial root inode. The demo assumes UID 1000 and a common UID/GID mapping across clients.

### Stop and restart

Close applications, check for failed writes, then unmount the native client before stopping services.

```sh
sudo umount /mnt/nebula
docker compose --profile clients down
docker compose --profile clients up -d --no-build --pull never --wait
sudo mount -t nebulafs nebula /mnt/nebula
```

The native mount is not registered in fstab. After a WSL shutdown ensure Docker is running, bring up the stack and mount again. Use mountpoint before issuing another mount. Keep .env and /etc/nebulafs/client.env private. Keep the same NEBULA_KEY across servers and clients. On Windows-backed checkouts Linux file modes may be emulated.

### Connect other Linux machines

Avoid exposing plaintext gRPC to untrusted networks. For an existing trusted SSH host running the Compose backend, forward ports on each additional client. Use a separate terminal or a managed service to keep the tunnel alive.

```sh
ssh -N -o ExitOnForwardFailure=yes \
  -L 127.0.0.1:17700:127.0.0.1:17700 \
  -L 127.0.0.1:17701:127.0.0.1:17701 \
  -L 127.0.0.1:17702:127.0.0.1:17702 \
  -L 127.0.0.1:17703:127.0.0.1:17703 user@storage-host
```

Provision the same secret securely on each client, install the binary and helper from the same release, then mount. Each machine must have its own private cache directory. Identical logical IDs a, b, c and replica count must be configured everywhere. Do not change the IDs when translating network addresses. A membership change needs explicit redistribution. There is no online membership protocol.

## Monitoring

```sh
curl -fsS http://127.0.0.1:19701/metrics
docker compose logs --tail 30 scheduler meta
docker compose exec -T scheduler python3 /opt/nebula/tier.py --once --dry-run
```

Each FUSE client exports local counters, reset on process restart. Treat these as observations of chunk requests, not open-file counts.

| Signal with nebulafs_ prefix | What to investigate |
|---|---|
| ram_hits, ssd_hits, misses, prefetches | Read mix by cache level. Read-ahead fills are counted separately from foreground misses. |
| ram_bytes, ssd_bytes, dirty_bytes | Accounted clean cache bytes and outstanding dirty block reservations. Dirty blocks are outside the clean cache budget. |
| remote_bytes, fallbacks, corrupt | Remote payload traffic, failed replica attempts and rejected SSD entries. Inspect disk health and isolate damage before losing a second copy. |
| evictions, invalidations | Admission pressure and stale inode generations on active handles. Content hashes keep unrelated versions reusable. |
| errors, waits, writes, commits | Write-back failures, lease retries, write callbacks and published batches. Check application fsync errors and preserve the source if a write fails. |

Set METRICS_PORT to 0 to disable the endpoint. For Prometheus on the same host, use a scrape target of 127.0.0.1:19701 and path /metrics. Container-local metrics listen on the corresponding container loopback. A collector needs access to that network namespace.

## Tier configuration

Each disk owns HOT, WARM and COLD paths. The default container creates three directories in one volume. Mount different devices under those paths to get physical NVMe, HDD and archive separation. Each object has the same SHA-256 name in all tiers. Cold objects use a Zstandard frame. Migration uses a temporary file, fdatasync, rename, directory fsync and a verified read before source deletion. Concurrent RPCs serialize per disk. Never point two tiers at the same directory.

The scheduler reloads [policy.json](../scheduler/policy.json) each pass. Set capacity_mib to zero for no configured quota, reserve_mib for minimum free space and high_watermark for pressure. Demand uses remote reads per hour and a smoothed fetch time. Cache-hit reports reduce hot promotion when clients already serve most accesses. Hash pins can override demand, subject to space. The cooldown limits oscillation. Activity statistics are volatile, and restart estimates age from file timestamps. Budget checks are advisory. They do not reserve or bill capacity.

## Rollout and recovery

- Quiesce writers and obtain successful fsync results. Stop clients and scheduler before taking a coordinated offline backup of the namespace volume, all three disk volumes, configuration and secrets. Retain a known-good immutable dataset digest for a restore test.
- Restore all volumes together into an isolated stack with identical disk IDs. Open the namespace only once. Compare actual bytes and digests from an independent cold client before allowing writes.
- If a data server fails, reads may use its replica. Writes to affected placements fail until both copies can be acknowledged. Restore the failed disk from a trusted backup. There is no automatic re-replication daemon.
- A metadata restart reopens the RocksDB WAL, drops old writer fences and temporarily refuses new advisory locks for 12 seconds. Applications must reacquire locks after uncertainty. Remount clients returning stale-handle or transport errors.
- Upgrade one tested release at a time with a cold backup and rollback image. Recreate services with the same volumes. Verify directory listings, a known checksum, fsync and a cross-client read. Reverting the image alone only works for compatible formats.

## Kubernetes on an existing cluster

Rendering and validation use no hosted infrastructure. The eight generated objects cover the server side only. They include two headless services, two StatefulSets, one scheduler Deployment, two ingress NetworkPolicies and one disk PodDisruptionBudget. The metadata service is a single writer. The disk StatefulSet uses three claims per replica. Use HOT_CLASS, WARM_CLASS, COLD_CLASS and META_CLASS to select physical storage. Hostname spread is a preference.

```sh
mkdir -p build
python3 deploy/render.py > build/nebulafs.yaml
docker run --rm -i ghcr.io/yannh/kubeconform:v0.6.7 -strict -summary -kubernetes-version 1.31.0 < build/nebulafs.yaml
```

**Cost boundary** Applying the manifests requests ten persistent volumes totaling 43 GiB and cluster compute. Only use a cluster with known available, unmetered capacity. No hosted cluster, public ingress, registry or cloud account is created by this repository.

On a pre-existing development cluster, load nebulafs:local onto each node or render with NEBULA_IMAGE set to an accessible pinned image. Review the manifests, storage classes and current context before applying. The following commands assume a new namespace and .env generated by scripts/init.sh.

```sh
kubectl config current-context
kubectl get storageclass
kubectl create namespace nebulafs
kubectl -n nebulafs create secret generic nebula-auth --from-env-file=.env
kubectl -n nebulafs create configmap nebula-policy --from-file=scheduler/policy.json
kubectl apply -f build/nebulafs.yaml
kubectl -n nebulafs rollout status statefulset/meta
kubectl -n nebulafs rollout status statefulset/disk
kubectl -n nebulafs rollout status deployment/scheduler
```

The policy permits same-namespace clients labeled app=nebulafs and role=client. Use META=meta-0.meta:7700 and DISKS=a=disk-0.disk:7700,b=disk-1.disk:7700,c=disk-2.disk:7700. Client hosts still require /dev/fuse and mount permission. Keep any privileged client deployment separate from the backend. Policies require a supporting CNI.

## CI

[The workflow](../.github/workflows/verify.yml) only runs when NEBULA_ENABLE_LOCAL_CI is true and a dedicated self-hosted Linux x64 runner labeled nebula-ephemeral is available. It has no hosted-runner fallback. Use a fresh disposable machine with Docker, FUSE, build dependencies and no unrelated workloads. The test disconnects the disposable third client from its Compose network. It does not edit host firewall rules. CI does not deploy cloud resources. Use sh scripts/verify.sh locally on an isolated clean machine to run the same checks.
