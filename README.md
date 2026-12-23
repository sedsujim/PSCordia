<div align="center">

<img src="assets/ps4/sce_sys/icon0.png" width="140" alt="PSCordia Logo" />

# PSCordia

**Native C/C++17 Discord client for jailbroken PlayStation 4 (GoldHEN)**  
*1:1 Discord Desktop 1080p UI · DMs & 100+ Servers · Background DAVE E2EE Voice while gaming · 720p30 Watch Streams · Universal Rich Presence*

[![Platform](https://img.shields.io/badge/Platform-PS4%20Orbis%20OS%20%2F%20GoldHEN%20(9.00–12.52)-003087?logo=playstation)](https://github.com/sedsujim/PSCordia)
[![PKG-Zone](https://img.shields.io/badge/PKG--Zone-Homebrew%20Store-00A8E8)](https://pkg-zone.com/)
[![Language](https://img.shields.io/badge/C%2B%2B-17%20(OpenOrbis%20%2B%20PacBrew)-00599C?logo=cplusplus)](CMakeLists.txt)
[![Voice](https://img.shields.io/badge/Voice-DAVE%20E2EE%20%2B%20libopus-5865F2?logo=discord)](docs/DESIGN.md)
[![License: MIT](https://img.shields.io/badge/License-MIT-green.svg)](LICENSE)

[🇪🇸 Leer en Español](README_ES.md) · [Website](https://sedsujim.github.io/PSCordia/) · [Technical Design](docs/DESIGN.md) · [Releases](https://github.com/sedsujim/PSCordia/releases/latest)

</div>

---

## Why PSCordia?

On PlayStation 4 (Orbis OS), launching a retail game suspends or closes the previous foreground app (`eboot.bin`) along with its graphics and audio contexts. **PSCordia** ships as an **All-in-One `.pkg`** that works immediately out of the box in **Embedded Mode** and also bundles an optional **1-click Background System Daemon (`PSCD00002`)**:

1. **`PSCD00001` — 1080p SDL2 Discord Frontend (`PSCordia-DAVE.pkg`):**  
   Full 1:1 Discord Desktop-style 1080p UI controlled via DualShock 4 (`libScePad`) and the native PS4 keyboard (`libSceImeDialog` with `×` Confirm / `○` Cancel patched). Works standalone with zero FTP setup!
2. **`PSCD00002` — Optional Background System Daemon (1-Click Install in `[L3] Settings`):**  
   Registered via `sceSystemServiceRegisterDaemon` (`CATEGORY = gdd`), keeps Discord Gateway v10, Voice Gateway v8, DAVE E2EE (`discord/libdave` + `mlspp` + OpenSSL 3), `libopus`, `libSceAudioOut`, `libSceAudioIn`, Watch Stream media, and Universal PS4 Rich Presence alive in the background — even while playing retail games!

Verified on real PS4 hardware across **FW 9.00, 10.01, 11.00, and 12.52** (GoldHEN).

---

## Features

- **1:1 Discord Desktop 1080p UI (EN / ES):**
  - Discord dark theme palette (`#1e1f22` / `#2b2d31` / `#313338`), animated server rail with Direct Messages (`@me`) at the top, circular Discord avatars, grouped chat messages, smooth 60fps transitions, and built-in **English / Spanish** toggle.
- **No-FTP Sign-In (`[R3]` Login Modal):**
  - **Direct Email + Password (+ 2FA TOTP) Login** right from the native PS4 keyboard — creates a dedicated session for your PS4 without conflicting with your phone/PC browser!
  - **Local Wi-Fi QR Code Setup** (`http://<PS4-IP>:8088`) if you prefer pairing from your phone.
- **Zero-DOM SAX Gateway Parser (100+ Servers):**
  - Streams massive multi-megabyte `READY` / `READY_SUPPLEMENTAL` / `GUILD_CREATE` payloads with a custom zero-DOM SAX parser so accounts in 50–100+ servers connect smoothly inside the PS4 daemon's tight FMEM heap.
- **Background Voice Calls While Gaming (DAVE E2EE):**
  - Full Discord **Voice Gateway v8**, **DAVE Protocol (`libdave` + `mlspp` + OpenSSL 3)**, and `aead_xchacha20_poly1305_rtpsize` (`libsodium`).
  - Switchable PS4 audio output ports (`VOICE`, `PERSONAL` with Sony's `MIX_TO_MAIN` for TV/HDMI + headsets, `MAIN`, `BGM`) plus automatic active PS4 account re-binding for secondary accounts.
- **1080p Voice Stage Grid:**
  - 3×2 participant cards with circular avatars, speaking rings, live **RX / TX audio meters**, **per-user volume (`0%–200%`)**, and **per-user local mute**.
- **Watch Friends' Streams (720p30 Spotlight):**
  - Watch friends' Discord Go Live streams decoded via FFmpeg H.264 in fullscreen **Spotlight** mode without interrupting voice chat.
  - *(Experimental outgoing PS4 Go Live screen sharing via `[R2]` / `libSceAvcap` is currently in active development.)*
- **Universal PS4 Game Rich Presence (`OP 3`):**
  - Automatically detects your running PS4 game (`CUSA*` / `PPSA*`) and attaches official Discord `application_id` artwork + live elapsed timer using `< 1 KB RAM` streaming lookup.
- **Optional HTTP Proxy Support:**
  - Set `"proxy_url": "http://IP:PORT"` in `/data/pscordia/config.json` to route REST, Auth, and Gateway WebSocket (`CONNECT` tunnel) through a local proxy in regions where Discord is blocked.

---

## PS4 Installation (GoldHEN)

### Option 1: PKG-Zone Homebrew Store (Easiest)
1. Open the **Homebrew Store (PKG-Zone)** on your PS4 and install **PSCordia**.
2. Launch **PSCordia** and press **`[R3]`** to sign in with your Discord Email & Password (or scan the Wi-Fi QR code).
3. *(Optional, for voice & Rich Presence while gaming)* Enable **GoldHEN FTP Server**, open **`[L3]` Settings → Install / Update Background Daemon (`PSCD00002`)**, then **reboot your PS4 once**.

### Option 2: GitHub Releases (USB / Package Installer)
1. Download `PSCordia-DAVE.pkg` from [Latest Release](https://github.com/sedsujim/PSCordia/releases/latest) and install it via **GoldHEN → Package Installer**.
2. Open **PSCordia** and sign in via **`[R3]`**.
3. *(Optional)* Install the bundled Background Daemon (`PSCD00002`) in 1 click from **`[L3]` Settings** (requires GoldHEN FTP enabled temporarily on `127.0.0.1:2121`), then reboot once.

*(Manual config is optional: PSCordia saves your settings automatically to `/data/pscordia/config.json`.)*

---

## DualShock 4 Controls

### Main View (DMs / Servers / Channels / Chat)

| Button | Action |
| :--- | :--- |
| `L1` / `R1` | Switch active pane (`Servers & DMs` / `Channels` / `Chat`) |
| `D-Pad Up / Down` | Navigate servers, channels, or scroll messages |
| `Cross (X)` | Select DM/server/channel, join voice, or open PS4 keyboard (`Chat` pane) |
| `Triangle` | Mute / unmute microphone |
| `Square` | Open **Available Streams** picker |
| `R2` | Start / stop experimental **Go Live** (while in voice) |
| `L2` | Switch to **Voice Stage Grid** (while in voice) |
| `L3` | Open **Settings** (Audio Port, Language EN/ES, 1-Click Daemon Installer) |
| `R3` | Open **Login** (Email + Password / 2FA / Wi-Fi QR) |
| `Circle` | Go back / leave voice channel |
| `OPTIONS` | Toggle live Daemon / UI log viewer |

### Voice Stage Grid & Spotlight View

| Button | Action |
| :--- | :--- |
| `D-Pad` | Select participant card (3×2 grid) |
| `L1` / `R1` | Adjust selected user's volume (`0%` – `200%`) |
| `Triangle` | Locally mute/unmute selected user |
| `Square` | Mute / unmute your microphone |
| `Cross (X)` | Open fullscreen **Spotlight** on selected streamer's Go Live stream |
| `R2` | Toggle experimental **Go Live** |
| `L2` | Switch back to **Chat View** |
| `Circle` | In Spotlight: return to Grid · In Grid: leave voice channel |
| `OPTIONS` | Toggle live log viewer |

---

## Building from Source

### Option A: GitHub Actions (Recommended, No Local Docker Needed)
- Push to `main` builds the fast base check (`PSCordia-PS4-base`).
- Trigger **Actions → Build PSCordia (PS4 PKG + Daemon) → Run workflow** with `with_dave = true` (or push a `v*` tag) to build and package `PSCordia-DAVE.pkg` with **OpenSSL 3 + mlspp + libdave** and the bundled `PSCD00002` daemon.

### Option B: Local Docker (Windows / Linux / macOS)
```powershell
# Windows (with DAVE E2EE + Video)
.\scripts\build_pkg.ps1 -WithDave
```
```bash
# Linux / macOS (with DAVE E2EE + Video)
./scripts/build_pkg.sh --with-dave
```

---

## Notes & Disclaimer

- **Account Usage:** PSCordia is an unofficial third-party Discord client. Using a personal user account with unofficial clients is against Discord's Terms of Service — use at your own discretion (or use a dedicated alt/test account).
- **Experimental Go Live:** *Watching* friends' streams (720p30) works out of the box. *Outgoing* PS4 screen sharing (`[R2]`) is actively being developed and tested across firmwares.

---

## A note on AI

To be completely transparent: PSCordia was built heavily with AI-assisted coding. Putting together a native C++17 PS4 client, a background system daemon, FFmpeg video decoding, and cross-compiling OpenSSL 3 + mlspp + libdave for OpenOrbis solo would have taken me months otherwise. Only thing that I DIDN'T make with AI was the logo, in pixlr editor.

That said, this isn't untested code dumped on GitHub — every release is tested on real PS4 hardware, real bugs reported by the community get fixed quickly, and the full source is MIT-licensed so anyone can inspect it, audit it, or contribute. If something breaks on your firmware, open an issue and I'll look into it!

## License

Released under the [MIT License](LICENSE). Built with [OpenOrbis PS4 Toolchain](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain), [PacBrew](https://github.com/PacBrew/pacbrew-repo), SDL2, FFmpeg, `libopus`, `libsodium`, `mbedtls`, `libcurl`, and [`discord/libdave`](https://github.com/discord/libdave).
