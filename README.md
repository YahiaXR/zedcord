<div align="center">

<img src="Screenshots/zedcord.svg" alt="ZEDCORD" width="112" />

# ZEDCORD

**A beautiful Windows Phone 8.1 style Discord client for Linux and ztOS.**

Built directly on Wayland and OpenGL ES 2.0 with batched rendering and elegant animations, with minimal resource consumption and low hardware requirements.

<p>
  <img src="https://img.shields.io/badge/version-v1.0.0_BETA-0078D7?style=flat-square" alt="Version v1.0.0 BETA" />
  <img src="https://img.shields.io/badge/language-C11-1C1C1C?style=flat-square" alt="C11" />
  <img src="https://img.shields.io/badge/graphics-Wayland_%2B_GLES_2.0-1C1C1C?style=flat-square" alt="Wayland + GLES 2.0" />
  <img src="https://img.shields.io/badge/platforms-ztOS_%7C_Linux_-767676?style=flat-square" alt="Platforms" />
</p>

[Screenshots](#screenshots) · [Installation](#installation) · [Features](#features) · [Build from Source](#building-from-source)

</div>

---

## Screenshots

<!-- Drop your images into assets/screenshots/ (or adjust filenames below) -->
<div align="center">
<table>
  <tr>
    <td align="center" width="33%">
      <img src="Screenshots/Client Home.png" alt="Dynamic Pivot" width="230" /><br />
      <sub><b>Home</b></sub>
    </td>
    <td align="center" width="33%">
      <img src="Screenshots/DMs & Emoji picker.png" alt="Chat, Markdown & Embeds" width="230" /><br />
      <sub><b>DMs & Emoji, Sticker & GIF Picker</b></sub>
    </td>
    <td align="center" width="33%">
      <img src="Screenshots/Server.png" alt="7x5 Emoji, Sticker & GIF Picker" width="230" /><br />
      <sub><b>Server Channel View</b></sub>
    </td>
  </tr>
  <tr>
    <td align="center" width="33%">
      <img src="Screenshots/Server Channel.png" alt="Full-Screen Media Viewer" width="230" /><br />
      <sub><b>Server Chat</b></sub>
    </td>
    <td align="center" width="33%">
      <img src="Screenshots/ImageViewer.png" alt="Profile Card & Invite Embeds" width="230" /><br />
      <sub><b>Full Screen Media Viewer</b></sub>
    </td>
    <td align="center" width="33%">
      <img src="Screenshots/Settings.png" alt="Settings & Fake Nitro" width="230" /><br />
      <sub><b>Settings</b></sub>
    </td>
  </tr>
</table>

<br />
</div>

---

## Installation

### One-Command Install (Any Linux & ztOS)

```sh
curl -fsSL [https://raw.githubusercontent.com/YahiaXR/ZEDCORD/main/install.sh](https://raw.githubusercontent.com/YahiaXR/ZEDCORD/main/install.sh) | sh
```

The installer automatically detects your architecture (`x86_64` or `aarch64`) and operating system:

- **ztOS (`aarch64`):** Installs the native build to `/usr/local/bin/zedcord`, checks required runtime libraries, and registers `ztMETRO` launcher and Live Tile support.
- **Desktop & Mobile Linux (`x86_64` / `aarch64`):** Installs a self-contained portable bundle into `~/.local/share/zedcord-app` with a symlink at `~/.local/bin/zedcord` and a desktop entry — **no `sudo` required**.

### Installer Options

```sh
# Uninstall (preserves account & cache in ~/.config/zedcord)
curl -fsSL [https://raw.githubusercontent.com/YahiaXR/ZEDCORD/main/install.sh](https://raw.githubusercontent.com/YahiaXR/ZEDCORD/main/install.sh) | sh -s -- --uninstall

# Uninstall and wipe all local config/cache data
curl -fsSL [https://raw.githubusercontent.com/YahiaXR/ZEDCORD/main/install.sh](https://raw.githubusercontent.com/YahiaXR/ZEDCORD/main/install.sh) | sh -s -- --uninstall --purge

# Build and install directly from source
curl -fsSL [https://raw.githubusercontent.com/YahiaXR/ZEDCORD/main/install.sh](https://raw.githubusercontent.com/YahiaXR/ZEDCORD/main/install.sh) | sh -s -- --from-source
```

---

## Features

### Windows Phone 8.1 Style
- **Design:** MetroUI receation of discord, similar to original WP 8.1 apps.
- **Animations:** Accurate elegant animations to windows phone, that run smoothly no matter the hardware.
- **Gestures:** Move across the entire client with just basic swipes, no need to stretch your fingers to click on back buttons on top of the display.

### Messaging, Media & Tools
- **Servers & DMs:** Fully functional messaging, ability to reply, send emotes, & more.
- **GIFs, Stickers & Emotes:** Ability to send stickers, emotes and GIFs (also shows your favorite gifs from discord!).
- **Image & Video:** Supports playing back video embeds, and browsing images directly inside the client.
- **Fake Ntiro (Built-in):** Toggleable directly in Settings.
- **QR Code Login:** Sign in securely using Discord's QR code authentication flow.

### Designed For Performance
- **Pure C11 + GLES 2.0:** No Electron, no Chromium, no webviews.
- **Low Memory Consumption:** Idles around < 100MB of ram only.
- **Always Smooth, Always Stutter Free:** Doesn't stutter, doesn't lag, remains performant even with multiple DMs opened at once.

---

## Platform Modes

ZEDCORD detects its runtime environment automatically


---

## Building from Source

### Dependencies

A C11/C++ compiler (`gcc` / `g++`), `make`, `pkg-config`, and development libraries for:
- `wayland-client`, `wayland-protocols`, `egl`, `glesv2`, `xkbcommon`
- `freetype2`, `pangoft2`, `fontconfig`
- `libcurl`, `sqlite3`, `openssl`
- `libavformat`, `libavcodec`, `libavutil`, `libswscale`, `libopus`, `rlottie`

### Compile & Run

```sh
git clone [https://github.com/YahiaXR/ZEDCORD.git](https://github.com/YahiaXR/ZEDCORD.git)
cd ZEDCORD
make -j$(nproc)
./zedcord
```

```sh
./zedcord --version
# ZEDCORD v1.0.0 BETA
```

---

## Inspirations & Credits

ZEDCORD stands on the shoulders of the designs, platforms, and open-source work that inspired and power it:

- **Windows Phone 8.1 & Metro Design Language (Microsoft):** The direct visual and interaction blueprint for ZEDCORD.
- **ztOS, `ztMETRO` & `ZrnMetroCore` (Zerone Laboratories):** The mobile Linux OS and native Metro framework.
- **Vencord (`FakeNitro`):** Inspiration for ZEDCORD's built-in, toggleable Fake Nitro emoji, sticker, etc.
- **CobaltCord:** Major Inspiration for the UI of ZEDCORD.
- **Open-Source Foundation:** Built with Wayland, OpenGL ES 2.0, FFmpeg, `rlottie`, FreeType, Pango, `libcurl`, SQLite, OpenSSL, and `libopus`.


---

## Disclaimer

ZEDCORD is an independent, unofficial third-party Discord client for Linux and ztOS. It is not affiliated with, endorsed by, or connected to Discord Inc. Using third-party clients may violate Discord's Terms of Service, use at your own discretion.

## License

Licensed under the terms of the [LICENSE](LICENSE) file in this repository.
