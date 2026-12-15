#!/bin/sh
set -eu
[ "$(id -u)" = 0 ] || { echo 'Run as root' >&2; exit 1; }
build=${1:-build}
install -d -m 0755 /usr/local/bin /sbin /mnt/nebula
install -d -m 0700 /etc/nebulafs
install -m 0755 "$build/nebulafs" /usr/local/bin/nebulafs
install -m 0755 scripts/mount.nebulafs /sbin/mount.nebulafs
if [ ! -e /etc/nebulafs/client.env ]; then
  umask 077
  key=$(sed -n 's/^NEBULA_KEY=//p' .env)
  echo "$key" | grep -Eq '^[a-f0-9]{64}$'
  {
    echo "NEBULA_KEY=$key"
    echo 'META=127.0.0.1:17700'
    echo 'DISKS=a=127.0.0.1:17701,b=127.0.0.1:17702,c=127.0.0.1:17703'
    echo 'CACHE_DIR=/var/cache/nebulafs'
    echo 'METRICS_PORT=19701'
    echo 'RAM_MIB=64'
    echo 'SSD_MIB=512'
    echo 'POLICY=lru'
  } > /etc/nebulafs/client.env
fi
