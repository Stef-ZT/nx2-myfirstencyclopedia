#!/bin/sh
# run a command in the Linux tools image (gcc, python3 + capstone; docker/tools.Dockerfile), repo at /work/port
ROOT=$(cd "$(dirname "$0")/.." && pwd)
exec docker run --rm -i ${DOCKER_CPUS:+--cpus=$DOCKER_CPUS} ${DOCKER_QUOTA:+--cpu-period=4000 --cpu-quota=$DOCKER_QUOTA} \
  --user "$(id -u):$(id -g)" -v "$ROOT":/work/port -w /work/port "${LK_TOOLS_IMAGE:-lk-tools}" sh -c "$*"
