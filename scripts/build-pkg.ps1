$ErrorActionPreference = "Stop"

$RootDir = Split-Path -Parent $PSScriptRoot
$DistDir = Join-Path $RootDir "dist"
New-Item -ItemType Directory -Force -Path $DistDir | Out-Null

Write-Host "==> 1/2 Construyendo imagen Docker OpenOrbis (solo tarda la primera vez)..." -ForegroundColor Cyan
docker build -t ps4-turbodrop-builder -f "$RootDir\docker\Dockerfile" "$RootDir"

Write-Host "==> 2/2 Generando assets y compilando PS4TurboDrop.pkg dentro de Docker..." -ForegroundColor Cyan
docker run --rm `
    -v "${RootDir}:/workspace" `
    ps4-turbodrop-builder `
    bash -c "python3 /workspace/tools/embed_web.py && python3 /workspace/tools/make_icons.py && cd /workspace/ps4_app && make clean && make ps4 LIBJBC_DIR=/opt/ps4-libjbc"

Copy-Item -Force "$RootDir\ps4_app\build\ps4\PS4TurboDrop.pkg" "$DistDir\PS4TurboDrop.pkg"
Write-Host ""
Write-Host "Listo! Tu PKG esta en: $DistDir\PS4TurboDrop.pkg" -ForegroundColor Green
