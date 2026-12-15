# PSCordia — Diseño Técnico y Arquitectura Dual (Daemon + UI .pkg)

## 1. Arquitectura de Dos Procesos en Orbis OS

En PlayStation 4 (Orbis OS), al abrir un juego o cambiar de aplicación en primer plano, el sistema suspende o cierra el proceso de aplicación anterior (`eboot.bin`) junto con su contexto gráfico y de audio. Para mantener una llamada de voz de Discord activa mientras se juega a otro título, **PSCordia** divide la arquitectura en dos ejecutables nativos C/C++17:

```mermaid
flowchart LR
    subgraph Daemon["pscordiad (Daemon Persistente GoldHEN / System)"]
        CFG["AppConfig (/data/pscordia/config.json)"]
        REST["RestClient (libcurl + mbedtls)"]
        GW["GatewayClient (WSS v10)"]
        VOICE["VoiceEngine (Voice GW v8 + UDP RTP + AEAD)"]
        DAVE["DaveSession (libdave + mlspp E2EE)"]
        OPUS["libopus (48kHz / 20ms)"]
        AUD["Ps4Audio (libSceAudioIn + libSceAudioOut VOICE/BGM)"]
        IPC_S["IpcServer (127.0.0.1:41907 NDJSON)"]
    end

    subgraph UI["PSCordia.pkg (App Gráfica SDL2 — Primer Plano)"]
        SYS["Ps4System + Bootstrap CA Bundle"]
        PAD["Ps4Pad (DualShock 4)"]
        IME["Ps4Ime (libSceImeDialog UTF-16LE)"]
        APP["AppUi (SDL2 + SDL2_ttf 1080p)"]
        IPC_C["IpcClient (127.0.0.1:41907)"]
    end

    APP <--> IPC_C
    IPC_C <-- "TCP Localhost NDJSON\n(Cierre/suspensión de UI NO corta la llamada)" --> IPC_S
    IPC_S --> GW
    IPC_S --> REST
    IPC_S --> VOICE
    GW -- "VOICE_STATE / VOICE_SERVER" --> VOICE
    AUD -- "SpscRingBuffer PCM" --> OPUS
    OPUS --> DAVE --> VOICE
    VOICE --> DAVE --> OPUS -- "SpscRingBuffer PCM" --> AUD
```

### 1.1 `pscordiad` — Daemon en Segundo Plano (`pscordiad.elf` / `pscordiad.self`)
- Se carga mediante **GoldHEN Payload Loader** (`/data/payloads/pscordiad.elf` / AutoRun / BinLoader puerto `9090`) o como daemon de sistema (`sceSystemServiceRegisterDaemon`).
- **Sin dependencias gráficas:** no inicializa `SDL2`, `libSceVideoOut` ni `libSceImeDialog`, evitando suspensión al lanzar un juego comercial o homebrew.
- **Audio mezclable en segundo plano:** abre `libSceAudioOut` intentando en orden de prioridad el puerto `VOICE` (`2`) → `BGM` (`1`) → `MAIN` (`0`) a 48 kHz estéreo, y captura micrófono por `libSceAudioIn` a 48 kHz mediante buffers circulares lock-free (`SpscRingBuffer`).
- **Mantiene la sesión completa de Discord:** Gateway v10, REST API, Voice Gateway v8, DAVE E2EE (`discord/libdave`), `libopus`, `libsodium` (`aead_xchacha20_poly1305_rtpsize`) y el servidor IPC TCP local.

### 1.2 `PSCordia.pkg` — Interfaz de Control Gráfica (`PSCD00001`)
- App ligera en SDL2 + `SDL2_ttf` (1920×1080) con control DualShock 4 (`libScePad`), teclado virtual nativo (`libSceImeDialog`) y el logo de **PSCordia**.
- Al arrancar, copia `/app0/assets/cacert.pem` a `/data/pscordia/cacert.pem` si aún no existe, para que `pscordiad` disponga de certificados raíz CA actualizados fuera del sandbox `/app0`.
- Se conecta a `pscordiad` en `127.0.0.1:41907`. Al salir de `PSCordia.pkg` para abrir un juego, solo se cierra el socket IPC local; la llamada continúa activa en `pscordiad`.

---

## 2. Protocolo IPC Local (`127.0.0.1:41907`, NDJSON)

Mensajes JSON delimitados por salto de línea (`\n`) sobre TCP loopback:

### Comandos UI → Daemon (`cmd`)
- `{"cmd":"get_state"}` — Solicita snapshot completo (estado Gateway, usuario, servidores, canales cargados, mensajes del canal activo, estado de voz, mute y hablantes).
- `{"cmd":"select_guild","guild_id":"..."}` — Carga canales del servidor y emite `channels`.
- `{"cmd":"select_channel","guild_id":"...","channel_id":"..."}` — Carga historial de mensajes recientes y suscribe la vista al canal.
- `{"cmd":"send_message","channel_id":"...","content":"..."}` — Envía mensaje vía REST.
- `{"cmd":"join_voice","guild_id":"...","channel_id":"..."}` — Envía `OP 4` al Gateway y arranca `VoiceEngine`.
- `{"cmd":"leave_voice"}` — Envía `OP 4` (`channel_id: null`) y detiene `VoiceEngine`.
- `{"cmd":"set_mute","muted":true|false}` — Silencia/reactiva captura en `Ps4Audio` y actualiza `OP 4`/`OP 5`.
- `{"cmd":"reload_config"}` — Recarga `/data/pscordia/config.json`.
- `{"cmd":"get_logs"}` — Devuelve las últimas líneas del `Logger` del daemon.

### Eventos Daemon → UI (`event`)
- `state_snapshot`, `gateway_status`, `guilds`, `channels`, `messages`, `message_create`, `voice_status`, `voice_speaking`, `logs`, `error`, `pong`.

---

## 3. Autenticación Desacoplada y VoIP DAVE (2026)

- **Configuración:** `/data/pscordia/config.json` (con lectura de respaldo desde `/data/ps4discord/config.json`).
- **`AuthProfile`:** Soporta `"account_type": "user"` (cabeceras de cliente desktop, `X-Super-Properties` Base64, `IDENTIFY` con `capabilities`) y `"account_type": "bot"` (`Authorization: Bot <token>`, `intents`).
- **DAVE E2EE + `aead_xchacha20_poly1305_rtpsize`:**
  - Voice Gateway v8 (`OP 0 Identify` con `"max_dave_protocol_version": 1`) evita el cierre `4017`.
  - Opcodes binarios/JSON `21–31` conectados a `discord/libdave` (`dave.h`) + `cisco/mlspp` + `OpenSSL 3` (`with-dave` en Docker).
  - Transporte UDP con descubrimiento IP (74 bytes), header RTP como AAD y cifrado AEAD `crypto_aead_xchacha20poly1305_ietf_encrypt` (`libsodium`).

---

## 4. Mitigaciones de OpenOrbis Toolchain

1. **`libSceAudioIn`:** `<orbis/AudioIn.h>` tiene prototipos vacíos en upstream; `orbis_audio_in_abi.h` declara las firmas reales ABI.
2. **`libSceImeDialog`:** `OrbisImeDialogSetting` usa punteros `wchar_t*` de 32 bits en FreeBSD, pero Orbis espera UTF-16LE (`uint16_t`). `Ps4Ime` realiza transcodificación UTF-8 ↔ UTF-16LE explícita.
3. **`ps4.cmake` (`add_pkg` / `add_self`):** `add_self` genera siempre `eboot.bin` para el `.pkg` (`pscordia_ui`), mientras `pscordiad` usa `create-fself` directamente generando `pscordiad.elf` y `pscordiad.self` sin colisionar con `eboot.bin`.
