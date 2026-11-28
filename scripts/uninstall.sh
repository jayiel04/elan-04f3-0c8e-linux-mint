#!/usr/bin/env bash
# ==============================================================================
# Desinstalador limpio del driver personalizado ELAN 04f3:0c8e
# Restaura fprintd a las librerías estándar del sistema Linux Mint / Ubuntu.
# ==============================================================================
set -euo pipefail

echo "==> Desinstalando driver personalizado ELAN 04f3:0c8e y restaurando estado base..."
ROOT_SCRIPT="$(mktemp /tmp/elan-0c8e-uninstall.XXXXXX.sh)"
trap 'rm -f "$ROOT_SCRIPT"' EXIT
cat > "$ROOT_SCRIPT" << 'EOF'
#!/usr/bin/env bash
set -euo pipefail
rm -f /etc/systemd/system/fprintd.service.d/elan-0c8e.conf
rm -rf /opt/libfprint-elan-0c8e
rm -f /etc/udev/hwdb.d/61-elan-0c8e.hwdb
rm -f /etc/udev/rules.d/71-elan-0c8e.rules
systemd-hwdb update
udevadm control --reload-rules
systemctl daemon-reload
systemctl restart fprintd || true
EOF
chmod 0700 "$ROOT_SCRIPT"

if [ "${ELAN_USE_PKEXEC:-0}" = "1" ] || [ ! -t 0 ]; then
  pkexec "$ROOT_SCRIPT"
else
  sudo "$ROOT_SCRIPT"
fi

echo "==> Restauración completada."
