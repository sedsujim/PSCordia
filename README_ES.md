<div align="center">

<img src="assets/ps4/sce_sys/icon0.png" width="140" alt="PSCordia Logo" />

# PSCordia

**Cliente nativo de Discord en C/C++17 para PlayStation 4 liberada (GoldHEN)**  
*Interfaz 1:1 estilo Discord 1080p · DMs y +100 servidores · Voz DAVE E2EE en segundo plano jugando · Ver Streams 720p30 · Rich Presence universal*

[![Platform](https://img.shields.io/badge/Platform-PS4%20Orbis%20OS%20%2F%20GoldHEN%20(9.00–12.52)-003087?logo=playstation)](https://github.com/sedsujim/PSCordia)
[![PKG-Zone](https://img.shields.io/badge/PKG--Zone-Homebrew%20Store-00A8E8)](https://pkg-zone.com/)
[![Language](https://img.shields.io/badge/C%2B%2B-17%20(OpenOrbis%20%2B%20PacBrew)-00599C?logo=cplusplus)](CMakeLists.txt)
[![Voice](https://img.shields.io/badge/Voice-DAVE%20E2EE%20%2B%20libopus-5865F2?logo=discord)](docs/DESIGN.md)
[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)

[🇺🇸 Read in English](README.md) · [Web](https://sedsujim.github.io/PSCordia/) · [Diseño Técnico](docs/DESIGN.md) · [Releases](https://github.com/sedsujim/PSCordia/releases/latest)

</div>

---

## ¿Por qué PSCordia?

En PlayStation 4 (Orbis OS), al abrir un juego comercial el sistema suspende o cierra la aplicación anterior (`eboot.bin`) junto con su contexto gráfico y de audio. **PSCordia** viene en un **único `.pkg` todo-en-uno** que funciona al instante en **Modo Embebido** y además incluye un **Daemon de sistema en segundo plano (`PSCD00002`)** instalable en 1 clic:

1. **`PSCD00001` — Interfaz SDL2 1080p (`PSCordia-DAVE.pkg`):**  
   Interfaz 1:1 estilo Discord de escritorio controlada con DualShock 4 (`libScePad`) y teclado nativo de PS4 (`libSceImeDialog` con `×` Confirmar / `○` Cancelar ya parcheado). Funciona sola sin necesitar FTP.
2. **`PSCD00002` — Daemon de sistema opcional (Instalación en 1 clic desde `[L3] Ajustes`):**  
   Registrado con `sceSystemServiceRegisterDaemon` (`CATEGORY = gdd`), mantiene vivos Discord Gateway v10, Voice Gateway v8, DAVE E2EE (`discord/libdave` + `mlspp` + OpenSSL 3), `libopus`, `libSceAudioOut`, `libSceAudioIn`, streams y Rich Presence **incluso mientras juegas títulos comerciales**.

Probado en hardware real de PS4 en **FW 9.00, 10.01, 11.00 y 12.52** (GoldHEN).

---

## Características

- **Interfaz 1:1 estilo Discord 1080p (ES / EN):**
  - Paleta oficial oscura de Discord, barra lateral animada con **Mensajes Directos (`@me`)**, avatares circulares, mensajes agrupados, animaciones a 60fps y selector de idioma **Español / Inglés**.
- **Inicio de sesión sin FTP (`[R3]` Sesión):**
  - **Correo + Contraseña (+ 2FA TOTP)** directo con el teclado de la PS4 — crea una sesión dedicada para tu PS4 sin cerrar la sesión de tu celular o PC.
  - **QR local por Wi-Fi** (`http://<IP-PS4>:8088`) si prefieres configurarlo desde el móvil.
- **Parser SAX Zero-DOM (+100 servidores):**
  - Procesa payloads `READY` de varios megabytes en streaming sin explotar la RAM del daemon de PS4.
- **Llamadas de voz en segundo plano jugando (DAVE E2EE):**
  - Soporte completo para **Voice Gateway v8**, **DAVE E2EE (`libdave` + `mlspp` + OpenSSL 3)** y `aead_xchacha20_poly1305_rtpsize`.
  - Selector de salida de audio (`VOICE`, `PERSONAL` con `MIX_TO_MAIN` para TV/HDMI + auriculares, `MAIN`, `BGM`) y re-vinculación automática al usuario activo de PS4 para cuentas secundarias.
- **Voice Stage 1080p:**
  - Tarjetas 3×2 con avatares circulares, indicadores de voz, medidores **RX / TX**, **volumen por usuario (`0%–200%`)** y mute local individual.
- **Ver Streams de amigos (720p30 Spotlight):**
  - Mira streams Go Live de tus amigos decodificados con FFmpeg H.264 a pantalla completa sin cortar tu llamada de voz.
  - *(La transmisión saliente de tu propia pantalla PS4 con `[R2]` / `libSceAvcap` está en desarrollo experimental activo.)*
- **Rich Presence Universal de PS4 (`OP 3`):**
  - Detecta automáticamente el juego que estás jugando (`CUSA*` / `PPSA*`) y muestra portada oficial + contador de tiempo en tu perfil de Discord.
- **Soporte opcional de Proxy HTTP:**
  - Agrega `"proxy_url": "http://IP:PUERTO"` en `/data/pscordia/config.json` para regiones donde Discord está bloqueado.

---

## Instalación en PS4 (GoldHEN)

### Opción 1: PKG-Zone Homebrew Store (Más fácil)
1. Abre la **Homebrew Store (PKG-Zone)** en tu PS4 e instala **PSCordia**.
2. Abre **PSCordia** y pulsa **`[R3]`** para iniciar sesión con tu correo y contraseña de Discord (o con el código QR por Wi-Fi).
3. *(Opcional, para voz y Rich Presence mientras juegas)* Activa el **servidor FTP de GoldHEN**, entra a **`[L3]` Ajustes → Instalar / Actualizar Daemon (`PSCD00002`)**, y **reinicia tu PS4 una vez**.

### Opción 2: GitHub Releases (USB / Package Installer)
1. Descarga `PSCordia-DAVE.pkg` desde [Último Release](https://github.com/sedsujim/PSCordia/releases/latest) e instálalo con **GoldHEN → Package Installer**.
2. Abre **PSCordia** e inicia sesión con **`[R3]`**.
3. *(Opcional)* Instala el daemon `PSCD00002` en 1 clic desde **`[L3]` Ajustes** y reinicia una vez.

---

## Controles DualShock 4

| Botón | Acción |
| :--- | :--- |
| `L1` / `R1` | Cambiar panel (`Servidores y DMs` / `Canales` / `Chat`) · En Stage: volumen por usuario |
| `D-Pad` | Navegar listas o mover selección en Voice Stage |
| `Equis (X)` | Elegir servidor/canal, entrar a voz, escribir con teclado PS4 o abrir Spotlight |
| `Triángulo` | Mutear / desmutear micrófono (o usuario seleccionado en Stage) |
| `Cuadrado` | Ver **Streams disponibles** · En Stage: mutear tu micrófono |
| `R2` | Iniciar / detener **Go Live** experimental (en voz) |
| `L2` | Alternar entre **Chat** y **Voice Stage Grid** |
| `L3` | Abrir **Ajustes** (Salida de audio, Idioma ES/EN, Instalador Daemon 1-clic) |
| `R3` | Abrir **Inicio de sesión** (Correo + Contraseña / 2FA / QR Wi-Fi) |
| `Círculo` | Volver / salir del canal de voz |
| `OPTIONS` | Ver logs en vivo del Daemon / UI |

---

## Nota sobre la IA

Para ser totalmente transparentes: PSCordia fue desarrollado en gran parte con asistencia de IA. Armar un cliente nativo de PS4 en C++17, un daemon de sistema en segundo plano, decodificación de video FFmpeg y compilar de forma cruzada OpenSSL 3 + mlspp + libdave para OpenOrbis yo solo me habría tomado meses de otro modo.

Dicho esto, no es código sin probar subido a la ligera: cada versión se prueba en hardware real de PS4, los bugs reportados por la comunidad se corrigen rápido y todo el código es abierto bajo licencia MIT para que cualquiera pueda revisarlo, auditarlo o contribuir. Si algo falla en tu firmware, abre un issue y lo revisamos!

## Licencia

Publicado bajo licencia [MIT](LICENSE). Construido con [OpenOrbis PS4 Toolchain](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain), [PacBrew](https://github.com/PacBrew/pacbrew-repo), SDL2, FFmpeg, `libopus`, `libsodium`, `mbedtls`, `libcurl` y [`discord/libdave`](https://github.com/discord/libdave).
