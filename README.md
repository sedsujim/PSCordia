# PSCordia

Cliente ligero de Discord 100% nativo en C/C++17 para PlayStation 4 (OpenOrbis + PacBrew), con **arquitectura dual** para mantener llamadas de voz activas en segundo plano mientras juegas a otro título de PS4:

1. **`pscordiad.elf` / `pscordiad.self` (Daemon en segundo plano):** Mantiene Gateway v10, Voice Gateway v8, UDP, DAVE E2EE (`libdave`), `libopus`, `libSceAudioIn`/`Out` y escucha órdenes por TCP en `127.0.0.1:41907`.
2. **`PSCordia.pkg` (App gráfica SDL2 en primer plano):** Interfaz de control 1080p para explorar servidores, leer/enviar mensajes con el teclado nativo de PS4, entrar a canales de voz o mutear el micro. Al cerrarla o abrir un juego, la llamada sigue viva en `pscordiad`.

> Documentación técnica completa: [docs/DESIGN.md](docs/DESIGN.md)

## Compilación con Docker (Windows / Linux)

### 1. Compilar base (Daemon + `.pkg` sin DAVE)

```powershell
.\scripts\build_pkg.ps1
```

Genera en `dist\`:
- `dist\PSCordia.pkg`
- `dist\pscordiad.elf`
- `dist\pscordiad.self`

### 2. Compilar completo con DAVE Voice E2EE (`libdave` + `mlspp` + `OpenSSL 3`)

```powershell
.\scripts\build_pkg.ps1 -WithDave
```

Genera `dist\PSCordia-DAVE.pkg`, `dist\pscordiad-DAVE.elf` y `dist\pscordiad-DAVE.self`.

*(En Linux/macOS: `./scripts/build_pkg.sh` o `./scripts/build_pkg.sh --with-dave`.)*

## Compilación gratis en la nube (GitHub Actions, sin Docker/WSL en Windows)

El repositorio incluye [`.github/workflows/build-ps4.yml`](.github/workflows/build-ps4.yml):
1. Crea un repositorio en GitHub (puede ser privado) y sube el contenido de `PSCordia`.
2. Al hacer `push` a `main` / `master`, se compila automáticamente en Linux y genera el artifact **`PSCordia-PS4-base`** en la pestaña **Actions**.
3. Para compilar con **DAVE Voice E2EE** (`libdave` + `mlspp`), ve a **Actions -> Build PSCordia (PS4 PKG + Daemon) -> Run workflow** y marca `with_dave`.

## Despliegue e Instalación en PS4 (GoldHEN)

1. Copia [`config.example.json`](config.example.json) vía FTP a `/data/pscordia/config.json` y escribe tu `"token"` (`"account_type": "user"` o `"bot"`).
2. Instala `dist/PSCordia.pkg` (o `PSCordia-DAVE.pkg`) con **GoldHEN -> Package Installer** y ábrelo una vez para inicializar `/data/pscordia/cacert.pem` (certificados raíz TLS).
3. Ejecuta el daemon `pscordiad.elf`:
   - **Opción recomendada (AutoRun en GoldHEN):** copia `pscordiad.elf` a `/data/payloads/pscordiad.elf` y actívalo en GoldHEN Payload Loader.
   - **Opción manual:** envíalo al puerto BinLoader `9090` de GoldHEN desde PC (`socat` / NetCat / PS4 Payload Sender).
4. Abre **PSCordia** desde el menú de PS4, únete a un canal de voz, pulsa el botón PS para abrir tu juego y sigue hablando sin cortes.

## Controles DualShock 4

| Botón | Acción |
| :--- | :--- |
| `L1` / `R1` | Cambiar foco entre Servidores, Canales y Chat |
| `Cruceta Arriba / Abajo` | Navegar lista o desplazarse por mensajes |
| `X (Cruz)` | Seleccionar servidor/canal, unirse a voz o abrir teclado PS4 para enviar mensaje |
| `Triángulo` | Silenciar / reactivar micrófono (Mute) |
| `Círculo` | Desconectarse del canal de voz / volver |
| `OPTIONS` | Mostrar / ocultar logs del daemon en pantalla |
