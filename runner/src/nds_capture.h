#pragma once
// Headless presented-frame capture for the interactive frontend. No window is
// shown, no audio device is opened and no desktop input is read: SDL's dummy
// drivers run the real frontend loop (adaptive widescreen compositor, title
// patches, audio mixer) and the finished screens are composed into the
// requested canvas and written as PNG.
//   --capture-out DIR        DIR/frame_%06d.png (composed canvas)
//   --capture-size WxH       canvas size (default 1920x1080)
//   --capture-layout L       stacked (as the window presents it, default) | top-large
//   --capture-from/--capture-to N    inclusive DS-frame range
//   --capture-every K        PNG sampling stride within that range
//   --capture-wav FILE       mixed stereo output at the DS mixer rate (32728 Hz)
//   --input-script FILE      "<frame> TOKEN[+TOKEN...]", '-' releases. Tokens: A B X Y L R
//                            START SELECT UP DOWN LEFT RIGHT, TOUCH:x,y, AIM:dx,dy (MPH aim)
//   --exit-at-frame N        stop after N frames
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "presentation_geometry.h"

// Opaque ARGB8888 canvas -> RGB PNG (recomp-presentation-core encoder);
// defined in frontend.cpp so the encoder is compiled once.
bool nds_capture_write_png(const std::string& path, const uint32_t* pixels,
                           int width, int height);

struct NdsCaptureOptions {
    bool enabled = false;
    std::string out_dir, wav_path, input_path, layout = "stacked";
    int width = 1920, height = 1080;
    long from = 1, to = -1, every = 1, exit_at = 0;
};

class NdsCapture {
public:
    struct Input {
        uint16_t keys = 0;  // active-high, frontend key_bit() layout
        bool touch = false;
        int tx = 0, ty = 0;
        int aim_x = 0, aim_y = 0;
    };
    NdsCaptureOptions opt;

    NdsCapture() = default;
    NdsCapture(const NdsCapture&) = delete;
    NdsCapture& operator=(const NdsCapture&) = delete;
    ~NdsCapture() {
        if (wav_) std::fclose(wav_);
    }

    void open(int wav_rate) {
        if (!opt.input_path.empty()) load_script();
        if (!opt.out_dir.empty()) std::filesystem::create_directories(opt.out_dir);
        if (!opt.wav_path.empty()) {
            wav_ = std::fopen(opt.wav_path.c_str(), "wb");
            rate_ = wav_rate;
            if (!wav_ || !header(0)) {
                if (wav_) std::fclose(wav_);
                wav_ = nullptr;
                throw std::runtime_error("cannot start WAV '" + opt.wav_path + "'");
            }
        }
    }
    bool failed() const { return failed_; }
    Input input_for(long frame) const {
        Input held;
        for (const auto& s : steps_) { if (s.first > frame) break; held = s.second; }
        return held;
    }
    void audio(long frame, const int16_t* samples, size_t frames) {
        if (failed_ || !wav_ || frames == 0 || !in_range(frame)) return;
        const size_t written = std::fwrite(samples, 4, frames, wav_);
        wav_frames_ += written;
        if (written != frames) {
            std::fprintf(stderr, "capture: cannot write WAV '%s'\n", opt.wav_path.c_str());
            failed_ = true;
        }
    }
    // ARGB8888 top (tw x th) and bottom (bw x bh) screens -> canvas -> PNG.
    void frame(long number, const uint32_t* top, int tw, const uint32_t* bottom, int bw,
               int th = 192, int bh = 192) {
        if (failed_ || opt.out_dir.empty() || !in_range(number) ||
            (number - std::max(1l, opt.from)) % opt.every != 0) return;
        const int W = opt.width, H = opt.height;
        canvas_.assign(size_t(W) * H, 0xFF141414u);
        const int logical_tw = (th > 192 && th % 192 == 0) ? tw / (th / 192) : tw;
        const int logical_bw = (bh > 192 && bh % 192 == 0) ? bw / (bh / 192) : bw;
        if (opt.layout == "top-large") {
            // Top screen fills the canvas height; the touch screen sits inset at the bottom-right.
            const NdsWindowCanvas canvas{logical_tw, 192, NdsCanvasFit::Adaptive};
            const auto t = nds_canvas_rect_to_device(nds_canvas_layout(canvas, W, H), canvas, {0, 0, logical_tw, 192});
            blit(top, tw, th, t.x, t.y, t.w, t.h);
            const int bw_px = W / 4, bh_px = bw_px * 192 / std::max(logical_bw, 1);
            blit(bottom, bw, bh, W - bw_px - W / 64, H - bh_px - H / 36, bw_px, bh_px);
        } else {
            // The window's stacked arrangement, fitted to the capture canvas.
            const auto placement = nds_screen_placement(NdsScreenLayout::Stacked, logical_tw, logical_bw);
            const NdsWindowCanvas canvas{placement.width, placement.height, NdsCanvasFit::Adaptive};
            const auto layout = nds_canvas_layout(canvas, W, H);
            const uint32_t* sources[2]{top, bottom};
            const int widths[2]{tw, bw};
            const int heights[2]{th, bh};
            for (int screen = 0; screen < 2; ++screen) {
                const auto r = nds_canvas_rect_to_device(layout, canvas, placement.screens[screen]);
                blit(sources[screen], widths[screen], heights[screen], r.x, r.y, r.w, r.h);
            }
        }
        char name[64];
        std::snprintf(name, sizeof name, "frame_%06ld.png", number);
        const std::string path = (std::filesystem::path(opt.out_dir) / name).string();
        if (nds_capture_write_png(path, canvas_.data(), W, H)) {
            ++written_;
        } else {
            std::fprintf(stderr, "capture: cannot write frame '%s'\n", path.c_str());
            failed_ = true;
        }
    }
    void finish(long frames) {
        if (!opt.enabled) return;
        if (wav_) {
            const bool finalized = header(wav_frames_ * 4);
            const int result = std::fclose(wav_);
            wav_ = nullptr;
            if (!finalized || result != 0) {
                std::fprintf(stderr, "capture: cannot finalize WAV '%s'\n", opt.wav_path.c_str());
                failed_ = true;
            }
        }
        std::fprintf(stderr, "capture: %llu frames written, %llu audio samples (%d Hz), present size %dx%d (%ld simulated)\n",
            (unsigned long long)written_, (unsigned long long)wav_frames_, rate_, opt.width, opt.height, frames);
    }

private:
    std::vector<std::pair<long, Input>> steps_;
    std::FILE* wav_ = nullptr;
    uint64_t wav_frames_ = 0, written_ = 0;
    int rate_ = 32728;
    bool failed_ = false;
    std::vector<uint32_t> canvas_;

    bool in_range(long frame) const {
        return frame >= std::max(1l, opt.from) && (opt.to < 0 || frame <= opt.to);
    }

    static uint16_t key(const std::string& n) {
        if (n == "A") return 1u << 0;      if (n == "B") return 1u << 1;
        if (n == "SELECT") return 1u << 2; if (n == "START") return 1u << 3;
        if (n == "RIGHT") return 1u << 4;  if (n == "LEFT") return 1u << 5;
        if (n == "UP") return 1u << 6;     if (n == "DOWN") return 1u << 7;
        if (n == "R") return 1u << 8;      if (n == "L") return 1u << 9;
        if (n == "X") return 1u << 10;     if (n == "Y") return 1u << 11;
        if (n == "-" || n.empty()) return 0;
        throw std::runtime_error("unknown button " + n + " in --input-script");
    }
    void load_script() {
        std::ifstream in(opt.input_path);
        if (!in) throw std::runtime_error("cannot read --input-script");
        std::string line;
        while (std::getline(in, line)) {
            auto hash = line.find('#'); if (hash != std::string::npos) line.resize(hash);
            std::istringstream s(line); long f; std::string b;
            if (!(s >> f)) continue;
            s >> b;
            Input held; std::istringstream t(b); std::string tok;
            while (std::getline(t, tok, '+')) {
                if (tok.rfind("TOUCH:", 0) == 0) { held.touch = std::sscanf(tok.c_str() + 6, "%d,%d", &held.tx, &held.ty) == 2; }
                else if (tok.rfind("AIM:", 0) == 0) { std::sscanf(tok.c_str() + 4, "%d,%d", &held.aim_x, &held.aim_y); }
                else held.keys |= key(tok);
            }
            steps_.emplace_back(f, held);
        }
        std::stable_sort(steps_.begin(), steps_.end(), [](auto& a, auto& b) { return a.first < b.first; });
    }
    // Bilinear blit of a sw x sh ARGB screen into the canvas rectangle.
    void blit(const uint32_t* src, int sw, int sh, int dx, int dy, int dw, int dh) {
        if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0 || !src) return;
        for (int y = 0; y < dh; ++y) {
            const int cy = dy + y; if (cy < 0 || cy >= opt.height) continue;
            const double fy = (y + 0.5) * double(sh) / dh - 0.5;
            const int y0 = std::clamp(int(std::floor(fy)), 0, sh - 1), y1 = std::min(y0 + 1, sh - 1);
            const double wy = std::clamp(fy - y0, 0.0, 1.0);
            for (int x = 0; x < dw; ++x) {
                const int cx = dx + x; if (cx < 0 || cx >= opt.width) continue;
                const double fx = (x + 0.5) * sw / double(dw) - 0.5;
                const int x0 = std::clamp(int(std::floor(fx)), 0, sw - 1), x1 = std::min(x0 + 1, sw - 1);
                const double wx = std::clamp(fx - x0, 0.0, 1.0);
                uint32_t out = 0xFF000000u;
                for (int sh = 0; sh <= 16; sh += 8) {
                    auto c = [&](int xx, int yy) { return double((src[size_t(yy) * sw + xx] >> sh) & 255); };
                    const double v = (c(x0, y0) * (1 - wx) + c(x1, y0) * wx) * (1 - wy) + (c(x0, y1) * (1 - wx) + c(x1, y1) * wx) * wy;
                    out |= uint32_t(v + 0.5) << sh;
                }
                canvas_[size_t(cy) * opt.width + cx] = out;
            }
        }
    }
    bool header(uint64_t data) {
        uint8_t h[44]; std::memcpy(h, "RIFF", 4); uint32_t v = uint32_t(36 + data); std::memcpy(h + 4, &v, 4);
        std::memcpy(h + 8, "WAVEfmt ", 8); uint32_t len = 16, rate = uint32_t(rate_), bps = rate * 4; uint16_t pcm = 1, ch = 2, bits = 16, align = 4;
        std::memcpy(h + 16, &len, 4); std::memcpy(h + 20, &pcm, 2); std::memcpy(h + 22, &ch, 2); std::memcpy(h + 24, &rate, 4);
        std::memcpy(h + 28, &bps, 4); std::memcpy(h + 32, &align, 2); std::memcpy(h + 34, &bits, 2); std::memcpy(h + 36, "data", 4);
        uint32_t d = uint32_t(data); std::memcpy(h + 40, &d, 4);
        return std::fseek(wav_, 0, SEEK_SET) == 0 &&
            std::fwrite(h, 1, sizeof h, wav_) == sizeof h &&
            std::fseek(wav_, 0, SEEK_END) == 0;
    }
};
