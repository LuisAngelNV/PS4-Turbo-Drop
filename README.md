<p align="center">
  <img src="ps4_app/pkg/icon0.png" alt="PS4 TurboDrop Icon" width="128" />
</p>

<h1 align="center">PS4 TurboDrop</h1>

<p align="center">
  Transferencia de archivos pesados (hasta 100+ GB), carpetas completas e instalación directa de <code>.pkg</code> hacia <strong>PS4 con GoldHEN</strong> desde PC o celular sin instalar apps externas.
</p>

<p align="center">
  <a href="https://github.com/LuisAngelNV/PS4-Turbo-Drop/releases">Descargar última Release (.pkg)</a> ·
  <a href="#capturas">Capturas</a> ·
  <a href="#instalación-rápida-sin-compilar">Instalación rápida</a> ·
  <a href="#uso-diario-pc-celular-y-ps4">Uso diario</a>
</p>

---

## Capturas

### Pantalla en la PS4 (VideoOut 720p + Código QR + Escape automático de Sandbox)

![Pantalla PS4 TurboDrop en TV](docs/images/ps4-tv-demo.png)

### Interfaz Web en PC / Celular (`http://<IP-PS4>:8080`)

<p align="center">
  <img src="docs/images/web-ui-demo.jpg" alt="Interfaz Web PS4 TurboDrop v1.2.0" width="760" />
</p>

---

## Funciones principales

1. **Stream binario directo + Subidas Reanudables + Botón Cancelar:**
   - Buffers de socket de hasta 4 MB (`TCP_NODELAY`) y escritura a disco en bloques de **1 MB** (bloques reanudables de **8 MB** en Web UI / **32 MB** en CLI).
   - Si se corta el Wi-Fi o se apaga la pantalla del celular, al volver a enviarlo **continúa exactamente desde el último bloque `.part`** (con reintentos sincronizados por `/api/upload-status` y verificación **SHA-256** opcional).
   - Incluye botón **Cancelar** en vivo para abortar la subida y elegir si conservar o limpiar el archivo `.part` en la PS4.
   - Descargas desde la PS4 también soportan **HTTP `Range` (`206 Partial Content`)** para reanudar descargas interrumpidas.
2. **Cola secuencial de `.pkg` + progreso BGFT en vivo:**
   - **Auto-instalar al terminar + Cola múltiple:** al subir varios `.pkg` juntos (por ejemplo Juego Base + Update + Fix + DLC), los ordena e instala de forma secuencial esperando a que cada uno termine, o usa el botón **Instalar PKGs** sobre archivos ya guardados en la PS4.
   - Muestra el **progreso en tiempo real** tanto en la Web UI como en la TV y permite marcar **Borrar `.pkg` al terminar instalación (100%)**.
   - **`install` desde PC (cero doble copia):** sirve el `.pkg` por HTTP con soporte `Range` desde tu PC y ordena a la PS4 descargarlo e instalarlo directo sin copiarlo antes a `/data`.
3. **Turbo `.tar` al vuelo + modo híbrido:** carpetas con archivos pequeños se empaquetan en streaming `.tar` **sin compresión**; carpetas que contienen archivos > 64 MB (como ISOs) se suben archivo por archivo en bloques reanudables manteniendo sus subcarpetas.
4. **Web UI embebida (PC y Celular sin instalar apps):** abre `http://<IP-DE-TU-PS4>:8080` en Chrome, Edge o Safari (o escanea el QR en pantalla).
5. **Modo GoldHEN FTP Turbo incluido:** subidas paralelas multi-hilo al FTP nativo de GoldHEN (puerto `2121`).

> **Recomendación clave:** Conecta tu PS4 por **cable Ethernet** al router en lugar de Wi-Fi para alcanzar la máxima velocidad de red.

---

## Instalación rápida (sin compilar)

1. Descarga `PS4TurboDrop.pkg` desde la sección [**Releases**](https://github.com/LuisAngelNV/PS4-Turbo-Drop/releases).
2. Cópialo a la raíz de una USB (`exFAT` o `FAT32`) e instálalo desde **GoldHEN → Package Installer**.
3. Abre **PS4 TurboDrop** en tu PS4 y entra desde tu PC o celular a la URL / QR que aparece en la TV.
4. Para salir limpiamente de la app en PS4, pulsa **Círculo (`O`)** u **`OPTIONS`**.

---

## Uso diario (PC, Celular y PS4)

### Desde Celular o Navegador de PC

1. Abre `http://<IP_PS4>:8080`.
2. Arrastra archivos pesados (subida en bloques reanudables de 8 MB) o carpetas completas (Turbo `.tar`).
3. Marca **Auto-instalar `.pkg` en PS4 al terminar subida** si quieres que los `.pkg` se instalen solos al llegar al 100%.
4. En cada archivo del explorador puedes pulsar **Instalar PKG** (si es `.pkg`), **SHA-256**, **Descargar** o **Borrar**.

### Desde Terminal en Mac / Windows / Linux

*(Descarga también [`pc_client/ps4drop.py`](pc_client/ps4drop.py) sin dependencias externas — solo Python 3 estándar.)*

```bash
# 1) Instalar .pkg DIRECTO sin copiarlo antes a /data (sin doble escritura)
python3 pc_client/ps4drop.py install 192.168.0.25 ./MiJuego_90GB.pkg

# 2) Subir archivo pesado (reanudable) con verificación SHA-256 y auto-instalación
python3 pc_client/ps4drop.py send 192.168.0.25 ./MiJuego.pkg --dest /data/pkg --verify --autoinstall

# 3) Subir una carpeta entera en modo Turbo .tar
python3 pc_client/ps4drop.py send 192.168.0.25 ./mis_roms --dest /data/roms

# 4) Descargar archivo (reanudable) o carpeta (.tar) desde PS4
python3 pc_client/ps4drop.py pull 192.168.0.25 /data/archivo.bin ./archivo.bin
python3 pc_client/ps4drop.py pull 192.168.0.25 /data/saves ./respaldo --dir
```

---

## Compilar el `.pkg` tú mismo (Docker + OpenOrbis)

### Requisitos
1. **Docker Desktop** instalado y corriendo (Linux containers).
2. **Git** instalado.

### En Windows (PowerShell)

```powershell
git clone https://github.com/LuisAngelNV/PS4-Turbo-Drop.git
cd PS4-Turbo-Drop
.\scripts\build-pkg.ps1
```

*(Si PowerShell bloquea scripts, ejecuta antes `Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass`.)*

### En Mac / Linux

```bash
git clone https://github.com/LuisAngelNV/PS4-Turbo-Drop.git
cd PS4-Turbo-Drop
bash scripts/build-pkg.sh
```

El paquete compilado quedará en `dist/PS4TurboDrop.pkg`.

---

## Extras: Simulador local, FTP Turbo y Pruebas

```bash
# Probar la Web UI desde PC/Celular sin PS4
python3 pc_client/ps4drop.py mock --port 8080

# Subida paralela al FTP integrado de GoldHEN (puerto 2121)
python3 pc_client/ps4drop.py ftp-turbo 192.168.0.25 ./mi_carpeta --dest /data --workers 4

# Compilar servidor host y correr pruebas automatizadas
make -C ps4_app host
python3 tests/test_ps4drop.py
```

---

## Estructura del proyecto

- [`web/index.html`](web/index.html) — Interfaz web responsive (subida reanudable 8 MB, `.tar` al vuelo, auto-install PKG, SHA-256).
- [`ps4_app/`](ps4_app/) — Código C nativo del `.pkg` para PS4 (`main.c`, `server.c`, `tar_stream.c`, `fs_utils.c`, `sha256.c`, `pkg_install.c`, `ps4_sandbox.c`, `display.c`, `qrcode.c`).
- [`pc_client/ps4drop.py`](pc_client/ps4drop.py) — Cliente CLI (`send`, `install`, `pull`, `ftp-turbo`, `mock`).
- [`docker/Dockerfile`](docker/Dockerfile) y [`docker/install_openorbis.py`](docker/install_openorbis.py) — Entorno Ubuntu 20.04 + OpenOrbis + `ps4-libjbc`.
- [`scripts/build-pkg.ps1`](scripts/build-pkg.ps1) y [`scripts/build-pkg.sh`](scripts/build-pkg.sh) — Scripts de compilación del `.pkg`.
- [`tools/embed_web.py`](tools/embed_web.py) y [`tools/make_icons.py`](tools/make_icons.py) — Generadores de `web_ui.h` e iconos del `.pkg`.
- [`.github/workflows/release.yml`](.github/workflows/release.yml) — Compilación automática en Docker y publicación de Releases al subir tags `v*`.
- [`tests/test_ps4drop.py`](tests/test_ps4drop.py) — Pruebas automatizadas.
