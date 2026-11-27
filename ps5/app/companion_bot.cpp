// SPDX-License-Identifier: GPL-3.0-or-later
#include "companion_bot.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

#include "https_client.hpp"
#include "json.hpp"

namespace ps5sd {

namespace {

constexpr const char * kTelegramApiBase   = "https://api.telegram.org/bot";
constexpr size_t       kMaxTgUploadBytes  = 50ULL * 1024ULL * 1024ULL;
constexpr size_t       kMaxTgCaptionBytes = 950;

std::string html_escape(const std::string & s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '&':
                out += "&amp;";
                break;
            case '<':
                out += "&lt;";
                break;
            case '>':
                out += "&gt;";
                break;
            default:
                out.push_back(static_cast<char>(c));
                break;
        }
    }
    return out;
}

std::string truncate_utf8(const std::string & s, size_t max_bytes) {
    if (s.size() <= max_bytes) {
        return s;
    }
    size_t i = max_bytes;
    while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0u) == 0x80u) {
        --i;
    }
    return s.substr(0, i);
}

std::string trim_ws(const std::string & s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) {
        ++a;
    }
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) {
        --b;
    }
    return s.substr(a, b - a);
}

std::string ascii_lower(std::string s) {
    for (char & c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool is_all_digits(const std::string & s) {
    if (s.empty()) {
        return false;
    }
    for (unsigned char c : s) {
        if (!std::isdigit(c)) {
            return false;
        }
    }
    return true;
}

// Extracts "/cmd" (lowercased, with @BotName stripped) and the remaining trimmed argument.
std::pair<std::string, std::string> parse_command(const std::string & raw) {
    const std::string t = trim_ws(raw);
    if (t.empty() || t[0] != '/') {
        return { "", t };
    }
    size_t end_tok = 0;
    while (end_tok < t.size() && !std::isspace(static_cast<unsigned char>(t[end_tok]))) {
        ++end_tok;
    }
    std::string tok = t.substr(0, end_tok);
    const size_t at = tok.find('@');
    if (at != std::string::npos) {
        tok = tok.substr(0, at);
    }
    const std::string arg = end_tok < t.size() ? trim_ws(t.substr(end_tok)) : "";
    return { ascii_lower(tok), arg };
}

bool ends_with_ci(const std::string & s, const std::string & suffix) {
    if (s.size() < suffix.size()) {
        return false;
    }
    return ascii_lower(s.substr(s.size() - suffix.size())) == suffix;
}

std::string basename_only(const std::string & path) {
    const size_t pos = path.find_last_of('/');
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

bool file_readable(const std::string & path, size_t * size_out = nullptr) {
    struct stat st = {};
    if (::stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    if (size_out) {
        *size_out = static_cast<size_t>(st.st_size);
    }
    return true;
}

bool sleep_interruptible(const std::atomic<bool> & running, int total_ms) {
    int elapsed = 0;
    while (running && elapsed < total_ms) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        elapsed += 200;
    }
    return running.load();
}

}  // namespace

CompanionBot & CompanionBot::instance() {
    static CompanionBot bot;
    return bot;
}

bool CompanionBot::is_healthy() const {
    std::lock_guard<std::mutex> lk(mu_);
    return running_.load() && healthy_;
}

std::string CompanionBot::last_error() const {
    std::lock_guard<std::mutex> lk(mu_);
    return last_error_;
}

void CompanionBot::start(const std::string & token, const std::string & allowed_chat_id,
                         GenerateCallback gen_fn, StatusCallback status_fn,
                         ModelsCallback models_fn, SwitchCallback switch_fn,
                         ModelIdsCallback ids_fn, TurboCallback turbo_fn,
                         GalleryCallback gallery_fn, CancelCallback cancel_fn) {
    stop();
    if (token.empty()) {
        std::lock_guard<std::mutex> lk(mu_);
        token_.clear();
        allowed_chat_id_ = allowed_chat_id;
        healthy_         = false;
        last_error_      = "Telegram bot token is empty.";
        return;
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        token_           = token;
        allowed_chat_id_ = allowed_chat_id;
        gen_fn_          = std::move(gen_fn);
        status_fn_       = std::move(status_fn);
        models_fn_       = std::move(models_fn);
        switch_fn_       = std::move(switch_fn);
        ids_fn_          = std::move(ids_fn);
        turbo_fn_        = std::move(turbo_fn);
        gallery_fn_      = std::move(gallery_fn);
        cancel_fn_       = std::move(cancel_fn);
        state_           = BotState::IDLE;
        active_job_id_.clear();
        healthy_         = false;
        last_error_.clear();
        last_update_id_  = 0;
    }

    running_ = true;
    worker_  = std::thread(&CompanionBot::poll_loop, this);
    std::fprintf(stderr, "[telegram] companion bot started (chat_id=%s)\n",
                 allowed_chat_id.empty() ? "auto-pair" : allowed_chat_id.c_str());
}

void CompanionBot::stop() {
    CancelCallback cancel_copy;
    std::string    job_copy;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cancel_copy = cancel_fn_;
        job_copy    = active_job_id_;
    }

    const bool was_running = running_.exchange(false);
    if (was_running && cancel_copy && generating_.load()) {
        cancel_copy(job_copy);
    }

    if (worker_.joinable()) {
        worker_.join();
    }
    if (gen_worker_.joinable()) {
        gen_worker_.join();
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        healthy_ = false;
        active_job_id_.clear();
    }
}

std::string CompanionBot::build_menu_markup(BotState st) const {
    nlohmann::json keyboard = nlohmann::json::array();

    if (st == BotState::AWAITING_PROMPT_IMG || st == BotState::AWAITING_PROMPT_VID) {
        keyboard.push_back({ "Cancel" });
    } else if (st == BotState::SETTINGS_MENU) {
        keyboard.push_back({ "Steps", "CFG" });
        keyboard.push_back({ "Size", "Frames" });
        keyboard.push_back({ "Back" });
    } else if (st == BotState::AWAITING_STEPS) {
        keyboard.push_back({ "4", "8", "12", "20", "30" });
        keyboard.push_back({ "Back" });
    } else if (st == BotState::AWAITING_CFG) {
        keyboard.push_back({ "1.0", "3.5", "5.0", "7.0" });
        keyboard.push_back({ "Back" });
    } else if (st == BotState::AWAITING_SIZE) {
        keyboard.push_back({ "512x512", "768x768", "1024x1024" });
        keyboard.push_back({ "1024x576", "768x1024", "Back" });
    } else if (st == BotState::AWAITING_FRAMES) {
        keyboard.push_back({ "17", "25", "33", "49" });
        keyboard.push_back({ "Back" });
    } else if (st == BotState::AWAITING_MODEL) {
        ModelIdsCallback ids_copy;
        {
            std::lock_guard<std::mutex> lk(mu_);
            ids_copy = ids_fn_;
        }
        std::vector<std::string> ids = ids_copy ? ids_copy() : std::vector<std::string>{};
        std::vector<std::string> row;
        for (size_t i = 0; i < ids.size() && i < 12; ++i) {
            row.push_back(std::to_string(i + 1) + ". " + ids[i]);
            if (row.size() == 2) {
                keyboard.push_back(row);
                row.clear();
            }
        }
        if (!row.empty()) {
            keyboard.push_back(row);
        }
        keyboard.push_back({ "Back" });
    } else {
        keyboard.push_back({ "Generate Image", "Generate Video" });
        keyboard.push_back({ "Turbo Preset", "Last Output" });
        keyboard.push_back({ "PS5 Status", "Switch Model" });
        keyboard.push_back({ "Settings", "Cancel Job" });
    }

    nlohmann::json markup = {
        { "keyboard", keyboard },
        { "resize_keyboard", true },
        { "is_persistent", true }
    };
    return markup.dump();
}

bool CompanionBot::send_message(const std::string & chat_id, const std::string & text, bool with_menu) {
    std::string token;
    BotState    st;
    {
        std::lock_guard<std::mutex> lk(mu_);
        token = token_;
        st    = state_;
    }
    if (token.empty() || chat_id.empty()) {
        return false;
    }

    std::string tls_err;
    if (!https_init(tls_err)) {
        std::lock_guard<std::mutex> lk(mu_);
        healthy_    = false;
        last_error_ = tls_err;
        return false;
    }

    nlohmann::json body = {
        { "chat_id", chat_id },
        { "text", text },
        { "parse_mode", "HTML" }
    };
    if (with_menu) {
        body["reply_markup"] = nlohmann::json::parse(build_menu_markup(st), nullptr, false);
    }

    HttpClient  client;
    client.set_timeout(15);
    std::string resp_text;
    int         status = 0;
    std::string err;
    const std::string url = std::string(kTelegramApiBase) + token + "/sendMessage";
    if (!http_post_bytes(client, url, "application/json", body.dump(), resp_text, status, err)) {
        std::fprintf(stderr, "[telegram] sendMessage failed: %s\n", err.c_str());
        return false;
    }
    if (status < 200 || status >= 300) {
        std::fprintf(stderr, "[telegram] sendMessage HTTP %d: %s\n", status, resp_text.c_str());
        return false;
    }
    return true;
}

bool CompanionBot::send_media(const std::string & chat_id, const std::string & media_path,
                              const std::string & caption, std::string * error_out) {
    std::string token;
    {
        std::lock_guard<std::mutex> lk(mu_);
        token = token_;
    }
    if (token.empty() || chat_id.empty()) {
        if (error_out) {
            *error_out = "Telegram bot token or chat ID is missing.";
        }
        return false;
    }

    size_t file_size = 0;
    if (!file_readable(media_path, &file_size)) {
        if (error_out) {
            *error_out = "Output file does not exist: " + media_path;
        }
        return false;
    }
    if (file_size == 0) {
        if (error_out) {
            *error_out = "Output file is empty.";
        }
        return false;
    }
    if (file_size > kMaxTgUploadBytes) {
        if (error_out) {
            *error_out = "File exceeds Telegram 50 MB upload limit.";
        }
        return false;
    }

    std::string tls_err;
    if (!https_init(tls_err)) {
        if (error_out) {
            *error_out = tls_err;
        }
        return false;
    }

    std::ifstream in(media_path, std::ios::binary);
    if (!in) {
        if (error_out) {
            *error_out = "Could not open file for reading.";
        }
        return false;
    }
    std::string file_bytes(file_size, '\0');
    in.read(&file_bytes[0], static_cast<std::streamsize>(file_size));
    if (!in) {
        if (error_out) {
            *error_out = "Failed while reading file bytes.";
        }
        return false;
    }

    std::string endpoint  = "sendDocument";
    std::string field     = "document";
    std::string mime      = "application/octet-stream";

    if (ends_with_ci(media_path, ".png")) {
        endpoint = "sendPhoto";
        field    = "photo";
        mime     = "image/png";
    } else if (ends_with_ci(media_path, ".jpg") || ends_with_ci(media_path, ".jpeg")) {
        endpoint = "sendPhoto";
        field    = "photo";
        mime     = "image/jpeg";
    } else if (ends_with_ci(media_path, ".mp4")) {
        endpoint = "sendVideo";
        field    = "video";
        mime     = "video/mp4";
    } else if (ends_with_ci(media_path, ".webm")) {
        endpoint = "sendVideo";
        field    = "video";
        mime     = "video/webm";
    } else if (ends_with_ci(media_path, ".webp")) {
        endpoint = "sendAnimation";
        field    = "animation";
        mime     = "image/webp";
    } else if (ends_with_ci(media_path, ".gif")) {
        endpoint = "sendAnimation";
        field    = "animation";
        mime     = "image/gif";
    }

    const std::string boundary = "----PS5SDTelegramBoundary8f3a1c9d4e2b";
    const std::string fname    = basename_only(media_path);
    const std::string safe_cap = truncate_utf8(caption, kMaxTgCaptionBytes);

    std::string payload;
    payload.reserve(file_size + 1024);

    auto add_field = [&](const std::string & name, const std::string & val) {
        payload += "--" + boundary + "\r\n";
        payload += "Content-Disposition: form-data; name=\"" + name + "\"\r\n\r\n";
        payload += val + "\r\n";
    };

    add_field("chat_id", chat_id);
    if (!safe_cap.empty()) {
        add_field("caption", safe_cap);
    }

    payload += "--" + boundary + "\r\n";
    payload += "Content-Disposition: form-data; name=\"" + field + "\"; filename=\"" + fname + "\"\r\n";
    payload += "Content-Type: " + mime + "\r\n\r\n";
    payload.append(file_bytes);
    payload += "\r\n--" + boundary + "--\r\n";

    HttpClient client;
    client.set_timeout(120);
    std::string resp_text;
    int         status = 0;
    std::string err;
    const std::string url          = std::string(kTelegramApiBase) + token + "/" + endpoint;
    const std::string content_type = "multipart/form-data; boundary=" + boundary;

    if (!http_post_bytes(client, url, content_type, payload, resp_text, status, err)) {
        if (error_out) {
            *error_out = err.empty() ? "Network error during Telegram upload." : err;
        }
        return false;
    }

    const nlohmann::json j = nlohmann::json::parse(resp_text, nullptr, false);
    if (status < 200 || status >= 300 || !j.is_object() || !j.value("ok", false)) {
        std::string desc = j.is_object() ? j.value("description", "") : "";
        if (desc.empty()) {
            desc = "Telegram HTTP " + std::to_string(status);
        }
        if (error_out) {
            *error_out = desc;
        }
        std::fprintf(stderr, "[telegram] %s error: %s\n", endpoint.c_str(), desc.c_str());
        return false;
    }

    return true;
}

bool CompanionBot::send_to_paired(const std::string & media_path, const std::string & caption,
                                  std::string * error_out) {
    std::string chat_id;
    std::string token;
    {
        std::lock_guard<std::mutex> lk(mu_);
        chat_id = allowed_chat_id_;
        token   = token_;
    }
    if (token.empty()) {
        if (error_out) {
            *error_out = "Telegram bot token is not configured.";
        }
        return false;
    }
    if (chat_id.empty()) {
        if (error_out) {
            *error_out = "No paired Telegram chat ID. Send /start to your bot in Telegram first.";
        }
        return false;
    }
    return send_media(chat_id, media_path, caption, error_out);
}

void CompanionBot::poll_loop() {
    bool       first_poll = true;
    HttpClient client;

    while (running_) {
        std::string tls_err;
        if (!https_init(tls_err)) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                healthy_    = false;
                last_error_ = tls_err;
            }
            sleep_interruptible(running_, 3000);
            continue;
        }

        std::string token;
        int64_t     offset = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            token  = token_;
            offset = last_update_id_;
        }
        if (token.empty()) {
            sleep_interruptible(running_, 1000);
            continue;
        }

        const int poll_timeout = first_poll ? 0 : 25;
        client.set_timeout(poll_timeout + 10);

        std::string url = std::string(kTelegramApiBase) + token +
                          "/getUpdates?timeout=" + std::to_string(poll_timeout);
        if (offset > 0) {
            url += "&offset=" + std::to_string(offset);
        }

        std::string resp_body;
        int         status = 0;
        std::string err;
        const bool  ok = http_get_text(
            client, url, [](const Url &) { return HttpHeaders{}; }, 4 * 1024 * 1024, resp_body, status, err);

        if (!running_) {
            break;
        }

        if (!ok || status != 200) {
            std::string msg = !err.empty() ? err : ("Telegram HTTP " + std::to_string(status));
            {
                std::lock_guard<std::mutex> lk(mu_);
                healthy_    = false;
                last_error_ = msg;
            }
            std::fprintf(stderr, "[telegram] getUpdates failed: %s\n", msg.c_str());
            sleep_interruptible(running_, 3000);
            continue;
        }

        const nlohmann::json j = nlohmann::json::parse(resp_body, nullptr, false);
        if (!j.is_object() || !j.value("ok", false) || !j.contains("result") || !j["result"].is_array()) {
            std::string desc = j.is_object() ? j.value("description", "Malformed Telegram response")
                                             : "Malformed JSON response";
            {
                std::lock_guard<std::mutex> lk(mu_);
                healthy_    = false;
                last_error_ = desc;
            }
            sleep_interruptible(running_, 3000);
            continue;
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            healthy_ = true;
            last_error_.clear();
        }

        const auto & updates = j["result"];

        if (first_poll) {
            int64_t max_id = 0;
            for (const auto & upd : updates) {
                const int64_t uid = upd.value("update_id", int64_t(0));
                if (uid > max_id) {
                    max_id = uid;
                }
            }
            if (max_id > 0) {
                std::lock_guard<std::mutex> lk(mu_);
                last_update_id_ = max_id + 1;
            }
            first_poll = false;
            continue;
        }

        for (const auto & upd : updates) {
            if (!running_) {
                break;
            }
            const int64_t uid = upd.value("update_id", int64_t(0));
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (uid >= last_update_id_) {
                    last_update_id_ = uid + 1;
                }
            }

            if (!upd.contains("message") || !upd["message"].is_object()) {
                continue;
            }
            const auto & msg = upd["message"];
            if (!msg.contains("chat") || !msg["chat"].is_object() || !msg.contains("text") || !msg["text"].is_string()) {
                continue;
            }
            std::string chat_id;
            if (msg["chat"]["id"].is_number_integer()) {
                chat_id = std::to_string(msg["chat"]["id"].get<int64_t>());
            } else if (msg["chat"]["id"].is_string()) {
                chat_id = msg["chat"]["id"].get<std::string>();
            }
            if (chat_id.empty()) {
                continue;
            }

            const std::string text          = msg["text"].get<std::string>();
            const auto [cmd, arg]           = parse_command(text);
            const std::string trimmed_text  = trim_ws(text);
            const std::string lower_text    = ascii_lower(trimmed_text);

            // Auto-pair allowed_chat_id_ only when /start arrives and no chat ID is configured yet.
            bool authorized = false;
            bool paired_now = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                if (allowed_chat_id_.empty()) {
                    if (cmd == "/start") {
                        allowed_chat_id_ = chat_id;
                        authorized       = true;
                        paired_now       = true;
                    }
                } else if (chat_id == allowed_chat_id_) {
                    authorized = true;
                }
            }

            if (!authorized) {
                if (cmd == "/start") {
                    send_message(chat_id, "This bot is paired to a different Chat ID.", false);
                }
                continue;
            }

            if (paired_now) {
                std::fprintf(stderr, "[telegram] auto-paired chat_id=%s via /start\n", chat_id.c_str());
            }

            auto launch_generation = [&](const std::string & prompt, bool want_video) {
                GenerateCallback gen_copy;
                CompanionParams  params_copy;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    if (generating_.load()) {
                        state_ = BotState::IDLE;
                        send_message(chat_id,
                                     "A generation job is already in progress. Use /cancel to stop it or /status to check.");
                        return;
                    }
                    state_       = BotState::IDLE;
                    gen_copy     = gen_fn_;
                    params_copy  = params_;
                }

                if (!gen_copy) {
                    send_message(chat_id, "Generation handler is not ready.");
                    return;
                }

                if (gen_worker_.joinable()) {
                    gen_worker_.join();
                }

                {
                    std::lock_guard<std::mutex> lk(mu_);
                    generating_ = true;
                    active_job_id_.clear();
                }

                std::string ack = want_video ? "Generating video...\nPrompt: <code>" : "Generating image...\nPrompt: <code>";
                ack += html_escape(truncate_utf8(prompt, 300)) + "</code>";
                send_message(chat_id, ack);

                gen_worker_ = std::thread([this, chat_id, prompt, want_video, params_copy, gen_copy]() {
                    std::string active_job;
                    std::string err;
                    const std::string out_path = gen_copy(prompt, want_video, params_copy, active_job, err);

                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        generating_ = false;
                        active_job_id_.clear();
                    }

                    if (!running_) {
                        return;
                    }
                    if (out_path.empty()) {
                        const std::string msg_err = err.empty() ? "Unknown generation failure." : err;
                        send_message(chat_id, "Generation failed: <code>" + html_escape(msg_err) + "</code>");
                        return;
                    }

                    std::string upload_err;
                    if (!send_media(chat_id, out_path, truncate_utf8(prompt, 500), &upload_err)) {
                        send_message(chat_id,
                                     "Output saved at <code>" + html_escape(basename_only(out_path)) +
                                         "</code>, but Telegram upload failed: <code>" + html_escape(upload_err) + "</code>");
                    } else {
                        send_message(chat_id, "Done: <code>" + html_escape(basename_only(out_path)) + "</code>");
                    }
                });
            };

            // Explicit slash commands always work regardless of previous conversational state.
            if (cmd == "/start" || cmd == "/help") {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    state_ = BotState::IDLE;
                }
                std::ostringstream help;
                if (paired_now) {
                    help << "Paired chat ID: <code>" << html_escape(chat_id) << "</code>\n\n";
                }
                help << "<b>PS5SD Companion Bot</b>\n\n"
                     << "/img &lt;prompt&gt; - Generate an image\n"
                     << "/vid &lt;prompt&gt; - Generate a video\n"
                     << "/turbo - Apply fast preset / turbo LoRA\n"
                     << "/last or /gallery - Send latest generated output\n"
                     << "/status - PS5 status, temperatures and queue\n"
                     << "/models - List installed models\n"
                     << "/switch &lt;n|id&gt; - Load a model\n"
                     << "/cancel - Cancel active generation\n"
                     << "/settings - Configure custom steps, CFG, size, frames\n"
                     << "/size &lt;w&gt;x&lt;h&gt; - Set custom resolution\n"
                     << "/steps &lt;n&gt; - Set custom step count\n"
                     << "/cfg &lt;v&gt; - Set custom CFG scale\n"
                     << "/frames &lt;n&gt; - Set video frame count\n"
                     << "/reset - Reset custom overrides to model defaults";
                send_message(chat_id, help.str());
                continue;
            }

            if (cmd == "/cancel" || lower_text == "cancel" || lower_text == "cancel job" || lower_text == "back") {
                BotState prev_state;
                bool     is_gen = false;
                CancelCallback cancel_copy;
                std::string    job_copy;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    prev_state  = state_;
                    state_      = BotState::IDLE;
                    is_gen      = generating_.load();
                    cancel_copy = cancel_fn_;
                    job_copy    = active_job_id_;
                }
                if ((cmd == "/cancel" || lower_text == "cancel job") && is_gen && cancel_copy) {
                    const bool cancelled = cancel_copy(job_copy);
                    send_message(chat_id, cancelled ? "Cancellation requested for active job."
                                                    : "Could not cancel active job.");
                } else if (prev_state != BotState::IDLE) {
                    send_message(chat_id, "Returned to main menu.");
                } else {
                    send_message(chat_id, is_gen ? "Job cancellation triggered." : "No active generation job.");
                }
                continue;
            }

            if (cmd == "/status" || lower_text == "ps5 status") {
                StatusCallback st_copy;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    state_  = BotState::IDLE;
                    st_copy = status_fn_;
                }
                const std::string reply = st_copy ? st_copy() : "Status callback unavailable.";
                send_message(chat_id, reply);
                continue;
            }

            if (cmd == "/models" || lower_text == "switch model") {
                ModelsCallback m_copy;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    state_ = BotState::AWAITING_MODEL;
                    m_copy = models_fn_;
                }
                std::string reply = m_copy ? m_copy() : "No model list available.";
                reply += "\n\nSend the model number or ID, or press Back.";
                send_message(chat_id, reply);
                continue;
            }

            if (cmd == "/switch") {
                if (arg.empty()) {
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        state_ = BotState::AWAITING_MODEL;
                    }
                    send_message(chat_id, "Usage: /switch &lt;number or model id&gt;");
                    continue;
                }
                SwitchCallback sw_copy;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    state_  = BotState::IDLE;
                    sw_copy = switch_fn_;
                }
                if (!sw_copy) {
                    send_message(chat_id, "Model switching is unavailable.");
                    continue;
                }
                std::string err;
                if (sw_copy(arg, err)) {
                    send_message(chat_id, "Switching model to <code>" + html_escape(arg) + "</code>...");
                } else {
                    send_message(chat_id, "Model switch failed: <code>" + html_escape(err) + "</code>");
                }
                continue;
            }

            if (cmd == "/turbo" || lower_text == "turbo preset") {
                TurboCallback tb_copy;
                CompanionParams params_copy;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    state_      = BotState::IDLE;
                    tb_copy     = turbo_fn_;
                    params_copy = params_;
                }
                if (!tb_copy) {
                    send_message(chat_id, "Turbo preset helper is unavailable.");
                    continue;
                }
                std::string summary;
                const bool  applied = tb_copy(params_copy, summary);
                if (applied) {
                    std::lock_guard<std::mutex> lk(mu_);
                    params_ = params_copy;
                }
                send_message(chat_id, summary);
                continue;
            }

            if (cmd == "/last" || cmd == "/gallery" || lower_text == "last output") {
                GalleryCallback gal_copy;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    state_   = BotState::IDLE;
                    gal_copy = gallery_fn_;
                }
                const std::vector<std::string> items = gal_copy ? gal_copy() : std::vector<std::string>{};
                if (items.empty()) {
                    send_message(chat_id, "Gallery is empty.");
                    continue;
                }
                const std::string & latest = items.front();
                std::string upload_err;
                if (!send_media(chat_id, latest, basename_only(latest), &upload_err)) {
                    send_message(chat_id,
                                 "Could not send latest output <code>" + html_escape(basename_only(latest)) +
                                     "</code>: <code>" + html_escape(upload_err) + "</code>");
                }
                continue;
            }

            if (cmd == "/reset") {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    params_ = CompanionParams{};
                    state_  = BotState::IDLE;
                }
                send_message(chat_id, "Custom generation overrides cleared (using loaded preset defaults).");
                continue;
            }

            if (cmd == "/settings" || lower_text == "settings") {
                CompanionParams p;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    state_ = BotState::SETTINGS_MENU;
                    p      = params_;
                }
                std::ostringstream os;
                os << "<b>Bot Generation Overrides</b>\n"
                   << "Steps: " << (p.has_custom_steps ? std::to_string(p.steps) : "preset default") << "\n"
                   << "CFG: " << (p.has_custom_cfg ? std::to_string(p.cfg) : "preset default") << "\n"
                   << "Size: " << (p.has_custom_size ? (std::to_string(p.width) + "x" + std::to_string(p.height))
                                                     : "preset default")
                   << "\nFrames: " << (p.has_custom_frames ? std::to_string(p.frames) : "preset default")
                   << "\nLoRA: " << (p.lora.empty() ? "none" : html_escape(p.lora))
                   << "\n\nSelect a setting to override or use /reset.";
                send_message(chat_id, os.str());
                continue;
            }

            if (cmd == "/steps" || lower_text == "steps") {
                if (arg.empty()) {
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        state_ = BotState::AWAITING_STEPS;
                    }
                    send_message(chat_id, "Send step count (1-100):");
                    continue;
                }
                const int val = std::atoi(arg.c_str());
                if (val < 1 || val > 100) {
                    send_message(chat_id, "Invalid steps. Choose 1-100.");
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    params_.steps            = val;
                    params_.has_custom_steps = true;
                    state_                   = BotState::IDLE;
                }
                send_message(chat_id, "Custom steps set to " + std::to_string(val) + ".");
                continue;
            }

            if (cmd == "/cfg" || lower_text == "cfg") {
                if (arg.empty()) {
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        state_ = BotState::AWAITING_CFG;
                    }
                    send_message(chat_id, "Send CFG scale (0.0-20.0):");
                    continue;
                }
                const float val = std::strtof(arg.c_str(), nullptr);
                if (val < 0.0f || val > 20.0f) {
                    send_message(chat_id, "Invalid CFG. Choose 0.0-20.0.");
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    params_.cfg            = val;
                    params_.has_custom_cfg = true;
                    state_                 = BotState::IDLE;
                }
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%.1f", val);
                send_message(chat_id, std::string("Custom CFG set to ") + buf + ".");
                continue;
            }

            if (cmd == "/size" || lower_text == "size") {
                if (arg.empty()) {
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        state_ = BotState::AWAITING_SIZE;
                    }
                    send_message(chat_id, "Send resolution as <code>&lt;width&gt;x&lt;height&gt;</code> (e.g. 768x1024):");
                    continue;
                }
                int w = 0, h = 0;
                if (std::sscanf(arg.c_str(), "%dx%d", &w, &h) != 2 || w < 128 || h < 128 || w > 2048 || h > 2048) {
                    send_message(chat_id, "Invalid resolution. Expected <code>&lt;width&gt;x&lt;height&gt;</code> between 128 and 2048.");
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    params_.width           = w;
                    params_.height          = h;
                    params_.has_custom_size = true;
                    state_                  = BotState::IDLE;
                }
                send_message(chat_id, "Custom resolution set to " + std::to_string(w) + "x" + std::to_string(h) + ".");
                continue;
            }

            if (cmd == "/frames" || lower_text == "frames") {
                if (arg.empty()) {
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        state_ = BotState::AWAITING_FRAMES;
                    }
                    send_message(chat_id, "Send video frame count (5-121):");
                    continue;
                }
                const int val = std::atoi(arg.c_str());
                if (val < 5 || val > 121) {
                    send_message(chat_id, "Invalid frames. Choose 5-121.");
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    params_.frames            = val;
                    params_.has_custom_frames = true;
                    state_                    = BotState::IDLE;
                }
                send_message(chat_id, "Custom video frames set to " + std::to_string(val) + ".");
                continue;
            }

            if (cmd == "/img" || lower_text == "generate image") {
                if (!arg.empty()) {
                    launch_generation(arg, false);
                } else {
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        state_ = BotState::AWAITING_PROMPT_IMG;
                    }
                    send_message(chat_id, "Send the image prompt now (or Cancel):");
                }
                continue;
            }

            if (cmd == "/vid" || lower_text == "generate video") {
                if (!arg.empty()) {
                    launch_generation(arg, true);
                } else {
                    {
                        std::lock_guard<std::mutex> lk(mu_);
                        state_ = BotState::AWAITING_PROMPT_VID;
                    }
                    send_message(chat_id, "Send the video prompt now (or Cancel):");
                }
                continue;
            }

            if (!cmd.empty()) {
                send_message(chat_id, "Unknown command <code>" + html_escape(cmd) + "</code>. Send /help for available commands.");
                continue;
            }

            // State-driven non-command input
            BotState st_now;
            SwitchCallback sw_copy;
            {
                std::lock_guard<std::mutex> lk(mu_);
                st_now  = state_;
                sw_copy = switch_fn_;
            }

            if (st_now == BotState::AWAITING_PROMPT_IMG) {
                launch_generation(trimmed_text, false);
                continue;
            }
            if (st_now == BotState::AWAITING_PROMPT_VID) {
                launch_generation(trimmed_text, true);
                continue;
            }
            if (st_now == BotState::AWAITING_MODEL) {
                if (!sw_copy) {
                    std::lock_guard<std::mutex> lk(mu_);
                    state_ = BotState::IDLE;
                    send_message(chat_id, "Model switching is unavailable.");
                    continue;
                }
                std::string target = trimmed_text;
                const size_t dot = target.find(". ");
                if (dot != std::string::npos && is_all_digits(target.substr(0, dot))) {
                    target = trim_ws(target.substr(dot + 2));
                }
                std::string err;
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    state_ = BotState::IDLE;
                }
                if (sw_copy(target, err)) {
                    send_message(chat_id, "Switching model to <code>" + html_escape(target) + "</code>...");
                } else {
                    send_message(chat_id, "Model switch failed: <code>" + html_escape(err) + "</code>");
                }
                continue;
            }
            if (st_now == BotState::AWAITING_STEPS) {
                const int val = std::atoi(trimmed_text.c_str());
                if (!is_all_digits(trimmed_text) || val < 1 || val > 100) {
                    send_message(chat_id, "Invalid steps. Enter an integer 1-100 or press Back.");
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    params_.steps            = val;
                    params_.has_custom_steps = true;
                    state_                   = BotState::SETTINGS_MENU;
                }
                send_message(chat_id, "Custom steps set to " + std::to_string(val) + ".");
                continue;
            }
            if (st_now == BotState::AWAITING_CFG) {
                char * endp = nullptr;
                const float val = std::strtof(trimmed_text.c_str(), &endp);
                if (endp == trimmed_text.c_str() || *endp != '\0' || val < 0.0f || val > 20.0f) {
                    send_message(chat_id, "Invalid CFG. Enter 0.0-20.0 or press Back.");
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    params_.cfg            = val;
                    params_.has_custom_cfg = true;
                    state_                 = BotState::SETTINGS_MENU;
                }
                char buf[32];
                std::snprintf(buf, sizeof(buf), "%.1f", val);
                send_message(chat_id, std::string("Custom CFG set to ") + buf + ".");
                continue;
            }
            if (st_now == BotState::AWAITING_SIZE) {
                int w = 0, h = 0;
                if (std::sscanf(trimmed_text.c_str(), "%dx%d", &w, &h) != 2 ||
                    w < 128 || h < 128 || w > 2048 || h > 2048) {
                    send_message(chat_id, "Invalid size. Use <code>&lt;width&gt;x&lt;height&gt;</code> (e.g. 768x1024) or press Back.");
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    params_.width           = w;
                    params_.height          = h;
                    params_.has_custom_size = true;
                    state_                  = BotState::SETTINGS_MENU;
                }
                send_message(chat_id, "Custom resolution set to " + std::to_string(w) + "x" + std::to_string(h) + ".");
                continue;
            }
            if (st_now == BotState::AWAITING_FRAMES) {
                const int val = std::atoi(trimmed_text.c_str());
                if (!is_all_digits(trimmed_text) || val < 5 || val > 121) {
                    send_message(chat_id, "Invalid frame count. Enter 5-121 or press Back.");
                    continue;
                }
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    params_.frames            = val;
                    params_.has_custom_frames = true;
                    state_                    = BotState::SETTINGS_MENU;
                }
                send_message(chat_id, "Custom video frames set to " + std::to_string(val) + ".");
                continue;
            }

            // Plain text in IDLE or SETTINGS_MENU never hijacks into size/settings: treat as direct image prompt when IDLE.
            if (st_now == BotState::IDLE && !trimmed_text.empty()) {
                launch_generation(trimmed_text, false);
            } else {
                send_message(chat_id, "Use the menu buttons or /help.");
            }
        }
    }
}

}  // namespace ps5sd
