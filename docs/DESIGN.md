# PSCordia — Technical Architecture & Dual-Process Design (`PSCD00002` Daemon + `PSCD00001` UI)

## 1. Dual-Process Orbis OS Architecture

On PlayStation 4 (Orbis OS), switching to a retail game suspends or terminates the previous foreground application process (`eboot.bin`) along with its audio and graphics contexts. To keep Discord voice, Rich Presence, and socket state alive while gaming, **PSCordia** splits responsibilities into two native C/C++17 executables:

```mermaid
flowchart LR
    subgraph Daemon["PSCD00002 / pscordiad (System Daemon — gdd, 12 MB FMEM Cap)"]
        CFG["AppConfig (/data/pscordia/config.json)"]
        REST["RestClient (libcurl + mbedtls)"]
        GW["GatewayClient (WSS v10 + OP 3 Presence)"]
        VOICE["VoiceEngine (Voice GW v8 + UDP RTP + AEAD + Per-User Vol/Mute)"]
        STREAM["StreamEngine (Watch Stream H.264/VP8 + DAVE)"]
        DAVE["DaveSession (libdave + mlspp E2EE)"]
        OPUS["libopus (48kHz / 20ms)"]
        AUD["Ps4Audio (Dynamic libSceAudioIn + libSceAudioOut VOICE/BGM)"]
        PRES["Ps4GameTracker (sceSystemServiceGetAppIdOfBigApp + sceKernelGetAppInfo\n+ SerialStation / Sony TMDB + 25k Streaming Index)"]
        IPC_S["IpcServer (127.0.0.1:41907 NDJSON)"]
        VID_S["VideoFrameServer (127.0.0.1:41908 YUV420)"]
    end

    subgraph UI["PSCD00001 / PSCordia.pkg (Foreground SDL2 1080p App)"]
        SYS["Ps4System + CA Bundle Bootstrap"]
        PAD["Ps4Pad (DualShock 4)"]
        IME["Ps4Ime (libSceImeDialog UTF-16LE)"]
        AVC["AvatarCache (libcurl + libpng Circular Masks)"]
        DEC["VideoDecoderClient (FFmpeg libavcodec)"]
        APP["AppUi (Classic + 1080p 3x2 Stage Grid + Spotlight)"]
        IPC_C["IpcClient (127.0.0.1:41907)"]
    end

    APP <--> IPC_C
    IPC_C <-- "Loopback TCP NDJSON\n(UI exit/suspend does NOT drop call)" --> IPC_S
    VID_S -- "Decoded/RTP frames" --> DEC --> APP
    IPC_S --> GW
    IPC_S --> REST
    IPC_S --> VOICE
    IPC_S --> STREAM
    PRES -- "ActiveGameInfo (every 5s)" --> GW
    GW -- "VOICE_STATE / VOICE_SERVER" --> VOICE
    AUD -- "SpscRingBuffer PCM" --> OPUS
    OPUS --> DAVE --> VOICE
    VOICE --> DAVE --> OPUS -- "SpscRingBuffer PCM" --> AUD
```

---

## 2. System Daemon Constraints & Solutions (`PSCD00002`)

Running as a native PS4 `gdd` background daemon (`TITLE_ID = NPXS21007`, signed with `--ptype fake --paid 0x3800000000000011` and daemon authinfo in [CMakeLists.txt](CMakeLists.txt) + [make_daemon_sfo.py](scripts/make_daemon_sfo.py)) imposes tight OS constraints:

- **12 MB FMEM Heap Cap (`--wrap` Allocators):** PacBrew's CRT `malloc_init()` tries to reserve/map `0xA0000000` (2.5 GB) of flexible memory, which fails inside a `gdd` daemon (~31 MB budget). [daemon_main.cpp](src/daemon/daemon_main.cpp) wraps `sceKernelReserveVirtualRange`, `sceKernelMapNamedSystemFlexibleMemory`, and `sceLibcMspaceCreate` to cap the daemon heap at **12 MB** (`0xC00000`, with `8/6/4 MB` fallbacks).
- **Dynamic Audio Module Loading:** `libSceAudioOut.sprx` and `libSceAudioIn.sprx` are loaded dynamically via `sceKernelLoadStartModule` + `sceKernelDlsym` inside [ps4_audio.cpp](src/platform/ps4_audio.cpp) rather than static `DT_NEEDED`, preventing daemon loader failures.
- **No Graphics/Image Decoding in Daemon:** Avatar fetching and circular `libpng` compositing (`AvatarCache`) and FFmpeg H.264 decoding (`VideoDecoderClient`) live strictly inside the UI target `pscordia_ui`.

---

## 3. Universal PS4 Game Rich Presence (`Ps4GameTracker`)

Implemented in [ps4_game_tracker.cpp](src/platform/ps4_game_tracker.cpp) without expanding daemon RAM usage:

1. **Foreground App Detection:** Queries `sceSystemServiceGetAppIdOfBigApp()` and scans PIDs via `sceKernelGetAppInfo(pid, info)` (resolved dynamically from `libkernel`) to extract the running `TITLE_ID` (ignoring system/homebrew prefixes such as `PSCD*`, `NPXS*`, `JOBE*`, `BREW*`, `NULL*`, `CHTM*`, and `CUSA00960`).
2. **Title Resolution Waterfall:**
   1. Manual overrides in `/data/pscordia/games.json`
   2. Local cache `/data/pscordia/title_cache.json`
   3. Local `param.sfo` / `pronunciation.xml` (where sandbox permissions allow)
   4. Built-in `TITLE_ID` fallback table
   5. **SerialStation API** (`https://api.serialstation.com/v1/title-ids/<TID>`) -> **Sony TMDB** (HMAC-SHA1 signed JSON URL), cached to `title_cache.json`
3. **Streaming Discord Index Matcher:** Reads `/data/pscordia/detectable_index.txt` (generated from Discord's `/applications/detectable` catalog by [build_detectable_index.ps1](scripts/build_detectable_index.ps1)) line by line in **< 1 KB RAM** to resolve exact/word-boundary/prefix matches to official Discord `application_id`s, and emits `OP 3 PRESENCE_UPDATE` via `GatewayClient::sendPresenceUpdate()`.
4. **Playtime Tracking:** Accumulates active gameplay seconds per `TITLE_ID` to `/data/pscordia/playtime.json`.

---

## 4. Local IPC Protocol (`127.0.0.1:41907`, NDJSON)

### UI -> Daemon Commands (`cmd`)
- `get_state` — Full snapshot (`DaemonStateSnapshot`: gateway status, self user, guilds, channels, messages, speakers, mic/rx RMS, active streams, recent logs).
- `select_guild`, `select_channel`, `send_message`
- `join_voice`, `leave_voice`, `set_mute`
- `set_user_volume` (`user_id`, `volume` 0–200%), `set_user_local_mute` (`user_id`, `muted`)
- `watch_stream`, `start_go_live`, `stop_stream`
- `reload_config`, `get_logs`, `shutdown_daemon`

### Daemon -> UI Events (`event`)
- `state_snapshot`, `gateway_status`, `guilds`, `channels`, `messages`, `message_create`, `voice_status`, `voice_speaking`, `stream_status`, `active_streams`, `logs`, `error`, `pong`.

*(Video frames for Watch Stream are streamed over `127.0.0.1:41908` via `VideoFrameServer` -> `VideoDecoderClient`.)*
