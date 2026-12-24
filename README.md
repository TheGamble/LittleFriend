# LittleFriend 📺

A tiny, cozy desk companion TV powered by a Raspberry Pi Zero 2W.

Bootstrap:
```Bash
# 1. Install the JSON single-header package from Trixie apt
sudo apt install -y nlohmann-json3-dev

# 2. Reuse the ImGui checkout from poc/
cd ~/LittleFriend
cp -r poc/third_party ./third_party

# 3. Build
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4

# 4. Stop old service & run directly on KMS/DRM (no X11!)
sudo systemctl stop littlefriend.service 2>/dev/null || true
SDL_VIDEODRIVER=kmsdrm ./build/littlefriend /video no
```
Once everything checks out, enable the service.
```Bash
sudo cp system/littlefriend.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now littlefriend.service
```