// Adapted from PS5LM (github.com/cobanov/PS5LM, GPL-3.0)
//
// PS5SD native app: stable-diffusion.cpp on the PS5's GPU through RADV
// (ggml-vulkan), with its state on the TV drawn by ps5-homebrew-ui through
// ps5-opengl.
//
// A title gets the console's direct memory (12 GiB) where a payload gets none,
// and RADV turns it into Vulkan device memory, so the whole model sits on the
// GPU. The app runs stable-diffusion.cpp's HTTP server (sd_server() from
// sd-server-lib, patches/sdcpp/0050-0054) on port 7860: the OpenAI and A1111
// image APIs, sd.cpp's own, the web UI (ps5/webui) at / and the gallery of
// /data/PS5SD/outputs. /data/PS5SD/model.txt names the model: an entry of the
// library (models.hpp: a checkpoint in /data/PS5SD/models or a preset in
// /data/PS5SD/presets) or a checkpoint's path; more of sd-server's arguments
// come from /data/PS5SD/server-args.txt (one a line). The app's own routes,
// /ps5sd/v1/app/models (list) and /ps5sd/v1/app/models/active (switch), are
// answered here (sd_app_request), and so are the model downloader's
// (downloader.hpp: the catalog, the download queue, Hugging Face search),
// which runs on threads of its own. The server runs on its own thread with a
// 16 MiB stack and is started again for a model switch; the main thread
// draws the screen and waits for /data/PS5SD/quit, which stops the server
// before the title ends.
//
// PS5SD_ONESHOT=1 in /data/PS5SD/env.txt makes one image instead ("hello
// sd"): the model from model.txt, any of sd-cli's arguments that gen_args.cpp
// knows from /data/PS5SD/app-args.txt (one a line), the PNG to
// /data/PS5SD/outputs/<time>.png. The app logs to /data/PS5SD/app.log.
//
// Built with PS5SD_NO_DISPLAY (scripts/build-app.sh with PS5SD_DISPLAY=0, or
// when the ps5-opengl SDK is not available), the app has no screen: no
// ps5-opengl, no ps5-homebrew-ui. Each phase then goes to app.log, the kernel
// log (klogsrv) and a system notification, and the sampling progress to a
// notification every quarter of the steps. The main thread only waits for
// /data/PS5SD/quit.
//
// SPDX-License-Identifier: GPL-3.0-or-later

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <cerrno>
#include <csignal>
#include <signal.h>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <vulkan/vulkan_core.h>

#include "app_status.hpp"
#include "console_stats.hpp"
#include "gen_args.hpp"
#include "ggml-backend.h"
#include "download_core.hpp"
#include "gallery_labels.hpp"
#include "prompt_tags.hpp"
#include "downloader.hpp"
#include "https_client.hpp"
#include "upload.hpp"
#include "models.hpp"
#include "json.hpp"
#include "mem_fit.hpp"
#include "server_hooks.h"
#include "stable-diffusion.h"
#include "version.hpp"
#include "storage_manager.hpp"
#include "face_studio.hpp"
#include "companion_bot.hpp"

// patches/sdcpp/0065 (server_activity.h): the WARN and ERROR lines sd.cpp logged
// since begin(), read back as a reason; here for a model that does not load.
void        sd_server_failure_log_begin();
std::string sd_server_failure_reason(const std::string & fallback);

#include <ps5platform/heap.h>
#include <ps5platform/kernel.h>

#ifndef PS5SD_NO_DISPLAY
#include "display.hpp"
#include "gfx/renderer.hpp"
#include "platform/ps5/pad.hpp"
#include "status_view.hpp"
#endif

// sd.cpp's copy of stb_image_write (it takes a PNG text chunk); the library
// itself does not compile one, so the app does, privately.
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#include "stb_image_write.h"

// ---- Vulkan without a loader ----------------------------------------------------
// RADV is linked in whole, and ggml-vulkan's dispatcher starts from
// vkGetInstanceProcAddr, which the ICD entry point answers for every command.
// The few commands ggml calls by name go to Mesa's common implementations,
// which dispatch through the object's own table.
extern "C" PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance instance, const char * name);
extern "C" PFN_vkVoidFunction vkGetInstanceProcAddr(VkInstance instance, const char * name) {
    return vk_icdGetInstanceProcAddr(instance, name);
}
extern "C" PFN_vkVoidFunction vk_common_GetDeviceProcAddr(VkDevice device, const char * name);
extern "C" void vk_common_GetPhysicalDeviceFeatures2(VkPhysicalDevice dev, VkPhysicalDeviceFeatures2 * features);
extern "C" void vk_common_CmdCopyBuffer(VkCommandBuffer cmd, VkBuffer src, VkBuffer dst, uint32_t n,
                                        const VkBufferCopy * regions);
extern "C" PFN_vkVoidFunction vkGetDeviceProcAddr(VkDevice device, const char * name) {
    return vk_common_GetDeviceProcAddr(device, name);
}
extern "C" void vkGetPhysicalDeviceFeatures2(VkPhysicalDevice dev, VkPhysicalDeviceFeatures2 * features) {
    vk_common_GetPhysicalDeviceFeatures2(dev, features);
}
extern "C" void vkCmdCopyBuffer(VkCommandBuffer cmd, VkBuffer src, VkBuffer dst, uint32_t n,
                                const VkBufferCopy * regions) {
    vk_common_CmdCopyBuffer(cmd, src, dst, n, regions);
}

extern "C" {
int sceSystemServiceHideSplashScreen(void);
int sceKernelSendNotificationRequest(uint32_t device, void * request, size_t size, int blocking);
int sceKernelUsleep(uint32_t microseconds);
int sceSystemServiceLoadExec(const char * path, const char * const * args);
int sceKernelDebugOutText(int channel, const char * text);
#ifdef PS5SD_NO_DISPLAY
int sceVideoOutOpen(int32_t user_id, int32_t bus_type, int32_t index, const void * param);
#endif
// sd-server-lib (patches/sdcpp/0050): serves until sd_server_terminate().
int  sd_server(int argc, char ** argv);
void sd_server_terminate(void);
// patches/sdcpp/0060 (auth.h): the key every request needs; "" for none.
void sd_server_set_api_key(const char * key);
// patches/sdcpp/0063 (runtime.h): the defaults of API requests, set at run time; -1 or "" for not set.
void sd_server_set_request_defaults(int steps, float cfg, const char * sampler, const char * scheduler, int width, int height);
// patches/sdcpp/0069 (runtime.h): the loaded preset's CLIP skip (-1 for none), its prompt starters and its name
// (into each saved PNG); "" for none.
void sd_server_set_preset_extras(int clip_skip, const char * prompt_starter, const char * negative_starter,
                                 const char * preset_name);
}

namespace {

using namespace ps5sd;

constexpr const char * kHomebrewBaseDir = "/data/homebrew";
constexpr const char * kHomebrewDir     = "/data/homebrew/PPSA99699";
constexpr const char * kHomebrewLog     = "/data/homebrew/PPSA99699/app.log";
constexpr const char * kHomebrewCrashLog= "/data/homebrew/PPSA99699/crash.log";
constexpr const char * kDocs            = "/app0/docs";  // the Help tab's docs (scripts/build-app.sh)
#ifndef PS5SD_NO_DISPLAY
constexpr const char * kFont    = "/app0/assets/fonts/dejavu-sans-mono.huifont";
#endif
constexpr double       kGiB     = 1073741824.0;
constexpr int          kPort    = 7860;  // sd-server's listen port unless server-args.txt names one
constexpr int          kStopWaitSeconds = 120;  // how long a quit waits for the server to stop

// Storage paths dynamically managed by StorageManager
std::string kDir;
std::string kLog;
std::string kCrashLog;
std::string kArgs;
std::string kServerArgs;
std::string kModel;
std::string kEnv;
std::string kQuit;
std::string kSettings;
std::string kApiKey;
std::string kOutputs;
std::string kLoras;
std::string kEmbeddings;
std::string kUpscalers;
std::string kModels;
std::string kPresets;
std::string kTags;

AppStatus g_status;
ConsoleStats g_console;  // the temperature, power, fan and load (console_stats.hpp)

ModelLibrary g_library{ "", "" };
GalleryLabels g_labels{ "" };
TagIndex g_tags{ "" };

std::string internal_settings_path() {
    struct stat st = {};
    if (::stat("/data/PS5SD", &st) == 0 && S_ISDIR(st.st_mode)) {
        return "/data/PS5SD/settings.json";
    }
    return "/data/MacheteAI/settings.json";
}

DownloaderConfig make_downloader_config() {
    DownloaderConfig dl;
    dl.models_dir         = kModels;
    dl.loras_dir          = kLoras;
    dl.upscalers_dir      = kUpscalers;
    dl.presets_dir        = kPresets;
    dl.queue_file         = std::string(kDir) + "/downloads.json";
    dl.hf_token_file      = std::string(kDir) + "/hf-token.txt";
    dl.civitai_token_file = std::string(kDir) + "/civitai-token.txt";
    if (const char * v = std::getenv("PS5SD_DL_CONNECTIONS"); v != nullptr && std::atoi(v) > 0) {
        dl.connections = std::atoi(v);
    }
    if (const char * v = std::getenv("PS5SD_DL_PIECE_MIB"); v != nullptr && std::atoi(v) > 0) {
        dl.piece_mib = static_cast<unsigned>(std::atoi(v));
    }
    return dl;
}

void update_storage_paths() {
    auto & sm   = StorageManager::instance();
    kDir        = sm.base_dir();
    kLog        = sm.log_file();
    kCrashLog   = sm.crash_log_file();
    kArgs       = sm.app_args_file();
    kServerArgs = sm.server_args_file();
    kModel      = sm.model_file();
    kEnv        = sm.env_file();
    kQuit       = sm.quit_file();
    kSettings   = sm.settings_file();
    kApiKey     = sm.api_key_file();
    kOutputs    = sm.outputs_dir();
    kLoras      = sm.loras_dir();
    kEmbeddings = sm.embeddings_dir();
    kUpscalers  = sm.upscalers_dir();
    kModels     = sm.models_dir();
    kPresets    = sm.presets_dir();
    kTags       = sm.tags_dir();

    g_library.models_dir = kModels;
    g_library.presets_dir = kPresets;
    g_library.extra_models_dirs = sm.search_model_dirs();
    g_labels.set_dir(kOutputs);
    g_tags.set_dir(kTags);
    FaceStudio::instance().init(sm.faces_dir(), sm.models_dir());
    downloader_update_paths(make_downloader_config());
}
std::mutex         g_settings_mutex;  // the HTTP threads read and change g_settings
AppSettings        g_settings;
std::mutex         g_key_mutex;  // the HTTP threads read and change g_api_key
std::string        g_api_key;

// The server's life, for the quit request and the "ready" announcement:
// started just before sd_server() is called, done once it has returned (its
// HTTP threads and its job worker have ended, the model is freed). Both are
// set again for every start; the worker is busy from the first start to the
// last stop, model switches between them included.
std::atomic<bool> g_server_started{false};
std::atomic<bool> g_server_done{false};
std::atomic<bool> g_worker_busy{false};
std::atomic<int>  g_server_port{kPort};
std::atomic<int>  g_generation{0};  // counts the server's starts
// For the memory hint (mem_fit.hpp): the models loaded since PS5SD started, the largest
// width x height that worked since the last one loaded, and the size of the request running.
std::atomic<int>     g_model_loads{0};
std::atomic<int64_t> g_largest_ok{0};
std::atomic<int64_t> g_job_size{0};
std::atomic<bool> g_quit_requested{false};
std::atomic<bool> g_quit_file{false};  // kQuit seen by watch_quit_file()

// A model switch: asked for by POST /ps5sd/v1/app/models/active (pending),
// taken up by the main loop, which stops the server (restart), and over once
// the new model is ready or has failed (switching).
std::atomic<bool> g_switch_pending{false};
std::atomic<bool> g_restart{false};
std::atomic<bool> g_switching{false};
// The server runs without a model (sd-server --standby, patches/sdcpp/0056).
std::atomic<bool> g_standby{false};

// The id of the model the server has ready ("" while it loads), and of the
// last one that came up, to go back to when a switch fails.
std::mutex  g_model_mutex;
std::string g_loaded_id;
std::string g_good_id;

std::string loaded_id() {
    std::lock_guard<std::mutex> lock(g_model_mutex);
    return g_loaded_id;
}

std::vector<std::string> read_lines(const std::string & path) {
    std::vector<std::string> out;
    std::ifstream in(path);
    for (std::string line; std::getline(in, line);) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
            line.pop_back();
        }
        if (!line.empty() && line[0] != '#') {
            out.push_back(line);
        }
    }
    return out;
}

std::vector<std::string> read_lines(const char * path) {
    return path ? read_lines(std::string(path)) : std::vector<std::string>{};
}

// A system notification on the TV.
void notify(const char * text) {
    struct {
        uint8_t reserved[45];
        char    message[3075];
    } request = {};
    std::snprintf(request.message, sizeof(request.message), "%s", text);
    sceKernelSendNotificationRequest(0, &request, sizeof(request), 0);
}

// One line to the kernel log, which klogsrv streams to the PC
// (scripts/ps5sd-app.sh log -f).
void klog(const std::string & line) {
    sceKernelDebugOutText(0, (line + "\n").c_str());
}

std::mutex  g_phase_mutex;
std::string g_current_phase = "Initializing";
std::string g_current_phase_detail;

// Flushes userspace stdio buffers and keeps /data/homebrew/PPSA99699/app.log
// synchronized with the active app.log if they are not already linked to the same inode.
void sync_app_logs() {
    std::fflush(stdout);
    std::fflush(stderr);
    if (kLog.empty()) {
        return;
    }
    struct stat st1 = {}, st2 = {};
    if (stat(kLog.c_str(), &st1) == 0) {
        if (stat(kHomebrewLog, &st2) != 0 || st1.st_ino != st2.st_ino || st1.st_dev != st2.st_dev) {
            std::ifstream src(kLog, std::ios::binary);
            if (src) {
                std::ofstream dst(kHomebrewLog, std::ios::binary | std::ios::trunc);
                if (dst) {
                    dst << src.rdbuf();
                    dst.flush();
                }
            }
        }
    }
}

// What the app is doing: on the screen, the log and the kernel log, and
// without a screen (PS5SD_NO_DISPLAY) in a notification too.
void set_phase(const std::string & phase, const std::string & detail = {}) {
    {
        std::lock_guard<std::mutex> lock(g_phase_mutex);
        g_current_phase = phase;
        g_current_phase_detail = detail;
    }
    g_status.set_phase(phase, detail);
    const std::string line = "PS5SD: " + phase + (detail.empty() ? "" : ": " + detail);
    std::printf("ps5sd: status: %s\n", line.c_str());
    klog(line);
#ifdef PS5SD_NO_DISPLAY
    notify(line.c_str());
#endif
    sync_app_logs();
}

const char * sig_name(int sig) {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV (Segmentation Fault - invalid memory access)";
        case SIGBUS:  return "SIGBUS (Bus Error - unaligned or non-existent physical memory)";
        case SIGABRT: return "SIGABRT (Abort - abort() called or assertion failure)";
        case SIGFPE:  return "SIGFPE (Floating Point Exception - division by zero or overflow)";
        case SIGILL:  return "SIGILL (Illegal Instruction - invalid CPU instruction)";
        default:      return "Unknown Signal";
    }
}

std::string get_current_timestamp() {
    std::time_t now = std::time(nullptr);
    struct tm tm_buf = {};
    char buf[64] = {};
    if (gmtime_r(&now, &tm_buf)) {
        std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S UTC", &tm_buf);
    } else {
        std::snprintf(buf, sizeof(buf), "Unknown (%ld)", static_cast<long>(now));
    }
    return std::string(buf);
}

std::string get_current_phase_string() {
    std::lock_guard<std::mutex> lock(g_phase_mutex);
    if (g_current_phase.empty()) {
        return "Unknown";
    }
    return g_current_phase + (g_current_phase_detail.empty() ? "" : ": " + g_current_phase_detail);
}

std::string get_active_model_string() {
    std::string model = loaded_id();
    if (!model.empty()) {
        return model;
    }
    try {
        model = g_status.snapshot().model;
        if (!model.empty()) {
            return model;
        }
    } catch (...) {}
    const auto lines = read_lines(kModel);
    if (!lines.empty() && !lines[0].empty()) {
        return lines[0] + " (loading / unconfirmed)";
    }
    return "(none / standby)";
}

std::string get_system_diagnostic_info() {
    std::ostringstream ss;
    try {
        const char * sys_info = sd_get_system_info();
        ss << "  stable-diffusion.cpp: " << (sys_info ? sys_info : "N/A") << "\n";
    } catch (...) {
        ss << "  stable-diffusion.cpp: unavailable\n";
    }

    try {
        int64_t at = 0;
        size_t free_pool = 0;
        const int64_t total_pool = sceKernelGetDirectMemorySize();
        sceKernelAvailableDirectMemorySize(0, total_pool, 2 * 1024 * 1024, &at, &free_pool);
        struct ps5_heap_stats heap = {};
        ps5_heap_stats(&heap);

        char mem_buf[256];
        std::snprintf(mem_buf, sizeof(mem_buf),
                      "  Direct Memory Pool: %.2f GiB free of %.2f GiB\n"
                      "  CPU Heap: %.2f GiB mapped (peak %.2f GiB)\n",
                      free_pool / kGiB, total_pool / kGiB,
                      heap.mapped_bytes / kGiB, heap.peak_bytes / kGiB);
        ss << mem_buf;

        for (size_t i = 0; i < ggml_backend_dev_count(); i++) {
            size_t dev_free = 0, dev_total = 0;
            ggml_backend_dev_memory(ggml_backend_dev_get(i), &dev_free, &dev_total);
            std::snprintf(mem_buf, sizeof(mem_buf),
                          "  Vulkan Device [%zu] (%s): %.2f GiB free of %.2f GiB\n",
                          i, ggml_backend_dev_name(ggml_backend_dev_get(i)),
                          dev_free / kGiB, dev_total / kGiB);
            ss << mem_buf;
        }
    } catch (...) {
        ss << "  Memory snapshot: could not read\n";
    }
    return ss.str();
}

std::string build_crash_report(const std::string & reason_text) {
    std::string app_ver = PS5SD_VERSION;
    std::string app_bld = PS5SD_BUILD;
    try {
        app_ver = get_app_version();
        app_bld = get_app_build();
    } catch (...) {}

    std::ostringstream ss;
    ss << "========================================\n"
       << "MACHETE PS5SD CRASH & DIAGNOSTIC REPORT\n"
       << "========================================\n"
       << "Timestamp: " << get_current_timestamp() << "\n"
       << "Version: " << app_ver << " (" << app_bld << ")\n"
       << "Signal / Reason: " << reason_text << "\n"
       << "Phase: " << get_current_phase_string() << "\n"
       << "Active Model: " << get_active_model_string() << "\n"
       << "System Info:\n" << get_system_diagnostic_info()
       << "Troubleshooting guidance for users / developers:\n"
       << "  1. If crash occurred during model load (SIGSEGV/SIGBUS/out of memory):\n"
       << "     - Verify checkpoint/diffusion model file integrity in /data/PS5SD/models/.\n"
       << "     - Large models (SDXL, Flux.1) require 4-bit or 8-bit quantization (Q4_0, Q8_0)\n"
       << "       to fit within the PS5 direct memory pool (12 GiB).\n"
       << "  2. If crash occurred during generation (sampling / vae / upscale):\n"
       << "     - Reduce output resolution (e.g. 512x512) or denoiser steps.\n"
       << "     - Lower batch count or avoid excessive LoRA combinations.\n"
       << "  3. Inspect preceding runtime logs in /data/homebrew/PPSA99699/app.log or\n"
       << "     /data/PS5SD/app.log for preceding execution trace.\n"
       << "  4. Review environment settings in /data/PS5SD/env.txt.\n"
       << "========================================\n\n";
    return ss.str();
}

void write_crash_report(const std::string & reason_text) {
    mkdir(kHomebrewBaseDir, 0777);
    mkdir(kHomebrewDir, 0777);
    if (!kDir.empty()) {
        mkdir(kDir.c_str(), 0777);
    }

    sync_app_logs();

    const std::string report = build_crash_report(reason_text);

    for (const std::string & path : { std::string(kHomebrewCrashLog), kCrashLog }) {
        if (path.empty()) continue;
        FILE * f = std::fopen(path.c_str(), "a");
        if (f != nullptr) {
            std::fwrite(report.data(), 1, report.size(), f);
            std::fflush(f);
            int fd = fileno(f);
            if (fd >= 0) {
                fsync(fd);
            }
            std::fclose(f);
        }
    }

    std::fprintf(stderr, "%s", report.c_str());
    std::fflush(stderr);

    notify("Machete PS5SD crashed! See crash.log in PPSA99699");
    klog(std::string("ps5sd: CRASH: ") + reason_text);
}

static std::atomic<bool> g_handling_crash{false};

static void write_raw_crash_msg(const char * path, const char * msg, size_t len) {
    if (!path || path[0] == '\0') {
        return;
    }
    const int fd = ::open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        size_t off = 0;
        while (off < len) {
            const ssize_t w = ::write(fd, msg + off, len - off);
            if (w <= 0) {
                break;
            }
            off += static_cast<size_t>(w);
        }
        ::close(fd);
    }
}

static void crash_signal_handler(int sig, siginfo_t *, void *) {
    if (g_handling_crash.exchange(true)) {
        signal(sig, SIG_DFL);
        raise(sig);
        return;
    }

    // Strictly async-signal-safe write (no mutexes, streams, or heap allocation).
    char msg[64] = "PS5SD fatal signal: ";
    size_t pos   = 20;
    if (sig >= 10) {
        msg[pos++] = static_cast<char>('0' + (sig / 10) % 10);
    }
    msg[pos++] = static_cast<char>('0' + (sig % 10));
    msg[pos++] = '\n';

    write_raw_crash_msg(kHomebrewCrashLog, msg, pos);
    if (!kCrashLog.empty()) {
        write_raw_crash_msg(kCrashLog.c_str(), msg, pos);
    }
    write_raw_crash_msg("/dev/stderr", msg, pos);

    signal(sig, SIG_DFL);
    raise(sig);
}

static void crash_terminate_handler() {
    if (g_handling_crash.exchange(true)) {
        std::abort();
        return;
    }

    std::string reason = "Uncaught C++ exception";
    try {
        auto ep = std::current_exception();
        if (ep) {
            std::rethrow_exception(ep);
        }
    } catch (const std::exception & e) {
        reason = std::string("Uncaught std::exception: ") + e.what();
    } catch (...) {
        reason = "Uncaught unknown exception (type not derived from std::exception)";
    }

    int64_t       at   = 0;
    size_t        free = 0;
    const int64_t pool = sceKernelGetDirectMemorySize();
    sceKernelAvailableDirectMemorySize(0, pool, 2 * 1024 * 1024, &at, &free);
    struct ps5_heap_stats heap = {};
    ps5_heap_stats(&heap);
    char mem_buf[192];
    std::snprintf(mem_buf, sizeof(mem_buf), " (pool free %.2f/%.2f GiB, cpu heap %.2f GiB, peak %.2f)",
                  free / kGiB, pool / kGiB, heap.mapped_bytes / kGiB, heap.peak_bytes / kGiB);
    reason += mem_buf;

    write_crash_report(reason);

    std::abort();
}

static void install_crash_handlers() {
    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = crash_signal_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);

    for (int sig : { SIGSEGV, SIGBUS, SIGABRT, SIGFPE, SIGILL }) {
        sigaction(sig, &sa, nullptr);
    }

    std::set_terminate(crash_terminate_handler);
}

// A notification for an outcome the screen also shows; the no-display build
// has already sent one for the phase (set_phase).
void notify_outcome(const char * text) {
#ifndef PS5SD_NO_DISPLAY
    notify(text);
#else
    (void) text;
#endif
}

// A quit request from the PC: the app ends itself the way the system expects
// (exit() and _Exit() end in SIGSYS for a title; killing one that is
// rendering has been followed by lost consoles). A running server is stopped
// first and the title ends only once sd_server() has returned, so no
// generation is on the GPU when it goes. The request is latched: the quit file
// stays until the very end (scripts/ps5sd-app.sh close waits for it to go),
// and a withdrawn file does not cancel a stop that has begun.
// The quit file is looked for on a thread of its own, once a second: an
// access() on /data can wait behind other I/O, and the main loop must keep
// presenting frames, or a Close from the home screen finds no GPU suspend
// point and ends in a crash report (docs/CONSOLE.md).
void watch_quit_file() {
    std::thread([] {
        while (!g_quit_file) {
            if (!kQuit.empty() && access(kQuit.c_str(), F_OK) == 0) {
                g_quit_file = true;
            }
            sceKernelUsleep(1000 * 1000);
        }
    }).detach();
}

void quit_if_asked() {
    using clock = std::chrono::steady_clock;
    static clock::time_point asked;
    if (!g_quit_requested) {
        if (!g_quit_file) {
            return;
        }
        g_quit_requested = true;
        asked            = clock::now();
        std::printf("ps5sd: quit requested\n");
        // Downloads and Telegram companion stop where they are; quit does not wait for downloads.
        downloader_stop();
        CompanionBot::instance().stop();
        if (g_server_started && !g_server_done) {
            set_phase("Stopping the server");
            sd_server_terminate();
        }
    }
    if (g_worker_busy) {
        if (clock::now() - asked < std::chrono::seconds(kStopWaitSeconds)) {
            return;  // asked again on the main loop's next pass
        }
        std::printf("ps5sd: the server did not stop in %d s; ending anyway\n", kStopWaitSeconds);
    }
    if (!kQuit.empty()) {
        unlink(kQuit.c_str());
    }
    std::fflush(nullptr);
    sync_app_logs();
    sceSystemServiceLoadExec("exit", nullptr);
}

// The free parts of the direct memory pool that a buffer of 2 MiB and more can
// use (2 MiB aligned): their sum, the largest and how many. Each GPU buffer is
// one physically contiguous block of the pool (PS5_Mesa's radv_ps5_memory_alloc),
// so the largest part is the largest buffer that can be made now.
// sceKernelAvailableDirectMemorySize gives one free part of a range, so the
// ranges left and right of it are asked again.
struct PoolFree {
    size_t total   = 0;
    size_t largest = 0;
    int    parts   = 0;
};

PoolFree pool_free(int64_t pool) {
    constexpr size_t kAlign = 2 * 1024 * 1024;
    PoolFree         out;
    std::vector<std::pair<int64_t, int64_t>> ranges = { { 0, pool } };
    while (!ranges.empty() && out.parts < 100000) {
        const auto range = ranges.back();
        ranges.pop_back();
        if (range.second - range.first < static_cast<int64_t>(kAlign)) {
            continue;
        }
        int64_t at   = 0;
        size_t  size = 0;
        if (sceKernelAvailableDirectMemorySize(range.first, range.second, kAlign, &at, &size) != 0 || size == 0 ||
            at < range.first || at + static_cast<int64_t>(size) > range.second) {
            continue;
        }
        out.total += size;
        out.largest = std::max(out.largest, size);
        out.parts++;
        ranges.push_back({ range.first, at });
        ranges.push_back({ at + static_cast<int64_t>(size), range.second });
    }
    return out;
}

// Where the memory is: the direct memory pool's free part (models, the GPU
// heap and the platform's malloc all come from it), the CPU heap, and what
// ggml says about each device.
void log_memory(const char * when) {
    int64_t       at   = 0;
    size_t        free = 0;
    const int64_t pool = sceKernelGetDirectMemorySize();
    sceKernelAvailableDirectMemorySize(0, pool, 2 * 1024 * 1024, &at, &free);
    const PoolFree parts = pool_free(pool);
    struct ps5_heap_stats heap = {};
    ps5_heap_stats(&heap);
    std::printf("ps5sd: memory %s: pool free %.2f of %.2f GiB (in %d parts: %.2f GiB, the largest %.2f), cpu heap %.2f GiB "
                "(peak %.2f)",
                when, free / kGiB, pool / kGiB, parts.parts, parts.total / kGiB, parts.largest / kGiB,
                heap.mapped_bytes / kGiB, heap.peak_bytes / kGiB);
    for (size_t i = 0; i < ggml_backend_dev_count(); i++) {
        size_t dev_free = 0, dev_total = 0;
        ggml_backend_dev_memory(ggml_backend_dev_get(i), &dev_free, &dev_total);
        std::printf(", %s free %zu total %zu", ggml_backend_dev_name(ggml_backend_dev_get(i)), dev_free, dev_total);
    }
    std::printf("\n");
    g_status.set_memory(free / kGiB, pool / kGiB);
}

// The last lines of a title that ends on an exception nothing caught: libc++
// prints its type, this adds what it said and where memory stood, which is
// what explained the one in docs/CONSOLE.md ("PS5SD ended by a full CPU heap").
// No locks (the thread that threw may hold g_status's) and as little
// allocation as can be: the cause may be a full heap.
[[noreturn]] void on_terminate() {
    static char what[256];
    std::snprintf(what, sizeof what, "%s", "no exception (std::terminate was called)");
    if (const std::exception_ptr e = std::current_exception()) {
        try {
            std::rethrow_exception(e);
        } catch (const std::exception & x) {
            std::snprintf(what, sizeof what, "%s", x.what());
        } catch (...) {
            std::snprintf(what, sizeof what, "%s", "an exception that is not a std::exception");
        }
    }
    std::printf("ps5sd: ending on an uncaught exception: %s\n", what);
    int64_t       at   = 0;
    size_t        free = 0;
    const int64_t pool = sceKernelGetDirectMemorySize();
    sceKernelAvailableDirectMemorySize(0, pool, 2 * 1024 * 1024, &at, &free);
    struct ps5_heap_stats heap = {};
    ps5_heap_stats(&heap);
    std::printf("ps5sd: memory at the end: pool free %.2f of %.2f GiB (the largest part), cpu heap %.2f GiB (peak %.2f)\n",
                free / kGiB, pool / kGiB, heap.mapped_bytes / kGiB, heap.peak_bytes / kGiB);
    std::fflush(stdout);
    std::abort();
}

// stable-diffusion.cpp's and ggml's log: to app.log, and the readable part to
// the screen.
void on_log(enum sd_log_level_t level, const char * text, void *) {
    static const char * const kLevels[] = { "debug", "verbose", "info", "warn", "error" };
    if (level == SD_LOG_DEBUG) {
        return;
    }
    std::printf("sd %s: %s", kLevels[level], text);
    if (level >= SD_LOG_INFO) {
        g_status.log(text);
    }
}

// Every step of loading (bytes) and sampling (denoiser steps), with its time.
void on_progress(int step, int steps, float seconds, void *) {
    using clock = std::chrono::steady_clock;
    static clock::time_point last;
    const clock::time_point  now = clock::now();
    const double wall = step <= 1 ? 0.0 : std::chrono::duration<double>(now - last).count();
    last = now;
    std::printf("ps5sd: step %d/%d, %.3f s/it (%.3f s since the last)\n", step, steps, seconds, wall);
    g_status.set_progress(step, steps, seconds);
#ifdef PS5SD_NO_DISPLAY
    // Without a screen, a notification at each quarter of the steps.
    static int last_quarter = -1;
    const int  quarter      = steps > 0 ? step * 4 / steps : 0;
    if (step <= 1) {
        last_quarter = 0;
    }
    if (steps > 0 && quarter > last_quarter) {
        last_quarter = quarter;
        char line[128];
        std::snprintf(line, sizeof(line), "PS5SD: step %d/%d, %.2f s/it", step, steps, seconds);
        klog(line);
        notify(line);
    }
#endif
}

// /data/PS5SD/outputs/YYYYMMDD-HHMMSS.png, in the console's local time.
std::string output_path() {
    const std::time_t t = std::time(nullptr);
    std::tm tm = {};
    localtime_r(&t, &tm);
    char name[128];
    std::snprintf(name, sizeof(name), "%s/%04d%02d%02d-%02d%02d%02d.png", kOutputs.c_str(), tm.tm_year + 1900, tm.tm_mon + 1,
                  tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    return name;
}

void log_devices() {
    for (size_t i = 0; i < ggml_backend_dev_count(); i++) {
        ggml_backend_dev_t dev = ggml_backend_dev_get(i);
        size_t free = 0, total = 0;
        ggml_backend_dev_memory(dev, &free, &total);
        std::printf("ps5sd: device %zu %s (%s): %.2f / %.2f GiB free\n", i, ggml_backend_dev_name(dev),
                    ggml_backend_dev_description(dev), free / kGiB, total / kGiB);
    }
}

// The one-shot generation (PS5SD_ONESHOT=1), on the worker thread: open the
// GPU, load the model, make one image, save it, free the model.
void generate_once() {
    log_devices();
    log_memory("before loading");

    GenOptions options;
    if (const auto model = read_lines(kModel); !model.empty()) {
        // A library id is the checkpoint it names; a path stays a path.
        options.model = model[0];
        ModelEntry  entry;
        std::string ignored;
        if (g_library.find(model[0], entry, ignored)) {
            for (size_t i = 0; i + 1 < entry.args.size(); i++) {
                if (entry.args[i] == "-m" || entry.args[i] == "--model") {
                    options.model = entry.args[i + 1];
                }
            }
        }
    }
    std::string error;
    if (!parse_gen_args(read_lines(kArgs), options, error)) {
        std::printf("ps5sd: %s\n", error.c_str());
        set_phase("Nothing to do", error);
        notify_outcome(("PS5SD: " + error).c_str());
        return;
    }
    sd_ctx_params_t     ctx_params;
    sd_img_gen_params_t gen_params;
    options.to_params(ctx_params, gen_params);
    if (char * text = sd_ctx_params_to_str(&ctx_params)) {
        std::printf("ps5sd: context\n%s", text);
        std::free(text);
    }

    const std::string model = options.model.empty() ? options.diffusion_model : options.model;
    set_phase("Loading the model", model);
    const auto t0 = std::chrono::steady_clock::now();
    sd_ctx_t * ctx = new_sd_ctx(&ctx_params);
    const auto t1 = std::chrono::steady_clock::now();
    if (ctx == nullptr) {
        std::printf("ps5sd: the model did not load\n");
        set_phase("The model did not load", "See " + kLog);
        notify_outcome(("PS5SD: the model did not load, see " + kLog).c_str());
        log_memory("after a failed load");
        return;
    }
    std::printf("ps5sd: context ready in %.1f s\n", std::chrono::duration<double>(t1 - t0).count());
    log_memory("after loading");

    if (char * text = sd_img_gen_params_to_str(&gen_params)) {
        std::printf("ps5sd: generation\n%s", text);
        std::free(text);
    }
    set_phase("Generating", options.prompt);
    sd_image_t * images = nullptr;
    int          count  = 0;
    const bool   ok     = generate_image(ctx, &gen_params, &images, &count);
    const auto   t2     = std::chrono::steady_clock::now();
    std::printf("ps5sd: generate_image %s, %d image(s) in %.1f s\n", ok ? "done" : "failed", count,
                std::chrono::duration<double>(t2 - t1).count());
    log_memory("after generating");

    if (ok && count > 0 && images[0].data != nullptr) {
        mkdir(kOutputs.c_str(), 0777);
        const std::string path = output_path();
        char parameters[1024];
        std::snprintf(parameters, sizeof(parameters),
                      "%s\nSteps: %d, CFG scale: %.1f, Seed: %lld, Size: %dx%d, Sampler: %s, Model: %s, PS5SD %s",
                      options.prompt.c_str(), options.steps, options.cfg_scale, (long long) options.seed,
                      options.width, options.height, sd_sample_method_name(options.sample_method), model.c_str(),
                      PS5SD_VERSION);
        const sd_image_t & im = images[0];
        const bool saved = stbi_write_png(path.c_str(), (int) im.width, (int) im.height, (int) im.channel, im.data, 0,
                                          parameters) != 0;
        std::printf("ps5sd: %s %s\n", saved ? "saved" : "could not save", path.c_str());
        if (saved) {
            g_status.set_result(path);
        }
        set_phase(saved ? "Done" : "The image could not be saved", path);
        notify_outcome(saved ? ("PS5SD: image saved to " + kOutputs).c_str() : "PS5SD: the image could not be saved");
    } else {
        set_phase("Generation failed", "See " + kLog);
        notify_outcome(("PS5SD: generation failed, see " + kLog).c_str());
    }
    free_sd_images(images, count);
    free_sd_ctx(ctx);
    log_memory("after freeing the model");
}

// One start of sd-server: its command line, and the model it loads.
struct ServerPlan {
    std::vector<std::string> args;
    std::string              id;    // the library's id ("" for server-args.txt's own -m)
    std::string              name;  // for the screen
};

// sd-server's command line: the active model's arguments (model.txt's entry
// in the library), the app's defaults, then server-args.txt (one argument a
// line). With an entry, server-args.txt's own model options are left out;
// without model.txt, server-args.txt must name the model. The entry's own
// settings ("# defaults:") are not on the command line: apply_preset_settings
// sets them at run time. sd-server appends to a string option given twice
// (--backend Vulkan --backend CPU would be "Vulkan,CPU"), so a default is only
// added when no argument names that option itself.
bool server_plan(ServerPlan & plan, std::string & error) {
    std::vector<std::string> extra  = read_lines(kServerArgs);
    const auto               active = read_lines(kModel);
    std::vector<std::string> model_args;
    if (!active.empty()) {
        ModelEntry entry;
        if (!g_library.find(active[0], entry, error)) {
            error = "model.txt: " + error;
            return false;
        }
        std::vector<std::string> kept;
        for (size_t i = 0; i < extra.size(); i++) {
            if (is_model_path_option(extra[i]) && i + 1 < extra.size()) {
                std::printf("ps5sd: server-args.txt: %s %s left out, the model is %s\n", extra[i].c_str(),
                            extra[i + 1].c_str(), entry.id.c_str());
                i++;
                continue;
            }
            kept.push_back(extra[i]);
        }
        extra      = kept;
        model_args = entry.args;
        plan.id    = entry.id;
        plan.name  = entry.name;
    }
    std::vector<std::string> given = model_args;
    given.insert(given.end(), extra.begin(), extra.end());
    const auto names = [&](std::initializer_list<const char *> options) {
        for (const auto & a : given) {
            for (const char * o : options) {
                if (a == o) {
                    return true;
                }
            }
        }
        return false;
    };
    if (!names({ "-m", "--model", "--diffusion-model" })) {
        error = "no model: put a model's id or path in model.txt";
        return false;
    }
    if (plan.name.empty()) {
        plan.name = read_server_config(kModel.c_str(), kServerArgs.c_str(), kPort).model;
    }
    std::vector<std::string> & args = plan.args;
    args = { "sd-server" };
    args.insert(args.end(), model_args.begin(), model_args.end());
    // Every interface, so the PC and the PS5's browser reach it.
    if (!names({ "-l", "--listen-ip" })) {
        args.insert(args.end(), { "--listen-ip", "0.0.0.0" });
    }
    if (!names({ "--listen-port" })) {
        args.insert(args.end(), { "--listen-port", std::to_string(kPort) });
    }
    // Every image also as a PNG in outputs, listed at /ps5sd/v1/gallery.
    if (!names({ "--output-dir" })) {
        args.insert(args.end(), { "--output-dir", kOutputs });
    }
    // As in the one-shot (gen_args.cpp): the console's GPU, and no auto-fit,
    // which would count the one pool of direct memory twice (as RAM and VRAM).
    if (!names({ "--backend" })) {
        args.insert(args.end(), { "--backend", "Vulkan" });
    }
    if (!names({ "--auto-fit" })) {
        args.insert(args.end(), { "--auto-fit", "off" });
    }
    // The text encoder's result for the last prompt only (sd.cpp keeps 4): the
    // same prompt with a new seed still skips the encoder. Each entry is CPU heap,
    // which comes from the same pool as the model: about 30 MB for FLUX.2 Klein 9B
    // (Qwen3-8B), and 4 of them rose the heap by 0.1 GiB on the console.
    if (!names({ "--conditioning-cache-size" })) {
        args.insert(args.end(), { "--conditioning-cache-size", "1" });
    }
    // Directories sd-server looks in (`<lora:name:1>` in a prompt, textual
    // inversions); they need not exist. Never left empty: the server checks
    // the embeddings directory with the throwing std::filesystem::exists, and
    // on the console stat("") fails with EINVAL, not ENOENT, which libc++
    // throws on.
    if (!names({ "--lora-model-dir" })) {
        args.insert(args.end(), { "--lora-model-dir", kLoras });
    }
    if (!names({ "--embd-dir" })) {
        args.insert(args.end(), { "--embd-dir", kEmbeddings });
    }
    // Upscaler models for the hires fix and POST /sdcpp/v1/upscale (sd-server
    // lists the top of the folder).
    if (!names({ "--hires-upscalers-dir" })) {
        args.insert(args.end(), { "--hires-upscalers-dir", kUpscalers });
    }
    args.insert(args.end(), extra.begin(), extra.end());
    for (size_t i = 0; i + 1 < args.size(); i++) {
        if (args[i] == "--listen-port") {
            g_server_port = std::atoi(args[i + 1].c_str());
        }
    }
    return true;
}

// sd-server without a model: the web UI, the gallery and the app's routes,
// so a fresh install can download and pick its first model. The listen
// address and port as server-args.txt gives them, if it does.
ServerPlan standby_plan() {
    ServerPlan plan;
    plan.name                     = "no model";
    std::string                    ip   = "0.0.0.0";
    std::string                    port = std::to_string(kPort);
    const std::vector<std::string> extra = read_lines(kServerArgs);
    for (size_t i = 0; i + 1 < extra.size(); i++) {
        if (extra[i] == "-l" || extra[i] == "--listen-ip") {
            ip = extra[i + 1];
        } else if (extra[i] == "--listen-port") {
            port = extra[i + 1];
        }
    }
    g_server_port = std::atoi(port.c_str());
    plan.args = { "sd-server", "--standby", "--listen-ip", ip, "--listen-port", port, "--output-dir", kOutputs };
    return plan;
}

// model.txt, written whole or not at all.
bool write_active_model(const std::string & id) {
    const std::string tmp = std::string(kModel) + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << id << "\n";
        if (!out) {
            return false;
        }
    }
    return std::rename(tmp.c_str(), kModel.c_str()) == 0;
}

// The entry's settings ("# defaults:") as the server's request defaults, set
// at run time, so a switch needs no restart; nullptr clears them (standby).
void apply_preset_settings(const ModelEntry * entry) {
    if (entry == nullptr) {
        sd_server_set_request_defaults(-1, -1, "", "", -1, -1);
        sd_server_set_preset_extras(-1, "", "", "");
        return;
    }
    const PresetSettings settings = preset_settings(entry->defaults);
    sd_server_set_request_defaults(settings.steps, settings.cfg, settings.sampler.c_str(), settings.scheduler.c_str(),
                                   settings.width, settings.height);
    // a checkpoint's name is its file, which the PNG has as "Model:" already
    sd_server_set_preset_extras(settings.clip_skip, entry->prompt_starter.c_str(), entry->negative_starter.c_str(),
                                entry->kind == "preset" ? entry->name.c_str() : "");
}

// The server, on the worker thread, until a quit request stops it; started
// again with the new model after a switch, and with the last model that
// worked when a switched-to one does not load.
void run_server() {
    struct NotBusy {
        ~NotBusy() { g_worker_busy = false; }
    } not_busy;
    log_devices();
    log_memory("before loading");
    bool force_standby = false;  // a model failed to load with none to go back to
    for (;;) {
        std::string error;
        ServerPlan  plan;
        const bool  standby = force_standby || !server_plan(plan, error);
        if (standby) {
            // No model yet (a fresh install), or model.txt names one that is
            // gone or does not load: the web UI without one, to fetch or pick one.
            std::printf("ps5sd: %s; standby without a model\n", force_standby ? "the model did not load" : error.c_str());
            plan = standby_plan();
        }
        force_standby = false;
        g_standby     = standby;
        std::printf("ps5sd: sd-server");
        std::vector<char *> argv;
        for (auto & a : plan.args) {
            argv.push_back(a.data());
            if (&a != &plan.args.front()) {
                std::printf(" %s", a.c_str());
            }
        }
        std::printf("\n");
        argv.push_back(nullptr);

        g_status.set_model(plan.name);
        g_status.set_port(g_server_port.load());
        if (standby) {
            set_phase("Starting without a model", "the web UI on port " + std::to_string(g_server_port.load()));
        } else {
            set_phase("Loading the model", plan.name + ", then the API on port " + std::to_string(g_server_port.load()));
        }
        int rc = 0;
        {
            // Done however sd_server() ends, an exception included
            // (start_thread reports it), so a quit request does not wait out
            // its time for nothing.
            struct MarkDone {
                ~MarkDone() {
                    g_server_done = true;
                    std::lock_guard<std::mutex> lock(g_model_mutex);
                    g_loaded_id.clear();
                }
            } mark_done;
            g_server_done    = false;
            g_server_started = true;
            if (g_quit_requested) {
                return;  // the quit came between two starts
            }
            ++g_generation;
            // The settings of the entry being started (none in standby, or when
            // server-args.txt names the model itself).
            ModelEntry  entry;
            std::string ignored;
            if (!standby && !plan.id.empty() && g_library.find(plan.id, entry, ignored)) {
                apply_preset_settings(&entry);
            } else {
                apply_preset_settings(nullptr);
            }
            sd_server_failure_log_begin();
            rc = sd_server((int) plan.args.size(), argv.data());
        }
        std::printf("ps5sd: sd_server returned %d\n", rc);
        if (rc != 0 && !standby && !plan.id.empty() && !g_quit_requested && !g_restart) {
            // Why, for the web UI (GET models' load_error) and the log: what
            // sd.cpp said, or what the file is when it is only a part of a model.
            ModelEntry  entry;
            std::string ignored;
            std::string why = sd_server_failure_reason("");
            const std::string prefix = "Generation failed: ";
            if (why.compare(0, prefix.size(), prefix) == 0) {
                why.erase(0, prefix.size());
            }
            if (why.empty() && g_library.find(plan.id, entry, ignored)) {
                why = part_reason(entry);
            }
            if (why.empty()) {
                why = "sd.cpp stopped while loading it and did not say why; " + kLog + " has its last lines. "
                      "A damaged or incomplete file, or a model PS5SD's stable-diffusion.cpp does not know, ends so.";
            }
            std::printf("ps5sd: %s did not load: %s\n", plan.id.c_str(), why.c_str());
            set_load_error(plan.id, plan.name + " did not load: " + why);
        }
        log_memory("after the server");
        if (g_quit_requested) {
            set_phase("Server stopped");
            return;
        }
        if (g_restart.exchange(false)) {
            std::printf("ps5sd: switching the model\n");
            continue;
        }
        std::string good;
        {
            std::lock_guard<std::mutex> lock(g_model_mutex);
            good = g_good_id;
        }
        if (rc != 0 && !good.empty() && good != plan.id && write_active_model(good)) {
            // A switch to a model that does not load (not enough memory, a
            // broken file): back to the one that worked, so the web UI stays.
            std::printf("ps5sd: %s did not load, back to %s\n", plan.id.c_str(), good.c_str());
            notify_outcome(("PS5SD: " + plan.name + " did not load, back to the last model").c_str());
            continue;
        }
        if (rc != 0 && !standby) {
            // Nothing that worked to go back to: the web UI stays up anyway.
            std::printf("ps5sd: %s did not load\n", plan.id.c_str());
            notify_outcome(("PS5SD: " + plan.name + " did not load, see " + kLog).c_str());
            force_standby = true;
            continue;
        }
        g_switching = false;
        if (rc != 0) {
            // The model did not load, the port could not be bound, or an
            // argument was wrong (the usage is in the log).
            set_phase("The server did not start", "See " + kLog);
            notify_outcome(("PS5SD: the server did not start, see " + kLog).c_str());
        } else {
            set_phase("The server stopped", "See " + kLog);
            notify_outcome(("PS5SD: the server stopped, see " + kLog).c_str());
        }
        return;
    }
}

// A switch the web UI asked for: the main loop stops the server, which the
// worker then starts again with the model model.txt now names.
void switch_if_asked() {
    if (!g_switch_pending.exchange(false) || g_quit_requested) {
        return;
    }
    g_restart = true;
    if (g_server_started && !g_server_done) {
        set_phase("Switching the model");
        sd_server_terminate();
    }
}

// Once the server accepts connections, says so: the phase, and a
// notification. Checked from the main loop, by connecting to it on loopback.
void announce_when_listening() {
    static int announced  = 0;  // the server start announced last
    const int  generation = g_generation.load();
    if (announced == generation || !g_server_started || g_server_done || g_quit_requested || g_restart) {
        return;
    }
    const int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) {
        return;
    }
    sockaddr_in addr     = {};
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons((uint16_t) g_server_port.load());
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    const bool up        = connect(s, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr)) == 0;
    close(s);
    if (!up) {
        return;
    }
    announced = generation;
    g_switching = false;
    const std::string port = std::to_string(g_server_port.load());
    if (g_standby) {
        std::printf("ps5sd: listening on port %s, without a model\n", port.c_str());
        set_phase("No model loaded", "Web UI on port " + port + ": download or pick one under Models");
        notify_outcome(("PS5SD: no model loaded; web UI on port " + port + ", tab Models").c_str());
        return;
    }
    {
        // The id of the model this start loaded: model.txt has not changed
        // since, as a switch is only asked for through this server.
        const auto  active = read_lines(kModel);
        ModelEntry  entry;
        std::string ignored;
        std::lock_guard<std::mutex> lock(g_model_mutex);
        g_loaded_id = !active.empty() && g_library.find(active[0], entry, ignored) ? entry.id : std::string();
        g_good_id   = g_loaded_id;
    }
    ++g_model_loads;
    g_largest_ok = 0;
    log_memory("after loading");
    std::printf("ps5sd: listening on port %s\n", port.c_str());
    set_phase("Ready", "API and web UI on port " + port);
    notify_outcome(("PS5SD: ready, API and web UI on port " + port).c_str());
}

// The console's address on the local network, for the dashboard's
// "http://<address>:<port>" and its QR code. Connecting a UDP socket sends
// nothing; the kernel only picks the interface a packet to that address would
// leave by, and getsockname() names it. Needs a default route; without one,
// PS5SD_ADDRESS in env.txt sets the address by hand. The approach comes from
// Machete PS5SD (github.com/VenezuelanBiggie24/Machete-PS5SD-IMG-and-VID).
std::string lan_address() {
    if (const char * v = std::getenv("PS5SD_ADDRESS"); v != nullptr && *v != '\0') {
        return v;
    }
    const int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) {
        return {};
    }
    sockaddr_in to     = {};
    to.sin_family      = AF_INET;
    to.sin_port        = htons(53);
    to.sin_addr.s_addr = htonl(0x08080808);  // 8.8.8.8; any address off the local network does
    sockaddr_in local  = {};
    socklen_t   len    = sizeof(local);
    std::string out;
    if (connect(s, reinterpret_cast<const sockaddr *>(&to), sizeof(to)) == 0 &&
        getsockname(s, reinterpret_cast<sockaddr *>(&local), &len) == 0) {
        const uint32_t a = ntohl(local.sin_addr.s_addr);
        if (a != 0 && (a >> 24) != 127) {
            char text[16];
            std::snprintf(text, sizeof(text), "%u.%u.%u.%u", a >> 24, (a >> 16) & 255u, (a >> 8) & 255u, a & 255u);
            out = text;
        }
    }
    close(s);
    return out;
}

// From the main loop: looks every 5 s while the address is not known, then
// once a minute (a new DHCP lease).
void watch_address() {
    static std::chrono::steady_clock::time_point next;
    static std::string                           known;
    const auto now = std::chrono::steady_clock::now();
    if (now < next) {
        return;
    }
    const std::string address = lan_address();
    next = now + (address.empty() ? std::chrono::seconds(5) : std::chrono::seconds(60));
    if (address != known) {
        known = address;
        g_status.set_address(address);
        std::printf("ps5sd: address %s\n", address.empty() ? "not known" : address.c_str());
    }
}

// A thread with a 16 MiB stack, as PS5LM gives llama-server: the console's
// default is small, and a deep frame overflowed one before (PS5SX2 30814bd).
void start_thread(std::function<void()> & fn) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 16u << 20);
    pthread_t t{};
    pthread_create(&t, &attr, [](void * p) -> void * {
        try {
            (*static_cast<std::function<void()> *>(p))();
        } catch (const std::exception & e) {
            std::printf("ps5sd: exception: %s\n", e.what());
            set_phase("Stopped by an error", e.what());
        } catch (...) {
            std::printf("ps5sd: unknown exception\n");
            set_phase("Stopped by an error", "unknown exception");
        }
        std::fflush(nullptr);
        return nullptr;
    }, &fn);
    pthread_attr_destroy(&attr);
}

// Makes the library entry `id` the active model and has the server started
// again with it, once the request that asks has been answered (models/active,
// and A1111's options). The HTTP status; the body in out.
int ask_switch(const std::string & id, std::string & out) {
    ModelEntry  entry;
    std::string error;
    if (!g_library.find(id, entry, error)) {
        out = error_json(error);
        return 404;
    }
    // Only a part of a model (a diffusion model without its text encoder, a
    // text encoder, a VAE): sd.cpp would stop while reading it, without a word.
    const std::string part = part_reason(entry);
    if (!part.empty()) {
        std::printf("ps5sd: switch to %s refused: %s\n", entry.id.c_str(), part.c_str());
        out = error_json(part);
        return 422;
    }
    if (g_switching || g_quit_requested) {
        out = error_json("the server is switching the model or stopping");
        return 409;
    }
    set_load_error("", "");  // a new try: the last failure is old news
    if (entry.id == loaded_id()) {
        out = models_json(g_library, entry.id, entry.id, false);
        return 200;
    }
    // A preset with the same model arguments as the loaded one: the server has
    // the model ready, so no restart. Its settings become the server's request
    // defaults at run time (apply_preset_settings).
    {
        ModelEntry  loaded;
        std::string ignored;
        const std::string current = loaded_id();
        if (!current.empty() && !g_standby && g_library.find(current, loaded, ignored) && loaded.args == entry.args) {
            if (!write_active_model(entry.id)) {
                out = error_json("could not write " + kModel);
                return 500;
            }
            apply_preset_settings(&entry);
            {
                std::lock_guard<std::mutex> lock(g_model_mutex);
                g_loaded_id = entry.id;
                g_good_id   = entry.id;
            }
            g_status.set_model(entry.name);
            std::printf("ps5sd: %s uses the loaded model; no restart\n", entry.id.c_str());
            out = models_json(g_library, entry.id, entry.id, false);
            return 200;
        }
    }
    if (!write_active_model(entry.id)) {
        out = error_json("could not write " + kModel);
        return 500;
    }
    std::printf("ps5sd: switch to %s asked for\n", entry.id.c_str());
    g_switching      = true;
    g_switch_pending = true;
    out              = models_json(g_library, entry.id, loaded_id(), true);
    return 202;
}

// The model A1111 clients see: the one loaded, or while a switch runs (or
// before the first load) the one model.txt names, as a library id.
std::string current_checkpoint() {
    const std::string loaded = loaded_id();
    if (!loaded.empty() && !g_switching) {
        return loaded;
    }
    const auto  active = read_lines(kModel);
    ModelEntry  entry;
    std::string ignored;
    if (active.empty()) {
        return {};
    }
    return g_library.find(active[0], entry, ignored) ? entry.id : active[0];
}

}  // namespace

// sd-server's activity hooks (server_hooks.h), called around every request's
// generation. Defined here, in an object of the link and not in an archive:
// inside the link's archive group lld could take the server's weak no-ops
// instead. The server sets its own progress and log callbacks, so the
// progress reaches the app only through these.
extern "C" void sd_activity_job_begin(const char * kind, const char * prompt, int w, int h, int steps) {
    std::printf("ps5sd: request %s, %dx%d, %d steps\n", kind, w, h, steps);
    g_job_size = (int64_t) w * h;
    g_status.set_progress(0, steps, 0);
    set_phase("Generating", prompt != nullptr && *prompt != '\0' ? prompt : kind);
}

extern "C" void sd_activity_progress(int step, int steps, float secs) {
    on_progress(step, steps, secs, nullptr);
}

// The image being denoised, for the screen's live preview; only called when
// the request asked for previews. The no-display build has nothing to show it on.
extern "C" void sd_activity_preview(const uint8_t * rgb, int w, int h) {
#ifndef PS5SD_NO_DISPLAY
    g_status.set_preview(rgb, w, h);
#else
    (void) rgb;
    (void) w;
    (void) h;
#endif
}

// The settings file, read once at the start; a missing or broken file leaves
// the defaults.
void load_settings() {
    std::ifstream      in(kSettings, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    std::string error;
    if (!text.str().empty() && !apply_settings(text.str(), g_settings, error)) {
        std::printf("ps5sd: %s: %s; using the defaults\n", kSettings.c_str(), error.c_str());
    }
    g_status.set_tv_images(g_settings.tv_images);
    g_status.set_ui_settings(g_settings.screensaver_mode, g_settings.screensaver_timeout_s,
                             static_cast<float>(g_settings.thermal_warn_temp));
    g_console.set_fan(g_settings.fan, g_settings.fan_target);
}

// Writes the settings to a temporary file and renames it over the old one.
bool save_settings(const AppSettings & settings) {
    const std::string tmp = std::string(kSettings) + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out << settings_json(settings) << "\n";
        if (!out.good()) {
            return false;
        }
    }
    return std::rename(tmp.c_str(), kSettings.c_str()) == 0;
}

// The API key the TV shows: the key, unless there is none or the setting
// hides it. Called with the key and the settings as they are now.
void show_api_key(const std::string & key, const AppSettings & settings) {
    g_status.set_api_key(settings.tv_api_key ? api_key_groups(key) : std::string());
}

// The key from api-key.txt, read once at the start; no file: no key.
void load_api_key() {
    const auto lines = read_lines(kApiKey);
    const std::string key = lines.empty() ? std::string() : lines[0];
    {
        std::lock_guard<std::mutex> lock(g_key_mutex);
        g_api_key = key;
    }
    sd_server_set_api_key(key.c_str());
    std::printf("ps5sd: API key %s\n", key.empty() ? "off" : "on");
    show_api_key(key, g_settings);
}

// A new key in api-key.txt (written to a temporary file and renamed), or
// none (the file deleted); the server needs it from the next request on.
// False with an error when the key cannot be made or written.
bool set_api_key(bool on, std::string & error) {
    std::string key;
    if (on) {
        unsigned char bytes[32];
        if (!random_bytes(bytes, sizeof(bytes))) {
            error = "no random source for a key";
            return false;
        }
        key = api_key_from_bytes(bytes, sizeof(bytes));
        const std::string tmp = std::string(kApiKey) + ".tmp";
        {
            std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
            out << key << "\n";
            if (!out.good()) {
                error = std::string("could not write ") + kApiKey;
                return false;
            }
        }
        if (std::rename(tmp.c_str(), kApiKey.c_str()) != 0) {
            error = std::string("could not write ") + kApiKey + ": " + std::strerror(errno);
            return false;
        }
    } else if (::unlink(kApiKey.c_str()) != 0 && errno != ENOENT) {
        error = std::string("could not delete ") + kApiKey + ": " + std::strerror(errno);
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(g_key_mutex);
        g_api_key = key;
    }
    sd_server_set_api_key(key.c_str());
    std::printf("ps5sd: API key %s\n", on ? "set to a new one" : "off");
    std::lock_guard<std::mutex> lock(g_settings_mutex);
    show_api_key(key, g_settings);
    return true;
}

namespace {

std::string tg_html_escape(const std::string & s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            default: out.push_back(static_cast<char>(c)); break;
        }
    }
    return out;
}

bool tg_is_digits(const std::string & s) {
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

bool is_video_model_id(const std::string & id) {
    std::string low = id;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return low.find("wan") != std::string::npos ||
           low.find("video") != std::string::npos ||
           low.find("ltx") != std::string::npos;
}

std::string json_error_text(const nlohmann::json & pj) {
    if (!pj.is_object() || !pj.contains("error")) {
        return "unknown error";
    }
    const auto & e = pj["error"];
    if (e.is_string()) {
        return e.get<std::string>();
    }
    if (e.is_object()) {
        return e.value("message", e.dump());
    }
    return e.dump();
}

std::mutex  g_companion_job_mutex;
std::string g_companion_active_job;

void set_companion_active_job(const std::string & id) {
    std::lock_guard<std::mutex> lock(g_companion_job_mutex);
    g_companion_active_job = id;
}

std::string get_companion_active_job() {
    std::lock_guard<std::mutex> lock(g_companion_job_mutex);
    return g_companion_active_job;
}

}  // namespace

std::string get_companion_status_text() {
    const auto snap = g_status.snapshot();
    float warn_temp = 80.0f;
    {
        std::lock_guard<std::mutex> lock(g_settings_mutex);
        warn_temp = static_cast<float>(g_settings.thermal_warn_temp);
    }
    std::ostringstream ss;
    ss << "<b>PlayStation 5 Telemetry &amp; Status</b>\n"
       << "------------------------\n"
       << "<b>Phase:</b> <code>" << tg_html_escape(snap.phase)
       << (snap.detail.empty() ? "" : ": " + tg_html_escape(snap.detail)) << "</code>\n"
       << "<b>Loaded Model:</b> <code>"
       << (snap.model.empty() ? "(standby / none)" : tg_html_escape(snap.model)) << "</code>\n";
    if (!std::isnan(snap.console.soc_c)) {
        ss << "<b>APU/SoC Temp:</b> <code>" << static_cast<int>(std::round(snap.console.soc_c)) << " C</code>"
           << (snap.console.soc_c >= warn_temp ? " (THERMAL ALERT)" : " (Normal)") << "\n";
    }
    if (!std::isnan(snap.console.fan)) {
        ss << "<b>Fan Speed:</b> <code>" << static_cast<int>(std::round(snap.console.fan * 100.0)) << " %</code>\n";
    }
    if (!std::isnan(snap.console.watts)) {
        ss << "<b>Power Draw:</b> <code>" << static_cast<int>(std::round(snap.console.watts)) << " W</code>\n";
    }
    if (snap.free_gib >= 0) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "<b>Free Direct Mem:</b> <code>%.1f GiB</code>\n", snap.free_gib);
        ss << buf;
    }
    ss << "------------------------\n"
       << "<i>State: " << tg_html_escape(snap.phase) << "</i>";
    return ss.str();
}

static std::mutex  g_companion_output_mutex;
static std::string g_companion_output_path;

static void set_companion_output(const std::string & path) {
    std::lock_guard<std::mutex> lock(g_companion_output_mutex);
    g_companion_output_path = path;
}

static std::string get_companion_output() {
    std::lock_guard<std::mutex> lock(g_companion_output_mutex);
    return g_companion_output_path;
}

std::vector<std::string> get_companion_model_ids() {
    const auto entries = g_library.list();
    std::vector<std::string> ids;
    ids.reserve(entries.size());
    for (const auto & e : entries) {
        ids.push_back(e.id);
    }
    return ids;
}

std::string get_companion_models_text() {
    const std::string active  = loaded_id();
    const auto        entries = g_library.list();
    std::ostringstream ss;
    ss << "<b>Installed Models</b> (" << entries.size() << " available)\n"
       << "------------------------\n"
       << "<b>Active model:</b> <code>"
       << (active.empty() ? "(standby / none)" : tg_html_escape(active)) << "</code>\n\n";
    int idx = 1;
    for (const auto & e : entries) {
        const bool is_video = is_video_model_id(e.id);
        ss << "  <b>" << idx++ << ".</b> <code>" << tg_html_escape(e.id) << "</code> ["
           << (is_video ? "VIDEO" : "IMAGE") << "]"
           << (e.id == active ? " <b>(ACTIVE)</b>" : "") << "\n";
    }
    ss << "------------------------\n"
       << "Send <code>/switch &lt;number or id&gt;</code> or choose a model below.";
    return ss.str();
}

bool switch_companion_model(const std::string & input_id, std::string & error) {
    const auto entries = g_library.list();
    std::string target_id = input_id;

    if (tg_is_digits(input_id)) {
        const long num = std::strtol(input_id.c_str(), nullptr, 10);
        if (num >= 1 && num <= static_cast<long>(entries.size())) {
            target_id = entries[static_cast<size_t>(num - 1)].id;
        }
    } else {
        std::string lower_in = input_id;
        std::transform(lower_in.begin(), lower_in.end(), lower_in.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        bool matched = false;
        for (const auto & e : entries) {
            std::string lower_e = e.id;
            std::transform(lower_e.begin(), lower_e.end(), lower_e.begin(), [](unsigned char c) {
                return static_cast<char>(std::tolower(c));
            });
            if (lower_e == lower_in) {
                target_id = e.id;
                matched   = true;
                break;
            }
        }
        if (!matched) {
            for (const auto & e : entries) {
                std::string lower_e = e.id;
                std::transform(lower_e.begin(), lower_e.end(), lower_e.begin(), [](unsigned char c) {
                    return static_cast<char>(std::tolower(c));
                });
                if (lower_e.find(lower_in) != std::string::npos || lower_in.find(lower_e) != std::string::npos) {
                    target_id = e.id;
                    break;
                }
            }
        }
    }

    std::string out;
    const int status = ask_switch(target_id, out);
    if (status == 200 || status == 202) {
        error = target_id;
        return true;
    }
    error = out.empty() ? ("Switch failed (" + std::to_string(status) + ")") : out;
    return false;
}

std::string companion_generate(const std::string & prompt, bool want_video, const CompanionParams & params,
                               std::string & active_job_out, std::string & error) {
    active_job_out.clear();
    const std::string active = loaded_id();
    if (active.empty()) {
        error = "No model is loaded on the PS5. Pick one with /models first.";
        return "";
    }

    const bool model_is_video = is_video_model_id(active);
    if (want_video && !model_is_video) {
        error = "Active model (" + active + ") generates images, not video. Switch to a video model with /models first.";
        return "";
    }
    if (!want_video && model_is_video) {
        error = "Active model (" + active + ") is a video model. Use /vid <prompt> or switch to an image model with /models.";
        return "";
    }
    const bool is_video = want_video || model_is_video;

    int port = g_server_port.load();
    if (port <= 0) {
        port = g_status.snapshot().port;
    }
    if (port <= 0) {
        port = kPort;
    }

    std::string api_key;
    {
        std::lock_guard<std::mutex> lock(g_key_mutex);
        api_key = g_api_key;
    }

    set_companion_output("");

    nlohmann::json body;
    body["prompt"]           = prompt;
    body["negative_prompt"]  = "";
    body["seed"]             = -1;
    body["preview"]          = "proj";
    body["preview_interval"] = 1;

    if (params.has_custom_size) {
        body["width"]  = params.width;
        body["height"] = params.height;
    }
    if (params.has_custom_steps) {
        body["sample_params"]["sample_steps"] = params.steps;
    }
    if (params.has_custom_cfg) {
        body["sample_params"]["guidance"]["txt_cfg"] = params.cfg;
    }
    if (!params.lora.empty()) {
        body["lora"] = nlohmann::json::array({ { { "path", params.lora }, { "multiplier", 1.0 } } });
    }

    if (is_video) {
        if (params.has_custom_frames) {
            body["video_frames"] = params.frames;
        }
        body["fps"]           = 16;
        body["output_format"] = "webm";
    } else {
        body["batch_count"]   = 1;
        body["output_format"] = "png";
    }

    HttpClient client;
    client.set_timeout(30);

    Url url;
    const std::string endpoint = is_video ? "/sdcpp/v1/vid_gen" : "/sdcpp/v1/img_gen";
    if (!parse_url("http://127.0.0.1:" + std::to_string(port) + endpoint, url)) {
        error = "Internal URL error";
        return "";
    }

    HttpHeaders headers;
    headers.emplace_back("Content-Type", "application/json");
    if (!api_key.empty()) {
        headers.emplace_back("Authorization", "Bearer " + api_key);
    }

    HttpResponse res;
    std::string  resp_body, req_err;
    const auto   on_body = [&](const char * b, size_t n) {
        if (resp_body.size() + n <= (2u << 20)) {
            resp_body.append(b, n);
        }
        return true;
    };

    if (!client.request("POST", url, headers, body.dump(), [](const HttpResponse &) { return true; }, on_body, res, req_err) ||
        res.status != 202) {
        error = std::string(is_video ? "Video" : "Image") + " request failed (" + std::to_string(res.status) + "): " +
                (req_err.empty() ? resp_body : req_err);
        return "";
    }

    const nlohmann::json j = nlohmann::json::parse(resp_body, nullptr, false);
    if (!j.is_object() || !j.contains("id") || !j["id"].is_string()) {
        error = "Invalid job response: " + resp_body;
        return "";
    }
    const std::string job_id = j["id"].get<std::string>();
    active_job_out = job_id;
    set_companion_active_job(job_id);

    Url poll_url;
    parse_url("http://127.0.0.1:" + std::to_string(port) + "/sdcpp/v1/jobs/" + job_id, poll_url);

    const int max_polls = is_video ? 750 : 300;
    for (int i = 0; i < max_polls; ++i) {
        if (g_quit_requested || g_restart) {
            set_companion_active_job("");
            error = "Interrupted by server shutdown or model switch.";
            return "";
        }
        std::this_thread::sleep_for(std::chrono::seconds(2));

        std::string  poll_resp;
        std::string  poll_err;
        HttpResponse poll_res;
        const auto   on_poll_body = [&](const char * b, size_t n) {
            if (poll_resp.size() + n <= (12u << 20)) {
                poll_resp.append(b, n);
            }
            return true;
        };

        if (client.request("GET", poll_url, headers, "", [](const HttpResponse &) { return true; },
                           on_poll_body, poll_res, poll_err) &&
            poll_res.status == 200) {
            const nlohmann::json pj = nlohmann::json::parse(poll_resp, nullptr, false);
            if (!pj.is_object() || !pj.contains("status") || !pj["status"].is_string()) {
                continue;
            }
            const std::string st = pj["status"].get<std::string>();
            if (st == "completed") {
                set_companion_active_job("");
                std::string out = pj.value("output_path", "");
                if (out.empty() && pj.contains("result") && pj["result"].is_object()) {
                    out = pj["result"].value("output_path", "");
                }
                if (out.empty()) {
                    out = get_companion_output();
                }
                if (out.empty() && !is_video) {
                    const std::string snap_res = g_status.snapshot().result;
                    if (!snap_res.empty()) {
                        out = snap_res;
                    }
                }
                if (!is_video && out.empty() && pj.contains("result") && pj["result"].is_object() &&
                    pj["result"].contains("images") && pj["result"]["images"].is_array() &&
                    !pj["result"]["images"].empty() && pj["result"]["images"][0].is_object()) {
                    const std::string b64 = pj["result"]["images"][0].value("b64_json", "");
                    if (!b64.empty()) {
                        nlohmann::json tmp = { { "image", b64 } };
                        std::string    png, png_err;
                        if (png_from_json(tmp.dump(), png, png_err) && !png.empty()) {
                            mkdir(kOutputs.c_str(), 0777);
                            const std::string fb_path = output_path();
                            std::ofstream     f(fb_path, std::ios::binary | std::ios::trunc);
                            if (f.is_open()) {
                                f.write(png.data(), static_cast<std::streamsize>(png.size()));
                                f.close();
                                out = fb_path;
                                set_companion_output(out);
                                g_status.set_result(out, prompt);
                            }
                        }
                    }
                }
                if (out.empty()) {
                    error = std::string(is_video ? "Video" : "Image") +
                            " generation completed but output file path was not captured.";
                    return "";
                }
                return out;
            }
            if (st == "failed" || st == "cancelled") {
                set_companion_active_job("");
                error = std::string(is_video ? "Video" : "Image") + " generation " + st + ": " + json_error_text(pj);
                return "";
            }
        }
    }

    set_companion_active_job("");
    error = is_video ? "Video generation timed out after 25 minutes." : "Image generation timed out after 10 minutes.";
    return "";
}

bool companion_turbo(CompanionParams & params, std::string & summary) {
    const std::string active = loaded_id();
    const auto        entries = g_library.list();

    std::string active_low = active;
    std::transform(active_low.begin(), active_low.end(), active_low.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    const bool is_vid = is_video_model_id(active);

    auto lower_str = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    };

    // First look for an installed fast LoRA compatible with the active model family.
    if (!kLoras.empty() && !active.empty()) {
        DIR * d = opendir(kLoras.c_str());
        if (d) {
            std::vector<std::string> matches;
            struct dirent * ent = nullptr;
            while ((ent = readdir(d)) != nullptr) {
                if (ent->d_name[0] == '.') {
                    continue;
                }
                const std::string fname = ent->d_name;
                const std::string low   = lower_str(fname);
                const bool fast_name = low.find("turbo") != std::string::npos ||
                                       low.find("lightning") != std::string::npos ||
                                       low.find("lcm") != std::string::npos ||
                                       low.find("hyper") != std::string::npos ||
                                       low.find("causvid") != std::string::npos ||
                                       low.find("fast") != std::string::npos;
                if (!fast_name) {
                    continue;
                }
                bool family_ok = false;
                if (is_vid && (low.find("wan") != std::string::npos || low.find("causvid") != std::string::npos)) {
                    family_ok = true;
                } else if (active_low.find("sdxl") != std::string::npos && low.find("sdxl") != std::string::npos) {
                    family_ok = true;
                } else if (active_low.find("flux") != std::string::npos && low.find("flux") != std::string::npos) {
                    family_ok = true;
                } else if ((active_low.find("sd15") != std::string::npos || active_low.find("sd1.5") != std::string::npos) &&
                           (low.find("sd15") != std::string::npos || low.find("lcm") != std::string::npos)) {
                    family_ok = true;
                } else if (low.find("wan") == std::string::npos && low.find("sdxl") == std::string::npos &&
                           low.find("flux") == std::string::npos) {
                    family_ok = !is_vid;
                }
                if (family_ok) {
                    matches.push_back(fname);
                }
            }
            closedir(d);
            if (!matches.empty()) {
                std::sort(matches.begin(), matches.end());
                params.lora              = matches.front();
                params.steps             = is_vid ? 4 : 6;
                params.cfg               = 1.0f;
                params.has_custom_steps  = true;
                params.has_custom_cfg    = true;
                summary = "Turbo mode armed using LoRA <code>" + tg_html_escape(params.lora) + "</code> (" +
                          std::to_string(params.steps) + " steps, CFG 1.0).";
                return true;
            }
        }
    }

    // Check if the loaded model is already a fast preset.
    auto is_fast_id = [&](const std::string & id) {
        const std::string l = lower_str(id);
        return l.find("turbo") != std::string::npos || l.find("lightning") != std::string::npos ||
               l.find("schnell") != std::string::npos || l.find("fast") != std::string::npos;
    };

    if (!active.empty() && is_fast_id(active)) {
        params.lora.clear();
        params.has_custom_steps = false;
        params.has_custom_cfg   = false;
        summary = "Active model <code>" + tg_html_escape(active) +
                  "</code> is already a fast preset. Cleared custom overrides so fast defaults apply.";
        return true;
    }

    // Look for an installed fast preset matching image or video mode.
    for (const auto & e : entries) {
        if (is_fast_id(e.id) && is_video_model_id(e.id) == is_vid) {
            std::string sw_out;
            const int st = ask_switch(e.id, sw_out);
            if (st == 200 || st == 202) {
                params.lora.clear();
                params.has_custom_steps = false;
                params.has_custom_cfg   = false;
                summary = "Switching to fast preset <code>" + tg_html_escape(e.id) + "</code>...";
                return true;
            }
        }
    }

    summary = "No fast preset or turbo/lightning LoRA is installed. Download one in Models -&gt; Catalog or LoRAs.";
    return false;
}

std::vector<std::string> companion_gallery() {
    struct Entry {
        std::string path;
        time_t      mtime;
    };
    std::vector<Entry> items;
    if (kOutputs.empty()) {
        return {};
    }
    DIR * d = opendir(kOutputs.c_str());
    if (!d) {
        return {};
    }
    struct dirent * dir = nullptr;
    while ((dir = readdir(d)) != nullptr) {
        if (dir->d_name[0] == '.') {
            continue;
        }
        const std::string name = dir->d_name;
        std::string low = name;
        std::transform(low.begin(), low.end(), low.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const auto has_ext = [&](const std::string & ext) {
            return low.size() > ext.size() && low.compare(low.size() - ext.size(), ext.size(), ext) == 0;
        };
        if (!(has_ext(".png") || has_ext(".jpg") || has_ext(".jpeg") ||
              has_ext(".mp4") || has_ext(".webm") || has_ext(".webp") || has_ext(".avi"))) {
            continue;
        }
        const std::string full = kOutputs + "/" + name;
        struct stat       st   = {};
        if (::stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            items.push_back({ full, st.st_mtime });
        }
    }
    closedir(d);

    std::sort(items.begin(), items.end(), [](const Entry & a, const Entry & b) {
        if (a.mtime != b.mtime) {
            return a.mtime > b.mtime;
        }
        return a.path > b.path;
    });

    std::vector<std::string> out;
    out.reserve(items.size());
    for (const auto & it : items) {
        out.push_back(it.path);
    }
    return out;
}

bool companion_cancel(const std::string & job_id) {
    int port = g_server_port.load();
    if (port <= 0) {
        port = kPort;
    }
    std::string api_key;
    {
        std::lock_guard<std::mutex> lock(g_key_mutex);
        api_key = g_api_key;
    }
    const std::string target_job = !job_id.empty() ? job_id : get_companion_active_job();

    HttpClient client;
    client.set_timeout(10);
    HttpHeaders headers;
    headers.emplace_back("Content-Type", "application/json");
    if (!api_key.empty()) {
        headers.emplace_back("Authorization", "Bearer " + api_key);
    }

    auto post_cancel = [&](const std::string & path) {
        Url u;
        if (!parse_url("http://127.0.0.1:" + std::to_string(port) + path, u)) {
            return false;
        }
        HttpResponse res;
        std::string  rb, rerr;
        const bool   ok = client.request("POST", u, headers, "{}", [](const HttpResponse &) { return true; },
                                         [&](const char * b, size_t n) { rb.append(b, n); return true; }, res, rerr);
        return ok && (res.status == 200 || res.status == 202);
    };

    if (!target_job.empty() && post_cancel("/sdcpp/v1/jobs/" + target_job + "/cancel")) {
        return true;
    }
    return post_cancel("/ps5sd/v1/jobs/cancel");
}

void start_companion_bot() {
    bool        enabled = false;
    std::string token;
    std::string chat_id;
    {
        std::lock_guard<std::mutex> lock(g_settings_mutex);
        enabled = g_settings.telegram_enabled;
        token   = g_settings.telegram_token;
        chat_id = g_settings.telegram_chat_id;
    }
    if (enabled && !token.empty()) {
        CompanionBot::instance().start(
            token,
            chat_id,
            companion_generate,
            get_companion_status_text,
            get_companion_models_text,
            switch_companion_model,
            get_companion_model_ids,
            companion_turbo,
            companion_gallery,
            companion_cancel
        );
    }
}

// The app's routes under /ps5sd/v1/app/ (patches/sdcpp/0054), on the
// server's HTTP threads:
//   GET  models         the library, the active model and the loaded one
//   POST models/active  {"id": "..."}: make it the active model and start the
//                       server again with it (202, with the library as GET
//                       gives it); the switch happens once this request has
//                       been answered, after the job that runs, if any.
//   DELETE models/<id>  delete a preset with its files, or a checkpoint
//                       (ModelLibrary::remove); 409 for the model in use.
//   compat/sd-models, compat/options (GET, POST), compat/models: the A1111
//                       and OpenAI model routes (patches/sdcpp/0055), from
//                       the library; POST options with sd_model_checkpoint
//                       switches like models/active.
//   catalog, downloads, downloads/<id>, hf/search: the model downloader
//                       (downloader.hpp), which runs on its own threads and
//                       keeps going while the server restarts.
//   gallery (POST)      {"image": "<base64 PNG>"}: an image the web UI made,
//                       saved to outputs (201 {"saved": "<name>"}).
//   gallery/labels (GET) {"labels": {"<file>": {"title", "tags"}}}; (POST)
//                       {"name": "<file>", "title": "...", "tags": [...]}: a
//                       file's name and tags (gallery_labels.hpp), answered
//                       with {"name", "title", "tags"} as kept.
//   gallery/keep (POST) {"name": "tmp_<file>"}: keeps an image made with
//                       "temporary" ({"kept": "<file>"}).
//   tags (GET)          {"files": [...], "tags": n}: the tag files in
//                       /data/PS5SD/tags; (POST) {"q": "...", "limit": n}:
//                       {"tags": [{"tag", "count", "alias"}]}, the tags that
//                       start with q (prompt_tags.hpp).
//   upscalers (GET), upscalers/<file> (DELETE): the upscaler models in
//                       /data/PS5SD/upscalers.
//   settings (GET, POST) the app's settings (AppSettings): {"tv_images": bool,
//                       "tv_api_key": bool}.
//   auth (GET), auth/enable, auth/disable (POST): the API key; enable makes
//                       a new one (also when there is one).
//   presets (POST), presets/<id> (GET, POST, DELETE): saved presets, the
//                       variants of a model (ModelLibrary::create_preset).
//   console (GET)       the console's temperature, power, fan and load, now,
//                       the last 2 minutes and the last hour (console_stats.hpp).
// GET docs/<name>: docs/MODELS.md or docs/API.md, which the title carries,
// for the web UI's Help tab.
int doc_request(const std::string & name, char ** out_body, size_t * out_len, const char ** content_type) {
    std::string out;
    int         status = 404;
    *content_type      = "application/json";
    if (name == "MODELS.md" || name == "API.md") {
        std::ifstream      in(std::string(kDocs) + "/" + name, std::ios::binary);
        std::ostringstream text;
        text << in.rdbuf();
        out = text.str();
        if (!out.empty()) {
            status        = 200;
            *content_type = "text/markdown; charset=utf-8";
        }
    }
    if (status != 200) {
        out = error_json("no doc " + name);
    }
    *out_body = static_cast<char *>(std::malloc(out.size()));
    if (*out_body != nullptr) {
        std::memcpy(*out_body, out.data(), out.size());
        *out_len = out.size();
    }
    return status;
}

// PUT uploads/<kind>/<name>: a file from the web UI (upload.hpp).
extern "C" int sd_app_upload(const char * path, uint64_t length, sd_app_reader read, void * read_ctx,
                             char ** out_body, size_t * out_len, const char ** content_type) {
    const std::string p = path;
    if (p.rfind("uploads/", 0) != 0) {
        return 0;
    }
    std::string out;
    int         status;
    if (g_quit_requested) {
        out    = error_json("the app is stopping");
        status = 503;
    } else {
        const UploadReader reader = [&](const std::function<bool(const char *, size_t)> & sink) {
            struct Ctx {
                const std::function<bool(const char *, size_t)> * sink;
            } ctx{ &sink };
            return read(
                       read_ctx,
                       [](void * c, const char * data, size_t n) -> int {
                           return (*static_cast<Ctx *>(c)->sink)(data, n) ? 1 : 0;
                       },
                       &ctx) != 0;
        };
        status = upload_file(UploadDirs{ kModels, kLoras, kEmbeddings, kPresets, kUpscalers, kTags }, p.substr(8), length, reader,
                             out);
    }
    *out_body = static_cast<char *>(std::malloc(out.size()));
    if (*out_body != nullptr) {
        std::memcpy(*out_body, out.data(), out.size());
        *out_len = out.size();
    }
    *content_type = "application/json";
    return status;
}

extern "C" int sd_app_request(const char * method, const char * path, const char * body, size_t body_len,
                              char ** out_body, size_t * out_len, const char ** content_type) {
    const std::string m = method;
    const std::string p = path;
    if (m == "GET" && p.rfind("docs/", 0) == 0) {
        return doc_request(p.substr(5), out_body, out_len, content_type);
    }
    std::string       out;
    // The downloader's routes (downloader.hpp: catalog, downloads, hf/search);
    // it catches its own errors.
    int status = downloader_route(m, p, body != nullptr ? std::string(body, body_len) : std::string(), out);
    if (status > 0) {
        // answered
    } else if (m == "GET" && p == "models") {
        const auto active = read_lines(kModel);
        out    = models_json(g_library, active.empty() ? "" : active[0], loaded_id(), g_switching, g_standby && !g_switching);
        status = 200;
    } else if (m == "POST" && p == "models/active") {
        const std::string id = body ? id_from_json(std::string(body, body_len)) : std::string();
        if (id.empty()) {
            out    = error_json("the body must be {\"id\": \"<model id>\"}");
            status = 400;
        } else {
            status = ask_switch(id, out);
        }
    } else if (m == "GET" && p == "console") {
        out    = g_console.json();
        status = 200;
    } else if (m == "GET" && p == "info") {
        out    = info_json(get_app_version(), sd_version(), sd_commit(), get_app_build());
        status = 200;
    } else if (m == "GET" && (p == "icon" || p == "icon.png" || p == "app/icon" || p == "app/icon.png")) {
        for (const char * icon_path : { "/app0/sce_sys/icon0.png", "sce_sys/icon0.png", "ps5/app/sce_sys/icon0.png" }) {
            std::ifstream file(icon_path, std::ios::binary);
            if (file.is_open()) {
                std::string data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
                file.close();
                if (!data.empty()) {
                    *out_body = static_cast<char *>(std::malloc(data.size()));
                    if (*out_body != nullptr) {
                        std::memcpy(*out_body, data.data(), data.size());
                        *out_len      = data.size();
                        *content_type = "image/png";
                        return 200;
                    }
                    out    = error_json("out of memory");
                    status = 500;
                    break;
                }
            }
        }
        if (status == 0) {
            out    = error_json("icon not found");
            status = 404;
        }
    } else if (m == "GET" && p == "storage/devices") {
        auto devs = StorageManager::instance().list_devices();
        nlohmann::json arr = nlohmann::json::array();
        for (const auto & d : devs) {
            arr.push_back({
                { "mount", d.mount_path },
                { "label", d.label },
                { "total_bytes", d.total_bytes },
                { "free_bytes", d.free_bytes },
                { "is_active", d.is_active },
                { "is_usb", d.is_usb },
                { "has_models", d.has_models }
            });
        }
        out    = arr.dump();
        status = 200;
    } else if (m == "POST" && p == "storage/select") {
        const nlohmann::json j = nlohmann::json::parse(
            body != nullptr ? std::string(body, body_len) : std::string(), nullptr, false);
        const std::string mount = j.is_object() && j.contains("mount") && j["mount"].is_string()
                                      ? j["mount"].get<std::string>()
                                      : "";
        std::string err;
        if (StorageManager::instance().set_active_storage(mount, err)) {
            AppSettings next;
            {
                std::lock_guard<std::mutex> lock(g_settings_mutex);
                const bool is_usb             = (mount.rfind("/mnt/usb", 0) == 0);
                g_settings.usb_storage_enabled = is_usb;
                g_settings.usb_mount           = is_usb ? mount : "";
                next                           = g_settings;
                update_storage_paths();
            }
            for (const std::string & dir : { kDir, kModels, kLoras, kEmbeddings, kPresets, kUpscalers, kOutputs, kTags,
                                             StorageManager::instance().faces_dir() }) {
                if (!dir.empty()) {
                    mkdir(dir.c_str(), 0777);
                }
            }
            save_settings(next);
            const std::string int_settings = internal_settings_path();
            if (int_settings != kSettings) {
                const std::string tmp = int_settings + ".tmp";
                std::ofstream     out_f(tmp, std::ios::binary | std::ios::trunc);
                if (out_f) {
                    out_f << settings_json(next) << "\n";
                    out_f.close();
                    std::rename(tmp.c_str(), int_settings.c_str());
                }
            }
            g_switching      = true;
            g_switch_pending = true;
            out    = nlohmann::json{ { "ok", true }, { "base_dir", StorageManager::instance().base_dir() },
                                     { "restarting", true } }.dump();
            status = 200;
        } else {
            out    = error_json(err);
            status = 400;
        }
    } else if (m == "GET" && p == "face/status") {
        out    = FaceStudio::instance().status_json();
        status = 200;
    } else if (m == "POST" && p == "face/upload") {
        if (!body || body_len == 0) {
            out    = error_json("empty face image payload");
            status = 400;
        } else {
            std::string err;
            if (FaceStudio::instance().set_reference_face(std::string(body, body_len), err)) {
                out    = nlohmann::json{ { "ok", true }, { "has_face", true } }.dump();
                status = 200;
            } else {
                out    = error_json(err);
                status = 400;
            }
        }
    } else if (m == "DELETE" && p == "face") {
        std::string err;
        if (FaceStudio::instance().clear_reference_face(err)) {
            out    = nlohmann::json{ { "ok", true }, { "has_face", false } }.dump();
            status = 200;
        } else {
            out    = error_json(err);
            status = 500;
        }
    } else if (m == "GET" && p == "face/image") {
        const std::string fpath = FaceStudio::instance().face_path();
        std::ifstream     in(fpath, std::ios::binary);
        if (in) {
            std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            if (!data.empty()) {
                *out_body = static_cast<char *>(std::malloc(data.size()));
                if (*out_body != nullptr) {
                    std::memcpy(*out_body, data.data(), data.size());
                    *out_len      = data.size();
                    const char * mime = FaceStudio::detect_mime(data);
                    *content_type     = mime ? mime : "application/octet-stream";
                    return 200;
                }
                out    = error_json("out of memory");
                status = 500;
            } else {
                out    = error_json("face reference file is empty");
                status = 404;
            }
        } else {
            out    = error_json("no face reference uploaded");
            status = 404;
        }
    } else if (m == "GET" && p == "companion/status") {
        bool        enabled = false;
        bool        has_token = false;
        bool        has_chat_id = false;
        {
            std::lock_guard<std::mutex> lock(g_settings_mutex);
            enabled     = g_settings.telegram_enabled;
            has_token   = !g_settings.telegram_token.empty();
            has_chat_id = !g_settings.telegram_chat_id.empty();
        }
        out = nlohmann::json{
            { "enabled", enabled },
            { "has_token", has_token },
            { "has_chat_id", has_chat_id },
            { "running", CompanionBot::instance().is_running() },
            { "healthy", CompanionBot::instance().is_healthy() },
            { "last_error", CompanionBot::instance().last_error() }
        }.dump();
        status = 200;
    } else if (m == "POST" && p == "companion/send") {
        const nlohmann::json j = nlohmann::json::parse(
            body != nullptr ? std::string(body, body_len) : std::string(), nullptr, false);
        if (!j.is_object()) {
            out    = error_json("invalid json");
            status = 400;
        } else {
            const std::string file    = j.contains("file") && j["file"].is_string() ? j["file"].get<std::string>() : "";
            const std::string caption = j.contains("caption") && j["caption"].is_string() ? j["caption"].get<std::string>() : "";
            if (file.empty() || !gallery_name_ok(file)) {
                out    = error_json("invalid or missing file name");
                status = 400;
            } else {
                const std::string full_path = kOutputs + "/" + file;
                struct stat       st        = {};
                if (::stat(full_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
                    out    = error_json("output file not found");
                    status = 404;
                } else {
                    std::string err;
                    const bool  ok = CompanionBot::instance().send_to_paired(full_path, caption, &err);
                    out = nlohmann::json{
                        { "ok", ok },
                        { "message", ok ? "Sent to Telegram companion bot." : (err.empty() ? "Failed to send to Telegram." : err) }
                    }.dump();
                    status = ok ? 200 : 502;
                }
            }
        }
    } else if (m == "GET" && p == "compat/sd-models") {
        out    = sd_models_json(g_library);
        status = 200;
    } else if (m == "GET" && p == "compat/models") {
        out    = openai_models_json(g_library);
        status = 200;
    } else if (m == "GET" && p == "compat/options") {
        out    = options_json(current_checkpoint());
        status = 200;
    } else if (m == "POST" && p == "compat/options") {
        // A1111 clients switch the model with {"sd_model_checkpoint": title};
        // the other options do not apply here and are ignored. A1111 answers
        // once the model has loaded; this answers at once, and GET options
        // names the new model from then on.
        const std::string checkpoint = checkpoint_from_options(body ? std::string(body, body_len) : std::string());
        const std::string id         = checkpoint.empty() ? std::string() : checkpoint_id(g_library, checkpoint);
        if (checkpoint.empty()) {
            out    = "{}";
            status = 200;
        } else if (id.empty()) {
            out    = error_json("no model " + checkpoint + "; GET /sdapi/v1/sd-models lists them");
            status = 404;
        } else {
            status = ask_switch(id, out);
            if (status == 200 || status == 202) {
                out    = "{}";
                status = 200;
            }
        }
    } else if (m == "GET" && p == "settings") {
        std::lock_guard<std::mutex> lock(g_settings_mutex);
        out    = settings_json(g_settings);
        status = 200;
    } else if (m == "POST" && p == "settings") {
        bool        tg_changed    = false;
        bool        tg_should_run = false;
        AppSettings next;
        {
            std::lock_guard<std::mutex> lock(g_settings_mutex);
            const AppSettings prev = g_settings;
            next                   = g_settings;
            std::string error;
            if (!apply_settings(body != nullptr ? std::string(body, body_len) : std::string(), next, error)) {
                out    = error_json(error);
                status = 400;
            } else if (!save_settings(next)) {
                out    = error_json(std::string("could not write ") + kSettings + ": " + std::strerror(errno));
                status = 500;
            } else {
                g_settings = next;
                g_status.set_tv_images(next.tv_images);
                g_status.set_ui_settings(next.screensaver_mode, next.screensaver_timeout_s,
                                         static_cast<float>(next.thermal_warn_temp));
                g_console.set_fan(next.fan, next.fan_target);
                {
                    std::lock_guard<std::mutex> key_lock(g_key_mutex);
                    show_api_key(g_api_key, next);
                }
                tg_should_run = next.telegram_enabled && !next.telegram_token.empty();
                tg_changed = (prev.telegram_enabled != next.telegram_enabled) ||
                             (prev.telegram_token != next.telegram_token) ||
                             (prev.telegram_chat_id != next.telegram_chat_id);
                out    = settings_json(next);
                status = 200;
            }
        }
        // Start/stop companion bot outside g_settings_mutex to avoid deadlocks or joining inside lock.
        if (status == 200) {
            if (!tg_should_run) {
                CompanionBot::instance().stop();
            } else if (tg_changed || !CompanionBot::instance().is_running()) {
                start_companion_bot();
            }
        }
    } else if (m == "GET" && p == "auth") {
        std::lock_guard<std::mutex> lock(g_key_mutex);
        out    = auth_json(g_api_key);
        status = 200;
    } else if (m == "POST" && (p == "auth/enable" || p == "auth/disable")) {
        std::string error;
        if (set_api_key(p == "auth/enable", error)) {
            std::lock_guard<std::mutex> lock(g_key_mutex);
            out    = auth_json(g_api_key);
            status = 200;
        } else {
            out    = error_json(error);
            status = 500;
        }
    } else if (m == "POST" && p == "presets") {
        // {"name", "base", "defaults": {"steps": "10", ...}}: a variant of base
        // (the loaded model when base is left out).
        const nlohmann::json j = nlohmann::json::parse(body != nullptr ? std::string(body, body_len) : std::string(),
                                                       nullptr, false);
        std::vector<std::pair<std::string, std::string>> defaults;
        std::string                                      error, id;
        std::string base = j.is_object() && j.contains("base") && j["base"].is_string() ? j["base"].get<std::string>()
                                                                                       : loaded_id();
        if (j.is_object() && j.contains("defaults") && j["defaults"].is_object()) {
            for (const auto & kv : j["defaults"].items()) {
                defaults.emplace_back(kv.key(), kv.value().is_string() ? kv.value().get<std::string>() : kv.value().dump());
            }
        }
        if (!j.is_object() || !j.contains("name") || !j["name"].is_string()) {
            out    = error_json("the body must be {\"name\": \"...\", \"base\": \"<model id>\", \"defaults\": {...}}");
            status = 400;
        } else if (base.empty()) {
            out    = error_json("no model is loaded; name the model as base");
            status = 400;
        } else if (!g_library.create_preset(j["name"].get<std::string>(), base, defaults, id, error)) {
            out    = error_json(error);
            status = error.rfind("no model", 0) == 0 ? 404 : 400;
        } else {
            std::printf("ps5sd: saved preset %s (base %s)\n", id.c_str(), base.c_str());
            const auto active = read_lines(kModel);
            nlohmann::json o  = nlohmann::json::parse(
                models_json(g_library, active.empty() ? "" : active[0], loaded_id(), g_switching, g_standby && !g_switching));
            o["id"] = id;
            out     = o.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
            status  = 201;
        }
    } else if (p.rfind("presets/", 0) == 0 && (m == "GET" || m == "POST" || m == "DELETE")) {
        const std::string id = p.substr(8);
        std::string       error, text;
        const auto        active = read_lines(kModel);
        if (m == "GET") {
            if (g_library.read_preset(id, text, error)) {
                out    = nlohmann::json{ { "id", id }, { "text", text } }.dump(-1, ' ', false,
                                                                            nlohmann::json::error_handler_t::replace);
                status = 200;
            } else {
                out    = error_json(error);
                status = 404;
            }
        } else if (m == "POST") {
            // {"text": "..."}: the preset's file, as GET gives it. A change to
            // the loaded model's arguments counts from its next load.
            const nlohmann::json j = nlohmann::json::parse(body != nullptr ? std::string(body, body_len) : std::string(),
                                                           nullptr, false);
            if (!j.is_object() || !j.contains("text") || !j["text"].is_string()) {
                out    = error_json("the body must be {\"text\": \"<the preset file>\"}");
                status = 400;
            } else if (!g_library.write_preset(id, j["text"].get<std::string>(), error)) {
                out    = error_json(error);
                status = error.rfind("no preset", 0) == 0 ? 404 : 400;
            } else {
                out    = models_json(g_library, active.empty() ? "" : active[0], loaded_id(), g_switching,
                                     g_standby && !g_switching);
                status = 200;
            }
        } else if ((!active.empty() && id == active[0]) || id == loaded_id()) {
            out    = error_json(id + " is in use; switch to another model or preset first");
            status = 409;
        } else if (!g_library.remove_variant(id, error)) {
            out    = error_json(error);
            status = error.rfind("no preset", 0) == 0 ? 404 : 409;
        } else {
            std::printf("ps5sd: deleted preset %s\n", id.c_str());
            out    = models_json(g_library, active.empty() ? "" : active[0], loaded_id(), g_switching,
                                 g_standby && !g_switching);
            status = 200;
        }
    } else if (m == "POST" && p == "fit") {
        // An img_gen or vid_gen body: will it fit in memory (mem_fit.hpp)? Nothing runs.
        FitQuery    q;
        std::string error;
        if (!fit_query_from_body(body != nullptr ? std::string(body, body_len) : std::string(), q, error)) {
            out    = error_json(error);
            status = 400;
        } else {
            ModelEntry        entry;
            std::string       ignored;
            const std::string id = loaded_id();
            q.family             = !id.empty() && g_library.find(id, entry, ignored) ? model_family(entry) : "";
            q.largest_ok         = g_largest_ok;
            q.other_model_before = g_model_loads > 1;
            out                  = fit_json(q, check_fit(q));
            status               = 200;
        }
    } else if (m == "GET" && p == "loras") {
        out    = loras_json(kLoras);
        status = 200;
    } else if (m == "DELETE" && p.rfind("loras/", 0) == 0) {
        // One LoRA file (subfolders as sd-server lists them). A job that
        // uses it has read it already.
        const std::string path = p.substr(6);
        std::string       error;
        if (!valid_dest(path, error)) {
            out    = error_json("not a LoRA file: " + path);
            status = 400;
        } else if (::unlink((std::string(kLoras) + "/" + path).c_str()) == 0) {
            out    = loras_json(kLoras);
            status = 200;
        } else if (errno == ENOENT) {
            out    = error_json("no LoRA " + path);
            status = 404;
        } else {
            out    = error_json("could not delete " + path + ": " + std::strerror(errno));
            status = 500;
        }
    } else if (m == "GET" && p == "upscalers") {
        out    = upscalers_json(kUpscalers);
        status = 200;
    } else if (m == "DELETE" && p.rfind("upscalers/", 0) == 0) {
        // One upscaler file; a running hires fix or upscale has read it already.
        const std::string name = p.substr(10);
        std::string       kind, file, error;
        if (!upload_target("upscalers/" + name, kind, file, error)) {
            out    = error_json("not an upscaler file: " + name);
            status = 400;
        } else if (::unlink((std::string(kUpscalers) + "/" + name).c_str()) == 0) {
            out    = upscalers_json(kUpscalers);
            status = 200;
        } else if (errno == ENOENT) {
            out    = error_json("no upscaler " + name);
            status = 404;
        } else {
            out    = error_json("could not delete " + name + ": " + std::strerror(errno));
            status = 500;
        }
    } else if (m == "POST" && p == "gallery") {
        // An image the web UI made (an inpainting put back together in the
        // page): written to outputs like a generated one.
        std::string png, error;
        if (!png_from_json(body != nullptr ? std::string(body, body_len) : std::string(), png, error)) {
            out    = error_json(error);
            status = 400;
        } else {
            const std::string name = edited_image_name(kOutputs, static_cast<long long>(std::time(nullptr)));
            const std::string path = std::string(kOutputs) + "/" + name;
            std::ofstream     file(path, std::ios::binary | std::ios::trunc);
            file.write(png.data(), static_cast<std::streamsize>(png.size()));
            file.close();
            if (!file) {
                ::unlink(path.c_str());
                out    = error_json("could not write " + path);
                status = 500;
            } else {
                g_status.set_result(path);
                out    = nlohmann::json{ { "saved", name } }.dump();
                status = 201;
            }
        }
    } else if (m == "GET" && p == "tags") {
        out    = g_tags.info_json();
        status = 200;
    } else if (m == "POST" && p == "tags") {
        // {"q": "<what was typed>", "limit": n}: the tags that start with it, the most used first
        const nlohmann::json j = nlohmann::json::parse(body != nullptr ? std::string(body, body_len) : std::string(), nullptr, false);
        if (!j.is_object() || !j.contains("q") || !j["q"].is_string()) {
            out    = error_json("the body must be {\"q\": \"...\", \"limit\": 10}");
            status = 400;
        } else {
            const int limit = j.contains("limit") && j["limit"].is_number_integer() ? j["limit"].get<int>() : 10;
            out    = TagIndex::hits_json(g_tags.find(j["q"].get<std::string>(), static_cast<size_t>(std::max(1, std::min(50, limit)))));
            status = 200;
        }
    } else if (m == "GET" && p == "gallery/labels") {
        out    = g_labels.all_json();
        status = 200;
    } else if (m == "POST" && p == "gallery/labels") {
        const nlohmann::json j = nlohmann::json::parse(body != nullptr ? std::string(body, body_len) : std::string(), nullptr, false);
        std::vector<std::string> tags;
        bool                     ok = j.is_object() && j.contains("name") && j["name"].is_string() &&
                  (!j.contains("title") || j["title"].is_string()) && (!j.contains("tags") || j["tags"].is_array());
        if (ok && j.contains("tags")) {
            for (const auto & t : j["tags"]) {
                ok = ok && t.is_string();
                if (t.is_string()) {
                    tags.push_back(t.get<std::string>());
                }
            }
        }
        GalleryLabel label;
        std::string  error;
        if (!ok) {
            out    = error_json("the body must be {\"name\": \"<file>\", \"title\": \"...\", \"tags\": [\"...\"]}");
            status = 400;
        } else if (!gallery_name_ok(j["name"].get<std::string>())) {
            out    = error_json("not a gallery file: " + j["name"].get<std::string>());
            status = 400;
        } else if (!g_labels.set(j["name"].get<std::string>(), j.value("title", std::string()), tags, label, error)) {
            out    = error_json(error);
            status = error.rfind("no file", 0) == 0 ? 404 : 400;
        } else {
            out    = nlohmann::json{ { "name", j["name"] }, { "title", label.title }, { "tags", label.tags } }.dump(
                -1, ' ', false, nlohmann::json::error_handler_t::replace);
            status = 200;
        }
    } else if (m == "POST" && p == "gallery/keep") {
        // An image made with "temporary" (patches/sdcpp/0069) kept after all.
        const nlohmann::json j = nlohmann::json::parse(body != nullptr ? std::string(body, body_len) : std::string(), nullptr, false);
        std::string          kept, error;
        if (!j.is_object() || !j.contains("name") || !j["name"].is_string()) {
            out    = error_json("the body must be {\"name\": \"tmp_<file>\"}");
            status = 400;
        } else if (!keep_temporary(kOutputs, j["name"].get<std::string>(), kept, error)) {
            out    = error_json(error);
            status = error.rfind("no file", 0) == 0 ? 404 : 409;
        } else {
            out    = nlohmann::json{ { "kept", kept } }.dump();
            status = 200;
        }
    } else if (m == "DELETE" && p.rfind("gallery/", 0) == 0) {
        // One file of the gallery (the PNGs and videos in outputs); the gallery lists
        // that folder on each request, so the file is all there is.
        const std::string name = p.substr(8);
        if (!gallery_name_ok(name)) {
            out    = error_json("not a gallery file: " + name);
            status = 400;
        } else if (::unlink((std::string(kOutputs) + "/" + name).c_str()) == 0) {
            // and what the server keeps for it: the thumbnail, a video's parameters
            ::unlink((std::string(kOutputs) + "/.thumbs/" + name + ".jpg").c_str());
            ::unlink((std::string(kOutputs) + "/.thumbs/" + name + ".txt").c_str());
            g_labels.remove(name);
            out    = "{\"deleted\": \"" + name + "\"}";
            status = 200;
        } else if (errno == ENOENT) {
            out    = error_json("no file " + name);
            status = 404;
        } else {
            out    = error_json("could not delete " + name + ": " + std::strerror(errno));
            status = 500;
        }
    } else if (m == "DELETE" && p.rfind("models/", 0) == 0) {
        // Never the model that is active or loaded, nor a file it uses (a
        // VAE that two presets share stays with the other one).
        const std::string id = p.substr(7);
        // In standby nothing is loaded, so model.txt's model may go too.
        const auto        active = g_standby ? std::vector<std::string>() : read_lines(kModel);
        const std::string loaded = loaded_id();
        std::vector<std::string> keep, deleted, kept;
        std::string              in_use_base;  // the base of the preset in use, if it is a variant
        for (const std::string & in_use : { active.empty() ? std::string() : active[0], loaded }) {
            ModelEntry  entry;
            std::string ignored;
            if (!in_use.empty() && g_library.find(in_use, entry, ignored)) {
                keep.insert(keep.end(), entry.files.begin(), entry.files.end());
                if (!entry.base.empty()) {
                    in_use_base = entry.base;
                }
            }
        }
        std::string error;
        if (g_switching || g_quit_requested) {
            out    = error_json("the server is switching the model or stopping");
            status = 409;
        } else if ((!active.empty() && id == active[0]) || id == loaded) {
            out    = error_json(id + " is the model in use; switch to another one first");
            status = 409;
        } else if (in_use_base == id) {
            out    = error_json("a preset of " + id + " is in use; switch to another model first");
            status = 409;
        } else if (!g_library.remove(id, keep, deleted, kept, error)) {
            out    = error_json(error);
            status = error.rfind("no model", 0) == 0 || error.rfind("not a model", 0) == 0 ? 404 : 409;
        } else {
            std::printf("ps5sd: deleted model %s (%zu file(s), %zu kept)\n", id.c_str(), deleted.size(), kept.size());
            out    = removed_json(g_library, deleted, kept, active.empty() ? "" : active[0], loaded);
            status = 200;
        }
    } else {
        return 0;
    }
    *out_body = static_cast<char *>(std::malloc(out.size()));
    if (*out_body != nullptr) {
        std::memcpy(*out_body, out.data(), out.size());
        *out_len = out.size();
    }
    *content_type = "application/json";
    return status;
}

// The dashboard draws PNGs; a video (vid_gen) is in the gallery, not on the TV.
static bool is_png_path(const std::string & path) {
    if (path.size() <= 4) {
        return false;
    }
    std::string ext = path.substr(path.size() - 4);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".png";
}

bool is_video_path(const std::string & path) {
    auto ends = [&](const char * ext) {
        const size_t el = std::strlen(ext);
        if (path.size() <= el) {
            return false;
        }
        std::string tail = path.substr(path.size() - el);
        std::transform(tail.begin(), tail.end(), tail.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return tail == ext;
    };
    return ends(".webm") || ends(".mp4") || ends(".webp") || ends(".avi");
}

std::string video_thumb_for(const std::string & outputs_dir, const std::string & media_path) {
    if (outputs_dir.empty() || media_path.empty()) {
        return "";
    }
    const size_t slash = media_path.find_last_of("/\\");
    const std::string fname = (slash != std::string::npos) ? media_path.substr(slash + 1) : media_path;
    const std::string thumb = outputs_dir + "/.thumbs/" + fname + ".jpg";
    struct stat       st    = {};
    if (::stat(thumb.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
        return thumb;
    }
    return "";
}

std::string read_png_prompt(const std::string & path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return "";
    }
    unsigned char sig[8] = {};
    in.read(reinterpret_cast<char *>(sig), 8);
    if (!in || sig[0] != 0x89 || sig[1] != 'P' || sig[2] != 'N' || sig[3] != 'G' ||
        sig[4] != 0x0D || sig[5] != 0x0A || sig[6] != 0x1A || sig[7] != 0x0A) {
        return "";
    }
    for (int chunk = 0; chunk < 32 && in; ++chunk) {
        unsigned char hdr[8] = {};
        in.read(reinterpret_cast<char *>(hdr), 8);
        if (!in) {
            break;
        }
        const uint32_t len = (uint32_t(hdr[0]) << 24) | (uint32_t(hdr[1]) << 16) |
                             (uint32_t(hdr[2]) << 8) | uint32_t(hdr[3]);
        const bool is_text = hdr[4] == 't' && hdr[5] == 'E' && hdr[6] == 'X' && hdr[7] == 't';
        const bool is_iend = hdr[4] == 'I' && hdr[5] == 'E' && hdr[6] == 'N' && hdr[7] == 'D';
        if (is_iend || len > (1u << 20)) {
            break;
        }
        if (is_text && len > 11) {
            std::string data(len, '\0');
            in.read(&data[0], static_cast<std::streamsize>(len));
            if (!in) {
                break;
            }
            if (data.compare(0, 11, std::string("parameters\0", 11)) == 0) {
                std::string p = data.substr(11);
                for (const char * marker : { "\nNegative prompt:", "\nSteps:", ", SDCPP:" }) {
                    const size_t cut = p.find(marker);
                    if (cut != std::string::npos) {
                        p.resize(cut);
                    }
                }
                while (!p.empty() && (p.back() == '\n' || p.back() == '\r' || p.back() == ' ')) {
                    p.pop_back();
                }
                return p;
            }
            in.seekg(4, std::ios::cur);
        } else {
            in.seekg(static_cast<std::streamoff>(len) + 4, std::ios::cur);
        }
    }
    return "";
}

extern "C" void sd_activity_job_end(int ok, const char * output_path) {
    log_memory("after a request");
    if (ok && g_job_size > g_largest_ok) {
        g_largest_ok = g_job_size.load();
    }
    if (!ok) {
        // The server's reason for the failure ("Cancelled", out of memory, the
        // last error), when it knows one (patches/sdcpp/0065).
        std::string reason = output_path != nullptr ? output_path : "";
        std::printf("ps5sd: failed: %s\n", reason.empty() ? "reason not known" : reason.c_str());
        if (reason == "Cancelled") {
            set_phase("Ready", "cancelled");  // a stop is no error (AppStatus::classify)
            return;
        }
        const std::string prefix = "Generation failed: ";
        if (reason.compare(0, prefix.size(), prefix) == 0) {
            reason.erase(0, prefix.size());
        }
        set_phase("Generation failed", reason.empty() ? ("See " + kLog) : reason);
        return;
    }
    // One path a line: every image or video of a batch, in order.
    std::string        first;
    std::istringstream paths(output_path != nullptr ? output_path : "");
    for (std::string path; std::getline(paths, path);) {
        if (!path.empty()) {
            const bool is_png = is_png_path(path);
            const bool is_vid = is_video_path(path);
            if (is_png || is_vid) {
                std::string prompt_txt = is_png ? read_png_prompt(path) : std::string();
                if (prompt_txt.empty()) {
                    const size_t sl = path.find_last_of("/\\");
                    const std::string fn = (sl != std::string::npos) ? path.substr(sl + 1) : path;
                    std::ifstream pin(kOutputs + "/.thumbs/" + fn + ".txt");
                    if (pin) {
                        std::getline(pin, prompt_txt);
                    }
                }
                const std::string thumb = is_vid ? video_thumb_for(kOutputs, path) : std::string();
                g_status.set_result(path, prompt_txt, thumb, is_vid);
            }
            if (first.empty()) {
                first = path;
            }
        }
    }
    if (ok && !first.empty()) {
        set_companion_output(first);
    }
    // A stop asked for during the job goes on once it ends; not ready then.
    if (g_quit_requested || g_restart) {
        return;
    }
    set_phase("Ready", first.empty() ? "image sent" : std::string("saved ") + first);
}

void scan_initial_gallery() {
    if (kOutputs.empty()) return;
    DIR * d = opendir(kOutputs.c_str());
    if (!d) return;
    struct ScanItem {
        std::string path;
        time_t      mtime;
        bool        is_video;
    };
    std::vector<ScanItem> files;
    struct dirent * dir = nullptr;
    while ((dir = readdir(d)) != nullptr) {
        if (dir->d_name[0] == '.') continue;
        const std::string name = dir->d_name;
        const std::string full = kOutputs + "/" + name;
        const bool is_vid = is_video_path(name);
        std::string low = name;
        std::transform(low.begin(), low.end(), low.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        auto has_ext = [&](const char * ext) {
            const size_t el = std::strlen(ext);
            return low.size() > el && low.compare(low.size() - el, el, ext) == 0;
        };
        if (is_vid || has_ext(".png") || has_ext(".jpg") || has_ext(".jpeg")) {
            struct stat st = {};
            if (::stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
                files.push_back({ full, st.st_mtime, is_vid });
            }
        }
    }
    closedir(d);
    std::sort(files.begin(), files.end(), [](const ScanItem & a, const ScanItem & b) {
        if (a.mtime != b.mtime) {
            return a.mtime > b.mtime;
        }
        return a.path > b.path;
    });
    for (const auto & item : files) {
        std::string prompt = item.is_video ? std::string() : read_png_prompt(item.path);
        const size_t slash = item.path.find_last_of("/\\");
        const std::string fname = (slash != std::string::npos) ? item.path.substr(slash + 1) : item.path;
        if (prompt.empty()) {
            const std::string txt_file = kOutputs + "/.thumbs/" + fname + ".txt";
            std::ifstream     prompt_in(txt_file);
            if (prompt_in.is_open()) {
                std::getline(prompt_in, prompt);
            }
        }
        const std::string thumb = item.is_video ? video_thumb_for(kOutputs, item.path) : std::string();
        g_status.add_existing_result(item.path, prompt, thumb, item.is_video);
    }
    std::printf("ps5sd: gallery: scanned %zu existing creation(s)\n", files.size());
}

int main(int, char **) {
    StorageManager::instance().init();
    update_storage_paths();
    FaceStudio::instance().init(StorageManager::instance().faces_dir(), StorageManager::instance().models_dir());

    mkdir(kHomebrewBaseDir, 0777);
    mkdir(kHomebrewDir, 0777);
    mkdir(kDir.c_str(), 0777);
    for (const std::string & dir : { kModels, kLoras, kEmbeddings, kPresets, kUpscalers, kTags, StorageManager::instance().faces_dir() }) {
        mkdir(dir.c_str(), 0777);  // uploads, downloads and sd-server's lists expect them
    }
    // stdout and stderr to a file the PC can fetch over FTP. Both append: with
    // "w", stdout kept its own offset and wrote over what stderr had appended
    // (the start of every error line). The file is emptied first instead.
    // Dual-location logging: ensure both active app.log and
    // /data/homebrew/PPSA99699/app.log capture identical application logs.
    if (std::FILE * log = std::fopen(kLog.c_str(), "w")) {
        std::fclose(log);
    }
    unlink(kHomebrewLog);
    if (link(kLog.c_str(), kHomebrewLog) != 0) {
        symlink(kLog.c_str(), kHomebrewLog);
    }
    if (std::freopen(kLog.c_str(), "a", stdout) != nullptr) {
        setvbuf(stdout, nullptr, _IOLBF, 0);
    }
    if (std::freopen(kLog.c_str(), "a", stderr) != nullptr) {
        setvbuf(stderr, nullptr, _IONBF, 0);
    }
    install_crash_handlers();
    std::printf("ps5sd: version " PS5SD_VERSION ", stable-diffusion.cpp %s (%s)\n", sd_version(), sd_commit());
    load_settings();
    load_api_key();
    start_companion_bot();
    // The images made with "Don't keep on the console" last until the title starts again.
    if (const int dropped = drop_temporary(kOutputs); dropped > 0) {
        std::printf("ps5sd: deleted %d image(s) that were not to be kept\n", dropped);
    }
    scan_initial_gallery();
    for (const std::string & id : update_catalog_presets(kPresets)) {
        std::printf("ps5sd: preset %s updated to the catalog's current settings\n", id.c_str());
    }
    g_console.start(g_status);
    // One device-local heap over the whole pool (RADV splits an APU's 2/3 to
    // 1/3), and a HOME, which a title lacks and libraries look up.
    setenv("radv_enable_unified_heap_on_apu", "true", 1);
    setenv("HOME", kDir.c_str(), 0);
    // Driver and backend switches to measure with, one NAME=value a line in
    // env.txt, set before the GPU opens; only the driver's, ggml's, sd's and
    // the app's own (PS5SD_VIDEOOUT).
    for (const auto & line : read_lines(kEnv)) {
        const size_t      eq   = line.find('=');
        const std::string name = line.substr(0, eq == std::string::npos ? 0 : eq);
        bool known = false;
        for (const char * prefix : { "RADV_", "MESA_", "ACO_", "GGML_", "SD_", "PS5SD_" }) {
            known = known || name.rfind(prefix, 0) == 0;
        }
        if (known) {
            setenv(name.c_str(), line.c_str() + eq + 1, 1);
        }
        std::printf("ps5sd: env %s%s\n", line.c_str(), known ? "" : " (ignored)");
    }
    sd_set_log_callback(on_log, nullptr);
    sd_set_progress_callback(on_progress, nullptr);
    std::printf("ps5sd: %s\n", sd_get_system_info());

#ifndef PS5SD_NO_DISPLAY
    // The screen first: it takes from the same memory as the model.
    Display display;
    if (!display.open(1920, 1080)) {
        std::printf("ps5sd: no display\n");
    }
    hui::gfx::Renderer renderer;
    Dashboard          view;
    const bool         ui_ok = renderer.init() && view.load(renderer, kFont);
    std::printf("ps5sd: screen %s\n", ui_ok ? "ready" : "failed");
    // The model and the port the server will use, for the screen before the
    // server has started (the same files server_args() reads), and the
    // console's address (watch_address() keeps it current).
    {
        const ServerConfig config = read_server_config(kModel.c_str(), kServerArgs.c_str(), kPort);
        g_status.set_model(config.model);
        g_status.set_port(config.port);
    }
    watch_address();
    auto last_frame = std::chrono::steady_clock::now();
    const auto render = [&] {
        const auto now = std::chrono::steady_clock::now();
        view.update(g_status.snapshot(), std::chrono::duration<float>(now - last_frame).count());
        last_frame = now;
        view.compose(renderer, get_app_version().c_str(), get_app_build().c_str());
        display.present(renderer);
    };
    set_phase("Opening the GPU");
    if (ui_ok) {
        render();
        display.swap();
    }
    sceSystemServiceHideSplashScreen();
    notify("PS5SD: starting");
#else
    std::printf("ps5sd: built without a display (PS5SD_NO_DISPLAY): status in this log, klog and notifications\n");
    // Nothing opens the video output in this build. PS5SD_VIDEOOUT=1 in
    // env.txt opens the main one for the system user, in case the shell wants
    // a title to hold one (not seen in PS5LM; see docs/PORTING.md).
    if (const char * v = std::getenv("PS5SD_VIDEOOUT"); v != nullptr && std::string(v) == "1") {
        const int handle = sceVideoOutOpen(255, 0, 0, nullptr);
        std::printf("ps5sd: sceVideoOutOpen: %d (0x%08x)\n", handle, (unsigned) handle);
    }
    sceSystemServiceHideSplashScreen();
    set_phase("Opening the GPU", "version " PS5SD_VERSION ", no display");
#endif

    // The server, or one image with PS5SD_ONESHOT=1 (env.txt). The worker is
    // never joined or detached: the platform's pthread wraps (radv-link.sh)
    // own its stack, and the title never ends on its own.
    const char *          oneshot = std::getenv("PS5SD_ONESHOT");
    const bool            once    = oneshot != nullptr && std::string(oneshot) == "1";
    std::function<void()> work    = once ? generate_once : run_server;
    g_worker_busy                 = !once;  // before the first quit check
    if (!once) {
        // The model downloader, on its own threads, apart from the server
        // (which is stopped and started again for a model switch): the queue
        // in downloads.json carries on.
        downloader_start(make_downloader_config());
    }
    start_thread(work);
    watch_quit_file();

#ifndef PS5SD_NO_DISPLAY
    hui::ps5::Pad pad;
    pad.open();
    std::uint32_t prev_buttons = 0;
    bool          prev_r2_down = false;
    auto          last_pad_t   = std::chrono::steady_clock::now();

    auto tv_trigger_quick_gen = [&](const std::string & base_prompt) {
        const auto cur_snap = g_status.snapshot();
        if (cur_snap.state == AppStatus::State::generating) {
            pad.rumble(0.2f, 0.08f);
            return;
        }
        const std::string active_mdl = loaded_id();
        if (active_mdl.empty()) {
            pad.rumble(0.2f, 0.08f);
            notify_outcome("PS5SD: load a model in the Web UI before generating");
            return;
        }
        const bool want_vid = is_video_model_id(active_mdl);
        pad.rumble(0.6f, 0.2f);
        std::string p = base_prompt;
        if (p.empty()) {
            p = "A cinematic masterpiece, highly detailed digital art";
        }
        notify_outcome(want_vid ? "PS5SD: starting TV quick video generation" : "PS5SD: starting TV quick image generation");
        std::thread([p, want_vid]() {
            try {
                CompanionParams cp;
                std::string     active_job;
                std::string     err;
                const std::string out_path = companion_generate(p, want_vid, cp, active_job, err);
                if (out_path.empty() && !err.empty()) {
                    std::printf("ps5sd: tv quick gen failed: %s\n", err.c_str());
                }
            } catch (const std::exception & e) {
                std::printf("ps5sd: tv quick gen exception: %s\n", e.what());
            } catch (...) {
                std::printf("ps5sd: tv quick gen unknown exception\n");
            }
        }).detach();
    };

    // The screen and the quit request until the system closes the title: a
    // title may not return from main or exit.
    for (uint64_t n = 0;; ++n) {
        if (ui_ok) {
            const auto  now_pad = std::chrono::steady_clock::now();
            const float pad_dt  = std::clamp(std::chrono::duration<float>(now_pad - last_pad_t).count(), 0.001f, 0.1f);
            last_pad_t          = now_pad;

            std::array<hui::PadSample, 16> samples;
            const std::size_t count = pad.read(samples);
            if (count > 0) {
                std::uint32_t          pressed          = 0;
                bool                   has_valid_sample = false;
                hui::PadSample         s                = {};
                for (std::size_t si = 0; si < count; ++si) {
                    const auto & smp = samples[si];
                    if (!smp.connected || (smp.buttons & hui::pad_bits::kIntercepted)) {
                        prev_buttons = 0;
                        prev_r2_down = false;
                        continue;
                    }
                    has_valid_sample = true;
                    s                = smp;
                    pressed |= (smp.buttons & ~prev_buttons);
                    prev_buttons = smp.buttons;
                }

                if (has_valid_sample) {
                    const float deadzone   = 18.0f;
                    const float sx         = static_cast<float>(s.left_x) - 128.0f;
                    const float sy         = static_cast<float>(s.left_y) - 128.0f;
                    const bool  stick_move = (sx * sx + sy * sy) > (deadzone * deadzone);
                    const bool  r2_down    = s.r2 > 180;
                    const bool  r2_pressed = r2_down && !prev_r2_down;
                    prev_r2_down           = r2_down;

                    const bool any_input = (pressed != 0) || stick_move || s.touch_active || r2_pressed;
                    if (view.screensaver_active()) {
                        if (any_input) {
                            view.wake_screensaver();
                            pad.rumble(0.15f, 0.05f);
                        }
                    } else {
                        if (any_input) {
                            view.note_input();
                        }
                        if (s.touch_active) {
                            view.set_cursor_pos(static_cast<float>(s.touch_x), static_cast<float>(s.touch_y));
                        } else if (stick_move) {
                            view.move_cursor(sx, sy, pad_dt);
                        }

                        if (pressed & hui::pad_bits::kSquare) {
                            if (view.fullscreen_gallery()) {
                                view.close_fullscreen();
                            } else if (view.has_pictures()) {
                                view.toggle_fullscreen();
                            }
                            pad.rumble(0.4f, 0.12f);
                        }
                        if (pressed & hui::pad_bits::kCircle) {
                            if (view.fullscreen_gallery()) {
                                view.close_fullscreen();
                                pad.rumble(0.3f, 0.1f);
                            } else if (view.has_pictures()) {
                                view.toggle_screensaver();
                                pad.rumble(0.4f, 0.12f);
                            }
                        }
                        if (pressed & hui::pad_bits::kOptions) {
                            view.toggle_log();
                            pad.rumble(0.2f, 0.06f);
                        }
                        if (pressed & (hui::pad_bits::kL1 | hui::pad_bits::kLeft)) {
                            view.cycle_picture(-1);
                            pad.rumble(0.25f, 0.08f);
                        }
                        if (pressed & (hui::pad_bits::kR1 | hui::pad_bits::kRight)) {
                            view.cycle_picture(1);
                            pad.rumble(0.25f, 0.08f);
                        }
                        if (pressed & hui::pad_bits::kCross) {
                            if (view.cursor_active()) {
                                if (view.handle_cursor_click()) {
                                    pad.rumble(0.3f, 0.1f);
                                }
                            } else if (view.fullscreen_gallery()) {
                                view.close_fullscreen();
                                pad.rumble(0.25f, 0.08f);
                            } else {
                                tv_trigger_quick_gen(view.current_picture_prompt());
                            }
                        }
                        if (r2_pressed && !(pressed & hui::pad_bits::kCross)) {
                            tv_trigger_quick_gen(view.current_picture_prompt());
                        }
                        if (pressed & hui::pad_bits::kTriangle) {
                            std::string pic_path = view.current_picture_path();
                            if (!pic_path.empty()) {
                                pad.rumble(0.5f, 0.15f);
                                std::string fname = pic_path;
                                const size_t slash = fname.find_last_of("/\\");
                                if (slash != std::string::npos) {
                                    fname = fname.substr(slash + 1);
                                }
                                GalleryLabel             cur_label;
                                GalleryLabel             existing;
                                std::string              keep_title;
                                std::vector<std::string> keep_tags;
                                if (g_labels.get(fname, existing)) {
                                    keep_title = existing.title;
                                    keep_tags  = existing.tags;
                                }
                                auto it_fav = std::find(keep_tags.begin(), keep_tags.end(), "favorite");
                                bool added  = false;
                                if (it_fav == keep_tags.end()) {
                                    keep_tags.push_back("favorite");
                                    added = true;
                                } else {
                                    keep_tags.erase(it_fav);
                                    added = false;
                                }
                                std::string err;
                                g_labels.set(fname, keep_title, keep_tags, cur_label, err);
                                notify_outcome(
                                    (added ? "PS5SD: marked " + fname + " as favorite"
                                           : "PS5SD: removed favorite from " + fname)
                                        .c_str());
                            }
                        }
                    }
                }
            }
            const auto snap = g_status.snapshot();
            static bool             s_pad_initialized   = false;
            static AppStatus::State s_prev_state        = AppStatus::State::starting;
            static bool             s_prev_screensaver  = false;
            const bool              ss_now              = view.screensaver_active();
            if (!s_pad_initialized || snap.state != s_prev_state) {
                s_pad_initialized  = true;
                s_prev_state       = snap.state;
                s_prev_screensaver = ss_now;
                if (snap.state == AppStatus::State::generating) {
                    pad.set_light_bar(255, 140, 0);
                    // Heavy trigger resistance on both L2 & R2 while generating.
                    pad.set_trigger_effect(3, 1, 1, 8, 8);
                } else {
                    if (ss_now) {
                        pad.set_light_bar(180, 0, 255);
                    } else {
                        pad.set_light_bar(0, 160, 255);
                    }
                    // Tactile shutter detent on R2, free L2.
                    pad.set_trigger_effect(2, 2, 2, 7, 7);
                    pad.set_trigger_effect(1, 0, 0, 0, 0);
                }
            } else if (snap.state != AppStatus::State::generating && ss_now != s_prev_screensaver) {
                s_prev_screensaver = ss_now;
                if (ss_now) {
                    pad.set_light_bar(180, 0, 255);
                } else {
                    pad.set_light_bar(0, 160, 255);
                }
            }
            pad.tick(pad_dt);

            render();
        }
        if (!display.swap() || !ui_ok) {
            sceKernelUsleep(16 * 1000);  // no vsync to wait on
        }
        if (n % 60 == 0) {
            watch_address();
            announce_when_listening();
            switch_if_asked();
            quit_if_asked();
            sync_app_logs();
        }
    }
#else
    // The quit request until the system closes the title: a title may not
    // return from main or exit.
    for (;;) {
        sceKernelUsleep(500 * 1000);
        watch_address();
        announce_when_listening();
        switch_if_asked();
        quit_if_asked();
        sync_app_logs();
    }
#endif
}
