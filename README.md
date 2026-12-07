# PS4 TurboDrop

Proyecto para transferir archivos **pesados** (`.pkg`, ISOs, multimedia) y **carpetas con muchos archivos pequeños** (ROMs, saves, homebrew) a máxima velocidad entre **PC (Mac/Windows)**, **Celular (Android/iPhone)** y **PS4 con GoldHEN**.

---

## ¿Por qué es más rápido que el FTP tradicional?

1. **Stream binario directo (`POST /api/upload`)**: sockets con buffers optimizados (hasta 4 MB + `TCP_NODELAY`) y escritura a disco en bloques de **1 MB** por petición HTTP.
2. **Turbo `.tar` al vuelo (`POST /api/upload-tar` / `GET /api/download-tar`)**: cuando subes o descargas carpetas o muchos archivos pequeños, todo se empaqueta en streaming `.tar` **sin compresión** dentro de **una sola conexión**, evitando la latencia archivo por archivo de FTP.
3. **Web UI embebida (PC y Celular sin instalar apps)**: abre `http://<IP-DE-TU-PS4>:8080` en Safari o Chrome desde tu teléfono o computadora.
4. **Modo GoldHEN FTP Turbo incluido**: cliente CLI con subidas multi-hilo paralelas contra el FTP de GoldHEN (puerto `2121`), usable incluso antes de compilar el `.pkg`.

> **Recomendación clave:** Conecta tu PS4 por **cable Ethernet** al router en lugar de Wi-Fi para obtener la máxima velocidad.

---

## Guía rápida paso a paso (Mac → Git → Windows Docker → PS4)

### Paso 1: Subir este proyecto a Git (en tu Mac)

El proyecto ya incluye `.gitignore` y `.gitattributes` (para evitar problemas de saltos de línea entre Mac, Windows y Docker). En tu Mac, dentro de la carpeta del proyecto:

```bash
git status
git add .
git commit -m "Proyecto inicial PS4 TurboDrop"
git push -u origin main
```

---

### Paso 2: Clonar y compilar el `.pkg` (en tu PC con Windows)

#### Requisitos en Windows
1. **Docker Desktop** instalado y **abierto/corriendo** (en modo Linux containers, que es el modo por defecto).
2. **Git** instalado.

*(No necesitas instalar Python, Clang ni el SDK de PS4 en Windows; todo se descarga y ejecuta dentro del contenedor Docker).*

#### Pasos en PowerShell
1. Clona tu repositorio y entra en la carpeta:
   ```powershell
   git clone <URL_DE_TU_REPO>
   cd PS4-Pruebas
   ```
2. Ejecuta el script de compilación:
   ```powershell
   .\scripts\build-pkg.ps1
   ```
   > **Si PowerShell bloquea la ejecución de scripts**, ejecuta primero en esa misma ventana:
   > ```powershell
   > Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass
   > .\scripts\build-pkg.ps1
   > ```
3. La primera vez tardará unos minutos mientras descarga Ubuntu, Clang/LLD, .NET, **OpenOrbis PS4 Toolchain** y **ps4-libjbc**. Al terminar verás:
   ```text
   Listo! Tu PKG esta en: ...\PS4-Pruebas\dist\PS4TurboDrop.pkg
   ```

*(Si prefieres correr Docker manualmente sin el script `.ps1`):*
```powershell
docker build -t ps4-turbodrop-builder -f docker\Dockerfile .
docker run --rm -v "${PWD}:/workspace" ps4-turbodrop-builder bash -c "python3 /workspace/tools/embed_web.py && python3 /workspace/tools/make_icons.py && cd /workspace/ps4_app && make clean && make ps4 LIBJBC_DIR=/opt/ps4-libjbc"
```
El `.pkg` quedará en `ps4_app\build\ps4\PS4TurboDrop.pkg`.

---

### Paso 3: Instalar `PS4TurboDrop.pkg` en tu PS4

Elige cualquiera de estas 2 formas:

- **Opción A (USB):** Copia `dist\PS4TurboDrop.pkg` a la raíz de una memoria USB (exFAT o FAT32), conéctala a la PS4 y ve a **GoldHEN → Package Installer**.
- **Opción B (Sin USB, por red con GoldHEN):**
  1. Activa el **FTP Server** en los ajustes de GoldHEN en tu PS4 y anota la IP de tu PS4.
  2. Desde tu PC (Windows o Mac, con Python 3):
     ```bash
     python3 pc_client/ps4drop.py ftp-turbo <IP_PS4> dist/PS4TurboDrop.pkg --dest /data/pkg
     ```
  3. En la PS4 abre **GoldHEN → Package Installer** (o *Debug Settings → Game → Package Installer*) e instala desde `/data/pkg` si usas un gestor como PS4-Xplorer/Itemzflow, o cópialo por USB la primera vez.

---

### Paso 4: Usar PS4 TurboDrop en el día a día

1. En tu PS4 (con GoldHEN activo), abre la app **PS4 TurboDrop**.
2. Verás una notificación en la consola con la dirección:
   ```text
   PS4 TurboDrop activo: http://192.168.X.X:8080
   ```
3. **Desde tu Celular (Android/iPhone) o Navegador de PC:**
   - Asegúrate de estar en la **misma red local** que la PS4.
   - Abre `http://192.168.X.X:8080` en Chrome o Safari.
   - Elige la ruta destino (`/data` o `/mnt/usb0`).
   - Arrastra o selecciona:
     - **Archivos grandes** (`.pkg`, videos, etc.) → subida binaria directa con barra y MB/s en vivo.
     - **Carpetas completas o varios archivos** → empaquetado `.tar` automático al vuelo.
   - También puedes navegar carpetas de la PS4, descargar archivos o bajar carpetas enteras en `.tar`.
4. **Desde Terminal en Mac/Windows (opcional, para automatizar o archivos enormes):**
   ```bash
   # Enviar un archivo grande a /data
   python3 pc_client/ps4drop.py send 192.168.1.50 ./juego.pkg --dest /data

   # Enviar una carpeta entera en modo Turbo .tar
   python3 pc_client/ps4drop.py send 192.168.1.50 ./mis_roms --dest /data/roms

   # Descargar un archivo desde la PS4
   python3 pc_client/ps4drop.py pull 192.168.1.50 /data/archivo.bin ./archivo.bin

   # Descargar una carpeta completa desde la PS4
   python3 pc_client/ps4drop.py pull 192.168.1.50 /data/saves ./respaldo --dir
   ```
5. Para salir de la app en la PS4, pulsa **Círculo (`O`)** o **`OPTIONS`**.

---

## Extras: Probar sin PS4 o usar FTP Turbo desde ya

### Simulador local (Mock) para probar la Web UI en Mac/Windows/Celular
```bash
python3 pc_client/ps4drop.py mock --port 8080
```
Abre la IP LAN que imprime en tu celular para probar toda la interfaz web antes de instalar el `.pkg`.

### Subida rápida al FTP de GoldHEN (puerto 2121)
```bash
python3 pc_client/ps4drop.py ftp-turbo <IP_PS4> ./mi_carpeta --dest /data --workers 4
```

---

## Solución rápida de problemas

- **Docker falla en Windows al montar volumen (`-v`):** Verifica que Docker Desktop esté iniciado y tenga acceso a la unidad donde clonaste el repo.
- **No carga `http://<IP_PS4>:8080` desde el celular:** Confirma que el celular no esté usando datos móviles ni una red Wi-Fi de invitados aislada (AP isolation), y verifica la IP de la PS4 en *Configuración → Red → Ver estado de conexión*.
- **No aparece `/data` o da error de permisos:** Asegúrate de haber ejecutado GoldHEN antes de abrir la app; si el sandbox no se liberó, la Web UI mostrará el badge `Acceso: Sandbox` en amarillo.
- **Si editas `web/index.html`:** Vuelve a ejecutar `.\scripts\build-pkg.ps1` (o `python3 tools/embed_web.py`) para re-embeber la web dentro del `.pkg`.

---

## Estructura del proyecto

- [`web/index.html`](web/index.html) — Interfaz web responsive para PC y móvil.
- [`ps4_app/`](ps4_app/) — Código C nativo del `.pkg` para PS4 (OpenOrbis + `ps4-libjbc`).
- [`pc_client/ps4drop.py`](pc_client/ps4drop.py) — Cliente CLI (`send`, `pull`, `ftp-turbo`, `mock`) en Python 3 estándar.
- [`docker/Dockerfile`](docker/Dockerfile) — Entorno Docker Ubuntu + OpenOrbis + `ps4-libjbc` + .NET.
- [`scripts/build-pkg.ps1`](scripts/build-pkg.ps1) y [`scripts/build-pkg.sh`](scripts/build-pkg.sh) — Scripts de compilación del `.pkg`.
- [`tools/embed_web.py`](tools/embed_web.py) y [`tools/make_icons.py`](tools/make_icons.py) — Generadores de `web_ui.h` e iconos del `.pkg`.
- [`tests/test_ps4drop.py`](tests/test_ps4drop.py) — Pruebas automatizadas (`make -C ps4_app host && python3 tests/test_ps4drop.py`).
