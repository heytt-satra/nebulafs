#!/bin/sh
set -eu
# Write only in a unique test directory shared by these three container mounts.
name="smoke-$(openssl rand -hex 8)"
for i in 1 2 3;do
  docker compose exec -T "client$i" mountpoint /mnt/nebula
done
docker compose exec -T client1 mkdir "/mnt/nebula/$name"
printf 'first\n' | docker compose exec -T client1 tee "/mnt/nebula/$name/source" >/dev/null
docker compose exec -T client2 mv "/mnt/nebula/$name/source" "/mnt/nebula/$name/current"
test "$(docker compose exec -T client3 cat "/mnt/nebula/$name/current")" = first
printf 'second\n' | docker compose exec -T client2 tee "/mnt/nebula/$name/current" >/dev/null
test "$(docker compose exec -T client1 cat "/mnt/nebula/$name/current")" = second
docker compose exec -T client3 unlink "/mnt/nebula/$name/current"
docker compose exec -T client1 rmdir "/mnt/nebula/$name"
echo 'PASS cross-container create, rename, read, overwrite and unlink'
