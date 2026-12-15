#!/usr/bin/env bash
set -euo pipefail

WITH_DAVE=0
CLEAN=0

for arg in "$@"; do
  case "$arg" in
    --with-dave) WITH_DAVE=1 ;;
    --clean) CLEAN=1 ;;
    *)
      echo "Uso: $0 [--with-dave] [--clean]" >&2
      exit 1
      ;;
  esac
done

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"

if [[ "${WITH_DAVE}" -eq 1 ]]; then
  TARGET="with-dave"
  DAVE_FLAG="ON"
  BUILD_DIR="build-ps4-dave"
  SUFFIX="-DAVE"
else
  TARGET="base"
  DAVE_FLAG="OFF"
  BUILD_DIR="build-ps4"
  SUFFIX=""
fi

IMAGE_TAG="pscordia-builder:${TARGET}"

if [[ "${CLEAN}" -eq 1 ]]; then
  rm -rf "${PROJECT_ROOT}/${BUILD_DIR}"
fi

echo "==> Construyendo imagen Docker (${IMAGE_TAG})..."
docker build --target "${TARGET}" -t "${IMAGE_TAG}" "${PROJECT_ROOT}"

echo "==> Compilando PSCordia (daemon pscordiad + UI .pkg)..."
docker run --rm -v "${PROJECT_ROOT}:/src" "${IMAGE_TAG}" bash -c \
  "source /opt/pacbrew/ps4/openorbis/ps4vars.sh && \
   openorbis-cmake -B ${BUILD_DIR} -G Ninja -DCMAKE_BUILD_TYPE=Release -DPSCORDIA_ENABLE_DAVE=${DAVE_FLAG} && \
   cmake --build ${BUILD_DIR} -j\$(nproc)"

mkdir -p "${PROJECT_ROOT}/dist"
PKG_FOUND="$(find "${PROJECT_ROOT}/${BUILD_DIR}" -maxdepth 1 -name '*.pkg' | head -n 1)"
if [[ -z "${PKG_FOUND}" ]]; then
  echo "Error: no se genero ningun archivo .pkg en ${BUILD_DIR}" >&2
  exit 1
fi

cp -f "${PKG_FOUND}" "${PROJECT_ROOT}/dist/PSCordia${SUFFIX}.pkg"
echo "==> PKG listo para GoldHEN: ${PROJECT_ROOT}/dist/PSCordia${SUFFIX}.pkg"

if [[ -f "${PROJECT_ROOT}/${BUILD_DIR}/pscordiad.elf" ]]; then
  cp -f "${PROJECT_ROOT}/${BUILD_DIR}/pscordiad.elf" "${PROJECT_ROOT}/dist/pscordiad${SUFFIX}.elf"
  echo "==> Daemon ELF listo: ${PROJECT_ROOT}/dist/pscordiad${SUFFIX}.elf"
fi
if [[ -f "${PROJECT_ROOT}/${BUILD_DIR}/pscordiad.self" ]]; then
  cp -f "${PROJECT_ROOT}/${BUILD_DIR}/pscordiad.self" "${PROJECT_ROOT}/dist/pscordiad${SUFFIX}.self"
  echo "==> Daemon FSELF listo: ${PROJECT_ROOT}/dist/pscordiad${SUFFIX}.self"
fi
