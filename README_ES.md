<div align="center">

<img src="assets/ps4/sce_sys/icon0.png" width="140" alt="Logo de PSCordia" />

# PSCordia

**Cliente nativo de Discord en C/C++17 para PlayStation 4 liberada (GoldHEN)**  
*Llamadas de voz DAVE E2EE en segundo plano jugando · Voice Stage Grid 1080p · Watch Stream 720p30 · Rich Presence universal*

[![Plataforma](https://img.shields.io/badge/Plataforma-PS4%20Orbis%20OS%20%2F%20GoldHEN-003087?logo=playstation)](https://github.com/sedsujim/PSCordia)
[![Lenguaje](https://img.shields.io/badge/C%2B%2B-17%20(OpenOrbis%20%2B%20PacBrew)-00599C?logo=cplusplus)](CMakeLists.txt)
[![Voz](https://img.shields.io/badge/Voz-DAVE%20E2EE%20%2B%20libopus-5865F2?logo=discord)](docs/DESIGN.md)
[![Licencia: MIT](https://img.shields.io/badge/Licencia-MIT-green.svg)](LICENSE)

[🇬🇧 Read in English](README.md) · [Diseño Técnico](docs/DESIGN.md) · [Releases](https://github.com/sedsujim/PSCordia/releases)

</div>

---

## ¿Por qué PSCordia?

En PlayStation 4 (Orbis OS), al abrir un juego el sistema suspende o cierra la aplicación anterior (`eboot.bin`) junto con su audio. **PSCordia** resuelve esto con una **arquitectura nativa de dos procesos**:

1. **`PSCD00002` — Daemon de sistema en segundo plano (`pscordiad.self`):**  
   Registrado mediante `sceSystemServiceRegisterDaemon` (`CATEGORY = gdd`), mantiene vivos Gateway v10, Voice Gateway v8, cifrado DAVE E2EE (`discord/libdave` + `mlspp`), `libopus`, `libSceAudioOut` (puerto `VOICE`), `libSceAudioIn`, descarga de streams y Rich Presence aunque cierres la interfaz para jugar.
2. **`PSCD00001` — Interfaz gráfica SDL2 1080p (`PSCordia-DAVE.pkg`):**  
   App ligera en SDL2 + `SDL2_ttf` controlada con DualShock 4 (`libScePad`) y teclado nativo de PS4 (`libSceImeDialog`), conectada al daemon por TCP local NDJSON (`127.0.0.1:41907`).

Probado en PS4 real (incluyendo **FW 12.52** con VueAfterFree + GoldHEN): voz activa con amigos dentro de **Elden Ring**, Watch Stream a 720p30 y Rich Presence en vivo.

---

## Características principales

- **Llamadas de voz en segundo plano jugando (DAVE E2EE):**
  - Soporte completo para **Voice Gateway v8**, protocolo **DAVE (`libdave` + `mlspp` + OpenSSL 3)** y cifrado `aead_xchacha20_poly1305_rtpsize` (`libsodium`).
  - Carga dinámica de `libSceAudioOut` (`VOICE` -> `BGM` -> `MAIN`) y `libSceAudioIn` para mantener entrada y salida de audio dentro de cualquier juego.
- **Voice Stage Grid 1080p estilo Discord:**
  - Cuadrícula 3×2 con avatares circulares descargados de forma asíncrona (`libcurl` + `libpng`), indicador de quién habla, icono de mute, medidores **RX/TX en vivo**, **volumen individual (`0%–200%`)** y **mute local por usuario**.
- **Ver streams de amigos (Watch Stream 720p30):**
  - Reensambla paquetes RTP H.264 sobre UDP/DAVE, decodifica mediante FFmpeg y los muestra a pantalla completa (**Spotlight**) sin cortar la voz.
- **Rich Presence universal para juegos de PS4 (`OP 3`):**
  - Detecta automáticamente el juego en primer plano mediante `sceSystemServiceGetAppIdOfBigApp` + `sceKernelGetAppInfo`.
  - Resuelve cualquier `TITLE_ID` (`CUSA*` / `PPSA*`) en cascada: `/data/pscordia/games.json` -> caché local (`/data/pscordia/title_cache.json`) -> `param.sfo` / `pronunciation.xml` -> tabla integrada -> **SerialStation API** -> **Sony TMDB** (HMAC-SHA1).
  - Lee en streaming (`/data/pscordia/detectable_index.txt`) los **25,577** juegos detectables oficiales de Discord gastando **< 1 KB de RAM** para enviar el `application_id` oficial y el reloj `timestamps.start` (y si un juego no está listado en Discord, muestra igualmente *"Jugando a `<Nombre>`"*).
  - Registra tu tiempo jugado local en `/data/pscordia/playtime.json`.
- **Chat de texto:**
  - Navega por servidores y canales, lee mensajes en tiempo real y escribe con el teclado nativo de PS4 (`libSceImeDialog`).

---

## Instalación paso a paso en PS4 (GoldHEN)

Descarga los archivos desde [Releases](https://github.com/sedsujim/PSCordia/releases):

1. **Instala el `.pkg` de interfaz (`PSCD00001`):**
   - Copia `PSCordia-DAVE.pkg` a `/data/pkg/PSCordia.pkg` (o por USB) e instálalo desde **GoldHEN -> Package Installer**.

2. **Instala el daemon en segundo plano (`PSCD00002`):**
   - Conéctate por FTP de GoldHEN (puerto `2121`), monta `/system` en escritura (`MTRW`) y sube:
     - `pscordiad-DAVE.self` -> `/system/vsh/app/PSCD00002/eboot.bin`
     - `PSCD00002_param.sfo` -> `/system/vsh/app/PSCD00002/sce_sys/param.sfo`
   - *(Al actualizar un daemon ya en ejecución, renombra primero `eboot.bin` -> `eboot.old` con `RNFR`/`RNTO`, sube el nuevo `eboot.bin`, borra `eboot.old` y reinicia la PS4.)*

3. **Sube tu configuración y el índice universal (`/data/pscordia/`):**
   - Copia [`config.example.json`](config.example.json) a `/data/pscordia/config.json` y pon tu `"token"` (`"account_type": "user"` o `"bot"`).
   - Copia `detectable_index.txt` (de Releases) a `/data/pscordia/detectable_index.txt`.
   - *(Opcional)* Usa [`games.example.json`](games.example.json) en `/data/pscordia/games.json` si quieres personalizar algún `TITLE_ID` manualmente.

4. **Uso diario:**
   - **Reinicia la PS4 una vez** tras copiar `PSCD00002`, activa **GoldHEN** y abre **PSCordia**.
   - Entra a tu canal de voz y abre cualquier juego (por ejemplo Elden Ring): la llamada y el Rich Presence automático siguen corriendo en segundo plano aunque cierres PSCordia.

---

## Controles DualShock 4

### Vista Clásica (Servidores / Canales / Chat)

| Botón | Acción |
| :--- | :--- |
| `L1` / `R1` | Cambiar panel activo (`Servidores` / `Canales` / `Chat`) |
| `Cruceta Arriba / Abajo` | Moverse por listas o mensajes |
| `Cruz (X)` | Seleccionar servidor/canal, entrar a voz o abrir teclado PS4 en Chat |
| `Triángulo` | Silenciar / activar tu micrófono |
| `Cuadrado` | Abrir / cerrar lista de streams disponibles |
| `L2` | Ir a la vista **Voice Stage Grid** (estando en llamada) |
| `Círculo` | Salir del canal de voz |
| `OPTIONS` | Mostrar / ocultar logs del daemon |

### Vista Voice Stage Grid y Spotlight

| Botón | Acción |
| :--- | :--- |
| `Cruceta` | Elegir tarjeta de participante (cuadrícula 3×2) |
| `L1` / `R1` | Subir / bajar volumen individual del usuario seleccionado (`0%` – `200%`) |
| `Triángulo` | Mutear localmente al usuario seleccionado (o tu micro si te seleccionas) |
| `Cuadrado` | Mutear / activar tu micrófono |
| `Cruz (X)` | Ver stream en pantalla completa (**Spotlight**) si el usuario está transmitiendo |
| `R2` | Abrir lista de streams disponibles |
| `L2` | Volver a **Vista Clásica** (Canales / Chat) |
| `Círculo` | En Spotlight: volver al Grid · En Grid: salir de voz |
| `OPTIONS` | Mostrar / ocultar logs del daemon |

---

## Compilación desde código fuente

### Docker local (Windows / Linux / macOS)

```powershell
# Windows (con DAVE E2EE + Video)
.\scripts\build_pkg.ps1 -WithDave
```

```bash
# Linux / macOS (con DAVE E2EE + Video)
./scripts/build_pkg.sh --with-dave
```

Para regenerar el índice de Discord (`dist/detectable_index.txt`):

```powershell
.\scripts\build_detectable_index.ps1
```

### GitHub Actions (sin Docker local)

El workflow [`.github/workflows/build-ps4.yml`](.github/workflows/build-ps4.yml) compila todo en Linux. Ejecútalo desde la pestaña **Actions** con `with_dave = true` para obtener el artefacto completo `PSCordia-PS4-with-dave`.

---

## Avisos y licencia

- **Token de usuario vs. Bot:** Soporta ambos en `config.json`. Usar tokens de cuenta personal automatizada infringe los Términos de Servicio de Discord; úsalo bajo tu propia responsabilidad (también puedes probar con token de Bot para chat/voz).
- **Go Live saliente:** Ver streams de amigos funciona de forma nativa. Transmitir pantalla desde PS4 requiere capturar el framebuffer por kernel según cada versión de firmware (no incluido para FW 12.52).
- **Licencia:** Publicado bajo [MIT License](LICENSE).
