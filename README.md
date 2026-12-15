# DeckRec Pro

> 🌐 [Leer en Español](README.es.md)

Hardware screen & audio recorder, library, editor, and wireless exporter plugin for **Decky Loader** on Steam Deck (SteamOS). Automatically adapts its interface to English or Spanish based on your Steam Deck language.

---

## Recording & Replay

- **Low-impact hardware capture:** Smooth gameplay recording (30, 40, 45, 60, or 90 FPS) at current screen resolution or GPU-upscaled **1080p** (fit, 16:9 crop, or stretch) and **1200p**, with High Quality MP4, Ultra MP4, and Master MKV profiles.
- **Auto-orientation & external displays:** Automatically detects screen rotation for the built-in panel or external HDMI/DisplayPort monitors (with optional manual override).
- **Overlays & audio:** Optional capture of Steam Performance Overlay (FPS, RAM, VRAM, frametime) and cursor, system audio, and microphone mixing with adjustable gain and separate audio tracks.
- **Instant Replay & live bookmarks:** Optional **30, 60, or 120 s** replay buffer (only uses resources while actively started) plus a live **★** button to bookmark key moments mid-game.
- **Configurable shortcuts & Quick Access:** Bind start/stop recording (or save Replay) to **L4, L5, R4, or R5** globally or per game, plus `Ctrl + Shift + F9` on keyboard. Includes a **Quick Access** option to pin DeckRec directly in Steam's `···` sidebar.
- **Flexible storage & recovery:** Save to internal SSD (`~/Videos/DeckRec`), microSD card, or external drives, with automatic recovery for interrupted recordings.

---

## Library, Player & Editing

- **Videos & Images views:** Organized by game with filters (all, current game, compressed, uncompressed), sorting, and an optional animated preview toggle.
- **Fullscreen Steam-style player:** Clean HUD-free fullscreen mode, playback speed (`0.5×`–`2×`), mute, quick jumps (`L1/R1` ±10 s, `L2/R2` ±30 s), `★` bookmark navigation, frame-by-frame stepping while paused (`-1f / +1f`), and instant PNG frame capture.
- **Lossless trim & animated GIFs:** Mark start and end points to save a new clip (or replace the original) instantly without re-encoding, or export short segments (≤ 15 s) as **animated GIFs** into your Images gallery.
- **Image viewer & custom video covers:** Zoomable viewer for PNG snapshots and GIFs, with the option to set any image as a custom thumbnail for any video (and restore the automatic thumbnail from the video menu).
- **Batch actions (`X`) & storage cleanup:** Queue background compression (10-bit H.265, H.264, or quick **Share 25MB** preset), **merge 2+ compatible clips losslessly**, batch export, or batch delete. Includes a **Storage by Game** breakdown at the bottom of the library with 1-click compression for raw clips.

---

## Export

- **Wireless Wi-Fi / LAN transfer:** Share videos, snapshots, and GIFs to your phone or PC via **QR code and PIN** over your local network, individually or as a ZIP, with automatic shutdown once finished.
- **USB / microSD copy:** SHA-256 verified copy to external drives under the `DeckRec` folder, including safe mount and unmount directly from the plugin.

---

## Installation on Steam Deck

### From ZIP (no terminal required)
1. Download `DeckRec-Pro-v4.1.1.zip` from **Releases**.
2. In Gaming Mode, open **Decky → Settings (gear icon) → Developer → Install Plugin from ZIP** and select the downloaded file.

### Building from source
Requires `podman` and `python3` on SteamOS / Linux:
```bash
bash scripts/build_steamdeck.sh
sudo ./install.sh
```

## Multi-GPU systems (eGPU) & kernel requirements

- **eGPU / hybrid graphics.** The engine automatically pins VAAPI, GBM and EGL
  to the render node of the DRM card that owns the active scanout connector
  (resolved via sysfs PCI bus ID), so capturing from an eGPU while the iGPU
  drives the internal panel encodes correctly. You can override the node with
  `DECKREC_RENDER_NODE=/dev/dri/renderD129`.
- **Newer kernels (DRM hardening).** Kernels that zero GEM handles in
  `MODE_GETFB2` for unprivileged clients require `CAP_SYS_ADMIN` for plane
  capture. `install.sh` applies `sudo setcap cap_sys_admin+ep` to
  `bin/deckrec-engine` automatically; if you install the ZIP manually, run
  that `setcap` command yourself or recording will produce black frames.
