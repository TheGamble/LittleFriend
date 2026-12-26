// src/main.cpp
// LittleFriend v1: KMS/DRM + OpenGL ES 2.0 + libmpv + Dear ImGui

#include <GLES2/gl2.h>
#include <SDL.h>
#include <mpv/client.h>
#include <mpv/render_gl.h>
#include <signal.h>
#include <strings.h>

#include <algorithm>
#include <atomic>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

#include "hardware.hpp"
#include "imgui.h"
#include "imgui_impl_opengl3.h"
#include "imgui_impl_sdl2.h"
#include "library.hpp"

static constexpr int UI_W = 640;
static constexpr int UI_H = 480;
static constexpr float SAFE_X = 36.0f;
static constexpr float SAFE_Y = 28.0f;
static constexpr unsigned int GPIO_BUTTON_PIN = 26;

static std::atomic<bool> g_running{true};
static std::atomic<bool> g_mpv_wakeup{false};

static void on_signal(int) { g_running = false; }
static void on_mpv_render_update(void* /*ctx*/) { g_mpv_wakeup = true; }

static void* get_proc_address(void* /*ctx*/, const char* name) {
    // Workaround mpv #17217: glFenceSync FD leak on RPi Trixie vc4/v3d Mesa
    if (std::strcmp(name, "glFenceSync") == 0) return nullptr;
    return SDL_GL_GetProcAddress(name);
}

enum class UIMode { Hidden, HUD, Library, Settings, Sleep, ShuttingDown };

// ---------- GLSL ES 1.00 Textured Quad Blitter ----------

static GLuint compile_shader(GLenum type, const char* src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
        std::fprintf(stderr, "Shader error: %s\n", log);
    }
    return sh;
}

static GLuint create_blit_program(GLint& out_pos, GLint& out_uv, GLint& out_tex) {
    static const char* VS = R"(
        attribute vec2 aPos;
        attribute vec2 aUV;
        varying vec2 vUV;
        void main() { vUV = aUV; gl_Position = vec4(aPos, 0.0, 1.0); }
    )";
    static const char* FS = R"(
        precision mediump float;
        varying vec2 vUV;
        uniform sampler2D uTex;
        void main() { gl_FragColor = texture2D(uTex, vUV); }
    )";
    GLuint vs = compile_shader(GL_VERTEX_SHADER, VS);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, FS);
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    out_pos = glGetAttribLocation(prog, "aPos");
    out_uv = glGetAttribLocation(prog, "aUV");
    out_tex = glGetUniformLocation(prog, "uTex");
    return prog;
}

// Solid dark overlay shader for software nightstand brightness dimming
static GLuint create_dim_program(GLint& out_pos, GLint& out_alpha) {
    static const char* VS = R"(
        attribute vec2 aPos;
        void main() { gl_Position = vec4(aPos, 0.0, 1.0); }
    )";
    static const char* FS = R"(
        precision mediump float;
        uniform float uAlpha;
        void main() { gl_FragColor = vec4(0.0, 0.0, 0.0, uAlpha); }
    )";
    GLuint vs = compile_shader(GL_VERTEX_SHADER, VS);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, FS);
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    out_pos = glGetAttribLocation(prog, "aPos");
    out_alpha = glGetUniformLocation(prog, "uAlpha");
    return prog;
}
enum class CrtAnim { None, PowerOff, PowerOn };
enum class ActionSheet { None, Episode, Season, Show };

static bool hit_rect(ImVec2 pmin, ImVec2 pmax, float x, float y) {
    return x >= pmin.x && x <= pmax.x && y >= pmin.y && y <= pmax.y;
}

static GLuint create_crt_program(GLint& out_pos, GLint& out_uv, GLint& out_sx,
                                 GLint& out_sy, GLint& out_glow, GLint& out_mask) {
    static const char* VS = R"(
        attribute vec2 aPos;
        attribute vec2 aUV;
        varying vec2 vLand;
        void main() {
            // aUV is already mapped to upright landscape [0..1] via quad_vbo
            vLand = aUV * 2.0 - 1.0;
            gl_Position = vec4(aPos, 0.0, 1.0);
        }
    )";
    static const char* FS = R"(
        precision mediump float;
        varying vec2 vLand;
        uniform float uScaleX;
        uniform float uScaleY;
        uniform float uGlow;
        uniform float uMaskAlpha;
        void main() {
            vec2 d = abs(vLand);
            float mx = smoothstep(uScaleX - 0.012, uScaleX + 0.016, d.x);
            float my = smoothstep(uScaleY - 0.012, uScaleY + 0.016, d.y);
            float outside = max(mx, my);

            // Avoid pow(0.0, ...) (undefined in GLSL ES 1.00 on VideoCore IV)
            float nx = d.x / max(uScaleX, 0.012);
            float ny = d.y / max(uScaleY, 0.012);
            float nx2 = nx * nx;
            float ny2 = ny * ny;
            float bx = exp(-nx2 * nx2);
            float by = exp(-ny2 * 1.8);
            float halo = exp(-(ny2 * 0.35 + nx2 * 0.55));
            float beam = clamp(bx * by + halo * 0.38, 0.0, 1.0) * uGlow;

            vec3 col = mix(vec3(0.0), vec3(0.90, 0.96, 1.0), beam);
            float alpha = clamp(max(outside * uMaskAlpha, beam), 0.0, 1.0);
            gl_FragColor = vec4(col, alpha);
        }
    )";
    GLuint vs = compile_shader(GL_VERTEX_SHADER, VS);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, FS);
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    out_pos = glGetAttribLocation(prog, "aPos");
    out_uv = glGetAttribLocation(prog, "aUV");
    out_sx = glGetUniformLocation(prog, "uScaleX");
    out_sy = glGetUniformLocation(prog, "uScaleY");
    out_glow = glGetUniformLocation(prog, "uGlow");
    out_mask = glGetUniformLocation(prog, "uMaskAlpha");
    return prog;
}

static GLuint create_static_program(GLint& out_pos, GLint& out_uv,
                                    GLint& out_time, GLint& out_intensity) {
    static const char* VS = R"(
        attribute vec2 aPos;
        attribute vec2 aUV;
        varying vec2 vLand;
        void main() {
            vLand = aUV * 2.0 - 1.0;
            gl_Position = vec4(aPos, 0.0, 1.0);
        }
    )";
    static const char* FS = R"(
        precision mediump float;
        varying vec2 vLand;
        uniform float uTime;       // wrapped 0..10 to preserve mediump precision
        uniform float uIntensity;  // 0..1 fade envelope

        // sin()-free hash: avoids precision striping on VideoCore IV mediump
        float hash(vec2 p) {
            p = fract(p * vec2(0.1031, 0.1030));
            p += dot(p, p.yx + 33.33);
            return fract((p.x + p.y) * p.x);
        }

        void main() {
            vec2 uv = vLand * 0.5 + 0.5;
            // Chunky analog CRT grain cells
            vec2 cell = floor(uv * vec2(160.0, 120.0));
            float n = hash(cell + vec2(uTime * 17.3, uTime * 31.7));

            // Subtle horizontal line tearing + faint rolling dark sync bar
            float lineNoise = hash(vec2(floor(uv.y * 90.0), uTime * 23.0));
            float syncY = fract(uTime * 2.2);
            float syncBar = smoothstep(0.08, 0.0, abs(uv.y - syncY));

            float snow = mix(n, lineNoise, 0.25) * (1.0 - syncBar * 0.65);
            // Slight cool CRT tube tint + raised floor so snow looks lively
            float luma = 0.08 + snow * 0.88;
            vec3 col = vec3(luma * 0.90, luma * 0.94, luma);

            gl_FragColor = vec4(col, uIntensity);
        }
    )";
    GLuint vs = compile_shader(GL_VERTEX_SHADER, VS);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, FS);
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    out_pos = glGetAttribLocation(prog, "aPos");
    out_uv = glGetAttribLocation(prog, "aUV");
    out_time = glGetUniformLocation(prog, "uTime");
    out_intensity = glGetUniformLocation(prog, "uIntensity");
    return prog;
}

static GLuint create_polish_program(GLint& out_pos, GLint& out_uv,
                                    GLint& out_scan, GLint& out_vig) {
    static const char* VS = R"(
        attribute vec2 aPos;
        attribute vec2 aUV;
        varying vec2 vLand;
        void main() {
            vLand = aUV * 2.0 - 1.0;
            gl_Position = vec4(aPos, 0.0, 1.0);
        }
    )";
    static const char* FS = R"(
        #ifdef GL_FRAGMENT_PRECISION_HIGH
        precision highp float;
        #else
        precision mediump float;
        #endif
        varying vec2 vLand;
        uniform float uScanlines;  // 0.0 = off, ~0.22 = visible strength
        uniform float uVignette;   // 0.0 = off, ~0.42 = soft bezel blend

        void main() {
            vec2 uv = vLand * 0.5 + 0.5;

            // Coarser 120-line CRT raster (visible on a 2.8" 285 PPI panel)
            float line = abs(fract(uv.y * 120.0) - 0.5) * 2.0;
            float scan = smoothstep(0.45, 0.90, line) * uScanlines;

            // Soft oval corner darkening (no pow() for VideoCore IV safety)
            vec2 d = vLand * vec2(0.95, 1.02);
            float r2 = dot(d, d);
            float vig = smoothstep(0.55, 1.55, r2) * uVignette;

            float alpha = clamp(scan + vig, 0.0, 0.65);
            gl_FragColor = vec4(0.0, 0.0, 0.0, alpha);
        }
    )";
    GLuint vs = compile_shader(GL_VERTEX_SHADER, VS);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, FS);
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    out_pos = glGetAttribLocation(prog, "aPos");
    out_uv = glGetAttribLocation(prog, "aUV");
    out_scan = glGetUniformLocation(prog, "uScanlines");
    out_vig = glGetUniformLocation(prog, "uVignette");
    return prog;
}

static void fmt_time(double sec, char* buf, size_t len) {
    if (sec < 0) sec = 0;
    int s = static_cast<int>(sec);
    if (s >= 3600) {
        std::snprintf(buf, len, "%d:%02d:%02d", s / 3600, (s % 3600) / 60, s % 60);
    } else {
        std::snprintf(buf, len, "%02d:%02d", s / 60, s % 60);
    }
}

static void fmt_clock(char* buf, size_t len) {
    std::time_t t = std::time(nullptr);
    std::tm* lt = std::localtime(&t);
    if (!lt) {
        buf[0] = '\0';
        return;
    }
    int hr = lt->tm_hour;
    const char* ampm = (hr >= 12) ? "PM" : "AM";
    hr = hr % 12;
    if (hr == 0) hr = 12;
    std::snprintf(buf, len, "%d:%02d %s", hr, lt->tm_min, ampm);
}

static void draw_gear_icon(ImDrawList* dl, ImVec2 center, float r, ImU32 col) {
    const int teeth = 8;
    const float tooth_len = r * 0.38f;
    const float tooth_w = r * 0.34f;
    for (int i = 0; i < teeth; ++i) {
        float ang = i * (2.0f * 3.1415926f / teeth);
        float ca = std::cos(ang), sa = std::sin(ang);
        ImVec2 p1(center.x + ca * (r - 1.0f), center.y + sa * (r - 1.0f));
        ImVec2 p2(center.x + ca * (r + tooth_len), center.y + sa * (r + tooth_len));
        dl->AddLine(p1, p2, col, tooth_w);
    }
    dl->AddCircle(center, r * 0.72f, col, 20, r * 0.42f);
}

static std::string default_state_path() {
    const char* home = std::getenv("HOME");
    return std::string(home ? home : ".") + "/.littlefriend_state.json";
}

// ---------- App State ----------

struct App {
    Library lib;
    StateStore state;
    mpv_handle* mpv = nullptr;
    mpv_render_context* mpv_gl = nullptr;
    bool is_pi = false;

    int cur_show = 0;
    int cur_season = 0;
    int cur_ep = 0;

    int browse_show = 0;
    int browse_season = 0;
    bool scroll_to_active = false;

    bool play_once_active = false;
    bool confirm_reset_history = false;

    ActionSheet sheet = ActionSheet::None;
    int sheet_show = 0;
    int sheet_season = 0;
    int sheet_ep = 0;

    UIMode mode = UIMode::HUD;
    UIMode pre_sleep_mode = UIMode::Hidden;
    float hud_hide_at = 0.0f;
    bool confirm_shutdown = false;
    bool do_poweroff_on_exit = false;
    float shutdown_at = 0.0f;

    // CRT collapse / warm-up animation state
    CrtAnim crt_anim = CrtAnim::None;
    float crt_start = 0.0f;
    bool pending_backlight_on = false;

    // Channel flip static burst & Trinitron stamp state
    bool static_active = false;
    float static_start = 0.0f;
    bool static_file_loaded = false;
    bool static_frame_ready = false;
    float static_fade_start = -1.0f;
    float ch_stamp_until = 0.0f;
    float ch_stamp_start = 0.0f;

    // Wake resume pill state
    bool pending_resume_pill = false;
    float resume_pill_until = 0.0f;

    // Nightstand sleep timer state
    float sleep_timer_end = 0.0f;   // 0.0f = off
    float sleep_dim_mult = 1.0f;    // fades 1.0 -> 0.0 over final 15s

    double cur_time = 0.0;
    double duration = 0.0;
    int is_paused = 0;
    int vid_w = 0, vid_h = 0;

    ChannelSfx sfx;

    bool has_media() const { return !lib.shows.empty(); }

    const Episode* current_ep() const {
        if (!has_media()) return nullptr;
        if (cur_show < 0 || cur_show >= static_cast<int>(lib.shows.size())) return nullptr;
        const auto& sh = lib.shows[cur_show];
        if (cur_season < 0 || cur_season >= static_cast<int>(sh.seasons.size())) return nullptr;
        const auto& se = sh.seasons[cur_season];
        if (cur_ep < 0 || cur_ep >= static_cast<int>(se.episodes.size())) return nullptr;
        return &se.episodes[cur_ep];
    }

    void apply_zoom() {
        double ps = state.fill_4x3 ? 1.0 : 0.0;
        int rc = mpv_set_property(mpv, "panscan", MPV_FORMAT_DOUBLE, &ps);
        std::printf("[Zoom] panscan=%.1f (rc=%d)\n", ps, rc);
    }

    void save_now(bool mark_watched = false) {
        if (!play_once_active) {
            if (const Episode* ep = current_ep()) {
                state.update_episode(ep->show_key, ep->rel_path, cur_time, duration, mark_watched);
            }
        }
        state.save();
    }

    void play_index(int sh_idx, int se_idx, int ep_idx,
                    double start_sec = 0.0, bool start_paused = false,
                    bool play_once = false, bool record_breadcrumb = false) {
        if (!has_media()) return;
        sh_idx = std::clamp(sh_idx, 0, static_cast<int>(lib.shows.size()) - 1);
        const auto& sh = lib.shows[sh_idx];
        se_idx = std::clamp(se_idx, 0, static_cast<int>(sh.seasons.size()) - 1);
        const auto& se = sh.seasons[se_idx];
        ep_idx = std::clamp(ep_idx, 0, static_cast<int>(se.episodes.size()) - 1);

        // Record "Back to S02E04" breadcrumb when jumping far within the same show
        if (record_breadcrumb && !play_once && !play_once_active) {
            auto rit = state.show_resume.find(sh.key);
            if (rit != state.show_resume.end()) {
                int os = 0, ose = 0, oep = 0;
                if (lib.find_episode(rit->second.rel_path, os, ose, oep) && os == sh_idx) {
                    bool far_jump = (ose != se_idx) || (std::abs(oep - ep_idx) > 2);
                    if (far_jump) {
                        state.prev_resume[sh.key] = rit->second;
                    }
                }
            }
        }

        cur_show = sh_idx;
        cur_season = se_idx;
        cur_ep = ep_idx;
        browse_show = sh_idx;
        browse_season = se_idx;
        play_once_active = play_once;

        const Episode& ep = se.episodes[ep_idx];
        cur_time = start_sec;
        duration = ep.duration_sec;
        is_paused = start_paused ? 1 : 0;

        mpv_set_property(mpv, "pause", MPV_FORMAT_FLAG, &is_paused);

        if (start_sec > 1.0) {
            std::string opt = "start=" + std::to_string(start_sec);
            const char* cmd[] = {"loadfile", ep.full_path.c_str(), "replace", "0", opt.c_str(), nullptr};
            mpv_command(mpv, cmd);
        } else {
            const char* cmd[] = {"loadfile", ep.full_path.c_str(), "replace", nullptr};
            mpv_command(mpv, cmd);
        }

        if (!play_once) {
            state.update_episode(ep.show_key, ep.rel_path, start_sec, ep.duration_sec, false);
        }
        state.save();
        std::printf("[Play] %s S%02dE%02d - %s (start=%.1fs%s%s)\n",
                    ep.show_title.c_str(), ep.season, ep.episode, ep.title.c_str(),
                    start_sec, start_paused ? ", paused" : "",
                    play_once ? ", once" : "");
    }

    void restore_last(bool start_paused = false) {
        if (!has_media()) return;
        int sh_i = lib.find_show(state.last_show_key);
        if (sh_i < 0) sh_i = 0;

        auto it = state.show_resume.find(lib.shows[sh_i].key);
        if (it != state.show_resume.end()) {
            int s = 0, se = 0, e = 0;
            if (lib.find_episode(it->second.rel_path, s, se, e)) {
                play_index(s, se, e, it->second.pos_sec, start_paused);
                return;
            }
        }
        play_index(sh_i, 0, 0, 0.0, start_paused);
    }

    void switch_channel(int dir, float now) {
        if (lib.shows.size() <= 1) return;
        save_now(false);
        int n = static_cast<int>(lib.shows.size());
        int next_sh = (cur_show + dir + n) % n;

        static_active = true;
        static_start = now;
        static_file_loaded = false;
        static_frame_ready = false;
        static_fade_start = -1.0f;
        ch_stamp_start = now;
        ch_stamp_until = now + 2.6f;

        if (state.channel_sfx) sfx.play();

        auto it = state.show_resume.find(lib.shows[next_sh].key);
        if (it != state.show_resume.end()) {
            int s = 0, se = 0, e = 0;
            if (lib.find_episode(it->second.rel_path, s, se, e)) {
                play_index(s, se, e, it->second.pos_sec);
                return;
            }
        }
        play_index(next_sh, 0, 0, 0.0);
    }

    void advance_episode(bool mark_current_watched) {
        if (!has_media()) return;

        // Finishing a one-off "Play Once" episode returns right back to your saved spot
        if (play_once_active) {
            play_once_active = false;
            auto it = state.show_resume.find(lib.shows[cur_show].key);
            if (it != state.show_resume.end()) {
                int s = 0, se = 0, e = 0;
                if (lib.find_episode(it->second.rel_path, s, se, e)) {
                    play_index(s, se, e, it->second.pos_sec);
                    return;
                }
            }
            play_index(cur_show, 0, 0, 0.0);
            return;
        }

        if (mark_current_watched) save_now(true);

        const auto& sh = lib.shows[cur_show];
        const auto& se = sh.seasons[cur_season];
        if (cur_ep + 1 < static_cast<int>(se.episodes.size())) {
            play_index(cur_show, cur_season, cur_ep + 1, 0.0);
        } else if (cur_season + 1 < static_cast<int>(sh.seasons.size())) {
            play_index(cur_show, cur_season + 1, 0, 0.0);
        } else {
            // Finished the entire show: bump rewatch counter, clear watched flags, restart S01E01
            state.times_completed[sh.key] += 1;
            state.reset_show(sh, true);
            play_index(cur_show, 0, 0, 0.0);
            std::printf("[Library] Completed %s (%dx) -> starting fresh rewatch\n",
                        sh.title.c_str(), state.times_completed[sh.key]);
        }
    }

    void reset_hud_timer(float now) {
        if (state.hud_timeout_sec > 0) {
            hud_hide_at = now + static_cast<float>(state.hud_timeout_sec);
        }
    }

    void enter_sleep(float now, double rewind_sec = 0.0) {
        if (mode == UIMode::Sleep || mode == UIMode::ShuttingDown ||
            crt_anim == CrtAnim::PowerOff) return;
        sleep_timer_end = 0.0f;
        sleep_dim_mult = 1.0f;
        if (rewind_sec > 0.0) {
            cur_time = std::max(0.0, cur_time - rewind_sec);
        }
        save_now(false);
        pending_backlight_on = false;
        crt_anim = CrtAnim::PowerOff;
        crt_start = now;
        std::printf("[Power] CRT collapse -> sleep (rewind=%.0fs)\n", rewind_sec);
    }

    void finish_sleep() {
        int p = 1;
        mpv_set_property(mpv, "pause", MPV_FORMAT_FLAG, &p);
        is_paused = 1;
        crt_anim = CrtAnim::None;
        mode = UIMode::Sleep;
        Backlight::set_on(false, is_pi);
        std::printf("[Power] Sleep ON\n");
    }

    void wake_from_sleep(float now) {
        if (mode != UIMode::Sleep && crt_anim != CrtAnim::PowerOff) return;
        mode = UIMode::Hidden;
        // Keep mpv paused through the warm-up; unpause when PowerOn finishes
        int p = 1;
        mpv_set_property(mpv, "pause", MPV_FORMAT_FLAG, &p);
        is_paused = 1;
        crt_anim = CrtAnim::PowerOn;
        crt_start = now;
        pending_backlight_on = true;
        pending_resume_pill = (cur_time > 5.0);
        std::printf("[Power] CRT warm-up -> wake\n");
    }

    void trigger_shutdown(float now) {
        save_now(false);
        crt_anim = CrtAnim::PowerOff;
        crt_start = now;
        mode = UIMode::ShuttingDown;
        shutdown_at = now + 0.35f;
        do_poweroff_on_exit = is_pi;
        std::printf("[Power] Safe shutdown initiated\n");
    }
};

// ---------- Main ----------

int main(int argc, char** argv) {
    // Line-buffer stdout so every printf appears in journalctl immediately
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::setvbuf(stderr, nullptr, _IOLBF, 0);
    
    std::string media_root = (argc >= 2) ? argv[1] : "/video";
    const char* hwdec_mode = (argc >= 3) ? argv[2] : "no";

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    std::setlocale(LC_NUMERIC, "C");

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) != 0) {
        std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    const char* driver = SDL_GetCurrentVideoDriver();
    const bool is_kmsdrm = driver && strcasecmp(driver, "kmsdrm") == 0;
    std::printf("[SDL] Driver: %s | Media: %s\n", driver ? driver : "?", media_root.c_str());

    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);

    Uint32 win_flags = SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN;
    if (is_kmsdrm) win_flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;

    SDL_Window* window = SDL_CreateWindow(
        "LittleFriend", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        UI_W, UI_H, win_flags);
    if (!window) {
        std::fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    SDL_GLContext gl_ctx = SDL_GL_CreateContext(window);
    if (!gl_ctx) {
        std::fprintf(stderr, "SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 1;
    }
    SDL_GL_SetSwapInterval(1);

    int fb_w = 0, fb_h = 0;
    SDL_GL_GetDrawableSize(window, &fb_w, &fb_h);
    const bool portrait_panel = (fb_w < fb_h);
    if (is_kmsdrm) SDL_ShowCursor(SDL_DISABLE);
    std::printf("[GL] %s | %dx%d | %s\n",
                reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
                fb_w, fb_h, portrait_panel ? "PORTRAIT (90 CCW)" : "LANDSCAPE");

    // Offscreen 640x480 landscape RGBA FBO for Dear ImGui
    GLuint ui_tex = 0, ui_fbo = 0;
    glGenTextures(1, &ui_tex);
    glBindTexture(GL_TEXTURE_2D, ui_tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, UI_W, UI_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    glGenFramebuffers(1, &ui_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, ui_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ui_tex, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    GLint loc_pos = -1, loc_uv = -1, loc_tex = -1;
    GLuint blit_prog = create_blit_program(loc_pos, loc_uv, loc_tex);
    GLint dim_pos = -1, dim_alpha = -1;
    GLuint dim_prog = create_dim_program(dim_pos, dim_alpha);
    GLint crt_pos = -1, crt_uv = -1, crt_sx = -1, crt_sy = -1, crt_glow = -1, crt_mask = -1;
    GLuint crt_prog = create_crt_program(crt_pos, crt_uv, crt_sx, crt_sy, crt_glow, crt_mask);
    GLint st_pos = -1, st_uv = -1, st_time = -1, st_int = -1;
    GLuint static_prog = create_static_program(st_pos, st_uv, st_time, st_int);
    GLint pol_pos = -1, pol_uv = -1, pol_scan = -1, pol_vig = -1;
    GLuint polish_prog = create_polish_program(pol_pos, pol_uv, pol_scan, pol_vig);

    static const GLfloat QUAD_UPRIGHT[16] = {
        -1.0f, -1.0f, 0.0f, 0.0f,
         1.0f, -1.0f, 1.0f, 0.0f,
        -1.0f,  1.0f, 0.0f, 1.0f,
         1.0f,  1.0f, 1.0f, 1.0f,
    };
    static const GLfloat QUAD_ROT_LEFT[16] = {
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f, -1.0f, 0.0f, 0.0f,
        -1.0f,  1.0f, 1.0f, 1.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
    };
    GLuint quad_vbo = 0;
    glGenBuffers(1, &quad_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(QUAD_UPRIGHT),
                 portrait_panel ? QUAD_ROT_LEFT : QUAD_UPRIGHT, GL_STATIC_DRAW);

    // Dear ImGui setup (warm amber CRT theme)
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.FontGlobalScale = 1.40f;

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 12.0f;
    style.ChildRounding = 10.0f;
    style.FrameRounding = 8.0f;
    style.GrabRounding = 6.0f;
    style.ScrollbarRounding = 8.0f;
    style.ScrollbarSize = 8.0f;
    style.WindowPadding = ImVec2(14.0f, 12.0f);
    style.ItemSpacing = ImVec2(8.0f, 8.0f);

    const ImVec4 COL_AMBER(0.84f, 0.42f, 0.10f, 1.00f);
    const ImVec4 COL_AMBER_HI(0.93f, 0.50f, 0.16f, 1.00f);
    const ImVec4 COL_DARK_TXT(0.06f, 0.06f, 0.08f, 1.00f);

    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.07f, 0.08f, 0.11f, 0.88f);
    style.Colors[ImGuiCol_ChildBg] = ImVec4(0.10f, 0.11f, 0.15f, 0.72f);
    style.Colors[ImGuiCol_Button] = ImVec4(0.19f, 0.22f, 0.29f, 0.96f);
    style.Colors[ImGuiCol_ButtonHovered] = ImVec4(0.26f, 0.30f, 0.39f, 1.00f);
    style.Colors[ImGuiCol_ButtonActive] = COL_AMBER;
    style.Colors[ImGuiCol_FrameBg] = ImVec4(0.17f, 0.20f, 0.26f, 0.95f);
    style.Colors[ImGuiCol_FrameBgHovered] = ImVec4(0.23f, 0.27f, 0.35f, 1.00f);
    style.Colors[ImGuiCol_FrameBgActive] = ImVec4(0.27f, 0.31f, 0.40f, 1.00f);
    style.Colors[ImGuiCol_SliderGrab] = COL_AMBER;
    style.Colors[ImGuiCol_SliderGrabActive] = COL_AMBER_HI;
    style.Colors[ImGuiCol_CheckMark] = COL_AMBER;
    style.Colors[ImGuiCol_Border] = ImVec4(1.0f, 1.0f, 1.0f, 0.12f);

    ImGui_ImplSDL2_InitForOpenGL(window, gl_ctx);
    ImGui_ImplOpenGL3_Init("#version 100");

    // libmpv setup
    App app;
    app.is_pi = is_kmsdrm;
    app.state.load(default_state_path());
    app.lib.load(media_root);

    app.mpv = mpv_create();
    if (!app.mpv) {
        std::fprintf(stderr, "mpv_create failed\n");
        return 1;
    }
    mpv_set_option_string(app.mpv, "vo", "libmpv");
    mpv_set_option_string(app.mpv, "ao", "alsa");
    mpv_set_option_string(app.mpv, "audio-channels", "mono");
    mpv_set_option_string(app.mpv, "gpu-dumb-mode", "yes");
    mpv_set_option_string(app.mpv, "hwdec", hwdec_mode);
    mpv_set_option_string(app.mpv, "osd-level", "0");
    mpv_set_option_string(app.mpv, "keep-open", "no");
    mpv_set_option_string(app.mpv, "msg-level", "all=warn");
    mpv_set_option_string(app.mpv, "panscan", app.state.fill_4x3 ? "1.0" : "0.0");

    if (mpv_initialize(app.mpv) < 0) {
        std::fprintf(stderr, "mpv_initialize failed\n");
        return 1;
    }

    mpv_opengl_init_params gl_init_params{get_proc_address, nullptr};
    mpv_render_param create_params[] = {
        {MPV_RENDER_PARAM_API_TYPE, const_cast<char*>(MPV_RENDER_API_TYPE_OPENGL)},
        {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &gl_init_params},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    };
    if (mpv_render_context_create(&app.mpv_gl, app.mpv, create_params) < 0) {
        std::fprintf(stderr, "mpv_render_context_create failed\n");
        return 1;
    }
    mpv_render_context_set_update_callback(app.mpv_gl, on_mpv_render_update, nullptr);

    // Ensure backlight is ON at boot
    Backlight::set_on(true, app.is_pi);
    app.sfx.init(app.is_pi);

    // Hardware inputs
    EvdevTouch touch;
    touch.start(portrait_panel, UI_W, UI_H);

    GpioButton button;
    if (app.is_pi) {
        button.start(GPIO_BUTTON_PIN, 40);
    }

    float now = SDL_GetTicks() / 1000.0f;
    const bool boot_off = button.active() && !button.is_on.load();
    Backlight::set_on(!boot_off, app.is_pi);
    // Always start paused so cold-boot warm-up finishes before playback kicks in
    app.restore_last(true);
    if (boot_off) {
        Backlight::set_on(false, app.is_pi);
        app.mode = UIMode::Sleep;
    } else {
        app.mode = app.has_media() ? UIMode::Hidden : UIMode::Library;
        app.crt_anim = CrtAnim::PowerOn;
        app.crt_start = now;
        app.pending_backlight_on = true;
        app.pending_resume_pill = (app.cur_time > 5.0);
    }
    app.mode = boot_off ? UIMode::Sleep : (app.has_media() ? UIMode::Hidden : UIMode::Library);

    // If no media exists, open Settings/empty state so user sees feedback
    if (!app.has_media()) {
        app.mode = UIMode::Library;
    }

    float last_poll_sec = -1.0f;
    float last_save_sec = now;
    float last_frame_sec = now;
    float smooth_fps = 24.0f;
    bool ui_was_hidden = true;

    bool prev_down = false;
    bool wake_tap_consumed = false;
    bool drag_active = false;
    float drag_start_y = 0.0f;
    float drag_last_y = 0.0f;
    float scroll_dy = 0.0f;

    float touch_down_at = 0.0f;
    float touch_hold_x = 0.0f, touch_hold_y = 0.0f;
    bool touch_held = false;
    bool long_press_fired = false;
    bool pending_long_press = false;
    float lp_x = 0.0f, lp_y = 0.0f;

    while (g_running) {
        now = SDL_GetTicks() / 1000.0f;
        float dt = std::clamp(now - last_frame_sec, 0.001f, 0.25f);
        last_frame_sec = now;
        float inst_fps = 1.0f / dt;
        smooth_fps = smooth_fps * 0.90f + inst_fps * 0.10f;

        // 1. Hardware latching switch (handled on main thread)
        if (button.pending_change.exchange(false)) {
            if (app.mode != UIMode::ShuttingDown) {
                if (button.is_on.load()) {
                    app.wake_from_sleep(now);
                } else {
                    app.enter_sleep(now);
                }
            }
        }

        // Handle delayed clean shutdown screen
        if (app.mode == UIMode::ShuttingDown && now >= app.shutdown_at) {
            g_running = false;
        }

        // 2. SDL events (quit, desktop keys, and mouse if no evdev touch)
        SDL_Event sev;
        while (SDL_PollEvent(&sev)) {
            if (sev.type == SDL_QUIT) {
                g_running = false;
            } else if (sev.type == SDL_KEYDOWN) {
                if (sev.key.keysym.sym == SDLK_ESCAPE) {
                    if (app.mode == UIMode::Library || app.mode == UIMode::Settings) {
                        app.mode = UIMode::HUD;
                        app.confirm_shutdown = false;
                        app.reset_hud_timer(now);
                    } else {
                        g_running = false;
                    }
                } else if (sev.key.keysym.sym == SDLK_SPACE) {
                    if (app.mode == UIMode::Sleep) app.wake_from_sleep(now);
                    else app.enter_sleep(now);
                } else if (sev.key.keysym.sym == SDLK_p) {
                    const char* cmd[] = {"cycle", "pause", nullptr};
                    mpv_command_async(app.mpv, 0, cmd);
                }
            }
            if (!touch.active() && app.mode != UIMode::Sleep && app.mode != UIMode::ShuttingDown) {
                ImGui_ImplSDL2_ProcessEvent(&sev);
                if (sev.type == SDL_MOUSEBUTTONDOWN) {
                    if (app.mode == UIMode::Hidden) {
                        app.mode = UIMode::HUD;
                        app.reset_hud_timer(now);
                    } else if (app.mode == UIMode::HUD) {
                        app.reset_hud_timer(now);
                    }
                }
            }
        }

        // 3. Evdev touch events (disabled during Sleep so wiping glass won't wake TV)
        scroll_dy = 0.0f;
        if (touch.active()) {
            for (const auto& te : touch.drain()) {
                if (app.mode == UIMode::Sleep || app.mode == UIMode::ShuttingDown) continue;

                if (!te.is_pos_only) {
                    if (te.down && !prev_down) {
                        drag_start_y = te.y;
                        drag_last_y = te.y;
                        drag_active = false;

                        touch_down_at = now;
                        touch_hold_x = te.x;
                        touch_hold_y = te.y;
                        touch_held = (app.mode == UIMode::Library && app.sheet == ActionSheet::None);
                        long_press_fired = false;

                        io.AddMousePosEvent(te.x, te.y);

                        if (app.mode == UIMode::Hidden) {
                            app.mode = UIMode::HUD;
                            app.reset_hud_timer(now);
                            wake_tap_consumed = true;
                        } else {
                            wake_tap_consumed = false;
                            if (app.mode == UIMode::HUD) app.reset_hud_timer(now);
                            io.AddMouseButtonEvent(0, true);
                        }
                    } else if (!te.down && prev_down) {
                        touch_held = false;
                        if (drag_active) {
                            // Release off-screen so ImGui resets active button without clicking it
                            io.AddMousePosEvent(-10000.0f, -10000.0f);
                            io.AddMouseButtonEvent(0, false);
                        } else if (!wake_tap_consumed && !long_press_fired) {
                            // Long-press already released off-screen when the sheet opened
                            io.AddMousePosEvent(te.x, te.y);
                            io.AddMouseButtonEvent(0, false);
                        }
                        wake_tap_consumed = false;
                        drag_active = false;
                        long_press_fired = false;
                    }
                    prev_down = te.down;
                } else if (prev_down) {
                    float dy = te.y - drag_last_y;
                    drag_last_y = te.y;
                    if (!drag_active && std::fabs(te.y - drag_start_y) > 12.0f) {
                        drag_active = true;
                    }
                    if (drag_active) {
                        touch_held = false;
                        scroll_dy += dy;
                    } else {
                        touch_hold_x = te.x;
                        touch_hold_y = te.y;
                        io.AddMousePosEvent(te.x, te.y);
                    }
                    if (app.mode == UIMode::HUD) app.reset_hud_timer(now);
                }
            }
        }

        // Fire Library long-press (0.5s stationary hold) and cancel ImGui click
        if (touch_held && !drag_active && !long_press_fired &&
            app.mode == UIMode::Library && app.sheet == ActionSheet::None &&
            (now - touch_down_at) >= 0.50f) {
            long_press_fired = true;
            touch_held = false;
            pending_long_press = true;
            lp_x = touch_hold_x;
            lp_y = touch_hold_y;
            io.AddMousePosEvent(-10000.0f, -10000.0f);
            io.AddMouseButtonEvent(0, false);
        }

        // Idle low-power loop while sleeping
        if (app.mode == UIMode::Sleep) {
            SDL_Delay(50);
            continue;
        }

        // 4. Drain libmpv events (auto-advance on true EOF)
        while (mpv_event* ev = mpv_wait_event(app.mpv, 0)) {
            if (ev->event_id == MPV_EVENT_NONE) break;
            if (ev->event_id == MPV_EVENT_END_FILE) {
                auto* ef = static_cast<mpv_event_end_file*>(ev->data);
                if (ef && ef->reason == MPV_END_FILE_REASON_EOF && app.has_media()) {
                    std::printf("[Play] EOF reached, advancing.\n");
                    app.advance_episode(true);
                }
            } else if (ev->event_id == MPV_EVENT_FILE_LOADED) {
                if (app.static_active) {
                    app.static_file_loaded = true;
                }
            } else if (ev->event_id == MPV_EVENT_PLAYBACK_RESTART) {
                if (app.static_active && app.static_file_loaded) {
                    app.static_frame_ready = true;
                }
            }
        }

        // 5. Gentle metadata poll (~4 Hz) + atomic state heartbeat (every 5s)
        if (now - last_poll_sec >= 0.25f) {
            last_poll_sec = now;
            double t = 0.0, d = 0.0;
            int p = 0;
            int64_t vw = 0, vh = 0;
            if (mpv_get_property(app.mpv, "time-pos", MPV_FORMAT_DOUBLE, &t) >= 0) app.cur_time = t;
            if (mpv_get_property(app.mpv, "duration", MPV_FORMAT_DOUBLE, &d) >= 0) app.duration = d;
            if (mpv_get_property(app.mpv, "pause", MPV_FORMAT_FLAG, &p) >= 0) app.is_paused = p;
            if (mpv_get_property(app.mpv, "width", MPV_FORMAT_INT64, &vw) >= 0) app.vid_w = static_cast<int>(vw);
            if (mpv_get_property(app.mpv, "height", MPV_FORMAT_INT64, &vh) >= 0) app.vid_h = static_cast<int>(vh);
        }
        if (now - last_save_sec >= 5.0f) {
            last_save_sec = now;
            if (!app.is_paused && app.has_media()) {
                app.save_now(false);
            }
        }

        // Auto-hide HUD when playing
        if (app.mode == UIMode::HUD && app.state.hud_timeout_sec > 0 &&
            !app.is_paused && now >= app.hud_hide_at) {
            app.mode = UIMode::Hidden;
        }
        // Nightstand Sleep Timer (gentle 15s fade out, then 15s rewind + CRT collapse)
        app.sleep_dim_mult = 1.0f;
        if (app.sleep_timer_end > 0.0f && app.mode != UIMode::Sleep &&
            app.mode != UIMode::ShuttingDown) {
            float rem = app.sleep_timer_end - now;
            if (rem <= 0.0f) {
                app.enter_sleep(now, 15.0);
            } else if (rem < 15.0f) {
                app.sleep_dim_mult = std::clamp(rem / 15.0f, 0.0f, 1.0f);
            }
        }

        // 6. Render LIVE video to default framebuffer (native 480x640)
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, fb_w, fb_h);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        const bool block_old_frame =
            app.static_active && !app.static_frame_ready &&
            (now - app.static_start) < 1.50f;
        if (app.has_media()) {
            if (g_mpv_wakeup.exchange(false)) {
                mpv_render_context_update(app.mpv_gl);
            }
            if (!block_old_frame) {
                mpv_opengl_fbo mpfbo{0, fb_w, fb_h, 0};
                int flip_y = 1;
                mpv_render_param rparams[] = {
                    {MPV_RENDER_PARAM_OPENGL_FBO, &mpfbo},
                    {MPV_RENDER_PARAM_FLIP_Y, &flip_y},
                    {MPV_RENDER_PARAM_INVALID, nullptr},
                };
                mpv_render_context_render(app.mpv_gl, rparams);
            }
        }

        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_CULL_FACE);
        glActiveTexture(GL_TEXTURE0);

        // 6b. Subtle CRT micro-scanlines + bezel edge vignette (over video only)
        if (app.has_media() && (app.state.scanlines || app.state.vignette)) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glUseProgram(polish_prog);
            glUniform1f(pol_scan, app.state.scanlines ? 0.22f : 0.0f);
            glUniform1f(pol_vig, app.state.vignette ? 0.42f : 0.0f);

            glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
            glEnableVertexAttribArray(static_cast<GLuint>(pol_pos));
            glEnableVertexAttribArray(static_cast<GLuint>(pol_uv));
            glVertexAttribPointer(static_cast<GLuint>(pol_pos), 2, GL_FLOAT, GL_FALSE,
                                  4 * sizeof(GLfloat), reinterpret_cast<void*>(0));
            glVertexAttribPointer(static_cast<GLuint>(pol_uv), 2, GL_FLOAT, GL_FALSE,
                                  4 * sizeof(GLfloat), reinterpret_cast<void*>(2 * sizeof(GLfloat)));
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            glDisableVertexAttribArray(static_cast<GLuint>(pol_pos));
            glDisableVertexAttribArray(static_cast<GLuint>(pol_uv));
        }

        // 7. Software nightstand brightness dimming (0% dim at 1.0, up to 80% dim at 0.2)
        const float eff_bright = app.state.brightness * app.sleep_dim_mult;
        const float dim_a = std::clamp(1.0f - eff_bright, 0.0f, 0.96f);
        if (dim_a > 0.01f) {
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            glUseProgram(dim_prog);
            glUniform1f(dim_alpha, dim_a);
            glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
            glEnableVertexAttribArray(static_cast<GLuint>(dim_pos));
            glVertexAttribPointer(static_cast<GLuint>(dim_pos), 2, GL_FLOAT, GL_FALSE,
                                  4 * sizeof(GLfloat), reinterpret_cast<void*>(0));
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            glDisableVertexAttribArray(static_cast<GLuint>(dim_pos));
        }

        // 7b. Channel-change procedural CRT static (held until Channel 2 is ready)
        if (app.static_active && app.crt_anim == CrtAnim::None) {
            constexpr float kMinStaticSec = 0.22f;
            constexpr float kFadeOutSec = 0.12f;
            constexpr float kMaxWaitSec = 1.50f;

            bool timed_out = (now - app.static_start) >= kMaxWaitSec;
            if (app.static_fade_start < 0.0f) {
                if ((app.static_frame_ready || timed_out) &&
                    (now - app.static_start) >= kMinStaticSec) {
                    app.static_fade_start = now;
                    app.ch_stamp_until = now + 2.4f;  // Full stamp duration from reveal
                }
            }

            float intensity = 1.0f;
            if (app.static_fade_start >= 0.0f) {
                float fp = (now - app.static_fade_start) / kFadeOutSec;
                if (fp >= 1.0f) {
                    app.static_active = false;
                    intensity = 0.0f;
                } else {
                    intensity = 1.0f - fp;
                }
            }

            if (app.static_active && intensity > 0.0f) {
                glEnable(GL_BLEND);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
                glUseProgram(static_prog);
                glUniform1f(st_time, std::fmod(now, 10.0f));
                glUniform1f(st_int, intensity);

                glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
                glEnableVertexAttribArray(static_cast<GLuint>(st_pos));
                glEnableVertexAttribArray(static_cast<GLuint>(st_uv));
                glVertexAttribPointer(static_cast<GLuint>(st_pos), 2, GL_FLOAT, GL_FALSE,
                                      4 * sizeof(GLfloat), reinterpret_cast<void*>(0));
                glVertexAttribPointer(static_cast<GLuint>(st_uv), 2, GL_FLOAT, GL_FALSE,
                                      4 * sizeof(GLfloat), reinterpret_cast<void*>(2 * sizeof(GLfloat)));
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
                glDisableVertexAttribArray(static_cast<GLuint>(st_pos));
                glDisableVertexAttribArray(static_cast<GLuint>(st_uv));
            }
        }

        // 8. Render UI into upright 640x480 FBO when any UI layer is visible
        const bool show_ch_stamp = (app.has_media() && now < app.ch_stamp_until);
        const bool show_resume_pill = (app.has_media() && now < app.resume_pill_until && !show_ch_stamp);
        const bool draw_ui =
            (app.crt_anim == CrtAnim::None) &&
            ((app.mode != UIMode::Hidden) || app.state.debug_overlay || show_ch_stamp || show_resume_pill);
        
        if (draw_ui) {
            glBindFramebuffer(GL_FRAMEBUFFER, ui_fbo);
            glViewport(0, 0, UI_W, UI_H);
            glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            glClear(GL_COLOR_BUFFER_BIT);

            ImGui_ImplOpenGL3_NewFrame();
            ImGui_ImplSDL2_NewFrame();
            io.DisplaySize = ImVec2(static_cast<float>(UI_W), static_cast<float>(UI_H));
            io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
            if (ui_was_hidden) {
                io.DeltaTime = 1.0f / 60.0f;  // Prevent wake-frame FPS spike artifact
            }
            ui_was_hidden = false;
            ImGui::NewFrame();

            // ---- Optional Debug Overlay (top-center safe arch, clear of CRT corners) ----
            if (app.state.debug_overlay) {
                char dbg[96];
                std::snprintf(dbg, sizeof(dbg), "%.0f FPS (%.1fms) | %dx%d",
                              smooth_fps, 1000.0f / std::max(smooth_fps, 1.0f),
                              app.vid_w, app.vid_h);
                ImVec2 ts = ImGui::CalcTextSize(dbg);
                float bw = ts.x + 24.0f;
                ImGui::SetNextWindowPos(ImVec2((UI_W - bw) * 0.5f, 12.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f, 6.0f));
                ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.05f, 0.06f, 0.09f, 0.72f));
                ImGui::Begin("##dbg", nullptr,
                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs);
                ImGui::TextUnformatted(dbg);
                ImGui::End();
                ImGui::PopStyleColor();
                ImGui::PopStyleVar();
            }

            // ---- Trinitron-style Channel Stamp (top-center safe arch) ----
            if (show_ch_stamp) {
                float rem = app.ch_stamp_until - now;
                float alpha = (rem < 0.5f) ? std::clamp(rem / 0.5f, 0.0f, 1.0f) : 1.0f;

                char ch_num[16];
                std::snprintf(ch_num, sizeof(ch_num), "CH %02d", app.cur_show + 1);
                const std::string& ch_name = app.lib.shows[app.cur_show].title;

                float num_w = ImGui::CalcTextSize(ch_num).x;
                float name_w = ImGui::CalcTextSize(ch_name.c_str()).x;
                float pill_w = num_w + name_w + 40.0f;
                float pill_y = app.state.debug_overlay ? 52.0f : 22.0f;

                ImGui::SetNextWindowPos(ImVec2((UI_W - pill_w) * 0.5f, pill_y));
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 8.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f);
                ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.04f, 0.05f, 0.07f, 0.78f));
                ImGui::Begin("##chstamp", nullptr,
                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs);
                ImGui::TextColored(ImVec4(0.28f, 0.92f, 0.46f, 1.0f), "%s", ch_num);
                ImGui::SameLine(0.0f, 12.0f);
                ImGui::TextColored(ImVec4(0.92f, 0.94f, 0.96f, 1.0f), "%s", ch_name.c_str());
                ImGui::End();
                ImGui::PopStyleColor();
                ImGui::PopStyleVar(3);
            }

            // ---- Warm "Resumed MM:SS" Wake Pill (top-center safe arch) ----
            if (show_resume_pill) {
                float rem = app.resume_pill_until - now;
                float alpha = (rem < 0.5f) ? std::clamp(rem / 0.5f, 0.0f, 1.0f) : 1.0f;

                char t_res[16], rmsg[48];
                fmt_time(app.cur_time, t_res, sizeof(t_res));
                std::snprintf(rmsg, sizeof(rmsg), "Resumed  %s", t_res);

                float rw = ImGui::CalcTextSize(rmsg).x + 28.0f;
                float ry = app.state.debug_overlay ? 52.0f : 22.0f;

                ImGui::SetNextWindowPos(ImVec2((UI_W - rw) * 0.5f, ry));
                ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f, 7.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 10.0f);
                ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.05f, 0.06f, 0.09f, 0.78f));
                ImGui::Begin("##resumepill", nullptr,
                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs);
                ImGui::TextColored(COL_AMBER_HI, "%s", rmsg);
                ImGui::End();
                ImGui::PopStyleColor();
                ImGui::PopStyleVar(3);
            }

            // ---- MODE: HUD (flush to bottom edge, padded inside CRT curve) ----
            if (app.mode == UIMode::HUD) {
                const float hud_h = 158.0f;
                const float hud_y = UI_H - hud_h;

                // Tap outside HUD dismisses it immediately
                if (ImGui::IsMouseClicked(0) && io.MousePos.y < hud_y && !wake_tap_consumed) {
                    app.mode = UIMode::Hidden;
                }

                ImGui::SetNextWindowPos(ImVec2(0.0f, hud_y));
                ImGui::SetNextWindowSize(ImVec2(static_cast<float>(UI_W), hud_h));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(46.0f, 12.0f));
                ImGui::Begin("##hud", nullptr,
                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBackground);

                // Custom flush-bottom rounded-top background
                ImDrawList* dl = ImGui::GetWindowDrawList();
                dl->AddRectFilled(ImVec2(0.0f, hud_y), ImVec2(UI_W, UI_H),
                                  IM_COL32(16, 18, 25, 222), 18.0f,
                                  ImDrawFlags_RoundCornersTop);
                dl->AddLine(ImVec2(18.0f, hud_y + 1.0f), ImVec2(UI_W - 18.0f, hud_y + 1.0f),
                            IM_COL32(255, 255, 255, 34), 1.0f);

                // Title & timestamp line
                const Episode* ep = app.current_ep();
                char header[160] = "No media found";
                if (ep) {
                    std::snprintf(header, sizeof(header), "%s%s  S%02dE%02d - %s",
                                  app.play_once_active ? "[Once] " : "",
                                  ep->show_title.c_str(), ep->season, ep->episode, ep->title.c_str());
                }
                char t_cur[16], t_dur[16], t_str[40];
                fmt_time(app.cur_time, t_cur, sizeof(t_cur));
                fmt_time(app.duration, t_dur, sizeof(t_dur));
                std::snprintf(t_str, sizeof(t_str), "%s / %s", t_cur, t_dur);

                float t_w = ImGui::CalcTextSize(t_str).x;
                float max_title_w = ImGui::GetContentRegionAvail().x - t_w - 24.0f;
                ImGui::PushClipRect(
                    ImGui::GetCursorScreenPos(),
                    ImVec2(ImGui::GetCursorScreenPos().x + max_title_w,
                           ImGui::GetCursorScreenPos().y + 30.0f),
                    true);
                ImGui::TextUnformatted(header);
                ImGui::PopClipRect();
                ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - t_w);
                ImGui::TextColored(ImVec4(0.75f, 0.78f, 0.85f, 1.0f), "%s", t_str);

                // Live scrub bar
                float scrub = static_cast<float>(app.cur_time);
                ImGui::SetNextItemWidth(-1.0f);
                if (ImGui::SliderFloat("##scrub", &scrub, 0.0f,
                                       app.duration > 0.0 ? static_cast<float>(app.duration) : 1.0f,
                                       "")) {
                    std::string ps = std::to_string(scrub);
                    const char* cmd[] = {"seek", ps.c_str(), "absolute", nullptr};
                    mpv_command_async(app.mpv, 0, cmd);
                    app.cur_time = scrub;
                    app.reset_hud_timer(now);
                }

                // Controls row: <<15 | Pause/Play | 30>> | Ch- | Ch+ | Library | [Gear]
                const float btn_h = 48.0f;
                const float gap = 6.0f;
                const float avail = ImGui::GetContentRegionAvail().x;
                const float gear_w = 52.0f;
                const float lib_w = 96.0f;
                const float ch_w = 60.0f;
                const float seek_w = 78.0f;
                const float play_w = avail - (seek_w * 2.0f + ch_w * 2.0f + lib_w + gear_w + gap * 6.0f);

                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(gap, 8.0f));

                if (ImGui::Button("<< 15", ImVec2(seek_w, btn_h))) {
                    const char* cmd[] = {"seek", "-15", "relative", nullptr};
                    mpv_command_async(app.mpv, 0, cmd);
                    app.reset_hud_timer(now);
                }
                ImGui::SameLine();
                ImGui::PushStyleColor(ImGuiCol_Button, COL_AMBER);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, COL_AMBER_HI);
                ImGui::PushStyleColor(ImGuiCol_Text, COL_DARK_TXT);
                if (ImGui::Button(app.is_paused ? "Play" : "Pause", ImVec2(play_w, btn_h))) {
                    const char* cmd[] = {"cycle", "pause", nullptr};
                    mpv_command_async(app.mpv, 0, cmd);
                    app.reset_hud_timer(now);
                }
                ImGui::PopStyleColor(3);
                ImGui::SameLine();
                if (ImGui::Button("30 >>", ImVec2(seek_w, btn_h))) {
                    const char* cmd[] = {"seek", "30", "relative", nullptr};
                    mpv_command_async(app.mpv, 0, cmd);
                    app.reset_hud_timer(now);
                }
                ImGui::SameLine();
                if (ImGui::Button("Ch -", ImVec2(ch_w, btn_h))) {
                    app.switch_channel(-1, now);
                    app.reset_hud_timer(now);
                }
                ImGui::SameLine();
                if (ImGui::Button("Ch +", ImVec2(ch_w, btn_h))) {
                    app.switch_channel(1, now);
                    app.reset_hud_timer(now);
                }
                ImGui::SameLine();
                if (ImGui::Button("Library", ImVec2(lib_w, btn_h))) {
                    app.browse_show = app.cur_show;
                    app.browse_season = app.cur_season;
                    app.scroll_to_active = true;
                    app.mode = UIMode::Library;
                }
                ImGui::SameLine();
                ImVec2 gp = ImGui::GetCursorScreenPos();
                if (ImGui::Button("##gear", ImVec2(gear_w, btn_h))) {
                    app.confirm_shutdown = false;
                    app.mode = UIMode::Settings;
                }
                draw_gear_icon(dl, ImVec2(gp.x + gear_w * 0.5f, gp.y + btn_h * 0.5f),
                               11.0f, IM_COL32(235, 238, 245, 255));

                ImGui::PopStyleVar();
                ImGui::End();
                ImGui::PopStyleVar();
            }

            // ---- MODE: LIBRARY (Show / Season underlines / Breadcrumb / Long-Press Sheets) ----
            else if (app.mode == UIMode::Library) {
                const bool sheet_open = (app.sheet != ActionSheet::None);

                ImGui::SetNextWindowPos(ImVec2(SAFE_X, SAFE_Y));
                ImGui::SetNextWindowSize(ImVec2(UI_W - 2.0f * SAFE_X, UI_H - 2.0f * SAFE_Y));
                ImGui::Begin("##library", nullptr,
                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoScrollbar);

                if (sheet_open) ImGui::BeginDisabled(true);

                if (!app.has_media()) {
                    ImGui::TextColored(COL_AMBER, "No videos found in /video");
                    ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - 90.0f);
                    if (ImGui::Button("Rescan", ImVec2(90.0f, 40.0f))) app.lib.load(media_root);
                } else {
                    const float top_h = 42.0f;
                    const float row_y = ImGui::GetCursorPosY();
                    int n_shows = static_cast<int>(app.lib.shows.size());
                    const auto& show = app.lib.shows[app.browse_show];

                    if (ImGui::Button("<", ImVec2(44.0f, top_h)) && n_shows > 1) {
                        app.browse_show = (app.browse_show - 1 + n_shows) % n_shows;
                        app.browse_season = 0;
                    }
                    ImGui::SameLine(0.0f, 6.0f);
                    ImGui::SetCursorPosY(row_y);
                    if (ImGui::Button(">", ImVec2(44.0f, top_h)) && n_shows > 1) {
                        app.browse_show = (app.browse_show + 1) % n_shows;
                        app.browse_season = 0;
                    }

                    // Show title (+ rewatch count if completed >= 1); long-press opens Show sheet
                    int comp = 0;
                    auto cit = app.state.times_completed.find(show.key);
                    if (cit != app.state.times_completed.end()) comp = cit->second;
                    char title_buf[128];
                    if (comp > 0) {
                        std::snprintf(title_buf, sizeof(title_buf), "%s  (%dx)", show.title.c_str(), comp);
                    } else {
                        std::snprintf(title_buf, sizeof(title_buf), "%s", show.title.c_str());
                    }

                    ImGui::SameLine(0.0f, 12.0f);
                    ImGui::SetCursorPosY(row_y + 9.0f);
                    ImGui::PushStyleColor(ImGuiCol_Text, COL_AMBER_HI);
                    ImGui::TextUnformatted(title_buf);
                    ImGui::PopStyleColor();
                    if ((pending_long_press && hit_rect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), lp_x, lp_y)) ||
                        (!sheet_open && ImGui::IsItemClicked(ImGuiMouseButton_Right))) {
                        app.sheet = ActionSheet::Show;
                        app.sheet_show = app.browse_show;
                        pending_long_press = false;
                    }

                    ImGui::SameLine();
                    ImGui::SetCursorPos(ImVec2(ImGui::GetWindowContentRegionMax().x - 46.0f, row_y));
                    if (ImGui::Button("X", ImVec2(46.0f, top_h))) {
                        app.mode = UIMode::HUD;
                        app.reset_hud_timer(now);
                    }

                    ImGui::SetCursorPosY(row_y + top_h + 6.0f);
                    ImGui::Separator();

                    // Optional 1-slot "Back to S02E04" breadcrumb pill
                    auto pit_prev = app.state.prev_resume.find(show.key);
                    if (pit_prev != app.state.prev_resume.end()) {
                        int bs = 0, bse = 0, bep = 0;
                        if (app.lib.find_episode(pit_prev->second.rel_path, bs, bse, bep) && bs == app.browse_show) {
                            const auto& be = app.lib.shows[bs].seasons[bse].episodes[bep];
                            char bmsg[96];
                            std::snprintf(bmsg, sizeof(bmsg), "Back to S%02dE%02d - %s",
                                          be.season, be.episode, be.title.c_str());
                            float bw = ImGui::GetContentRegionAvail().x - 44.0f;
                            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.24f, 0.20f, 0.14f, 0.96f));
                            ImGui::PushStyleColor(ImGuiCol_Text, COL_AMBER_HI);
                            if (ImGui::Button(bmsg, ImVec2(bw, 34.0f))) {
                                double back_pos = pit_prev->second.pos_sec;
                                app.state.prev_resume.erase(show.key);
                                app.play_index(bs, bse, bep, back_pos, false, false, false);
                                app.mode = UIMode::Hidden;
                            }
                            ImGui::PopStyleColor(2);
                            ImGui::SameLine(0.0f, 6.0f);
                            if (ImGui::Button("x##clrprev", ImVec2(38.0f, 34.0f))) {
                                app.state.prev_resume.erase(show.key);
                                app.state.save();
                            }
                        } else {
                            app.state.prev_resume.erase(show.key);
                        }
                    }

                    // Left column: Season pills w/ 3px progress underlines (drag-scrollable)
                    ImGui::BeginChild("##seasons", ImVec2(82.0f, 0.0f), false);
                    if (!sheet_open && drag_active && std::fabs(scroll_dy) > 0.0f &&
                        ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows |
                                               ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) {
                        ImGui::SetScrollY(ImGui::GetScrollY() - scroll_dy);
                    }
                    for (size_t j = 0; j < show.seasons.size(); ++j) {
                        const auto& se_item = show.seasons[j];
                        bool active = (static_cast<int>(j) == app.browse_season);
                        if (active) {
                            ImGui::PushStyleColor(ImGuiCol_Button, COL_AMBER);
                            ImGui::PushStyleColor(ImGuiCol_Text, COL_DARK_TXT);
                        }
                        ImVec2 sp = ImGui::GetCursorScreenPos();
                        float sw_p = ImGui::GetContentRegionAvail().x;
                        const float sh_p = 46.0f;

                        char slbl[24];
                        std::snprintf(slbl, sizeof(slbl), "S %d", se_item.number);
                        if (ImGui::Button(slbl, ImVec2(sw_p, sh_p))) {
                            app.browse_season = static_cast<int>(j);
                        }
                        if (active) ImGui::PopStyleColor(2);

                        if ((pending_long_press && hit_rect(sp, ImVec2(sp.x + sw_p, sp.y + sh_p), lp_x, lp_y)) ||
                            (!sheet_open && ImGui::IsItemClicked(ImGuiMouseButton_Right))) {
                            app.sheet = ActionSheet::Season;
                            app.sheet_show = app.browse_show;
                            app.sheet_season = static_cast<int>(j);
                            pending_long_press = false;
                        }

                        // Season completion underline
                        int s_total = static_cast<int>(se_item.episodes.size());
                        int s_watched = 0;
                        int s_started = 0;
                        for (const auto& ep_c : se_item.episodes) {
                            auto it = app.state.ep_progress.find(ep_c.rel_path);
                            if (it != app.state.ep_progress.end()) {
                                if (it->second.watched) ++s_watched;
                                else if (it->second.pos_sec > 5.0) ++s_started;
                            }
                        }
                        if (s_total > 0 && (s_watched > 0 || s_started > 0)) {
                            float sfrac = std::clamp(
                                (s_watched + 0.5f * s_started) / static_cast<float>(s_total), 0.0f, 1.0f);
                            bool s_done = (s_watched == s_total);
                            ImDrawList* sdl = ImGui::GetWindowDrawList();
                            float by = sp.y + sh_p - 4.0f;
                            sdl->AddRectFilled(
                                ImVec2(sp.x + 5.0f, by),
                                ImVec2(sp.x + 5.0f + (sw_p - 10.0f) * sfrac, by + 3.0f),
                                s_done ? IM_COL32(80, 190, 115, 235)
                                       : (active ? IM_COL32(25, 20, 15, 190) : IM_COL32(230, 120, 35, 235)),
                                2.0f);
                        }
                    }
                    ImGui::EndChild();

                    ImGui::SameLine();

                    // Right column: Episodes w/ progress bars (drag-scrollable + long-press)
                    ImGui::BeginChild("##episodes", ImVec2(0.0f, 0.0f), false);
                    if (!sheet_open && drag_active && std::fabs(scroll_dy) > 0.0f &&
                        ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows |
                                               ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) {
                        ImGui::SetScrollY(ImGui::GetScrollY() - scroll_dy);
                    }

                    const auto& season = show.seasons[app.browse_season];
                    for (size_t k = 0; k < season.episodes.size(); ++k) {
                        const auto& ep = season.episodes[k];
                        bool is_cur = (app.browse_show == app.cur_show &&
                                       app.browse_season == app.cur_season &&
                                       static_cast<int>(k) == app.cur_ep);
                        auto pit = app.state.ep_progress.find(ep.rel_path);
                        float frac = 0.0f;
                        bool watched = false;
                        if (pit != app.state.ep_progress.end()) {
                            watched = pit->second.watched;
                            if (pit->second.dur_sec > 1.0) {
                                frac = std::clamp(float(pit->second.pos_sec / pit->second.dur_sec), 0.0f, 1.0f);
                            }
                        }

                        char label[180];
                        std::snprintf(label, sizeof(label), "%sE%02d  %s%s##ep_%zu",
                                      is_cur ? "> " : "", ep.episode, ep.title.c_str(),
                                      watched ? "  [done]" : "", k);

                        if (is_cur) {
                            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.30f, 0.22f, 0.14f, 0.96f));
                        }
                        ImVec2 bp = ImGui::GetCursorScreenPos();
                        float row_w = ImGui::GetContentRegionAvail().x;
                        const float row_h = 48.0f;

                        ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, ImVec2(0.02f, 0.45f));
                        bool clicked = ImGui::Button(label, ImVec2(row_w, row_h));
                        ImGui::PopStyleVar();
                        if (is_cur) ImGui::PopStyleColor();

                        if ((pending_long_press && hit_rect(bp, ImVec2(bp.x + row_w, bp.y + row_h), lp_x, lp_y)) ||
                            (!sheet_open && ImGui::IsItemClicked(ImGuiMouseButton_Right))) {
                            app.sheet = ActionSheet::Episode;
                            app.sheet_show = app.browse_show;
                            app.sheet_season = app.browse_season;
                            app.sheet_ep = static_cast<int>(k);
                            pending_long_press = false;
                        }

                        if (frac > 0.02f || watched) {
                            ImDrawList* edl = ImGui::GetWindowDrawList();
                            float bar_y = bp.y + row_h - 4.0f;
                            float fill = watched ? 1.0f : frac;
                            edl->AddRectFilled(
                                ImVec2(bp.x + 6.0f, bar_y),
                                ImVec2(bp.x + 6.0f + (row_w - 12.0f) * fill, bar_y + 3.0f),
                                watched ? IM_COL32(80, 190, 115, 220) : IM_COL32(230, 120, 35, 235),
                                2.0f);
                        }

                        if (is_cur && app.scroll_to_active) {
                            ImGui::SetScrollHereY(0.35f);
                            app.scroll_to_active = false;
                        }
                        if (clicked) {
                            double resume = (pit != app.state.ep_progress.end() && !watched)
                                                ? pit->second.pos_sec
                                                : 0.0;
                            app.play_index(app.browse_show, app.browse_season,
                                           static_cast<int>(k), resume, false, false, true);
                            app.mode = UIMode::Hidden;
                        }
                    }
                    ImGui::EndChild();
                }

                if (sheet_open) ImGui::EndDisabled();
                ImGui::End();

                // Clear unhandled long-press so it doesn't linger past this frame
                pending_long_press = false;

                // ---- Long-Press Action Sheet Overlay ----
                if (app.sheet != ActionSheet::None && app.has_media()) {
                    const float aw = 410.0f;
                    const float ah = (app.sheet == ActionSheet::Episode) ? 316.0f : 230.0f;
                    ImGui::SetNextWindowPos(ImVec2((UI_W - aw) * 0.5f, (UI_H - ah) * 0.5f));
                    ImGui::SetNextWindowSize(ImVec2(aw, ah));
                    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.08f, 0.09f, 0.13f, 0.97f));
                    ImGui::Begin("##actionsheet", nullptr,
                                 ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                 ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                 ImGuiWindowFlags_NoScrollbar);

                    const auto& sh_t = app.lib.shows[app.sheet_show];

                    if (app.sheet == ActionSheet::Episode) {
                        const auto& ep_t = sh_t.seasons[app.sheet_season].episodes[app.sheet_ep];
                        auto pit = app.state.ep_progress.find(ep_t.rel_path);
                        bool w = (pit != app.state.ep_progress.end() && pit->second.watched);

                        ImGui::TextColored(COL_AMBER_HI, "S%02dE%02d - %s",
                                           ep_t.season, ep_t.episode, ep_t.title.c_str());
                        ImGui::Separator();

                        if (ImGui::Button("Play Once (Keep My Spot)", ImVec2(-1.0f, 44.0f))) {
                            app.play_index(app.sheet_show, app.sheet_season, app.sheet_ep,
                                           0.0, false, true, false);
                            app.sheet = ActionSheet::None;
                            app.mode = UIMode::Hidden;
                        }
                        if (ImGui::Button(w ? "Mark Unwatched" : "Mark Watched", ImVec2(-1.0f, 44.0f))) {
                            app.state.set_watched(ep_t, !w);
                            app.sheet = ActionSheet::None;
                        }
                        if (ImGui::Button("Mark Prior Episodes Watched", ImVec2(-1.0f, 44.0f))) {
                            app.state.mark_prior_watched(sh_t, app.sheet_season, app.sheet_ep);
                            app.sheet = ActionSheet::None;
                        }
                        if (ImGui::Button("Reset Episode Progress", ImVec2(-1.0f, 44.0f))) {
                            app.state.reset_episode(ep_t);
                            app.sheet = ActionSheet::None;
                        }
                        if (ImGui::Button("Cancel", ImVec2(-1.0f, 40.0f))) {
                            app.sheet = ActionSheet::None;
                        }
                    } else if (app.sheet == ActionSheet::Season) {
                        const auto& se_t = sh_t.seasons[app.sheet_season];
                        ImGui::TextColored(COL_AMBER_HI, "%s  -  Season %d",
                                           sh_t.title.c_str(), se_t.number);
                        ImGui::Separator();

                        if (ImGui::Button("Mark Season Watched", ImVec2(-1.0f, 46.0f))) {
                            app.state.mark_season_watched(se_t);
                            app.sheet = ActionSheet::None;
                        }
                        if (ImGui::Button("Reset Season Progress", ImVec2(-1.0f, 46.0f))) {
                            app.state.reset_season(sh_t, app.sheet_season);
                            app.sheet = ActionSheet::None;
                        }
                        if (ImGui::Button("Cancel", ImVec2(-1.0f, 42.0f))) {
                            app.sheet = ActionSheet::None;
                        }
                    } else if (app.sheet == ActionSheet::Show) {
                        ImGui::TextColored(COL_AMBER_HI, "%s", sh_t.title.c_str());
                        ImGui::Separator();

                        if (ImGui::Button("Jump to First Unwatched", ImVec2(-1.0f, 46.0f))) {
                            int fse = 0, fep = 0;
                            app.state.find_first_unwatched(sh_t, fse, fep);
                            app.play_index(app.sheet_show, fse, fep, 0.0, false, false, true);
                            app.sheet = ActionSheet::None;
                            app.mode = UIMode::Hidden;
                        }
                        if (ImGui::Button("Reset Show Progress", ImVec2(-1.0f, 46.0f))) {
                            app.state.reset_show(sh_t, true);
                            app.sheet = ActionSheet::None;
                        }
                        if (ImGui::Button("Cancel", ImVec2(-1.0f, 42.0f))) {
                            app.sheet = ActionSheet::None;
                        }
                    }

                    ImGui::End();
                    ImGui::PopStyleColor();
                }
            }

           // ---- MODE: SETTINGS (Clock, Brightness, Auto-Hide, Sleep Timer, Toggles, Power) ----
            else if (app.mode == UIMode::Settings) {
                const float sw = 468.0f;
                const float sh = 416.0f;
                ImGui::SetNextWindowPos(ImVec2((UI_W - sw) * 0.5f, (UI_H - sh) * 0.5f));
                ImGui::SetNextWindowSize(ImVec2(sw, sh));
                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f, 5.0f));
                ImGui::Begin("##settings", nullptr,
                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoScrollbar);

                float row_y = ImGui::GetCursorPosY();
                ImGui::SetCursorPosY(row_y + 5.0f);
                ImGui::PushStyleColor(ImGuiCol_Text, COL_AMBER_HI);
                ImGui::TextUnformatted("Settings");
                ImGui::PopStyleColor();

                char clk[16];
                fmt_clock(clk, sizeof(clk));
                if (clk[0] != '\0') {
                    ImGui::SameLine(0.0f, 14.0f);
                    ImGui::TextColored(ImVec4(0.65f, 0.68f, 0.76f, 1.0f), "%s", clk);
                }

                ImGui::SameLine();
                ImGui::SetCursorPos(ImVec2(ImGui::GetWindowContentRegionMax().x - 44.0f, row_y));
                if (ImGui::Button("X", ImVec2(44.0f, 34.0f))) {
                    app.confirm_shutdown = false;
                    app.mode = UIMode::HUD;
                    app.reset_hud_timer(now);
                }
                ImGui::SetCursorPosY(row_y + 38.0f);
                ImGui::Separator();

                // Brightness slider
                int br_pct = static_cast<int>(std::round(app.state.brightness * 100.0f));
                ImGui::Text("Brightness: %d%%", br_pct);
                ImGui::SetNextItemWidth(-1.0f);
                if (ImGui::SliderInt("##bright", &br_pct, 20, 100, "")) {
                    app.state.brightness = br_pct / 100.0f;
                    app.state.save();
                }

                // HUD Auto-Hide
                ImGui::TextUnformatted("HUD Auto-Hide");
                const int opts[] = {3, 5, 8, 0};
                const char* olbl[] = {"3s", "5s", "8s", "Stay"};
                float ow = (ImGui::GetContentRegionAvail().x - 24.0f) / 4.0f;
                for (int i = 0; i < 4; ++i) {
                    if (i > 0) ImGui::SameLine();
                    bool sel = (app.state.hud_timeout_sec == opts[i]);
                    if (sel) {
                        ImGui::PushStyleColor(ImGuiCol_Button, COL_AMBER);
                        ImGui::PushStyleColor(ImGuiCol_Text, COL_DARK_TXT);
                    }
                    if (ImGui::Button(olbl[i], ImVec2(ow, 36.0f))) {
                        app.state.hud_timeout_sec = opts[i];
                        app.state.save();
                    }
                    if (sel) ImGui::PopStyleColor(2);
                }

                // Nightstand Sleep Timer
                if (app.sleep_timer_end > now) {
                    int rem_s = static_cast<int>(app.sleep_timer_end - now);
                    ImGui::Text("Sleep Timer: %02d:%02d", rem_s / 60, rem_s % 60);
                } else {
                    ImGui::TextUnformatted("Sleep Timer");
                }
                const int s_mins[] = {0, 15, 30, 60, 90};
                const char* slbl[] = {"Off", "15m", "30m", "60m", "90m"};
                float sw_btn = (ImGui::GetContentRegionAvail().x - 32.0f) / 5.0f;
                for (int i = 0; i < 5; ++i) {
                    if (i > 0) ImGui::SameLine();
                    bool is_off_sel = (s_mins[i] == 0 && app.sleep_timer_end <= now);
                    if (is_off_sel) {
                        ImGui::PushStyleColor(ImGuiCol_Button, COL_AMBER);
                        ImGui::PushStyleColor(ImGuiCol_Text, COL_DARK_TXT);
                    }
                    if (ImGui::Button(slbl[i], ImVec2(sw_btn, 36.0f))) {
                        app.sleep_timer_end = (s_mins[i] == 0) ? 0.0f : (now + s_mins[i] * 60.0f);
                    }
                    if (is_off_sel) ImGui::PopStyleColor(2);
                }

                // Toggles
                if (ImGui::Checkbox("Debug (FPS / Res)", &app.state.debug_overlay)) {
                 app.state.save();
                }
                ImGui::SameLine(0.0f, 18.0f);
                if (ImGui::Checkbox("Fill 4:3 (Zoom)", &app.state.fill_4x3)) {
                    app.apply_zoom();
                    app.state.save();
                }
                if (ImGui::Checkbox("Scanlines", &app.state.scanlines)) {
                    app.state.save();
                }
                ImGui::SameLine(0.0f, 18.0f);
                if (ImGui::Checkbox("Vignette", &app.state.vignette)) {
                    app.state.save();
                }
                ImGui::SameLine(0.0f, 18.0f);
                if (ImGui::Checkbox("Ch SFX", &app.state.channel_sfx)) {
                    app.state.save();
                }

                ImGui::Separator();

                float avail_s = ImGui::GetContentRegionAvail().x;
                float tw = (avail_s - 16.0f) / 3.0f;
                float hw = (avail_s - 8.0f) * 0.5f;

                if (ImGui::Button("Rescan", ImVec2(tw, 40.0f))) {
                    app.save_now(false);
                    app.lib.load(media_root);
                    app.restore_last();
                }
                ImGui::SameLine();
                if (ImGui::Button("Reset History", ImVec2(tw, 40.0f))) {
                    app.confirm_reset_history = true;
                    app.confirm_shutdown = false;
                }
                ImGui::SameLine();
                if (ImGui::Button("Sleep", ImVec2(tw, 40.0f))) {
                    app.enter_sleep(now);
                }

                if (app.confirm_reset_history) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.20f, 0.18f, 1.0f));
                    if (ImGui::Button("Confirm Reset All", ImVec2(hw, 40.0f))) {
                        app.state.reset_all_history();
                        app.play_once_active = false;
                        app.confirm_reset_history = false;
                    }
                    ImGui::PopStyleColor();
                    ImGui::SameLine();
                    if (ImGui::Button("Cancel", ImVec2(hw, 40.0f))) {
                        app.confirm_reset_history = false;
                    }
                } else if (app.confirm_shutdown) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.20f, 0.18f, 1.0f));
                    if (ImGui::Button("Confirm Power Off", ImVec2(hw, 40.0f))) {
                        app.trigger_shutdown(now);
                    }
                    ImGui::PopStyleColor();
                    ImGui::SameLine();
                    if (ImGui::Button("Cancel", ImVec2(hw, 40.0f))) {
                        app.confirm_shutdown = false;
                    }
                } else {
                    if (ImGui::Button("Shut Down TV", ImVec2(hw, 40.0f))) {
                        app.confirm_shutdown = true;
                        app.confirm_reset_history = false;
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Exit App", ImVec2(hw, 40.0f))) {
                        g_running = false;
                    }
                }

                ImGui::End();
                ImGui::PopStyleVar();
            }

            // ---- MODE: SHUTTING DOWN ----
            else if (app.mode == UIMode::ShuttingDown) {
                ImGui::SetNextWindowPos(ImVec2(UI_W * 0.5f - 160.0f, UI_H * 0.5f - 44.0f));
                ImGui::SetNextWindowSize(ImVec2(320.0f, 88.0f));
                ImGui::Begin("##bye", nullptr,
                             ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                             ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                             ImGuiWindowFlags_NoInputs);
                ImGui::SetCursorPos(ImVec2(48.0f, 30.0f));
                ImGui::TextColored(COL_AMBER_HI, "Shutting down...");
                ImGui::End();
            }

            ImGui::Render();
            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());

            // Blit rotated premultiplied-alpha UI FBO over live video
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glViewport(0, 0, fb_w, fb_h);
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_SCISSOR_TEST);
            glDisable(GL_CULL_FACE);
            glEnable(GL_BLEND);
            glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);

            glUseProgram(blit_prog);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, ui_tex);
            glUniform1i(loc_tex, 0);

            glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
            glEnableVertexAttribArray(static_cast<GLuint>(loc_pos));
            glEnableVertexAttribArray(static_cast<GLuint>(loc_uv));
            glVertexAttribPointer(static_cast<GLuint>(loc_pos), 2, GL_FLOAT, GL_FALSE,
                                  4 * sizeof(GLfloat), reinterpret_cast<void*>(0));
            glVertexAttribPointer(static_cast<GLuint>(loc_uv), 2, GL_FLOAT, GL_FALSE,
                                  4 * sizeof(GLfloat),
                                  reinterpret_cast<void*>(2 * sizeof(GLfloat)));
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            glDisableVertexAttribArray(static_cast<GLuint>(loc_pos));
            glDisableVertexAttribArray(static_cast<GLuint>(loc_uv));
        } else {
            ui_was_hidden = true;
        }

        // 9. CRT collapse / warm-up shader pass
        if (app.crt_anim != CrtAnim::None) {
            float sx = 1.0f, sy = 1.0f, glow = 0.0f, mask = 1.0f;
            bool finished = false;

            if (app.crt_anim == CrtAnim::PowerOff) {
                float p = std::clamp((now - app.crt_start) / 0.30f, 0.0f, 1.0f);
                if (p < 0.50f) {
                    // Vertical squash into glowing horizontal line
                    float k = p / 0.50f;
                    float inv = 1.0f - k;
                    sx = 1.0f;
                    sy = 0.018f + (1.0f - 0.018f) * (inv * inv);
                    glow = k * 0.95f;
                    mask = 1.0f;
                } else if (p < 0.85f) {
                    // Horizontal pinch into center dot
                    float k = (p - 0.50f) / 0.35f;
                    float inv = 1.0f - k;
                    sx = 0.024f + (1.0f - 0.024f) * (inv * inv);
                    sy = 0.018f - 0.004f * k;
                    glow = 0.95f + 0.05f * k;
                    mask = 1.0f;
                } else {
                    // Dot fades out
                    float k = (p - 0.85f) / 0.15f;
                    sx = 0.024f * (1.0f - k * 0.6f);
                    sy = 0.014f * (1.0f - k * 0.4f);
                    glow = 1.0f - k;
                    mask = 1.0f;
                }
                if (p >= 1.0f) finished = true;
            } else {  // PowerOn
                if (app.pending_backlight_on) {
                    // Swap one pure black frame BEFORE lighting the LCD
                    glBindFramebuffer(GL_FRAMEBUFFER, 0);
                    glViewport(0, 0, fb_w, fb_h);
                    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
                    glClear(GL_COLOR_BUFFER_BIT);
                    SDL_GL_SwapWindow(window);
                    Backlight::set_on(true, app.is_pi);
                    app.pending_backlight_on = false;
                    app.crt_start = SDL_GetTicks() / 1000.0f;
                    now = app.crt_start;
                }

                float p = std::clamp((now - app.crt_start) / 0.38f, 0.0f, 1.0f);
                if (p < 0.24f) {
                    // Center dot wakes up
                    float k = p / 0.24f;
                    sx = 0.026f;
                    sy = 0.016f;
                    glow = 0.12f + 0.83f * k;
                    mask = 1.0f;
                } else if (p < 0.50f) {
                    // Dot expands into horizontal line
                    float k = (p - 0.24f) / 0.26f;
                    float ease = 1.0f - (1.0f - k) * (1.0f - k);
                    sx = 0.026f + (1.0f - 0.026f) * ease;
                    sy = 0.016f + 0.008f * ease;
                    glow = 0.95f;
                    mask = 1.0f;
                } else {
                    // Line opens vertically into live video
                    float k = (p - 0.50f) / 0.50f;
                    float ease = 1.0f - (1.0f - k) * (1.0f - k);
                    sx = 1.0f;
                    sy = 0.024f + (1.0f - 0.024f) * ease;
                    glow = 0.95f * (1.0f - k);
                    mask = 1.0f - ease;
                }
                if (p >= 1.0f) finished = true;
            }

            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glViewport(0, 0, fb_w, fb_h);
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_SCISSOR_TEST);
            glDisable(GL_CULL_FACE);
            glEnable(GL_BLEND);
            glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

            glUseProgram(crt_prog);
            glUniform1f(crt_sx, sx);
            glUniform1f(crt_sy, sy);
            glUniform1f(crt_glow, glow);
            glUniform1f(crt_mask, mask);

            glBindBuffer(GL_ARRAY_BUFFER, quad_vbo);
            glEnableVertexAttribArray(static_cast<GLuint>(crt_pos));
            glEnableVertexAttribArray(static_cast<GLuint>(crt_uv));
            glVertexAttribPointer(static_cast<GLuint>(crt_pos), 2, GL_FLOAT, GL_FALSE,
                                  4 * sizeof(GLfloat), reinterpret_cast<void*>(0));
            glVertexAttribPointer(static_cast<GLuint>(crt_uv), 2, GL_FLOAT, GL_FALSE,
                                  4 * sizeof(GLfloat), reinterpret_cast<void*>(2 * sizeof(GLfloat)));
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            glDisableVertexAttribArray(static_cast<GLuint>(crt_pos));
            glDisableVertexAttribArray(static_cast<GLuint>(crt_uv));

            if (finished) {
                if (app.crt_anim == CrtAnim::PowerOff) {
                    if (app.mode == UIMode::ShuttingDown) {
                        app.crt_anim = CrtAnim::None;
                        Backlight::set_on(false, app.is_pi);
                    } else {
                        app.finish_sleep();
                    }
                } else {
                    app.crt_anim = CrtAnim::None;
                    if (app.has_media()) {
                        int p = 0;
                        mpv_set_property(app.mpv, "pause", MPV_FORMAT_FLAG, &p);
                        app.is_paused = 0;
                        
                    }
                    if (app.pending_resume_pill) {
                        app.resume_pill_until = now + 2.4f;
                        app.pending_resume_pill = false;
                    }
                }
            }
        }

        SDL_GL_SwapWindow(window);
    }

    // Save final playback position cleanly before exiting
    app.save_now(false);
    touch.stop();
    button.stop();

    mpv_render_context_set_update_callback(app.mpv_gl, nullptr, nullptr);
    mpv_render_context_free(app.mpv_gl);
    mpv_terminate_destroy(app.mpv);

    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();

    glDeleteBuffers(1, &quad_vbo);
    glDeleteProgram(blit_prog);
    glDeleteProgram(dim_prog);
    glDeleteProgram(crt_prog);
    glDeleteProgram(static_prog);
    glDeleteProgram(polish_prog);
    glDeleteFramebuffers(1, &ui_fbo);
    glDeleteTextures(1, &ui_tex);

    SDL_GL_DeleteContext(gl_ctx);
    SDL_DestroyWindow(window);
    SDL_Quit();

    if (app.do_poweroff_on_exit) {
        Backlight::set_on(false, true);
        int rc = std::system("sudo systemctl poweroff");
        (void)rc;
    }
    return 0;
}