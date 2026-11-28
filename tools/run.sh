#!/bin/sh
# run a python tool in the Linux tools image, repo at /work/port
ROOT=$(cd "$(dirname "$0")/.." && pwd)
exec docker run --rm -i --user "$(id -u):$(id -g)" -v "$ROOT":/work/port -w /work/port "${LK_TOOLS_IMAGE:-lk-tools}" python3 "$@"
