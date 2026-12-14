# YouTube Music (YTm) for Innioasis Y1

Native C YouTube Music client for the **Innioasis Y1** (`liby1` + static FFmpeg + static OpenSSL 3.2.3), built for Nugget with a YouTube Music TV & Android-inspired interface using **Roboto** (with Korean **Wanted Sans** fallback) and official **Material Symbols Rounded** icons.

## Features

- **Direct InnerTube API (No Proxy)**:
  - Connects directly to YouTube / YouTube Music InnerTube endpoints (`VISIONOS` for full-length `audio/mp4` AAC streaming, `TVHTML5` for authenticated personalized feeds, and `WEB_REMIX` for browse, search, lyrics, and guest discovery).
- **Guest Mode & Account Sign-In**:
  - Works out of the box in Guest mode.
  - **TV Device Code OAuth** (`Settings → Account → Sign In (TV Code)` via `google.com/device`) with automatic token refresh, profile picture + display name, and personalized **Home** (`Recently played`, `Listen again`, `Song mixes`), **Explore**, **Library** (`Liked Music`, `Your Library`, `Playlists`), and **Up Next / Radio**.
  - **`cookies.txt` Import** (`/mnt/sdcard/.ytm/cookies.txt`).
- **Offline Downloads**:
  - Save tracks and cover art to `/mnt/sdcard/.ytm/offline/` for offline playback from **Library → Downloads**.
- **Search & Keyboard**:
  - Dedicated **Top Result**, **Songs**, **Artists**, and **Albums & Playlists** sections.
  - Full Korean (Hangul IME) + English MeUI 4×10 on-screen keyboard.
- **Audio, Hardware & Power Management**:
  - Ported MeUI audio pipeline (`y1_audio` DMA, 80 dB / Q12 volume curve + headphone PGA gain, wake lock, and paced Bluetooth A2DP AAC/SBC streaming).
  - Ported MeUI 3-tier CPU power scaling, smooth backlight fade, and screen-off playback / idle sleep.
  - Optimized 299 MHz-friendly software renderer with dirty-flag frame gating and `memcpy`-accelerated rounded artwork.
  - Launches **ConfigApp** without stopping playback, plus built-in **Shut Down**, Wi-Fi, Bluetooth, Brightness, and Volume settings.

## Controls

- **Global Media Controls (iPod-style across views)**:
  - **Play / Pause**: Toggle playback.
  - **Prev / Skip**: Tap for previous/next track; **hold** to rewind / fast-forward (±10 s). *(Exception: inside the Now Playing Context View, Prev/Skip switches between `UP NEXT`, `LYRICS`, and `ACTIONS`.)*
- **Home / Explore / Library / Search**:
  - **Wheel**: Scroll vertically between shelves (each horizontal carousel is selected as a single element).
  - **Center (Select)**: Enter horizontal carousel scroll; press again to play a track or open a playlist/album. **Long-press Center** on any item to open its Context Menu (`Play Now`, `Play Next`, `Add to Queue`, `Start Radio`, `Save Offline`, `Go to Artist`, `Go to Album`).
  - **Menu**: Exit carousel scroll; press again to open the Top Navigation Pill (`Playing | Home | Explore | Library | Search | Setting`).
- **Now Playing**:
  - **Wheel**: Adjust volume.
  - **Center**: Open Now Playing Context View (`UP NEXT`, `LYRICS`, `ACTIONS`).
  - **Menu**: Open Top Navigation Pill.

## Building & Staging

Requires the Nugget Y1 cross-compilation environment (`liby1`, static FFmpeg, and static OpenSSL):

```bash
make -j$(nproc)
make stage
```

`make stage` outputs the self-contained `.ytm/` bundle (`ytm`, fonts, Material Symbols Rounded SVG icons, CA certificates, `APP_MANIFEST.NUG`, and `APP_ICN.PNG`) to `../!nugget/main/dist/rockbox_sdcard/.ytm/`.

## Testing in QEMU

From the Nugget repository root:

```bash
bash tools/qemu_emu/run_emu.sh ytm
```
