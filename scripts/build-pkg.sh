#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DIST_DIR="${ROOT_DIR}/dist"
mkdir -p "${DIST_DIR}"

python3 "${ROOT_DIR}/tools/embed_web.py"
python3 "${ROOT_DIR}/tools/make_icons.py"

docker build -t ps4-turbodrop-builder -f "${ROOT_DIR}/docker/Dockerfile" "${ROOT_DIR}"

docker run --rm \
  -v "${ROOT_DIR}:/workspace" \
  ps4-turbodrop-builder \
  bash -c "cd /workspace/ps4_app && make clean && make ps4 LIBJBC_DIR=/opt/ps4-libjbc"

cp -f "${ROOT_DIR}/ps4_app/build/ps4/PS4TurboDrop.pkg" "${DIST_DIR}/PS4TurboDrop.pkg"
echo "Listo: ${DIST_DIR}/PS4TurboDrop.pkg"
