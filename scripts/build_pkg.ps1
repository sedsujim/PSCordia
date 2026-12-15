param(
    [switch]$WithDave,
    [switch]$Clean
)

$ErrorActionPreference = "Stop"

$ProjectRoot = Split-Path -Parent $PSScriptRoot
$Target = if ($WithDave) { "with-dave" } else { "base" }
$ImageTag = "pscordia-builder:$Target"
$DaveFlag = if ($WithDave) { "ON" } else { "OFF" }
$BuildDir = if ($WithDave) { "build-ps4-dave" } else { "build-ps4" }

Write-Host "==> Verificando Docker..." -ForegroundColor Cyan
$DockerCmd = Get-Command docker -ErrorAction SilentlyContinue
$DockerExe = if ($DockerCmd) {
    $DockerCmd.Source
} elseif (Test-Path "C:\Program Files\Docker\Docker\resources\bin\docker.exe") {
    "C:\Program Files\Docker\Docker\resources\bin\docker.exe"
} else {
    throw "Docker no esta instalado. Instala Docker Desktop para Windows e intentalo de nuevo."
}

$DockerBinDir = Split-Path -Parent $DockerExe
if ($env:PATH -notlike "*$DockerBinDir*") {
    $env:PATH = "$DockerBinDir;$env:PATH"
}

function Test-DockerEngine {
    & $DockerExe info *> $null
    return ($LASTEXITCODE -eq 0)
}

if (-not (Test-DockerEngine)) {
    $DesktopExe = "C:\Program Files\Docker\Docker\Docker Desktop.exe"
    if (Test-Path $DesktopExe) {
        if (-not (Get-Process -Name "Docker Desktop" -ErrorAction SilentlyContinue)) {
            Write-Host "==> Iniciando Docker Desktop..." -ForegroundColor Yellow
            Start-Process -FilePath $DesktopExe | Out-Null
        } else {
            Write-Host "==> Esperando a que Docker Engine termine de iniciar..." -ForegroundColor Yellow
        }

        $ready = $false
        for ($i = 0; $i -lt 9; $i++) {
            Start-Sleep -Seconds 5
            if (Test-DockerEngine) {
                $ready = $true
                break
            }
        }
        if (-not $ready) {
            throw "Docker Desktop esta abierto pero Docker Engine no respondio en 45s. Revisa si pide aceptar terminos, actualizar WSL2 o reiniciar Windows."
        }
    } else {
        throw "Docker Engine no esta activo. Abre Docker Desktop y espera a que muestre 'Engine running'."
    }
}

$BuildPath = Join-Path $ProjectRoot $BuildDir
if ($Clean -and (Test-Path $BuildPath)) {
    Remove-Item -Recurse -Force $BuildPath
}

Write-Host "==> Construyendo imagen Docker ($ImageTag, target=$Target)..." -ForegroundColor Cyan
& $DockerExe build --target $Target -t $ImageTag $ProjectRoot
if ($LASTEXITCODE -ne 0) {
    throw "Fallo al construir la imagen Docker."
}

$MountPath = "${ProjectRoot}:/src"
$BuildCmd = "source /opt/pacbrew/ps4/openorbis/ps4vars.sh && " +
            "openorbis-cmake -B $BuildDir -G Ninja -DCMAKE_BUILD_TYPE=Release -DPSCORDIA_ENABLE_DAVE=$DaveFlag && " +
            "cmake --build $BuildDir -j`$(nproc)"

Write-Host "==> Compilando PSCordia (daemon pscordiad + UI .pkg)..." -ForegroundColor Cyan
& $DockerExe run --rm -v $MountPath $ImageTag bash -c $BuildCmd
if ($LASTEXITCODE -ne 0) {
    throw "Fallo la compilacion dentro de Docker."
}

$DistDir = Join-Path $ProjectRoot "dist"
New-Item -ItemType Directory -Force -Path $DistDir | Out-Null

$PkgFiles = Get-ChildItem -Path $BuildPath -Filter "*.pkg" -ErrorAction SilentlyContinue
if (-not $PkgFiles) {
    throw "No se encontro ningun archivo .pkg en $BuildDir."
}

$Suffix = if ($WithDave) { "-DAVE" } else { "" }

foreach ($pkg in $PkgFiles) {
    $DestPkg = Join-Path $DistDir "PSCordia${Suffix}.pkg"
    Copy-Item -Force $pkg.FullName $DestPkg
    Write-Host "==> PKG listo para GoldHEN: $DestPkg" -ForegroundColor Green
}

$ElfSrc = Join-Path $BuildPath "pscordiad.elf"
$SelfSrc = Join-Path $BuildPath "pscordiad.self"
if (Test-Path $ElfSrc) {
    $DestElf = Join-Path $DistDir "pscordiad${Suffix}.elf"
    Copy-Item -Force $ElfSrc $DestElf
    Write-Host "==> Daemon ELF listo: $DestElf" -ForegroundColor Green
}
if (Test-Path $SelfSrc) {
    $DestSelf = Join-Path $DistDir "pscordiad${Suffix}.self"
    Copy-Item -Force $SelfSrc $DestSelf
    Write-Host "==> Daemon FSELF listo: $DestSelf" -ForegroundColor Green
}
