#!/usr/bin/env bash
# ==============================================================================
# Instalador del driver personalizado ELAN 04f3:0c8e e integración con Linux Mint
# - Respalda y limpia parches manuales previos (/opt/libfprint-elanmoc2)
# - Instala libfprint-2.so.2 + libfprint-2-tod.so.1 en /opt/libfprint-elan-0c8e
#   (aislado de sobrescrituras de apt upgrade y 100% compatible con TOD ABI)
# - Instala reglas udev/hwdb para ahorro de energía y detección de 04f3:0c8e
# - Instala e integra Fingwit (GUI oficial de Linux Mint) + PAM (sudo, Polkit, bloqueo)
# ==============================================================================
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DIST_DIR="$ROOT_DIR/dist"
BACKUP_DIR="$ROOT_DIR/.backup/$(date +%Y%m%d_%H%M%S)"
TARGET_DIR="/opt/libfprint-elan-0c8e/lib"
DROPIN_DIR="/etc/systemd/system/fprintd.service.d"

if [ ! -f "$DIST_DIR/libfprint-2.so.2.0.0" ] || [ ! -f "$DIST_DIR/libfprint-2-tod.so.1" ]; then
  echo "No se encontraron binarios en dist/. Ejecutando scripts/build.sh primero..."
  "$ROOT_DIR/scripts/build.sh"
fi

echo "==> Verificando presencia del lector USB 04f3:0c8e..."
if ! lsusb -d 04f3:0c8e >/dev/null; then
  echo "ERROR: No se detectó el sensor Elan 04f3:0c8e en el bus USB." >&2
  exit 1
fi
lsusb -d 04f3:0c8e

echo "==> Creando respaldo de configuración previa en $BACKUP_DIR..."
mkdir -p "$BACKUP_DIR"
if [ -d /opt/libfprint-elanmoc2 ]; then
  cp -a /opt/libfprint-elanmoc2 "$BACKUP_DIR/"
fi
if [ -d "$DROPIN_DIR" ]; then
  cp -a "$DROPIN_DIR" "$BACKUP_DIR/"
fi
cp -a /etc/pam.d/common-auth "$BACKUP_DIR/common-auth.bak" 2>/dev/null || true

echo "==> Instalando librerías compiladas e integración de sistema (requiere privilegios root)..."
ROOT_SCRIPT="$(mktemp /tmp/elan-0c8e-install.XXXXXX.sh)"
trap 'rm -f "$ROOT_SCRIPT"' EXIT
cat > "$ROOT_SCRIPT" << EOF
#!/usr/bin/env bash
set -euo pipefail

# 1. Instalar par coherente libfprint-2.so.2 + libfprint-2-tod.so.1
install -d -m 0755 "$TARGET_DIR"
install -m 0644 "$DIST_DIR/libfprint-2.so.2.0.0" "$TARGET_DIR/libfprint-2.so.2.0.0"
ln -sfn "libfprint-2.so.2.0.0" "$TARGET_DIR/libfprint-2.so.2"
install -m 0644 "$DIST_DIR/libfprint-2-tod.so.1" "$TARGET_DIR/libfprint-2-tod.so.1"

# 2. Configurar override limpio de systemd para fprintd y retirar el antiguo
install -d -m 0755 "$DROPIN_DIR"
rm -f "$DROPIN_DIR/elan-local.conf"
cat > "$DROPIN_DIR/elan-0c8e.conf" << 'CONF'
[Service]
Environment="LD_LIBRARY_PATH=/opt/libfprint-elan-0c8e/lib"
CONF

if [ -d /opt/libfprint-elanmoc2 ]; then
  rm -rf /opt/libfprint-elanmoc2
fi

# 3. Instalar reglas udev y hwdb para 04f3:0c8e
install -d -m 0755 /etc/udev/hwdb.d /etc/udev/rules.d
install -m 0644 "$ROOT_DIR/udev/61-elan-0c8e.hwdb" /etc/udev/hwdb.d/61-elan-0c8e.hwdb
install -m 0644 "$ROOT_DIR/udev/71-elan-0c8e.rules" /etc/udev/rules.d/71-elan-0c8e.rules
systemd-hwdb update
udevadm control --reload-rules
udevadm trigger --subsystem-match=usb --attr-match=idVendor=04f3 --attr-match=idProduct=0c8e || true

# 4. Instalar Fingwit (app gráfica oficial de Linux Mint) y módulos PAM si faltan
export DEBIAN_FRONTEND=noninteractive
if ! dpkg -s fingwit libpam-fingwit fprintd libpam-fprintd >/dev/null 2>&1; then
  apt-get update -qq || true
  apt-get install -y fingwit libpam-fingwit fprintd libpam-fprintd
  glib-compile-schemas /usr/share/glib-2.0/schemas 2>/dev/null || true
fi

# 5. Activar perfiles PAM (fingwit + fprintd) de forma no interactiva
pam-auth-update --package --enable fingwit fprintd

# 6. Recargar systemd y reiniciar fprintd
systemctl daemon-reload
systemctl restart fprintd
EOF
chmod 0700 "$ROOT_SCRIPT"

if [ "${ELAN_USE_PKEXEC:-0}" = "1" ] || [ ! -t 0 ]; then
  pkexec "$ROOT_SCRIPT"
else
  sudo "$ROOT_SCRIPT"
fi

echo "==> Instalación completada correctamente."
echo "    - Driver cargado desde: $TARGET_DIR"
echo "    - Aplicación gráfica instalada: fingwit (Huellas dactilares en el menú de Linux Mint)"
