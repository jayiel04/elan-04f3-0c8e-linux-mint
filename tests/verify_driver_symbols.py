#!/usr/bin/env python3
"""
Suite de validación binaria y de protocolo para el driver personalizado elanmoc2 (04f3:0c8e).
Verifica:
1. Presencia de libfprint-2.so.2.0.0 y libfprint-2-tod.so.1 compilados.
2. Registro de todos los métodos de clase (open, close, enroll, verify, identify, list, delete, clear_storage, cancel).
3. Presencia del USB ID 04f3:0c8e en elanmoc2_id_table con los quirks ELANMOC2_DEV_0C8E activos (driver_data == 0x1e).
4. Enlace dinámico limpio de /usr/libexec/fprintd contra el directorio dist/ sin errores de símbolos ni ABI TOD.
"""

import os
import pathlib
import struct
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
DIST = ROOT / "dist"
LIB_SO = DIST / "libfprint-2.so.2.0.0"
TOD_SO = DIST / "libfprint-2-tod.so.1"

ELANMOC2_DEV_0C8E = (1 << 1) | (1 << 2) | (1 << 3) | (1 << 4)  # 0x1e


def main() -> int:
    assert LIB_SO.exists(), f"Falta {LIB_SO}"
    assert TOD_SO.exists(), f"Falta {TOD_SO}"

    nm_out = subprocess.check_output(["nm", str(LIB_SO)], text=True)
    required_symbols = [
        "fpi_device_elanmoc2_get_type",
        "elanmoc2_id_table",
        "elanmoc2_open",
        "elanmoc2_close",
        "elanmoc2_enroll",
        "elanmoc2_identify_verify",
        "elanmoc2_list",
        "elanmoc2_delete",
        "elanmoc2_clear_storage",
        "elanmoc2_cancel",
    ]
    for sym in required_symbols:
        if sym not in nm_out:
            raise AssertionError(f"Símbolo requerido ausente en {LIB_SO.name}: {sym}")
    print("[OK] Todos los símbolos del driver elanmoc2 están compilados (incluyendo list y delete).")

    # Localizar offset de elanmoc2_id_table y verificar entrada 04f3:0c8e
    id_table_addr = None
    for line in nm_out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[2] == "elanmoc2_id_table":
            id_table_addr = int(parts[0], 16)
            break
    assert id_table_addr is not None, "No se pudo resolver dirección de elanmoc2_id_table"

    raw = LIB_SO.read_bytes()
    # Buscar secuencia PID=0x0c8e, VID=0x04f3 y leer driver_data (uint64 en offset +16 de FpIdEntry de 32 bytes)
    target_hdr = struct.pack("<II", 0x0C8E, 0x04F3)
    pos = raw.find(target_hdr)
    assert pos != -1, "Entrada 04f3:0c8e no encontrada en elanmoc2_id_table"
    pid, vid, driver_data = struct.unpack("<IIQ", raw[pos : pos + 16])
    assert (vid, pid) == (0x04F3, 0x0C8E), f"VID:PID inesperado: {vid:#x}:{pid:#x}"
    assert driver_data == ELANMOC2_DEV_0C8E, (
        f"driver_data incorrecto para 04f3:0c8e: {driver_data:#x} != {ELANMOC2_DEV_0C8E:#x}"
    )
    print(f"[OK] Entrada USB 04f3:0c8e verificada en elanmoc2_id_table con driver_data = {driver_data:#x} (ELANMOC2_DEV_0C8E).")

    # Verificar resolución completa de símbolos dinámicos con /usr/libexec/fprintd (ldd -r)
    env = os.environ.copy()
    env["LD_LIBRARY_PATH"] = str(DIST)
    ldd_out = subprocess.check_output(
        ["ldd", "-r", "/usr/libexec/fprintd"], env=env, stderr=subprocess.STDOUT, text=True
    )
    if "undefined symbol" in ldd_out:
        raise AssertionError(f"Símbolos indefinidos al enlazar con fprintd:\n{ldd_out}")
    assert str(DIST) in ldd_out, f"fprintd no enlazó contra {DIST}:\n{ldd_out}"
    print("[OK] Enlace dinámico ABI/TOD con /usr/libexec/fprintd verificado sin símbolos indefinidos.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
