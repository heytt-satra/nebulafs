#!/bin/sh
set -eu
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j "${JOBS:-3}"
ctest --test-dir build --output-on-failure
python3 tests/mounted.py build
python3 tests/migration.py build
python3 tests/integrity.py build
python3 deploy/render.py > build/nebulafs.yaml
docker run --rm -i ghcr.io/yannh/kubeconform:v0.6.7 -strict -summary -kubernetes-version 1.31.0 < build/nebulafs.yaml
sh scripts/init.sh
docker compose --profile clients config -q
docker build -t nebulafs:local .
docker compose --profile clients up -d --no-build --pull never --wait
sh scripts/cluster-smoke.sh
python3 tests/partition.py
