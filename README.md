# PS4 TurboDrop

Proyecto para transferir archivos **pesados** (`.pkg`, ISOs, multimedia) y **carpetas con muchos archivos pequeños** (ROMs, saves, homebrew) a máxima velocidad entre **PC (Mac/Windows)**, **Celular (Android/iPhone)** y **PS4 con GoldHEN**.

## ¿Por qué es más rápido que el FTP normal?

1. **Stream binario directo (`POST /api/upload`)**: buffers de socket de hasta 4 MB (`TCP_NODELAY`) y lectura/escritura a disco en bloques de **1 MB** por petición HTTP.
2. **Turbo `.tar` al vuelo (`POST /api/upload-tar` / `GET /api/download-tar`)**: cuando subes o descargas carpetas o lotes de archivos pequeños desde PC o navegador móvil, todo se empaqueta en streaming `.tar` **sin compresión** dentro de **una sola conexión**, evitando la latencia archivo por archivo de FTP y sin gastar CPU de la PS4.
3. **Web UI embebida sin instalar apps en el celular**: abre `http://<IP-DE-TU-PS4>:8080` en Safari o Chrome desde tu teléfono o PC.
4. **Modo GoldHEN FTP Turbo incluido**: mientras compilas el `.pkg`, puedes usar el cliente CLI contra el FTP nativo de GoldHEN (puerto `2121`) con subidas paralelas multi-hilo.

> **Tip de velocidad:** Conectar la PS4 por **cable Ethernet** al router (en lugar de Wi-Fi) marca la mayor diferencia en velocidad real.

---

## Estructura del proyecto

- [`web/index.html`](web/index.html) — Interfaz web responsive (PC y móvil) con soporte drag & drop y empaquetado `.tar` en el navegador.
- [`ps4_app/`](ps4_app/) — Aplicación homebrew nativa en C para PS4 (`.pkg`) compilable con OpenOrbis PS4 Toolchain + `ps4-libjbc` (para acceso a `/data` y `/mnt/usb0`).
- [`pc_client/ps4drop.py`](pc_client/ps4drop.py) — CLI en Python 3 estándar (`send`, `pull`, `ftp-turbo`, `mock`).
- [`docker/Dockerfile`](docker/Dockerfile) — Imagen Docker con OpenOrbis + `ps4-libjbc` + `.NET` para generar el `.pkg`.
- [`scripts/build-pkg.ps1`](scripts/build-pkg.ps1) — Script en PowerShell para compilar `dist/PS4TurboDrop.pkg` en Windows con Docker.
- [`tools/embed_web.py`](tools/embed_web.py) y [`tools/make_icons.py`](tools/make_icons.py) — Generan `ps4_app/include/web_ui.h` e iconos del `.pkg`.
- [`tests/test_ps4drop.py`](tests/test_ps4drop.py) — Pruebas automatizadas del servidor C compilado, servidor mock y cliente CLI.

---

## 1. Compilar el `.pkg` en Windows (con Docker)

Copia la carpeta del proyecto a tu PC con Windows (con Docker Desktop corriendo) y ejecuta en PowerShell dentro de la carpeta:

```powershell
.\scripts\build-pkg.ps1
```

Esto construye la imagen con **OpenOrbis PS4 Toolchain** + **ps4-libjbc**, compila el código C y deja el instalable en:

```text
dist\PS4TurboDrop.pkg
```

Instálalo en tu PS4 desde **GoldHEN -> Package Installer** (por USB o con el servidor FTP de GoldHEN).

---

## 2. Uso con el `.pkg` en la PS4

1. Abre **PS4 TurboDrop** en tu PS4. Verás una notificación en pantalla con la URL (`http://<IP_PS4>:8080`).
2. **Desde Celular o PC:** Abre esa URL en el navegador para subir archivos grandes, carpetas enteras o descargar backups desde `/data` o `/mnt/usb0`.
3. **Desde Terminal (Mac/Windows/Linux):**
   ```bash
   # Enviar un archivo grande (.pkg, etc.) a /data
   python3 pc_client/ps4drop.py send 192.168.1.50 ./juego.pkg --dest /data

   # Enviar una carpeta entera en modo Turbo .tar
   python3 pc_client/ps4drop.py send 192.168.1.50 ./mis_roms --dest /data/roms

   # Descargar una carpeta desde PS4
   python3 pc_client/ps4drop.py pull 192.168.1.50 /data/saves ./respaldo --dir
   ```
4. En la PS4, pulsa **Círculo (`O`)** o **`OPTIONS`** para cerrar el servidor limpiamente.

---

## 3. Usar hoy mismo sin compilar el `.pkg`

### Opción A: Probar la Web UI desde tu Mac y Celular (Mock local)
```bash
python3 pc_client/ps4drop.py mock --port 8080
```
Abre la URL LAN que imprime en tu celular o navegador para probar la interfaz, subidas `.tar` y descargas.

### Opción B: Acelerar el FTP integrado de GoldHEN (puerto 2121)
Activa el **FTP Server** en los ajustes de GoldHEN y ejecuta desde tu Mac o Windows:
```bash
python3 pc_client/ps4drop.py ftp-turbo 192.168.1.50 ./mi_carpeta --dest /data --workers 4
```

---

## 4. Ejecutar pruebas locales (Mac/Linux)

```bash
make -C ps4_app host
python3 tests/test_ps4drop.py
```
