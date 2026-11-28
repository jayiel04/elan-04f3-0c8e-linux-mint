# 🖐️ Lector de Huella Digital en Linux Mint para Portátiles HP (`Elan 04f3:0c8e`)

![Linux Mint 22.x](https://img.shields.io/badge/Linux%20Mint-22.x%20%2F%20Ubuntu%2024.04-87CF3E?logo=linuxmint&logoColor=white)
![Sensor](https://img.shields.io/badge/Sensor%20USB-04f3%3A0c8e%20(ELAN%3AARM--M4)-blue)
![Estado](https://img.shields.io/badge/Estado-Funcionando%20(Multidedo)-brightgreen)
![Licencia](https://img.shields.io/badge/Licencia-LGPL%20v2.1-lightgrey)

Si instalaste **Linux Mint** (o Ubuntu 24.04) en tu portátil **HP** (como el **HP Laptop 15-fc0xxx**, HP 15s, Pavilion o similares) y descubriste que el lector de huella no aparece en ninguna configuración, **este proyecto lo soluciona por completo**.

Con este instalador tendrás:
* ✅ **Aplicación gráfica oficial en tu menú** (*Huellas dactilares* / `Fingwit`) para agregar o borrar dedos fácilmente, sin pelearte con comandos raros.
* ✅ **Varios dedos a la vez** (índice, pulgar, mano izquierda o derecha, hasta 10 huellas guardadas en el lector).
* ✅ **Desbloqueo con un toque** al bloquear la pantalla, al abrir programas que piden contraseña de administrador (como el *Gestor de actualizaciones*) y al usar `sudo` en la terminal.
* ✅ **Resistente a actualizaciones:** las actualizaciones normales de Linux Mint no borrarán ni dañarán tu huella.

---

## 🔍 Paso 1: ¿Sirve para mi computador?

Antes de instalar, comprobemos en 5 segundos que tu computador tenga este mismo lector de huella:

1. Abre la aplicación **Terminal** (`Ctrl + Alt + T`).
2. Escribe este comando y presiona `Enter`:
   ```bash
   lsusb
   ```
3. Busca en la lista una línea que diga **`04f3:0c8e`**, parecida a esta:
   ```text
   Bus 003 Device 002: ID 04f3:0c8e Elan Microelectronics Corp. ELAN:ARM-M4
   ```

👉 **Si ves `04f3:0c8e`, ¡este driver es exactamente para tu portátil!** *(Si ves otro número distinto, no lo instales porque cada modelo de sensor usa un idioma diferente).*

---

## 🚀 Paso 2: Cómo instalarlo (fácil)

Copia y pega estos comandos en tu **Terminal** y presiona `Enter`:

```bash
git clone https://github.com/jayiel04/elan-04f3-0c8e-linux-mint.git
cd elan-04f3-0c8e-linux-mint
./scripts/install.sh
```

**¿Qué va a pasar mientras corre?**
1. Descargará automáticamente lo necesario y construirá el driver para tu sistema (tarda alrededor de 1 minuto).
2. Te pedirá tu contraseña de Linux Mint para instalar el driver y la aplicación gráfica oficial **Huellas dactilares** (*Fingwit*).
3. Al terminar verás el mensaje: **`Instalación completada correctamente`**.

---

## 👆 Paso 3: Cómo registrar tus dedos

1. Abre el **Menú de Linux Mint** y escribe **Huellas dactilares** (también puedes abrirla escribiendo `fingwit` en la terminal).
2. Elige el dedo que quieras guardar (por ejemplo, *Índice derecho*).
3. **Apoya y levanta tu dedo 8 veces** sobre el lector, moviéndolo un poquito en cada toque para que reconozca bien toda la yema, hasta que aparezca como completado.
4. ¡Listo! Si quieres, repite el proceso con otros dedos (por ejemplo tu pulgar o un dedo de la otra mano).

---

## 💡 ¿Dónde funciona mi huella ahora?

* **Pantalla bloqueada:** cuando bloquees tu portátil (`Ctrl + Alt + L`) o vuelva de suspensión, despierta la pantalla y pon tu dedo en el lector.
* **Ventanas de permisos en Linux Mint:** cuando abras el *Gestor de actualizaciones*, instales un programa o cambies ajustes del sistema, simplemente pon el dedo cuando salga el cuadro de autenticación.
* **Terminal (`sudo`):** cuando ejecutes un comando con `sudo`, apoya el dedo en lugar de escribir la contraseña.

> **Nota útil sobre el encendido del computador:**  
> Por seguridad en Linux Mint, la **primera vez que enciendes o reinicias** el computador te seguirá pidiendo tu contraseña escrita. Esto es intencional para desbloquear de forma segura tu *llavero de contraseñas* (donde Chrome, Wi-Fi y tus cuentas guardan sus claves cifradas). Una vez iniciada tu sesión, todo lo demás funcionará con tu huella.

---

## 🧹 ¿Cómo desinstalarlo si algún día quiero quitarlo?

Si en algún momento quieres dejar tu Linux Mint exactamente como venía de fábrica, abre la terminal dentro de la carpeta del proyecto y ejecuta:

```bash
./scripts/uninstall.sh
```

---

## ❓ Preguntas frecuentes

**1. ¿Si actualizo Linux Mint desde el Gestor de actualizaciones dejará de funcionar?**  
No. El driver se instala en su propia carpeta dedicada (`/opt/libfprint-elan-0c8e`) para que las actualizaciones del sistema no lo sobrescriban por accidente.

**2. Tenía huellas registradas antes en Windows o con otro intento fallido y me da error al guardar.**  
Abre la terminal, borra las huellas viejas con `fprintd-delete "$USER"` (o elimínalas desde la papelera de la app **Huellas dactilares**) y vuelve a registrarlas.

**3. Quiero probar rápido desde la terminal si lee bien mi dedo.**  
Ejecuta `fprintd-verify` y apoya el dedo: verás `verify-match (done)`.

---

<details>
<summary><strong>🔧 Detalles técnicos del driver (para desarrolladores y curiosos)</strong></summary>

### Arquitectura y diagnóstico del sensor `04f3:0c8e`

El lector `04f3:0c8e` (`Elan Microelectronics Corp. ELAN:ARM-M4`, `bcdDevice 7.02`) es un dispositivo **Match-on-Chip (MoC)** que procesa, almacena y compara las plantillas biométricas dentro de su propio microcontrolador ARM-M4 mediante transferencias USB Bulk (`EP 0x01 OUT`, `EP 0x83 IN` para control y `EP 0x84 IN` para eventos de captura).

Mediante pruebas directas por `libusb` contra el hardware real en un **HP Laptop 15-fc0xxx** (placa `8B2F`, Linux Mint 22.3 "Zena" / base Ubuntu 24.04 `noble`) y análisis de capturas USB, este driver (`driver/elanmoc2.c` y `driver/elanmoc2.h`) resuelve cinco problemas que impedían el funcionamiento en `libfprint` oficial y forks comunitarios previos:

1. **Comando `IDENTIFY` de 4 bytes (`40 ff 03 00`):** El driver `elanmoc2` genérico envía 3 bytes (`40 ff 03`), ante lo cual el firmware `0c8e` responde siempre `0xfd` (*Finger not recognized*). El firmware `0c8e` requiere 4 bytes (`ELANMOC2_QUIRK_IDENTIFY_4B`).
2. **Tramas de 70 bytes en `FINGER_INFO` (`40 ff 12 <slot>`):** El firmware `0702` transmite **70 bytes** (`64 + 6` bytes repartidos en dos paquetes USB Bulk). Leer únicamente 64 bytes (`wMaxPacketSize`) dejaba **6 bytes en cero residuales** en la cola de `EP 0x83`, desincronizando cualquier comando posterior y haciendo que `fprintd` eliminara las huellas almacenadas. Usamos buffers de recepción Bulk IN de **128 bytes** (`ELANMOC2_USB_RX_BUF_SIZE`).
3. **Secuencia `check_enroll_collision` (`40 ff 10`) y respuesta de 3 bytes en `COMMIT` (`40 00 ff`):** Mantiene la verificación `40 ff 10` requerida antes de `40 ff 11` cuando ya existen huellas en flash y soporta respuestas variables de 2 o 3 bytes.
4. **Escaneo dinámico de slots libres (`0..9`), `list` y `delete` individual:** Localiza automáticamente el primer slot vacío (evitando colisiones al borrar huellas intermedias) e implementa `list`, `delete` y `clear_storage` sin recurrir a borrados totales del chip.
5. **Compatibilidad ABI/TOD 100% y corrección de memoria:** Compila sobre la fuente exacta de Ubuntu 24.04 (`libfprint_1.94.7+tod1-0ubuntu5~24.04.9` con `-Dtod=true`), respetando `TOD_PADDING_ALIGNED` y corrigiendo las dobles liberaciones de `GError`/`GTask` presentes en forks antiguos.

### Estructura del repositorio

```text
.
├── driver/
│   ├── elanmoc2.c                        # Driver personalizado en C para 04f3:0c8e
│   └── elanmoc2.h                        # Comandos USB, estados SSM y quirks
├── patches/
│   └── 0001-elanmoc2-hp-04f3-0c8e.patch  # Parche unificado sobre libfprint 1.94.7+tod1
├── udev/
│   ├── 61-elan-0c8e.hwdb                 # Regla hwdb para autosuspend USB seguro
│   └── 71-elan-0c8e.rules                # Regla udev de permisos y energía
├── scripts/
│   ├── build.sh                          # Descarga fuente oficial Ubuntu y compila
│   ├── install.sh                        # Instala en /opt, configura udev, Fingwit y PAM
│   └── uninstall.sh                      # Desinstalación limpia y restauración
└── tests/
    └── verify_driver_symbols.py          # Validación de símbolos, quirks y enlace ABI/TOD
```

</details>

<details>
<summary><strong>🌍 English Quick Start</strong></summary>

### ELAN `04f3:0c8e` (`ELAN:ARM-M4`) Fingerprint Driver for Linux Mint 22.x & Ubuntu 24.04

Working multi-finger `libfprint` (`1.94.7+tod1`) driver and native **Fingwit** GUI integration for HP laptops (such as **HP Laptop 15-fc0xxx**) equipped with the `04f3:0c8e` Match-on-Chip fingerprint sensor.

1. **Check your sensor ID:** run `lsusb` and verify `04f3:0c8e` appears.
2. **Build & install:**
   ```bash
   git clone https://github.com/jayiel04/elan-04f3-0c8e-linux-mint.git
   cd elan-04f3-0c8e-linux-mint
   ./scripts/install.sh
   ```
3. **Enroll your fingers:** open **Fingerprints** (`fingwit`) from the application menu or run `fprintd-enroll -f right-index-finger`.
4. **Uninstall (optional):** `./scripts/uninstall.sh`.

</details>

---

## 📜 Licencia y créditos

Distribuido bajo licencia **GNU LGPL v2.1+** (igual que `libfprint`). Basado en la arquitectura inicial `elanmoc2` de Davide Depau, con ingeniería de protocolo en vivo, soporte multidedo completo e integración nativa para Linux Mint en portátiles HP `04f3:0c8e`.
