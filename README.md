# LittleFriend 📺

A tiny, self-contained bedside and desk TV powered by a Raspberry Pi Zero 2 W. Built for playing preprocessed comfort shows offline with a live translucent touch UI, persistent episode progress, and retro CRT effects.

<!-- Add your hero photo here once committed, e.g.:
![LittleFriend playing Friends](docs/hero.jpg)
-->

## Features

- **Live UI over playing video** — Single-process C++ app rendering directly to KMS/DRM + OpenGL ES 2.0 (no X11, no desktop environment, no window compositor overhead).
- **Multi-show Library & resume tracking** — Browse shows, seasons, and drag-scrollable episode lists with per-episode progress bars and watched indicators. Progress and settings save atomically to ext4 (`~/.littlefriend_state.json`) so sudden unplugs don't lose your spot.
- **Tactile CRT polish** — Power-off tube collapse and power-on warm-up animations synced to the physical switch, procedural GLSL static burst with a Trinitron-style channel stamp on channel flips, optional 80 ms synthesized tuner click/static SFX, soft edge vignette, and optional scanlines.
- **Nightstand-friendly controls** — Software brightness dimming (`20%–100%`), configurable HUD auto-hide, a Sleep Timer with a 15-second fade-out and rewind, optional `Fill 4:3 (Zoom)` (`panscan`), a live clock in Settings, and a safe 2-step shutdown.
- **Offline media pipeline** — `tools/preprocess.py` converts Sonarr-organized libraries into native pre-rotated H.264 + 2-pass loudness-normalized mono AAC with 2-second keyframes for instant seeking and small SD card footprints.

## Origin & Why It Deviated

LittleFriend grew out of Brandon Withrow's [Simpsons TV](https://github.com/buba447/simpsonstv) project. The original unit was built as a gift when my partner left a stressful work-from-home job for a new in-office role—something cozy she could keep on her desk between meetings, and which now lives on her nightstand.

The original Simpsons TV (and my first fork, [friendstv](https://github.com/TheGamble/friendstv)) was great at playing one folder of videos randomly, but living with it for a year surfaced a few gaps: no persistent resume state across power loss, no season/episode navigation, and no clean way to add multiple shows.

An early Python + Pygame + VLC/X11 refactor solved those features on paper, but ran poorly on a 512 MB Pi Zero 2 W because X11 window embedding killed direct video scanout and forced CPU rotation and color conversion. Moving to a single C++ binary with `libmpv`'s OpenGL ES 2.0 render API, Dear ImGui, and offline-preprocessed media eliminated X11 completely and brought back full-speed playback with real translucent controls on top.

## Hardware Overview

Exact switches, pots, speakers, and enclosure choices will vary from build to build, so those parts are left as an exercise for the reader. The core hardware this software targets is:

- **Compute:** Raspberry Pi Zero 2 W
- **Display:** Waveshare 2.8" DPI LCD (`480x640` portrait hardware, Goodix GT911 capacitive touch over I2C, mounted landscape behind a curved bezel)
- **Storage:** microSD card sized for your library (tested with a 16 GB OS partition + 240 GB FAT32 `/video` partition)
- **Audio:** USB sound card/DAC (or Pi PWM audio) connected to a small mono amp/speaker
- **Controls (expected pins):**
  - Latching power switch wired between **BCM GPIO 26** (physical pin 37) and **GND** (physical pin 39) for soft sleep/wake
  - Display backlight toggled on **GPIO 18** via `pinctrl set 18 op dl/dh`
  - Analog potentiometer wired inline with the speaker for hardware volume attenuation

If you're planning a build and want advice on parts, wiring, or enclosure tweaks, feel free to open a GitHub Discussion or issue.

## Controls & Settings

- **Single tap (while playing):** Shows the bottom HUD (title, timestamp, scrub bar, `<< 15`, `Pause`/`Play`, `30 >>`, `Ch -`, `Ch +`, `Library`, and the Settings gear).
- **Library:** Switch shows with `<` / `>`, tap season pills, drag anywhere on either list to scroll, tap an episode to play/resume.
- **Settings (gear icon):** Brightness, HUD auto-hide (`3s / 5s / 8s / Stay`), Sleep Timer (`Off / 15m / 30m / 60m / 90m`), Debug overlay (FPS / frame time / video resolution), `Fill 4:3 (Zoom)`, `Scanlines`, `Vignette`, `Ch SFX`, Rescan Library, Sleep, Safe Shutdown, and Exit.
- **Physical switch:** Pushed in (`lo`) = awake/playing; popped out (`hi`) = CRT collapse, paused, backlight off. If booted with the switch out, playback stays paused with the backlight off.
- **Library long-press (0.5s hold):**
  - **Episode row:** `Play Once (Keep My Spot)`, `Mark Watched`/`Unwatched`, `Mark Prior Episodes Watched`, or `Reset Episode Progress`.
  - **Season pill:** `Mark Season Watched` or `Reset Season Progress` (season pills also show a subtle progress underline).
  - **Show title:** `Jump to First Unwatched` or `Reset Show Progress` (completed shows display a rewatch count like `(2x)` and reset automatically at the end of the final episode).
- **Breadcrumb:** Jumping ahead within a show displays a `Back to SXXEYY` pill at the top of the Library so you never lose your binge spot.
- **Settings → Reset History:** 2-step confirmation to clear all watch progress while keeping display/audio settings intact.

## Initial Install Guide

### 1. Image the SD Card & Prepare `/video`

Flash **Raspberry Pi OS Lite** (Debian Trixie recommended; 64-bit and 32-bit both work) with [Raspberry Pi Imager](https://www.raspberrypi.com/software/). Configure your hostname, username, password, Wi-Fi, and **SSH** during imaging.

Create a separate **FAT32 partition** on the SD card for your media (for example with GParted after flashing, leaving the root `ext4` partition around 16 GB). Keeping media on a separate partition mounted read-only while watch state lives on `ext4` protects your library from corruption on sudden unplugs.

> **Optional boot splash (`/opt/splash.png`):** If you want a custom splash image displayed during early boot before LittleFriend starts, you can place a PNG at `/opt/splash.png` and invoke it with a lightweight framebuffer viewer (such as `fbi` in an early systemd unit) or `plymouth`. Splash setup is not bundled with this repo.

Note: For SD card longevity on unexpected power cuts, use a **High Endurance microSD card** and add `noatime` to your root `/` entry in `/etc/fstab` (stops Linux from writing access timestamps on every read):

```text
PARTUUID=<your-root-partuuid>  /  ext4  defaults,noatime  0  1
```

Feel free to do this in Step 4 when you're mounting the `/video` partition, since you have to edit `/etc/fstab` there anyways.

### 2. Configure Display & Audio

Edit `/boot/firmware/config.txt`:

```bash
sudo nano /boot/firmware/config.txt
```

Replace `dtoverlay=vc4-kms-v3d` with a 128 MB CMA pool (leave `gpu_mem` unset/default so GBM allocates cleanly):

```ini
dtoverlay=vc4-kms-v3d,cma-128
max_framebuffers=2
disable_overscan=1
arm_boost=1
```

Under `[all]`, configure the Waveshare 2.8" DPI display, Goodix touch controller, GPIO 26 pull-up, and audio:

```ini
[all]
dtoverlay=vc4-kms-dpi-2inch8
dtoverlay=waveshare-touch-28dpi
gpio=26=ip,pu
hdmi_ignore_edid_audio=1
dtparam=audio=on
audio_pwm_mode=2
disable_audio_dither=1
```

*(USB audio devices are detected automatically by ALSA. On some panel revisions, `dtoverlay=waveshare-28dpi-3b-4b` is also required if the screen stays blank.)*

Reboot to load the overlays:

```bash
sudo reboot
```

### 3. Install Build Dependencies & Permissions

After SSHing back in:

```bash
sudo apt update && sudo apt upgrade -y
sudo apt install -y \
    build-essential \
    cmake \
    pkg-config \
    git \
    libsdl2-dev \
    libmpv-dev \
    libgles2-mesa-dev \
    nlohmann-json3-dev

# Hardware access (display, GPU, touch, audio, GPIO)
sudo usermod -aG video,render,input,audio,gpio "$USER"

# Allow passwordless shutdown from the Settings menu
echo "$USER ALL=(ALL) NOPASSWD: /bin/systemctl poweroff" | sudo tee /etc/sudoers.d/littlefriend > /dev/null
sudo chmod 440 /etc/sudoers.d/littlefriend
sudo visudo -cf /etc/sudoers.d/littlefriend

# Keep systemd logs in RAM to reduce SD card writes
sudo sed -i 's/^#\?Storage=.*/Storage=volatile/' /etc/systemd/journald.conf
sudo sed -i 's/^#\?RuntimeMaxUse=.*/RuntimeMaxUse=16M/' /etc/systemd/journald.conf
sudo systemctl restart systemd-journald
```

Log out and back in so the new group memberships take effect.

### 4. Mount `/video`

```bash
sudo mkdir -p /video
```

Check your partition device name with `lsblk -f`, then add an entry to `/etc/fstab` (replace `/dev/mmcblk0p3` if yours differs):

```text
/dev/mmcblk0p3  /video  vfat  defaults,ro,nofail  0  0
```

Mount it:

```bash
sudo mount -a
```

*(When adding new shows over SSH, temporarily remount read-write with `sudo mount -o remount,rw /video`, copy your files, then `sudo mount -o remount,ro /video`.)*

### 5. Preprocess Your Media (On a PC)

`tools/preprocess.py` expects a Sonarr-style layout (`<Show>/Season XX/<Show> - S01E05 - Title [tags].mkv`), requires Python 3 and `ffmpeg`/`ffprobe` on `PATH`, and outputs:

- Pre-rotated active-picture H.264 High L4.0 `yuv420p` (`360x640` for 16:9, `480x640` for 4:3, `268x640` for 2.39:1—no baked black bars)
- Balanced 2-pass linear loudness-normalized mono AAC (48 kHz, 96 kbps)
- `2s` keyframe interval and `+faststart` moov atom
- FAT32-safe filenames matching `/video/Friends (1994)/Season 01/Friends - S01E03 - The One with the Thumb - LF.mp4`
- A `library.json` manifest (LittleFriend also falls back to recursive folder scanning if needed)

```bash
# Preview conversions without encoding
python3 tools/preprocess.py ./TV ./out --dry-run

# Test 1 episode first to confirm rotation direction and speaker loudness
python3 tools/preprocess.py ./TV ./out --only "Friends" --sample 1 --thumbs

# Batch encode (default --jobs = cpu_count // 4, paired with -threads 4 per ffmpeg worker)
python3 tools/preprocess.py ./TV ./out --crf 22 --preset medium --jobs 6 --thumbs
```

If your test clip renders upside down, re-run with `--rotate right`. Copy the contents of `./out` to `/video` on the SD card.

### 6. Clone, Build & Test

```bash
cd ~
git clone https://github.com/<your-username>/LittleFriend.git
cd ~/LittleFriend

if [ ! -d third_party/imgui ]; then
    mkdir -p third_party
    git clone --depth 1 https://github.com/ocornut/imgui.git third_party/imgui
fi

# -j2 avoids running out of memory on 512 MB RAM while compiling nlohmann/json
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j2
```

Quick sanity checks:

```bash
# Verify backlight control (should blink off for 1 second)
pinctrl set 18 op dl && sleep 1 && pinctrl set 18 op dh

# Run manually on KMS/DRM (Ctrl+C to exit)
SDL_VIDEODRIVER=kmsdrm ./build/littlefriend /video no
```

### 7. Enable Auto-Start on Boot

```bash
sudo tee /etc/systemd/system/littlefriend.service > /dev/null << EOF
[Unit]
Description=LittleFriend TV
After=local-fs.target sound.target

[Service]
Type=simple
User=$USER
Group=$USER
WorkingDirectory=$HOME/LittleFriend
Environment=SDL_VIDEODRIVER=kmsdrm
Environment=HOME=$HOME
StandardOutput=journal
StandardError=journal
ExecStart=$HOME/LittleFriend/build/littlefriend /video no
Restart=on-failure
RestartSec=2s

[Install]
WantedBy=multi-user.target
EOF

sudo systemctl daemon-reload
sudo systemctl enable --now littlefriend.service
```

Check logs anytime with:

```bash
journalctl -u littlefriend.service -f
```

### 8. Optional Remote Access & Updates

Both run headlessly with zero desktop environment:

- **Raspberry Pi Connect Lite:** `sudo apt install -y rpi-connect-lite && rpi-connect on && rpi-connect signin`
- **Tailscale:** `curl -fsSL https://tailscale.com/install.sh | sh && sudo tailscale up`

Manual updates from GitHub:

```bash
cd ~/LittleFriend
git pull
cmake --build build -j2
sudo systemctl restart littlefriend.service
```

## Notes & Known Quirks

- **Workaround for `mpv` #17217:** On Raspberry Pi Trixie `vc4`/`v3d` Mesa drivers, `libmpv`'s GL renderer can leak `glFenceSync` file descriptors. `src/main.cpp` intentionally returns `nullptr` for `glFenceSync` in `get_proc_address` to prevent this.
- **No media included:** Bring your own legally owned video files.

## Disclosures

- **Hardware & safety:** This project is provided as-is, without warranty of any kind. Your hardware, wiring, soldering, power supply, and enclosure are your own responsibility—please work safely with electronics and test changes carefully. I am not responsible for any damage to hardware, SD cards, data, or property.
- **AI-use disclaimer:** LittleFriend was originally conceived, wired, physically built, and operated by humans, and every change is tested and overseen on real hardware by a human. However, the C++ refactor (`cpp-refactor` → `v1.0`) was heavily piloted with AI assistance, primarily **Gemini Helium**.

## Credits

- **Original concept & build:** [Simpsons TV by Brandon Withrow](https://github.com/buba447/simpsonstv) and the [Waveshare Build Guide](https://withrow.io/simpsons-tv-build-guide-waveshare)
- **Previous iteration:** [friendstv](https://github.com/TheGamble/friendstv)
- **Third-party software & libraries:**
  - [mpv / libmpv](https://mpv.io/) (GPLv2+ / LGPLv2.1+) — video decoding, audio output, `panscan`, and OpenGL ES 2.0 render API
  - [Dear ImGui](https://github.com/ocornut/imgui) (MIT) — translucent HUD, Library browser, and Settings UI
  - [SDL2](https://www.libsdl.org/) (zlib) — KMS/DRM windowing and OpenGL ES 2.0 context
  - [nlohmann/json](https://github.com/nlohmann/json) (MIT) — `library.json` manifest and state persistence
  - [FFmpeg](https://ffmpeg.org/) — offline media preprocessing via `tools/preprocess.py`