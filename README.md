# LittleFriend 📺

A tiny, cozy desk companion TV powered by a Raspberry Pi Zero 2W.

## Initial Install

### 1. Image the SD Card

In **Raspberry Pi Imager**:
* **Device:** Raspberry Pi Zero 2 W
* **OS:** Raspberry Pi OS Lite (64-bit, or 32-bit if you want ~60 MB extra RAM headroom—both work cleanly)
* **OS Customization:**
  * Set hostname (e.g., `littlefriend`)
  * Create your username and password
  * Configure Wi-Fi credentials and country code
  * Enable **SSH** (password or public key)

Boot the Pi and SSH in:
```bash
ssh <your-user>@littlefriend.local
```

---

### 2. Configure Display & Audio (`/boot/firmware/config.txt`)

Open `/boot/firmware/config.txt`:
```bash
sudo nano /boot/firmware/config.txt
```

1. Ensure the KMS/DRM overlay includes a `128 MB` CMA pool (replace the existing `dtoverlay=vc4-kms-v3d` line):
   ```ini
   dtoverlay=vc4-kms-v3d,cma-128
   max_framebuffers=2
   disable_overscan=1
   arm_boost=1
   ```
   *(Do **not** set a large `gpu_mem=` value with `vc4-kms-v3d`; leave it unset/default.)*

2. Under `[all]`, add the Waveshare 2.8" DPI display, Goodix touch, and audio lines:
   ```ini
   [all]
   dtoverlay=vc4-kms-dpi-2inch8
   dtoverlay=waveshare-touch-28dpi
   hdmi_ignore_edid_audio=1
   dtparam=audio=on
   audio_pwm_mode=2
   disable_audio_dither=1
   ```
   *(USB audio devices are picked up automatically by ALSA. If your specific 2.8" DPI panel stays blank under KMS alone, also include `dtoverlay=waveshare-28dpi-3b-4b`.)*

Reboot to load the display and touch drivers:
```bash
sudo reboot
```

---

### 3. Update OS, Install Build Dependencies & Set Permissions

After reconnecting over SSH:

```bash
# 1. Update system & install C++ build deps (no X11, no Python venv)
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

# 2. Grant hardware access (display, GPU, touch, audio, GPIO)
sudo usermod -aG video,render,input,audio,gpio "$USER"

# 3. Allow passwordless safe shutdown for the GPIO 26 long-press & Settings menu
echo "$USER ALL=(ALL) NOPASSWD: /bin/systemctl poweroff" | sudo tee /etc/sudoers.d/littlefriend > /dev/null
sudo chmod 440 /etc/sudoers.d/littlefriend
sudo visudo -cf /etc/sudoers.d/littlefriend

# 4. Keep systemd logs in RAM (protects SD card from frequent writes / power cuts)
sudo sed -i 's/^#\?Storage=.*/Storage=volatile/' /etc/systemd/journald.conf
sudo sed -i 's/^#\?RuntimeMaxUse=.*/RuntimeMaxUse=16M/' /etc/systemd/journald.conf
sudo systemctl restart systemd-journald
```

Log out and back in (or reboot later before testing) so the new group memberships take effect:
```bash
exit
```
*(SSH back in before Step 4.)*

---

### 4. Set Up Media Storage (`/video`)

Create the mount point:
```bash
sudo mkdir -p /video
```

* **If using a separate FAT32 partition** (e.g., `/dev/mmcblk0p3`):
  Find its UUID/device with `lsblk -f`, then add it to `/etc/fstab` **read-only** (since LittleFriend saves state to `~/.littlefriend_state.json` on ext4, mounting FAT32 `ro` prevents corruption on sudden unplugs):
  ```bash
  sudo nano /etc/fstab
  ```
  Add:
  ```text
  /dev/mmcblk0p3  /video  vfat  defaults,ro,nofail  0  0
  ```
  Then mount it:
  ```bash
  sudo mount -a
  ```
  *(Whenever you want to copy new files onto `/video` over SSH: `sudo mount -o remount,rw /video`, copy files, then `sudo mount -o remount,ro /video`.)*

* **If storing media directly on the root ext4 partition:**
  ```bash
  sudo chown "$USER:$USER" /video
  ```

---

### 5. Clone & Build LittleFriend

```bash
cd ~
git clone https://github.com/<YOUR_USERNAME>/LittleFriend.git
cd ~/LittleFriend

# If on a feature branch, check it out here:
# git checkout <branch-name>

# Clone Dear ImGui (if not already committed/vendored inside the repo)
if [ ! -d third_party/imgui ]; then
    mkdir -p third_party
    git clone --depth 1 https://github.com/ocornut/imgui.git third_party/imgui
fi

# Configure & build (-j2 avoids OOM on 512 MB RAM while compiling nlohmann/json)
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j2
```

Verify the backlight toggle works before launching:
```bash
pinctrl set 18 op dl && sleep 1 && pinctrl set 18 op dh
```

Run a manual live test directly on KMS/DRM (no X11):
```bash
SDL_VIDEODRIVER=kmsdrm ./build/littlefriend /video no
```

Check:
* Video plays upright in landscape with mono audio.
* Tapping opens the translucent bottom HUD flush to the bottom edge.
* Gear icon opens Settings (Brightness, Auto-Hide, Debug Overlay, Rescan, Sleep, Shut Down).
* Short press on GPIO 26 sleeps/wakes the backlight; 3-second hold powers off safely.

Press `Ctrl+C` in SSH to exit the manual test.

---

### 6. Enable Auto-Start on Boot (`systemd`)

Generate the service using your actual username and home directory:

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

Check status and logs:
```bash
journalctl -u littlefriend.service -f
```

*(If `littlefriend` ever fails to claim DRM master at boot, check `systemctl status getty@tty1`—usually SDL2 KMSDRM grabs it fine, and `sudo systemctl disable --now getty@tty1` resolves any contention.)*

---

### 7. Optional Remote Access

Both work headlessly with zero desktop/X11:

* **Raspberry Pi Connect Lite:**
  ```bash
  sudo apt install -y rpi-connect-lite
  rpi-connect on
  rpi-connect signin
  ```
* **Tailscale:**
  ```bash
  curl -fsSL https://tailscale.com/install.sh | sh
  sudo tailscale up
  ```
