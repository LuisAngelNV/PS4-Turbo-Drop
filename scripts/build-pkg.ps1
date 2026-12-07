$ErrorActionPreference = "Stop"

$RootDir = Split-Path -Parent $PSScriptRoot
$DistDir = Join-Path $RootDir "dist"
New-Item -ItemType Directory -Force -Path $DistDir | Out-Null

# Verify Docker daemon is running before building
docker info *> $null
if ($LASTEXITCODE -ne 0) {
    Write-Host ""
    Write-Host "ERROR: Docker Desktop no esta corriendo (o esta en modo Windows containers)." -ForegroundColor Red
    Write-Host "1. Abre Docker Desktop y espera a que diga 'Engine running'." -ForegroundColor Yellow
    Write-Host "2. Si usas Windows containers, clic derecho en el icono de Docker -> 'Switch to Linux containers...'." -ForegroundColor Yellow
    exit 1
}

Write-Host "==> 1/2 Construyendo imagen Docker OpenOrbis (solo tarda la primera vez)..." -ForegroundColor Cyan
docker build -t ps4-turbodrop-builder -f "$RootDir\docker\Dockerfile" "$RootDir"
if ($LASTEXITCODE -ne 0) {
    Write-Host "ERROR: Fallo 'docker build'." -ForegroundColor Red
    exit $LASTEXITCODE
}

Write-Host "==> 2/2 Generando assets y compilando PS4TurboDrop.pkg dentro de Docker..." -ForegroundColor Cyan
docker run --rm `
    -v "${RootDir}:/workspace" `
    ps4-turbodrop-builder `
    bash -c "python3 /workspace/tools/embed_web.py && python3 /workspace/tools/make_icons.py && cd /workspace/ps4_app && make clean && make ps4 LIBJBC_DIR=/opt/ps4-libjbc"
if ($LASTEXITCODE -ne 0) {
    Write-Host "ERROR: Fallo la compilacion dentro de Docker." -ForegroundColor Red
    exit $LASTEXITCODE
}

$PkgBuilt = Join-Path $RootDir "ps4_app\build\ps4\PS4TurboDrop.pkg"
if (-not (Test-Path $PkgBuilt)) {
    Write-Host "ERROR: No se genero $PkgBuilt" -ForegroundColor Red
    exit 1
}

Copy-Item -Force $PkgBuilt "$DistDir\PS4TurboDrop.pkg"
Write-Host ""
Write-Host "Listo! Tu PKG esta en: $DistDir\PS4TurboDrop.pkg" -ForegroundColor Green
