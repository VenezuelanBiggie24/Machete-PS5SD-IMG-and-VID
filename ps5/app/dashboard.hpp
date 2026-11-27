// PS5SD's screen: a dashboard built from ps5-homebrew-ui's components, in the
// design language of the kit's "Pulse" design (night-blue tiles on a dot
// matrix, one accent per tile, tracked capitals for labels, mono numerals).
//
// What it shows, read from a snapshot of AppStatus (app_status.hpp):
//   - the app, its state and the address to type into a browser;
//   - the running job: prompt, progress, speed, time left, the live preview;
//   - the last finished image, and a strip of the recent ones;
//   - the direct memory pool and the tail of the log.
//
// One frame is update(snapshot, dt), then compose(renderer, version), then the
// platform presents the renderer. main.cpp and scripts/preview-app-ui.sh make
// the same calls, so the PC preview proves the wiring.
//
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "app_status.hpp"
#include "core/tween.hpp"
#include "gfx/backdrop_spec.hpp"
#include "gfx/draw_list.hpp"
#include "gfx/font.hpp"
#include "ui/components/badge.hpp"
#include "ui/components/progress.hpp"
#include "ui/components/stat.hpp"
#include "ui/fonts.hpp"
#include "ui/motion.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace hui::gfx {
class Renderer;
}

namespace ps5sd {

class Dashboard {
  public:
    Dashboard();
    Dashboard(const Dashboard &)             = delete;
    Dashboard & operator=(const Dashboard &) = delete;
    ~Dashboard();

    // Loads the fonts. font_path is the title's DejaVu Sans Mono (the one
    // scripts/build-app.sh has always copied); Inter and Montserrat are read
    // from the same folder. Needs a current GL context.
    bool load(hui::gfx::Renderer & renderer, const std::string & font_path);

    // Takes the new state and advances the animations by dt seconds. Decodes
    // at most one finished image and uploads the textures it needs (GL).
    void update(const AppStatus::Snapshot & s, float dt);

    // Queues the frame on the renderer: the backdrop, then the tiles.
    void compose(hui::gfx::Renderer & renderer, const char * version, const char * build = nullptr);

    // Shows the log in place of the recent images, or back (for a button once
    // the main loop reads the controller).
    void toggle_log() { log_open_ = !log_open_; }
    bool log_open() const { return log_open_; }

    // Toggles ambient gallery screensaver mode on TV.
    void toggle_screensaver() {
        if (pictures_.empty()) {
            screensaver_active_ = false;
            return;
        }
        screensaver_active_ = !screensaver_active_;
        if (!screensaver_active_) idle_time_ = 0.0f;
    }
    bool screensaver_active() const { return screensaver_active_; }
    void wake_screensaver() {
        idle_time_ = 0.0f;
        screensaver_active_ = false;
    }
    void note_input() {
        idle_time_ = 0.0f;
    }

    // Fullscreen Cinema Gallery mode on TV.
    void toggle_fullscreen() {
        if (pictures_.empty()) {
            fullscreen_gallery_ = false;
            return;
        }
        fullscreen_gallery_ = !fullscreen_gallery_;
    }
    bool fullscreen_gallery() const { return fullscreen_gallery_; }
    void close_fullscreen() { fullscreen_gallery_ = false; }
    bool has_pictures() const { return !pictures_.empty(); }

    // On-screen virtual pointer cursor controlled by DualSense analog stick or touchpad.
    void move_cursor(float stick_x, float stick_y, float dt);
    void set_cursor_pos(float x, float y);
    bool cursor_active() const { return cursor_active_ && cursor_timer_ > 0.0f; }
    float cursor_x() const { return cursor_x_; }
    float cursor_y() const { return cursor_y_; }
    bool handle_cursor_click();

    // Cycles the active gallery image with DualSense L1/R1 or D-Pad.
    void cycle_picture(int delta) {
        if (pictures_.empty()) return;
        const int n = static_cast<int>(pictures_.size());
        selected_picture_index_ = (selected_picture_index_ + delta) % n;
        if (selected_picture_index_ < 0) selected_picture_index_ += n;
    }
    int selected_picture() const { return selected_picture_index_; }

    std::string current_picture_path() const {
        if (pictures_.empty() || selected_picture_index_ < 0 ||
            selected_picture_index_ >= static_cast<int>(pictures_.size())) {
            return "";
        }
        return pictures_[selected_picture_index_].path;
    }

    std::string current_picture_prompt() const {
        if (pictures_.empty() || selected_picture_index_ < 0 ||
            selected_picture_index_ >= static_cast<int>(pictures_.size())) {
            return "";
        }
        return pictures_[selected_picture_index_].prompt;
    }

    // Skips the entrance animation and the springs' travel (the PC preview
    // calls it before a picture; the console never does).
    void settle();

  private:
    // A GL texture and what it holds.
    struct Texture {
        uint32_t id     = 0;
        int      width  = 0;
        int      height = 0;
    };
    // A finished creation the dashboard has met: its thumbnail, and the large
    // picture while it is the active selection.
    struct Picture {
        std::string path;
        std::string thumb_path;
        std::string prompt;
        Texture     thumb;
        Texture     large;
        bool        is_video = false;
        bool        failed   = false;
    };

    bool load_font(const std::string & path, hui::gfx::Font & font, hui::ui::FontRef & ref);
    void upload(Texture & texture, int width, int height, const uint8_t * rgba);
    void release(Texture & texture);
    void sync_pictures(const AppStatus::Snapshot & s);
    void sync_preview(const AppStatus::Snapshot & s);
    void sync_components(float dt);

    // Drawing, all const: the frame is a pure function of the state.
    void draw(hui::gfx::DrawList & list, const char * version, const char * build = nullptr) const;
    void draw_header(hui::gfx::DrawList & list, const char * version, const char * build = nullptr) const;
    void draw_server(hui::gfx::DrawList & list, const hui::gfx::Rect & r) const;
    void sync_qr();
    // The QR code of the web UI's address, its right edge at right, centred on cy; its width.
    float draw_qr(hui::gfx::DrawList & list, float right, float cy, float target_px = 132.0f) const;
    void draw_activity(hui::gfx::DrawList & list, const hui::gfx::Rect & r) const;
    void draw_image(hui::gfx::DrawList & list, const hui::gfx::Rect & r) const;
    void draw_recent(hui::gfx::DrawList & list, const hui::gfx::Rect & r) const;
    void draw_memory(hui::gfx::DrawList & list, const hui::gfx::Rect & r) const;
    void draw_footer(hui::gfx::DrawList & list) const;
    void draw_cursor(hui::gfx::DrawList & list) const;
    void draw_fullscreen_gallery(hui::gfx::DrawList & list) const;
    void draw_stat(hui::gfx::DrawList & list, const char * name, const std::string & value, float x,
                   float baseline) const;
    void draw_panel(hui::gfx::DrawList & list, const hui::gfx::Rect & r, float radius, hui::gfx::Color accent,
                    float lit) const;
    float caps(hui::gfx::DrawList & list, const std::string & text, float x, float baseline, float size,
               hui::gfx::Color color, hui::gfx::Align align = hui::gfx::Align::left) const;
    hui::ui::Canvas canvas(hui::gfx::DrawList & list) const;
    hui::gfx::Color state_color(AppStatus::State state) const;

    hui::gfx::Renderer * renderer_ = nullptr;
    hui::gfx::Font       regular_font_, semibold_font_, display_font_, mono_font_;
    hui::ui::Fonts       fonts_;
    hui::ui::Theme       theme_;
    hui::gfx::BackdropSpec backdrop_;
    hui::gfx::DrawList     scene_;  // the renderer keeps a pointer to it until the frame is presented

    AppStatus::Snapshot snap_;
    float               clock_ = 0;  // seconds since the first frame
    float               age_   = 0;  // the same, for the entrance
    bool                log_open_ = false;
    bool                screensaver_active_ = false;
    bool                fullscreen_gallery_ = false;
    float               idle_time_ = 0.0f;
    int                 selected_picture_index_ = 0;
    bool                loaded_   = false;
    float               cursor_x_ = 960.0f;
    float               cursor_y_ = 540.0f;
    bool                cursor_active_ = false;
    float               cursor_timer_ = 0.0f;

    // The state's colour, eased, so a change of state recolours the screen.
    hui::ui::SpringColor accent_;
    bool                 accent_set_ = false;
    hui::tween::Spring   reveal_;  // the large picture's fade in

    // Components (ps5-homebrew-ui's own): they keep their springs here.
    hui::ui::Chip        state_chip_;
    hui::ui::ProgressBar progress_;
    hui::ui::ProgressBar memory_;
    hui::ui::Spinner     spinner_;
    hui::ui::EmptyState  empty_;
    bool                 progress_shown_ = false;

    Texture                preview_;
    uint64_t               preview_serial_ = 0;
    std::vector<uint8_t>   scratch_;  // RGBA of a preview frame
    std::vector<Picture>   pictures_;  // newest first, the snapshot's recent list
    std::string            shown_key_;  // what the large image area shows, to fade on a change

    // The address as a QR code (qrcodegen), made again only when the text changes.
    std::string            qr_text_;
    int                    qr_size_ = 0;  // modules a side, 0 for none
    std::vector<uint8_t>   qr_;           // qr_size_ * qr_size_, 1 for dark
};

}  // namespace ps5sd
