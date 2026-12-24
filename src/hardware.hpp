#pragma once

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/gpio.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct TouchEvent {
    float x = 0.0f;
    float y = 0.0f;
    bool down = false;
    bool is_pos_only = false;
};

// Direct evdev reader for Waveshare Goodix GT911 (tracks Slot 0)
class EvdevTouch {
public:
    ~EvdevTouch() { stop(); }

    bool start(bool rotate_left, int ui_w, int ui_h) {
        rotate_left_ = rotate_left;
        ui_w_ = ui_w;
        ui_h_ = ui_h;
        fd_ = find_device();
        if (fd_ < 0) {
            std::printf("[Touch] No touchscreen found; using SDL mouse.\n");
            return false;
        }
        stopping_ = false;
        thread_ = std::thread(&EvdevTouch::run, this);
        return true;
    }

    void stop() {
        stopping_ = true;
        if (thread_.joinable()) thread_.join();
        if (fd_ >= 0) {
            close(fd_);
            fd_ = -1;
        }
    }

    std::vector<TouchEvent> drain() {
        std::lock_guard<std::mutex> lock(mtx_);
        std::vector<TouchEvent> out;
        out.swap(queue_);
        return out;
    }

    bool active() const { return fd_ >= 0; }

private:
    int fd_ = -1;
    bool rotate_left_ = true;
    int ui_w_ = 640, ui_h_ = 480;
    int min_x_ = 0, max_x_ = 639;
    int min_y_ = 0, max_y_ = 479;
    std::atomic<bool> stopping_{false};
    std::thread thread_;
    std::mutex mtx_;
    std::vector<TouchEvent> queue_;

    static std::string to_lower(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    int find_device() {
        DIR* dir = opendir("/dev/input");
        if (!dir) return -1;
        while (dirent* ent = readdir(dir)) {
            if (std::strncmp(ent->d_name, "event", 5) != 0) continue;
            std::string path = std::string("/dev/input/") + ent->d_name;
            int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK);
            if (fd < 0) continue;

            char name[256] = {};
            if (ioctl(fd, EVIOCGNAME(sizeof(name)), name) >= 0) {
                std::string low = to_lower(name);
                if (low.find("goodix") != std::string::npos ||
                    low.find("touch") != std::string::npos) {
                    input_absinfo ax{}, ay{};
                    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) == 0 &&
                        ax.maximum > ax.minimum) {
                        min_x_ = ax.minimum;
                        max_x_ = ax.maximum;
                    } else if (ioctl(fd, EVIOCGABS(ABS_X), &ax) == 0 &&
                               ax.maximum > ax.minimum) {
                        min_x_ = ax.minimum;
                        max_x_ = ax.maximum;
                    }
                    if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) == 0 &&
                        ay.maximum > ay.minimum) {
                        min_y_ = ay.minimum;
                        max_y_ = ay.maximum;
                    } else if (ioctl(fd, EVIOCGABS(ABS_Y), &ay) == 0 &&
                               ay.maximum > ay.minimum) {
                        min_y_ = ay.minimum;
                        max_y_ = ay.maximum;
                    }
                    std::printf("[Touch] %s (%s) X=[%d..%d] Y=[%d..%d]\n",
                                name, path.c_str(), min_x_, max_x_, min_y_, max_y_);
                    closedir(dir);
                    return fd;
                }
            }
            close(fd);
        }
        closedir(dir);
        return -1;
    }

    void map_coords(int raw_x, int raw_y, float& ux, float& uy) const {
        float px = std::clamp(float(raw_x - min_x_) / float(max_x_ - min_x_), 0.0f, 1.0f);
        float py = std::clamp(float(raw_y - min_y_) / float(max_y_ - min_y_), 0.0f, 1.0f);
        if (rotate_left_) {
            // Verified against Goodix GT911 (X=[0..639], Y=[0..479]) + transpose=2
            ux = (1.0f - py) * ui_w_;
            uy = px * ui_h_;
        } else {
            ux = px * ui_w_;
            uy = py * ui_h_;
        }
    }

    void push(const TouchEvent& ev) {
        std::lock_guard<std::mutex> lock(mtx_);
        queue_.push_back(ev);
    }

    void run() {
        int slot = 0;
        bool slot0_down = false;
        bool pending_down = false;
        bool pending_up = false;
        bool pos_dirty = false;
        int raw_x = 0, raw_y = 0;

        input_event ev{};
        pollfd pfd{fd_, POLLIN, 0};

        while (!stopping_) {
            int pr = poll(&pfd, 1, 50);
            if (pr <= 0) continue;

            while (read(fd_, &ev, sizeof(ev)) == sizeof(ev)) {
                if (ev.type == EV_ABS) {
                    if (ev.code == ABS_MT_SLOT) {
                        slot = ev.value;
                    } else if (slot == 0 && ev.code == ABS_MT_TRACKING_ID) {
                        if (ev.value >= 0) {
                            slot0_down = true;
                            pending_down = true;
                        } else {
                            slot0_down = false;
                            pending_up = true;
                        }
                    } else if (slot == 0 &&
                               (ev.code == ABS_MT_POSITION_X || ev.code == ABS_X)) {
                        raw_x = ev.value;
                        pos_dirty = true;
                    } else if (slot == 0 &&
                               (ev.code == ABS_MT_POSITION_Y || ev.code == ABS_Y)) {
                        raw_y = ev.value;
                        pos_dirty = true;
                    }
                } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                    float ux = 0.0f, uy = 0.0f;
                    map_coords(raw_x, raw_y, ux, uy);
                    if (pending_down) {
                        push({ux, uy, true, false});
                        pending_down = false;
                        pos_dirty = false;
                    } else if (pending_up) {
                        push({ux, uy, false, false});
                        pending_up = false;
                        pos_dirty = false;
                    } else if (pos_dirty && slot0_down) {
                        push({ux, uy, true, true});
                        pos_dirty = false;
                    }
                }
            }
        }
    }
};

// Direct Linux GPIO v2 level-sampled button (immune to heavy switch bounce).
// Short press -> pending_short; hold >= hold_ms -> pending_long.
class GpioButton {
public:
    std::atomic<bool> pending_short{false};
    std::atomic<bool> pending_long{false};

    ~GpioButton() { stop(); }

    bool start(unsigned int pin, int hold_ms = 3000, int stable_ms = 40) {
        hold_ms_ = hold_ms;
        // Clamp stable window sensibly even if caller passes a larger value
        stable_ms_ = std::clamp(stable_ms, 20, 60);

        const char* chips[] = {"/dev/gpiochip0", "/dev/gpiochip4"};
        int chip_fd = -1;
        for (const char* path : chips) {
            chip_fd = open(path, O_RDONLY);
            if (chip_fd >= 0) break;
        }
        if (chip_fd < 0) {
            std::printf("[Button] No /dev/gpiochip* accessible; running without GPIO button.\n");
            std::fflush(stdout);
            return false;
        }

        gpio_v2_line_request req{};
        req.offsets[0] = pin;
        req.num_lines = 1;
        std::strncpy(req.consumer, "littlefriend", sizeof(req.consumer) - 1);
        // No edge interrupts: level-polling is completely immune to switch bounce storms
        req.config.flags = GPIO_V2_LINE_FLAG_INPUT |
                           GPIO_V2_LINE_FLAG_BIAS_PULL_UP |
                           GPIO_V2_LINE_FLAG_ACTIVE_LOW;

        if (ioctl(chip_fd, GPIO_V2_GET_LINE_IOCTL, &req) < 0) {
            std::printf("[Button] Could not request GPIO %u: %s\n", pin, std::strerror(errno));
            std::fflush(stdout);
            close(chip_fd);
            return false;
        }
        close(chip_fd);

        line_fd_ = req.fd;
        stopping_ = false;
        std::printf("[Button] Active on GPIO %u (poll, pull-up, %dms settle, %ds hold)\n",
                    pin, stable_ms_, hold_ms_ / 1000);
        std::fflush(stdout);
        thread_ = std::thread(&GpioButton::run, this);
        return true;
    }

    void stop() {
        stopping_ = true;
        if (thread_.joinable()) thread_.join();
        if (line_fd_ >= 0) {
            close(line_fd_);
            line_fd_ = -1;
        }
    }

private:
    int line_fd_ = -1;
    int hold_ms_ = 3000;
    int stable_ms_ = 40;
    std::atomic<bool> stopping_{false};
    std::thread thread_;

    static int64_t now_ms() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    bool read_pressed() const {
        gpio_v2_line_values vals{};
        vals.mask = 1ULL;
        if (ioctl(line_fd_, GPIO_V2_LINE_GET_VALUES_IOCTL, &vals) < 0) {
            return false;
        }
        // ACTIVE_LOW is applied by the kernel -> 1 = shorted to GND (pressed)
        return (vals.bits & 1ULL) != 0;
    }

    void run() {
        constexpr int kPollMs = 10;
        const int required_samples = std::max(2, stable_ms_ / kPollMs);

        bool stable_pressed = read_pressed();
        bool candidate = stable_pressed;
        int candidate_count = 0;

        bool hold_fired = false;
        int64_t pressed_at = stable_pressed ? now_ms() : 0;

        while (!stopping_) {
            std::this_thread::sleep_for(std::chrono::milliseconds(kPollMs));
            bool raw = read_pressed();

            if (raw != stable_pressed) {
                if (raw == candidate) {
                    ++candidate_count;
                } else {
                    candidate = raw;
                    candidate_count = 1;
                }

                if (candidate_count >= required_samples) {
                    stable_pressed = raw;
                    candidate_count = 0;
                    int64_t t = now_ms();

                    if (stable_pressed) {
                        pressed_at = t;
                        hold_fired = false;
                        std::printf("[Button] DOWN\n");
                        std::fflush(stdout);
                    } else {
                        std::printf("[Button] UP (held %lldms)\n",
                                    static_cast<long long>(t - pressed_at));
                        std::fflush(stdout);
                        if (!hold_fired && pressed_at > 0) {
                            pending_short = true;
                        }
                        pressed_at = 0;
                        hold_fired = false;
                    }
                }
            } else {
                candidate = stable_pressed;
                candidate_count = 0;
            }

            if (stable_pressed && !hold_fired && pressed_at > 0 &&
                (now_ms() - pressed_at) >= hold_ms_) {
                hold_fired = true;
                std::printf("[Button] HOLD -> shutdown\n");
                std::fflush(stdout);
                pending_long = true;
            }
        }
    }
};

// Backlight control via pinctrl on GPIO 18 (verified working on this build)
class Backlight {
public:
    static void set_on(bool on, bool is_pi) {
        if (!is_pi) {
            std::printf("[Backlight] %s\n", on ? "ON" : "OFF");
            return;
        }
        const char* cmd = on ? "pinctrl set 18 op dh" : "pinctrl set 18 op dl";
        int rc = std::system(cmd);
        std::printf("[Backlight] %s (rc=%d)\n", on ? "ON" : "OFF", rc);
        std::fflush(stdout);
    }
};