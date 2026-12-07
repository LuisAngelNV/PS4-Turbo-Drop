# PS4 TurboDrop

Proyecto para transferir archivos **pesados** (`.pkg` de hasta 90+ GB, ISOs, multimedia) y **carpetas con muchos archivos pequeños** (ROMs, saves, homebrew) a máxima velocidad entre **PC (Mac/Windows)**, **Celular (Android/iPhone)** y **PS4 con GoldHEN**.

---

## Funciones principales

1. **Stream binario directo + Subidas Reanudables (32 MB por bloque):**
   - Buffers de socket de hasta 4 MB (`TCP_NODELAY`) y escritura a disco en bloques de **1 MB**.
   - Los archivos grandes se suben en bloques reanudables de **32 MB** a un `.part` temporal; si se corta la red o se apaga la pantalla del celular a la mitad de un archivo de 90 GB, al volver a enviarlo **continúa exactamente desde el último bloque** (con reintentos automáticos y verificación **SHA-256** opcional).
   - Descargas desde la PS4 también soportan **HTTP `Range` (`206 Partial Content`)** para reanudar descargas interrumpidas.
2. **Instalación directa / automática de `.pkg` (BGFT):**
   - **`install` desde PC (cero doble copia):** sirve el `.pkg` por HTTP con soporte `Range` desde tu PC y ordena a la PS4 (`libSceBgft` + `libSceAppInstUtil`) descargarlo e instalarlo en segundo plano directo sin copiarlo antes a `/data`.
   - **Auto-instalar al terminar (Web UI y CLI `--autoinstall`):** al subir un `.pkg` desde celular o PC, al llegar al 100% la PS4 dispara automáticamente la instalación (y también tienes botón **Instalar PKG** en el explorador o por URL HTTP).
3. **Turbo `.tar` al vuelo:** carpetas y lotes de archivos pequeños se empaquetan en streaming `.tar` **sin compresión** dentro de una sola conexión.
4. **Web UI embebida (PC y Celular sin instalar apps):** abre `http://<IP-DE-TU-PS4>:8080` en Safari o Chrome.
5. **Modo GoldHEN FTP Turbo incluido:** subidas paralelas multi-hilo al FTP nativo de GoldHEN (puerto `2121`).

> **Recomendación clave:** Conecta tu PS4 por **cable Ethernet** al router en lugar de Wi-Fi para obtener la máxima velocidad.

---

## Guía rápida paso a paso (Mac → Git → Windows Docker → PS4)

### Paso 1: Subir este proyecto a Git (en tu Mac)

```bash
git add -A
git commit -m "PS4 TurboDrop"
git push
```

---

### Paso 2: Clonar y compilar el `.pkg` (en tu PC con Windows)

#### Requisitos en Windows
1. **Docker Desktop** instalado y **corriendo** (Linux containers).
2. **Git** instalado.

#### En PowerShell
```powershell
git clone <URL_DE_TU_REPO>
cd PS4-Pruebas
.\scripts\build-pkg.ps1
```
*(Si PowerShell bloquea scripts, ejecuta antes `Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass`).*

Al terminar, el paquete queda en:
```text
dist\PS4TurboDrop.pkg
```

---

### Paso 3: Instalar `PS4TurboDrop.pkg` en tu PS4

- Copia `dist\PS4TurboDrop.pkg` a la raíz de una USB (exFAT o FAT32) e instálalo en **GoldHEN → Package Installer**.

---

### Paso 4: Uso diario (PC, Celular y PS4)

1. Abre **PS4 TurboDrop** en tu PS4. Verás una notificación con `http://<IP_PS4>:8080`.
2. **Desde Celular o Navegador de PC:**
   - Abre `http://<IP_PS4>:8080`.
   - Arrastra archivos pesados (se suben en bloques de 32 MB reanudables) o carpetas completas (Turbo `.tar`).
   - Marca **Auto-instalar `.pkg` en PS4 al terminar subida** si quieres que los `.pkg` se instalen solos al llegar al 100%.
   - En cada archivo del explorador puedes pulsar **SHA-256**, **Instalar PKG** (si es `.pkg`), **Descargar** o **Borrar**.
3. **Desde Terminal en Mac/Windows:**
   ```bash
   # 1) Instalar .pkg DIRECTO sin copiarlo antes a /data (sin doble escritura)
   python3 pc_client/ps4drop.py install 192.168.1.50 ./MiJuego_90GB.pkg

   # 2) Subir archivo pesado (reanudable) con verificación SHA-256 y auto-instalación
   python3 pc_client/ps4drop.py send 192.168.1.50 ./MiJuego.pkg --dest /data/pkg --verify --autoinstall

   # 3) Subir una carpeta entera en modo Turbo .tar
   python3 pc_client/ps4drop.py send 192.168.1.50 ./mis_roms --dest /data/roms

   # 4) Descargar archivo (reanudable) o carpeta (.tar) desde PS4
   python3 pc_client/ps4drop.py pull 192.168.1.50 /data/archivo.bin ./archivo.bin
   python3 pc_client/ps4drop.py pull 192.168.1.50 /data/saves ./respaldo --dir
   ```
4. Para salir de la app en la PS4, pulsa **Círculo (`O`)** o **`OPTIONS`**.

---

## Extras: Simulador local y FTP Turbo

```bash
# Probar la Web UI desde Mac/Windows/Celular sin PS4
python3 pc_client/ps4drop.py mock --port 8080

# Subida paralela al FTP integrado de GoldHEN (puerto 2121)
python3 pc_client/ps4drop.py ftp-turbo 192.168.1.50 ./mi_carpeta --dest /data --workers 4
```

---

## Pruebas locales (Mac/Linux)

```bash
make -C ps4_app host
python3 tests/test_ps4drop.py
```

---

## Estructura del proyecto

- [`web/index.html`](web/index.html) — Interfaz web responsive (subida reanudable 32 MB, `.tar` al vuelo, auto-install PKG, SHA-256).
- [`ps4_app/`](ps4_app/) — Código C nativo del `.pkg` para PS4 (`server.c`, `tar_stream.c`, `sha256.c`, `pkg_install.c`, `ps4_sandbox.c`).
- [`pc_client/ps4drop.py`](pc_client/ps4drop.py) — Cliente CLI (`send`, `install`, `pull`, `ftp-turbo`, `mock`).
- [`docker/Dockerfile`](docker/Dockerfile) y [`docker/install_openorbis.py`](docker/install_openorbis.py) — Entorno Ubuntu 20.04 + OpenOrbis + `ps4-libjbc`.
- [`scripts/build-pkg.ps1`](scripts/build-pkg.ps1) y [`scripts/build-pkg.sh`](scripts/build-pkg.sh) — Scripts de compilación del `.pkg`.
- [`tools/embed_web.py`](tools/embed_web.py) y [`tools/make_icons.py`](tools/make_icons.py) — Generadores de `web_ui.h` e iconos del `.pkg`.
- [`tests/test_ps4drop.py`](tests/test_ps4drop.py) — Pruebas automatizadas.
