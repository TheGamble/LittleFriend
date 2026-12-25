#pragma once

#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <regex>
#include <string>
#include <vector>
#include <cmath>
#include <cstdint>
#include <fstream>

namespace fs = std::filesystem;
using json = nlohmann::json;

struct Episode {
    std::string show_key;    // Folder key (e.g. "Friends (1994)")
    std::string show_title;  // Clean display title (e.g. "Friends")
    int season = 1;
    int episode = 1;
    std::string title;
    std::string rel_path;    // Relative to media_root (used as stable ID)
    std::string full_path;
    double duration_sec = 0.0;
};

struct Season {
    int number = 1;
    std::vector<Episode> episodes;
};

struct Show {
    std::string key;
    std::string title;
    std::vector<Season> seasons;
};

inline std::string strip_year_suffix(const std::string& s) {
    static const std::regex kYear(R"(\s*\(\d{4}\)$)");
    return std::regex_replace(s, kYear, "");
}

inline std::string clean_fallback_title(const std::string& stem) {
    static const std::regex kLF(R"(\s*-\s*LF$)", std::regex::icase);
    static const std::regex kBracket(R"(\[[^\]]*\])");
    static const std::regex kSE(R"(^.*?[Ss]\d{1,3}[Ee]\d{1,3}(?:[-–]?[Ee]\d{1,3})?\s*-?\s*)");
    static const std::regex kGroup(R"(\s+-[A-Za-z0-9._]{2,}$)");
    std::string t = std::regex_replace(stem, kLF, "");
    t = std::regex_replace(t, kBracket, "");
    t = std::regex_replace(t, kSE, "");
    t = std::regex_replace(t, kGroup, "");
    while (!t.empty() && (t.front() == ' ' || t.front() == '-')) t.erase(t.begin());
    while (!t.empty() && (t.back() == ' ' || t.back() == '-' || t.back() == '.')) t.pop_back();
    return t;
}

class Library {
public:
    std::string media_root;
    std::vector<Show> shows;

    void load(const std::string& root) {
        media_root = root;
        shows.clear();

        // show_key -> (display_title, season_num -> episodes)
        std::map<std::string, std::pair<std::string, std::map<int, std::vector<Episode>>>> tree;
        std::map<std::string, bool> seen_rel;

        // 1. Load library.json if present
        fs::path manifest_path = fs::path(root) / "library.json";
        if (fs::exists(manifest_path)) {
            try {
                std::ifstream f(manifest_path);
                json data = json::parse(f);
                if (data.contains("entries") && data["entries"].is_object()) {
                    for (auto& [rel, e] : data["entries"].items()) {
                        fs::path full = fs::path(root) / rel;
                        if (!fs::exists(full)) continue;

                        Episode ep;
                        ep.rel_path = rel;
                        ep.full_path = full.string();
                        ep.show_key = e.value("show_key", e.value("show_dir", e.value("show", "Unknown")));
                        std::string raw_show = e.value("show", ep.show_key);
                        ep.show_title = strip_year_suffix(raw_show);
                        ep.season = e.value("season", 1);
                        ep.episode = e.value("episode", 1);
                        ep.title = e.value("title", "");
                        ep.duration_sec = e.value("duration_sec", 0.0);

                        auto& node = tree[ep.show_key];
                        node.first = ep.show_title;
                        node.second[ep.season].push_back(ep);
                        seen_rel[rel] = true;
                    }
                }
            } catch (const std::exception& ex) {
                std::printf("[Library] Manifest read error: %s\n", ex.what());
            }
        }

        // 2. Fallback scan catches newly dropped files not yet in library.json
        if (fs::exists(root) && fs::is_directory(root)) {
            static const std::regex kSERe(R"([Ss](\d{1,3})[Ee](\d{1,3}))");
            for (const auto& entry : fs::recursive_directory_iterator(
                     root, fs::directory_options::skip_permission_denied)) {
                if (!entry.is_regular_file()) continue;
                auto fname = entry.path().filename().string();
                if (!fname.empty() && fname[0] == '.') continue;

                std::string ext = entry.path().extension().string();
                std::transform(ext.begin(), ext.end(), ext.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (ext != ".mp4" && ext != ".mkv" && ext != ".m4v" && ext != ".avi") continue;

                std::string rel = fs::relative(entry.path(), root).generic_string();
                if (seen_rel.count(rel)) continue;

                std::vector<std::string> parts;
                for (const auto& p : fs::relative(entry.path(), root)) {
                    parts.push_back(p.string());
                }

                Episode ep;
                ep.rel_path = rel;
                ep.full_path = entry.path().string();
                ep.show_key = (parts.size() >= 2) ? parts[0] : "Videos";
                ep.show_title = strip_year_suffix(ep.show_key);

                std::string stem = entry.path().stem().string();
                std::smatch m;
                if (std::regex_search(stem, m, kSERe)) {
                    ep.season = std::stoi(m[1].str());
                    ep.episode = std::stoi(m[2].str());
                }
                ep.title = clean_fallback_title(stem);
                if (ep.title.empty()) {
                    char buf[32];
                    std::snprintf(buf, sizeof(buf), "Episode %02d", ep.episode);
                    ep.title = buf;
                }

                auto& node = tree[ep.show_key];
                node.first = ep.show_title;
                node.second[ep.season].push_back(ep);
            }
        }

        // 3. Flatten sorted into vectors
        for (auto& [key, val] : tree) {
            Show sh;
            sh.key = key;
            sh.title = val.first;
            for (auto& [snum, eps] : val.second) {
                std::sort(eps.begin(), eps.end(), [](const Episode& a, const Episode& b) {
                    if (a.episode != b.episode) return a.episode < b.episode;
                    return a.rel_path < b.rel_path;
                });
                Season se;
                se.number = snum;
                se.episodes = std::move(eps);
                sh.seasons.push_back(std::move(se));
            }
            if (!sh.seasons.empty()) {
                shows.push_back(std::move(sh));
            }
        }

        std::printf("[Library] Loaded %zu show(s) from %s\n", shows.size(), root.c_str());
    }

    int find_show(const std::string& key) const {
        for (size_t i = 0; i < shows.size(); ++i) {
            if (shows[i].key == key) return static_cast<int>(i);
        }
        return -1;
    }

    bool find_episode(const std::string& rel, int& out_sh, int& out_se, int& out_ep) const {
        for (size_t i = 0; i < shows.size(); ++i) {
            for (size_t j = 0; j < shows[i].seasons.size(); ++j) {
                for (size_t k = 0; k < shows[i].seasons[j].episodes.size(); ++k) {
                    if (shows[i].seasons[j].episodes[k].rel_path == rel) {
                        out_sh = static_cast<int>(i);
                        out_se = static_cast<int>(j);
                        out_ep = static_cast<int>(k);
                        return true;
                    }
                }
            }
        }
        return false;
    }
};

struct ShowResume {
    std::string rel_path;
    double pos_sec = 0.0;
};

struct EpProgress {
    double pos_sec = 0.0;
    double dur_sec = 0.0;
    bool watched = false;
};

// Crash-safe atomic JSON state & settings persisted on ext4
class StateStore {
public:
    std::string filepath;
    std::string last_show_key;
    float brightness = 1.0f;       // 0.20 .. 1.00 (software night dimming)
    int hud_timeout_sec = 5;       // 3, 5, 8, or 0 (never auto-hide)
    bool debug_overlay = false;    // FPS / frame time / res toggle
    bool scanlines = false;        // Subtle CRT scanlines (off by default)
    bool vignette = true;          // Soft corner darkening matching bezel
    bool fill_4x3 = false;         // panscan=1.0 zoom to crop widescreen bars
    bool channel_sfx = true;       // Subtle 80ms tuner click + static on Ch-/Ch+

    std::map<std::string, ShowResume> show_resume;
    std::map<std::string, EpProgress> ep_progress;

    void load(const std::string& path) {
        filepath = path;
        if (!fs::exists(path)) return;
        try {
            std::ifstream f(path);
            json d = json::parse(f);
            last_show_key = d.value("last_show_key", "");
            brightness = std::clamp(d.value("brightness", 1.0f), 0.20f, 1.0f);
            hud_timeout_sec = d.value("hud_timeout_sec", 5);
            debug_overlay = d.value("debug_overlay", false);
            scanlines = d.value("scanlines", false);
            vignette = d.value("vignette", true);
            fill_4x3 = d.value("fill_4x3", false);
            channel_sfx = d.value("channel_sfx", true);

            if (d.contains("show_resume") && d["show_resume"].is_object()) {
                for (auto& [k, v] : d["show_resume"].items()) {
                    show_resume[k] = {v.value("rel_path", ""), v.value("pos_sec", 0.0)};
                }
            }
            if (d.contains("ep_progress") && d["ep_progress"].is_object()) {
                for (auto& [k, v] : d["ep_progress"].items()) {
                    ep_progress[k] = {v.value("pos_sec", 0.0),
                                      v.value("dur_sec", 0.0),
                                      v.value("watched", false)};
                }
            }
            std::printf("[State] Loaded from %s\n", path.c_str());
        } catch (const std::exception& ex) {
            std::printf("[State] Corrupt state ignored: %s\n", ex.what());
        }
    }

    void update_episode(const std::string& show_key, const std::string& rel_path,
                        double pos_sec, double dur_sec, bool mark_watched = false) {
        last_show_key = show_key;
        show_resume[show_key] = {rel_path, mark_watched ? 0.0 : pos_sec};
        auto& ep = ep_progress[rel_path];
        ep.pos_sec = mark_watched ? 0.0 : pos_sec;
        if (dur_sec > 0.0) ep.dur_sec = dur_sec;
        if (mark_watched) ep.watched = true;
    }

    void save() const {
        if (filepath.empty()) return;
        json d;
        d["last_show_key"] = last_show_key;
        d["brightness"] = brightness;
        d["hud_timeout_sec"] = hud_timeout_sec;
        d["debug_overlay"] = debug_overlay;
        d["scanlines"] = scanlines;
        d["vignette"] = vignette;
        d["fill_4x3"] = fill_4x3;
        d["channel_sfx"] = channel_sfx;

        json sr = json::object();
        for (const auto& [k, v] : show_resume) {
            sr[k] = {{"rel_path", v.rel_path}, {"pos_sec", v.pos_sec}};
        }
        d["show_resume"] = sr;

        json ep = json::object();
        for (const auto& [k, v] : ep_progress) {
            ep[k] = {{"pos_sec", v.pos_sec}, {"dur_sec", v.dur_sec}, {"watched", v.watched}};
        }
        d["ep_progress"] = ep;

        fs::path target(filepath);
        fs::path tmp = target.parent_path() / (target.filename().string() + ".tmp");
        try {
            if (!target.parent_path().empty()) {
                fs::create_directories(target.parent_path());
            }
            {
                std::ofstream f(tmp, std::ios::trunc);
                f << d.dump(2);
                f.flush();
            }
            std::rename(tmp.c_str(), target.c_str());
        } catch (const std::exception& ex) {
            std::printf("[State] Save error: %s\n", ex.what());
        }
    }
};
// Synthesizes a subtle 80ms mono tuner thunk + soft CRT static WAV into /tmp (tmpfs)
// and plays it on demand via aplay so no second ALSA stream stays open while idle.
class ChannelSfx {
public:
    void init(bool enabled_platform) {
        enabled_ = enabled_platform;
        if (!enabled_) return;

        constexpr uint32_t kRate = 48000;
        constexpr float kDurSec = 0.080f;
        constexpr uint32_t kSamples = static_cast<uint32_t>(kRate * kDurSec);
        constexpr uint32_t kDataBytes = kSamples * sizeof(int16_t);
        constexpr uint32_t kRiffSize = 36 + kDataBytes;

        std::ofstream f(wav_path_, std::ios::binary | std::ios::trunc);
        if (!f) {
            std::printf("[SFX] Could not write %s\n", wav_path_);
            enabled_ = false;
            return;
        }

        auto w32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
        auto w16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };

        // Standard 44-byte RIFF/WAVE PCM header (mono, 16-bit, 48 kHz)
        f.write("RIFF", 4); w32(kRiffSize); f.write("WAVE", 4);
        f.write("fmt ", 4); w32(16); w16(1); w16(1);
        w32(kRate); w32(kRate * 2); w16(2); w16(16);
        f.write("data", 4); w32(kDataBytes);

        // Deterministic PRNG + gentle 1-pole low-pass for warm analog hiss
        uint32_t rng = 0x12345678u;
        float lp = 0.0f;
        float phase = 0.0f;

        for (uint32_t i = 0; i < kSamples; ++i) {
            float t = static_cast<float>(i) / static_cast<float>(kRate);

            // Soft white noise -> low-pass static wisp
            rng = rng * 1664525u + 1013904223u;
            float white = (static_cast<int32_t>(rng) / 2147483648.0f);
            lp += 0.28f * (white - lp);
            float attack = std::min(1.0f, t / 0.002f);
            float hiss_env = attack * std::exp(-t * 38.0f);

            // Brief damped mechanical knob thunk (190 Hz -> 75 Hz)
            float freq = 75.0f + 115.0f * std::exp(-t * 110.0f);
            phase += 2.0f * 3.1415926f * freq / static_cast<float>(kRate);
            float thunk = std::sin(phase) * std::exp(-t * 140.0f);

            float sample = std::clamp((lp * hiss_env * 0.42f + thunk * 0.28f) * 0.65f, -0.95f, 0.95f);
            int16_t pcm = static_cast<int16_t>(sample * 32767.0f);
            f.write(reinterpret_cast<const char*>(&pcm), 2);
        }
        std::printf("[SFX] Generated %s (80ms mono)\n", wav_path_);
    }

    void play() {
        if (!enabled_) return;
        bool expected = false;
        if (!playing_.compare_exchange_strong(expected, true)) return;

        std::thread([this]() {
            int rc = std::system("aplay -q /tmp/lf_ch.wav >/dev/null 2>&1");
            (void)rc;
            playing_ = false;
        }).detach();
    }

private:
    static constexpr const char* wav_path_ = "/tmp/lf_ch.wav";
    bool enabled_ = false;
    std::atomic<bool> playing_{false};
};