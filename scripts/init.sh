#!/bin/sh
set -eu
umask 077
[ ! -e .env ] || exit 0
set -C
key=$(openssl rand -hex 32)
printf 'NEBULA_KEY=%s\n' "$key" > .env
