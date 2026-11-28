# Driver Personalizado ELAN `04f3:0c8e` para Linux Mint (HP Laptop 15-fc0xxx)

Driver personalizado `elanmoc2` en espacio de usuario basado en `libfprint 1.94.7+tod1` (base Ubuntu 24.04 / **Linux Mint 22.3 "Zena"**), diseñado específicamente para el lector de huella **Match-on-Chip `Elan Microelectronics Corp. ELAN:ARM-M4` (`USB ID 04f3:0c8e`)** integrado en el **HP Laptop 15-fc0xxx** y portátiles HP equivalentes.

Incluye integración completa con **Fingwit** (la herramienta gráfica nativa de Linux Mint para Cinnamon), `sudo`, ventanas de autenticación administrativa (**Polkit / `pkexec`**) y bloqueo de pantalla (**`cinnamon-screensaver`**).

---

## Diagnóstico Técnico: ¿Por qué fallaba el sensor `04f3:0c8e`?

El chip `04f3:0c8e` (`bcdDevice 7.02`) es un lector **Match-on-Chip (MoC)** que almacena y compara las plantillas biométricas dentro de su propio microcontrolador ARM-M4 mediante transferencias USB Bulk (`EP 0x01 OUT`, `EP 0x83 IN` y `EP 0x84 IN`).

Al analizar capturas USB del protocolo y los registros del sistema (`syslog` / `auth.log`), identificamos **cinco problemas críticos** en los parches comunitarios previos:

1. **Formato de `IDENTIFY` de 4 bytes (`ELANMOC2_QUIRK_IDENTIFY_4B`):** El driver `elanmoc2` genérico envía 3 bytes (`40 ff 03`), ante lo cual el firmware `0c8e` responde sistemáticamente `0xfd` (*Finger not recognized*) o agota el tiempo de espera. El firmware `0c8e` exige una trama de **4 bytes (`40 ff 03 00`)**.
2. **Trama de 70 bytes en `FINGER_INFO` (`40 ff 12 <slot>`) y 3 bytes en `COMMIT` (`40 00 ff`):** En el firmware `0c8e` (`0702`), `cmd_finger_info` devuelve **70 bytes** (`64 + 6` bytes en dos paquetes USB Bulk). Los drivers previos solo leían 64 bytes (`wMaxPacketSize`), dejando 6 bytes residuales (`00 00 00 00 00 00`) atrapados en la cola `EP 0x83`, lo que desincronizaba cualquier verificación o segundo registro posterior. Nuestro driver utiliza buffers Bulk IN de **128 bytes** y escaneo dinámico de slots libres (`0..9`).
3. **Secuencia pre-commit `40 ff 10` y soporte multidedo real:** A diferencia de parches previos que omitían `40 ff 10` o borraban todas las huellas del chip en cada registro y solo verificaban el slot `0`, este driver ejecuta la verificación de colisión `40 ff 10` requerida por el firmware antes de `COMMIT`, localiza el primer slot libre disponible y soporta **múltiples dedos (hasta 10 slots)**, listado (`list`) y **eliminación individual (`delete`)** desde la interfaz gráfica de Linux Mint.
5. **Seguridad de memoria y compatibilidad ABI TOD:** Se corrigieron las dobles liberaciones de `GError`/`GTask` que causaban `segfault` en `fprintd`, y se compila sobre la fuente exacta `1.94.7+tod1-0ubuntu5~24.04.9` generando tanto `libfprint-2.so.2` como `libfprint-2-tod.so.1`.

---

## Estructura del Proyecto

```text
.
├── driver/
│   ├── elanmoc2.c          # Implementación del driver personalizado para 04f3:0c8e
│   └── elanmoc2.h          # Definiciones de protocolo, comandos USB y quirks
├── patches/
│   └── 0001-elanmoc2-hp-04f3-0c8e.patch  # Parche unificado sobre libfprint 1.94.7+tod1
├── udev/
│   ├── 61-elan-0c8e.hwdb   # Regla hwdb para autosuspend seguro
│   └── 71-elan-0c8e.rules  # Regla udev para permisos y energía del sensor
├── scripts/
│   ├── build.sh            # Descarga fuente oficial Ubuntu, aplica parches y compila
│   ├── install.sh          # Instala driver aislado en /opt, reglas udev y Fingwit + PAM
│   └── uninstall.sh        # Revierte limpiamente el sistema al estado original
└── tests/
    └── verify_driver_symbols.py # Validación de símbolos, quirks binarios y enlace ABI/TOD
```

---

## Compilación e Instalación

### 1. Compilar el driver y ejecutar verificaciones
```bash
chmod +x scripts/*.sh tests/verify_driver_symbols.py
./scripts/build.sh
./tests/verify_driver_symbols.py
```

### 2. Instalar el driver e integrar con Linux Mint (Fingwit + PAM)
```bash
./scripts/install.sh
```
El instalador:
- Respalda cualquier configuración previa en `.backup/`.
- Instala `libfprint-2.so.2` y `libfprint-2-tod.so.1` en `/opt/libfprint-elan-0c8e/lib` mediante un *drop-in* de `systemd` (`elan-0c8e.conf`), evitando que futuras actualizaciones de `apt upgrade` rompan la huella.
- Instala las reglas `udev`/`hwdb` para el sensor `04f3:0c8e`.
- Instala **Fingwit** (`fingwit` + `libpam-fingwit`) y activa PAM para `sudo`, diálogos administrativos Polkit y protector de pantalla de Cinnamon.

---

## Uso en Linux Mint

- **Interfaz gráfica:** Abre el menú de Linux Mint y busca **Huellas dactilares** (o ejecuta `fingwit` en la terminal) para registrar, probar o eliminar dedos individualmente.
- **Terminal (`fprintd`):**
  ```bash
  fprintd-list "$USER"
  fprintd-enroll -f right-index-finger
  fprintd-verify
  ```
- **Desinstalación / Rollback:**
  ```bash
  ./scripts/uninstall.sh
  ```
