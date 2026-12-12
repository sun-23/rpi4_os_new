#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PY312="/home/sun/anaconda3/envs/img_pdf_ocr/bin/python3"
PIP312="/home/sun/anaconda3/envs/img_pdf_ocr/bin/pip"
PYDEPS_DIR="${SCRIPT_DIR}/.pydeps"
SRC_DIR="${SCRIPT_DIR}/qemu-11.2"
BUILD_DIR="${SCRIPT_DIR}/qemu-11.2-build"
PREFIX_DIR="${SCRIPT_DIR}/qemu"

if [ ! -f "${PYDEPS_DIR}/.py312_ready" ]; then
    echo "[build-qemu] Installing meson & packaging for Python 3.12 into ${PYDEPS_DIR}..."
    rm -rf "${PYDEPS_DIR}"
    mkdir -p "${PYDEPS_DIR}"
    "${PIP312}" install --no-deps --target "${PYDEPS_DIR}" meson packaging
    cat > "${PYDEPS_DIR}/meson" << 'EOF'
#!/usr/bin/env bash
exec /home/sun/anaconda3/envs/img_pdf_ocr/bin/python3 -m mesonbuild.mesonmain "$@"
EOF
    chmod +x "${PYDEPS_DIR}/meson"
    touch "${PYDEPS_DIR}/.py312_ready"
fi

export PYTHONPATH="${PYDEPS_DIR}:${PYTHONPATH:-}"
export PATH="${PYDEPS_DIR}:${PATH}"
export PKG_CONFIG_PATH="/home/sun/anaconda3/lib/pkgconfig:/usr/lib/x86_64-linux-gnu/pkgconfig:/usr/share/pkgconfig"

mkdir -p "${BUILD_DIR}"
cd "${BUILD_DIR}"

if [ ! -f build.ninja ]; then
    echo "[build-qemu] Configuring QEMU 11.2 (aarch64-softmmu)..."
    MESON="${PYDEPS_DIR}/meson" "${SRC_DIR}/configure" \
        --prefix="${PREFIX_DIR}" \
        --python="${PY312}" \
        --target-list=aarch64-softmmu \
        --enable-vnc \
        --disable-docs \
        --disable-werror \
        --extra-ldflags="-Wl,-rpath,/home/sun/anaconda3/lib"
fi

echo "[build-qemu] Building QEMU 11.2..."
ninja -j"$(nproc)" qemu-system-aarch64
echo "[build-qemu] Installing binary to ${PREFIX_DIR}/bin..."
mkdir -p "${PREFIX_DIR}/bin"
cp -f "${BUILD_DIR}/qemu-system-aarch64" "${PREFIX_DIR}/bin/qemu-system-aarch64"
echo "[build-qemu] Done: ${PREFIX_DIR}/bin/qemu-system-aarch64"
