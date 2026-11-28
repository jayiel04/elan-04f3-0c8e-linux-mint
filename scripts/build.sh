#!/usr/bin/env bash
# ==============================================================================
# Script de compilación reproducible del driver ELAN 04f3:0c8e para Linux Mint 22.x
# Compila sobre la base exacta Ubuntu 24.04 (noble) libfprint 1.94.7+tod1-0ubuntu5~24.04.9
# garantizando compatibilidad ABI 100% con fprintd y libfprint-2-tod1.
# ==============================================================================
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
UPSTREAM_DIR="$ROOT_DIR/upstream-src"
SRC_DIR="$UPSTREAM_DIR/libfprint-1.94.7+tod1"
BUILD_DIR="$ROOT_DIR/build"
DIST_DIR="$ROOT_DIR/dist"
PATCH_DIR="$ROOT_DIR/patches"

ORIG_TAR="libfprint_1.94.7+tod1.orig.tar.bz2"
DEB_TAR="libfprint_1.94.7+tod1-0ubuntu5~24.04.9.debian.tar.xz"
UBUNTU_POOL="http://archive.ubuntu.com/ubuntu/pool/main/libf/libfprint"

mkdir -p "$UPSTREAM_DIR" "$DIST_DIR" "$PATCH_DIR"

echo "==> [0/5] Verificando herramientas de compilación..."
BUILD_DEPS=(
  build-essential meson ninja-build pkg-config curl bzip2 xz-utils patch git python3
  libglib2.0-dev libgusb-dev libgudev-1.0-dev libpixman-1-dev libnss3-dev libssl-dev libcairo2-dev libudev-dev
)
MISSING_DEPS=()
for pkg in "${BUILD_DEPS[@]}"; do
  if ! dpkg -s "$pkg" >/dev/null 2>&1; then
    MISSING_DEPS+=("$pkg")
  fi
done
if [ "${#MISSING_DEPS[@]}" -gt 0 ]; then
  echo "Instalando dependencias de compilación faltantes: ${MISSING_DEPS[*]}"
  sudo apt-get update -qq || true
  sudo apt-get install -y "${MISSING_DEPS[@]}"
fi

echo "==> [1/5] Preparando código fuente oficial libfprint 1.94.7+tod1..."
if [ ! -f "$UPSTREAM_DIR/$ORIG_TAR" ]; then
  curl -fL "$UBUNTU_POOL/$ORIG_TAR" -o "$UPSTREAM_DIR/$ORIG_TAR"
fi
if [ ! -f "$UPSTREAM_DIR/$DEB_TAR" ]; then
  curl -fL "$UBUNTU_POOL/$DEB_TAR" -o "$UPSTREAM_DIR/$DEB_TAR"
fi

rm -rf "$SRC_DIR" "$BUILD_DIR"
mkdir -p "$SRC_DIR"
tar -xjf "$UPSTREAM_DIR/$ORIG_TAR" -C "$SRC_DIR" --strip-components=1
tar -xJf "$UPSTREAM_DIR/$DEB_TAR" -C "$SRC_DIR"

echo "==> [2/5] Aplicando parches oficiales de Ubuntu 24.04.9..."
pushd "$SRC_DIR" >/dev/null
while IFS= read -r patch_name; do
  [[ -z "$patch_name" || "$patch_name" =~ ^# ]] && continue
  patch -p1 --quiet < "debian/patches/$patch_name"
done < debian/patches/series

# Guardar árbol base limpio en git temporal para exportar el parche unificado
git init -q
git config user.name "build"
git config user.email "build@localhost"
git add -A
git commit -q -m "base: ubuntu 1.94.7+tod1-0ubuntu5~24.04.9"

echo "==> [3/5] Integrando driver personalizado elanmoc2 (04f3:0c8e)..."
mkdir -p libfprint/drivers/elanmoc2
cp "$ROOT_DIR/driver/elanmoc2.h" libfprint/drivers/elanmoc2/elanmoc2.h
cp "$ROOT_DIR/driver/elanmoc2.c" libfprint/drivers/elanmoc2/elanmoc2.c

python3 - << 'PY'
import pathlib

# 1. Registrar elanmoc2 en meson.build raíz
meson_root = pathlib.Path("meson.build")
txt = meson_root.read_text()
if "'elanmoc2'," not in txt:
    txt = txt.replace("    'elanmoc',\n", "    'elanmoc',\n    'elanmoc2',\n")
    meson_root.write_text(txt)

# 2. Registrar fuentes de elanmoc2 en libfprint/meson.build
meson_lib = pathlib.Path("libfprint/meson.build")
ltxt = meson_lib.read_text()
if "'elanmoc2'" not in ltxt:
    ltxt = ltxt.replace(
        "    'elanmoc' :\n        [ 'drivers/elanmoc/elanmoc.c' ],\n",
        "    'elanmoc' :\n        [ 'drivers/elanmoc/elanmoc.c' ],\n"
        "    'elanmoc2' :\n        [ 'drivers/elanmoc2/elanmoc2.c' ],\n"
    )
    meson_lib.write_text(ltxt)

# 3. Retirar de allowlist_id_table los PIDs ahora soportados por elanmoc2
hwdb_c = pathlib.Path("libfprint/fprint-list-udev-hwdb.c")
htxt = hwdb_c.read_text()
for pid in ("0x0c00", "0x0c4c", "0x0c5e"):
    htxt = htxt.replace(f"  {{ .vid = 0x04f3, .pid = {pid} }},\n", "")
hwdb_c.write_text(htxt)
PY

echo "==> [4/5] Configurando y compilando con Meson y Ninja (TOD habilitado)..."
meson setup "$BUILD_DIR" \
  --prefix=/usr \
  -Ddrivers=all \
  -Dtod=true \
  -Dudev_hwdb=enabled \
  -Dudev_rules=enabled \
  -Dgtk-examples=false \
  -Ddoc=false \
  -Dintrospection=false \
  -Dinstalled-tests=false

ninja -C "$BUILD_DIR"

# Regenerar autosuspend.hwdb usando la herramienta interna de libfprint para mantener consistencia
"$BUILD_DIR/libfprint/fprint-list-udev-hwdb" > data/autosuspend.hwdb
ninja -C "$BUILD_DIR"

# Exportar parche unificado limpio bajo control de versiones
git add -A
git diff --cached > "$PATCH_DIR/0001-elanmoc2-hp-04f3-0c8e.patch"
popd >/dev/null

echo "==> [5/5] Exportando binarios compilados a dist/..."
cp -f "$BUILD_DIR/libfprint/libfprint-2.so.2.0.0" "$DIST_DIR/libfprint-2.so.2.0.0"
ln -sfn "libfprint-2.so.2.0.0" "$DIST_DIR/libfprint-2.so.2"
TOD_REAL="$(readlink -f "$BUILD_DIR/libfprint/tod/libfprint-2-tod.so.1")"
cp -f "$TOD_REAL" "$DIST_DIR/libfprint-2-tod.so.1"

echo "Compilación exitosa:"
ls -lh "$DIST_DIR" "$PATCH_DIR/0001-elanmoc2-hp-04f3-0c8e.patch"
