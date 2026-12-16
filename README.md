<div align="center">

<img src="assets/ps4/sce_sys/icon0.png" width="140" alt="PSCordia Logo" />

# PSCordia

**Native C/C++17 Discord client for jailbroken PlayStation 4 (GoldHEN)**  
*Background DAVE E2EE Voice calls while gaming · 1080p Voice Stage Grid · 720p30 Watch Streams · Universal PS4 Game Rich Presence*

[![Platform](https://img.shields.io/badge/Platform-PS4%20Orbis%20OS%20%2F%20GoldHEN-003087?logo=playstation)](https://github.com/sedsujim/PSCordia)
[![Language](https://img.shields.io/badge/C%2B%2B-17%20(OpenOrbis%20%2B%20PacBrew)-00599C?logo=cplusplus)](CMakeLists.txt)
[![Voice](https://img.shields.io/badge/Voice-DAVE%20E2EE%20%2B%20libopus-5865F2?logo=discord)](docs/DESIGN.md)
[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)

[🇪🇸 Leer en Español](README_ES.md) · [Technical Design](docs/DESIGN.md) · [Releases](https://github.com/sedsujim/PSCordia/releases)

</div>

---

## Why PSCordia?

On PlayStation 4 (Orbis OS), launching a retail game suspends or closes the previous foreground app (`eboot.bin`) along with its graphics and audio contexts. **PSCordia** solves this with a native **dual-process architecture**:

1. **`PSCD00002` — Background System Daemon (`pscordiad.self`):**  
   Registered via `sceSystemServiceRegisterDaemon` (`CATEGORY = gdd`), keeps Discord Gateway v10, Voice Gateway v8, DAVE E2EE (`discord/libdave` + `mlspp`), `libopus`, `libSceAudioOut` (`VOICE` port), `libSceAudioIn`, Watch Stream media, and PS4 Rich Presence alive in the background — even when the UI is suspended or closed while playing retail games.
2. **`PSCD00001` — 1080p SDL2 Frontend (`PSCordia-DAVE.pkg`):**  
   Lightweight SDL2 + `SDL2_ttf` app controlled via DualShock 4 (`libScePad`) and the native PS4 keyboard (`libSceImeDialog`), talking to the daemon over localhost TCP NDJSON (`127.0.0.1:41907`).

Tested on real PS4 hardware (including **FW 12.52** via VueAfterFree + GoldHEN) with live multi-user voice inside **Elden Ring**, 720p30 stream playback, and live Discord Rich Presence.

---

## Features

- **Background Voice Calls While Gaming (DAVE E2EE):**
  - Full support for Discord **Voice Gateway v8**, **DAVE Protocol (`libdave` + `mlspp` + OpenSSL 3)**, and `aead_xchacha20_poly1305_rtpsize` encryption (`libsodium`).
  - Uses `libSceAudioOut` (`VOICE` -> `BGM` -> `MAIN` fallback) and `libSceAudioIn` loaded dynamically so audio keeps flowing in and out inside retail games.
- **1080p Discord Voice Stage Grid:**
  - 3×2 participant card grid with asynchronous circular Discord avatars (`libcurl` + `libpng`), speaking highlights, mute badges, live **RX / TX audio level meters**, **per-user volume (`0%–200%`)**, and **per-user local mute**.
- **Watch Friends' Streams (720p30):**
  - Connects to active Go Live streams in your voice channel over UDP/DAVE, reassembles RTP H.264 frames, decodes via FFmpeg, and renders in full-screen **Spotlight** mode alongside concurrent voice chat.
- **Universal PS4 Game Rich Presence (`OP 3`):**
  - Automatically detects the foreground PS4 game via `sceSystemServiceGetAppIdOfBigApp` + `sceKernelGetAppInfo`.
  - Resolves any `TITLE_ID` (`CUSA*` / `PPSA*`) through a local-first + online waterfall: custom overrides (`/data/pscordia/games.json`) -> cached titles (`/data/pscordia/title_cache.json`) -> local `param.sfo` / `pronunciation.xml` -> built-in table -> **SerialStation API** -> **Sony TMDB** (HMAC-SHA1).
  - Streams `/data/pscordia/detectable_index.txt` (**25,577** official Discord detectable games) using **< 1 KB RAM** to attach official Discord `application_id` artwork + live `timestamps.start` timer (and still shows `"Playing <Game Name>"` for unlisted exclusives/homebrew).
  - Persists local playtime counters in `/data/pscordia/playtime.json`.
- **Text Chat:**
  - Browse servers and channels, view real-time messages, and send messages using the native PS4 on-screen keyboard (`libSceImeDialog`).

---

## PS4 Installation (GoldHEN)

Download the latest assets from [Releases](https://github.com/sedsujim/PSCordia/releases):

1. **Install the UI Package (`PSCD00001`):**
   - Copy `PSCordia-DAVE.pkg` to `/data/pkg/PSCordia.pkg` (or USB) and install it via **GoldHEN -> Package Installer**.

2. **Install the Background System Daemon (`PSCD00002`):**
   - Connect via GoldHEN FTP (usually port `2121`), mount `/system` read-write (`MTRW` FTP command), and upload:
     - `pscordiad-DAVE.self` -> `/system/vsh/app/PSCD00002/eboot.bin`
     - `PSCD00002_param.sfo` -> `/system/vsh/app/PSCD00002/sce_sys/param.sfo`
   - *(If updating an already-running daemon over FTP, rename `eboot.bin` -> `eboot.old` first via `RNFR`/`RNTO`, upload the new `eboot.bin`, delete `eboot.old`, then reboot the PS4.)*

3. **Upload Configuration & Universal Game Index (`/data/pscordia/`):**
   - Copy [`config.example.json`](config.example.json) to `/data/pscordia/config.json` and set your `"token"` (`"account_type": "user"` or `"bot"`).
   - Copy `detectable_index.txt` from the release assets to `/data/pscordia/detectable_index.txt`.
   - *(Optional)* Copy [`games.example.json`](games.example.json) to `/data/pscordia/games.json` if you want custom names or Discord `application_id` overrides for specific `TITLE_ID`s.

4. **Launch:**
   - **Reboot the PS4 once** after copying `PSCD00002` to `/system/vsh/app/`, re-enable **GoldHEN**, and open **PSCordia**.
   - Once opened, `PSCD00002` stays running in the background — join a voice channel, launch any PS4 game, and keep talking while your Discord profile updates automatically!

---

## DualShock 4 Controls

### Classic View (Servers / Channels / Chat)

| Button | Action |
| :--- | :--- |
| `L1` / `R1` | Switch active pane (`Servers` / `Channels` / `Chat`) |
| `D-Pad Up / Down` | Navigate server/channel list or scroll messages |
| `Cross (X)` | Select server/channel, join voice channel, or open PS4 keyboard (`Chat` pane) |
| `Triangle` | Mute / unmute microphone |
| `Square` | Toggle **Available Streams** overlay |
| `L2` | Switch to **Voice Stage Grid** (while in voice) |
| `Circle` | Leave voice channel |
| `OPTIONS` | Toggle daemon log viewer |

### Voice Stage Grid & Spotlight View

| Button | Action |
| :--- | :--- |
| `D-Pad` | Move selection across participant tiles (3×2 grid) |
| `L1` / `R1` | Adjust selected user's volume (`0%` – `200%`, ±10% steps) |
| `Triangle` | Locally mute/unmute selected user (or self mic if own tile is selected) |
| `Square` | Mute / unmute your microphone |
| `Cross (X)` | Open **Spotlight** fullscreen on selected streamer's Go Live stream |
| `R2` | Open **Available Streams** picker |
| `L2` | Switch back to **Classic View** (Channels / Chat) |
| `Circle` | In Spotlight: return to Grid · In Grid: leave voice channel |
| `OPTIONS` | Toggle daemon log viewer |

---

## Building from Source

### Option A: Local Docker (Windows / Linux / macOS)

Uses PacBrew + OpenOrbis + `discord/libdave` + `cisco/mlspp`:

```powershell
# Windows (with DAVE E2EE + Video)
.\scripts\build_pkg.ps1 -WithDave
```

```bash
# Linux / macOS (with DAVE E2EE + Video)
./scripts/build_pkg.sh --with-dave
```

Outputs in `dist/`:
- `PSCordia-DAVE.pkg` (`PSCD00001` UI app)
- `pscordiad-DAVE.elf` & `pscordiad-DAVE.self` (`PSCD00002` background daemon)
- `PSCD00002_param.sfo`

To regenerate the Discord detectable games index (`dist/detectable_index.txt`):

```powershell
.\scripts\build_detectable_index.ps1
```

### Option B: GitHub Actions (No Local Docker Required)

The workflow [`.github/workflows/build-ps4.yml`](.github/workflows/build-ps4.yml) builds automatically on Linux runners:
- Pushes trigger the base build (`PSCordia-PS4-base`).
- Trigger **Actions -> Build PSCordia (PS4 PKG + Daemon) -> Run workflow** with `with_dave = true` for `PSCordia-PS4-with-dave`.

---

## Notes & Disclaimer

- **Account Type:** Both `"user"` and `"bot"` tokens are supported in `config.json`. Be aware that automating a personal Discord user account is against Discord's Terms of Service — use at your own discretion (or use a dedicated test account / bot token).
- **Go Live Broadcasting:** *Watching* friends' streams works natively on PS4. *Broadcasting* your PS4 screen requires a firmware-specific kernel framebuffer capture payload, which is not included for FW 12.52.
- **Playtime Badges:** Discord evaluates profile badges (such as Game Time badges) strictly server-side; PSCordia sends standard `OP 3` presence payloads (`type: 0`, `application_id`, `platform: "desktop"`, `timestamps.start`).

---

## License

Released under the [MIT License](LICENSE). Built with [OpenOrbis PS4 Toolchain](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain), [PacBrew](https://github.com/PacBrew/pacbrew-repo), SDL2, FFmpeg, `libopus`, `libsodium`, `mbedtls`, `libcurl`, and [`discord/libdave`](https://github.com/discord/libdave).
