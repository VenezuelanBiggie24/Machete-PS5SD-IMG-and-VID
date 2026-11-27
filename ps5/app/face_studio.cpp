// SPDX-License-Identifier: GPL-3.0-or-later
#include "face_studio.hpp"

#include <filesystem>
#include <fstream>
#include <sstream>
#include "json.hpp"

namespace fs = std::filesystem;

namespace ps5sd {

FaceStudio & FaceStudio::instance() {
    static FaceStudio studio;
    return studio;
}

void FaceStudio::init(const std::string & faces_dir, const std::string & models_dir) {
    faces_dir_  = faces_dir;
    models_dir_ = models_dir;
    std::error_code ec;
    fs::create_directories(fs::u8path(faces_dir_), ec);
}

std::string FaceStudio::face_path() const {
    if (faces_dir_.empty()) {
        return "/data/MacheteAI/faces/active_face.png";
    }
    return (fs::u8path(faces_dir_) / "active_face.png").u8string();
}

bool FaceStudio::has_reference_face() const {
    std::error_code ec;
    const fs::path p = fs::u8path(face_path());
    return fs::exists(p, ec) && fs::is_regular_file(p, ec) && fs::file_size(p, ec) > 0;
}

const char * FaceStudio::detect_mime(const std::string & bytes) {
    if (bytes.size() >= 8 &&
        static_cast<unsigned char>(bytes[0]) == 0x89 && bytes[1] == 'P' && bytes[2] == 'N' && bytes[3] == 'G') {
        return "image/png";
    }
    if (bytes.size() >= 3 &&
        static_cast<unsigned char>(bytes[0]) == 0xFF &&
        static_cast<unsigned char>(bytes[1]) == 0xD8 &&
        static_cast<unsigned char>(bytes[2]) == 0xFF) {
        return "image/jpeg";
    }
    if (bytes.size() >= 12 &&
        bytes.compare(0, 4, "RIFF") == 0 &&
        bytes.compare(8, 4, "WEBP") == 0) {
        return "image/webp";
    }
    return nullptr;
}

bool FaceStudio::set_reference_face(const std::string & image_bytes, std::string & error) {
    if (image_bytes.empty()) {
        error = "image payload is empty";
        return false;
    }
    if (image_bytes.size() > (16u << 20)) {
        error = "reference image is too large (max 16 MiB)";
        return false;
    }
    if (detect_mime(image_bytes) == nullptr) {
        error = "reference image must be a valid PNG, JPEG, or WebP file";
        return false;
    }
    std::error_code ec;
    fs::create_directories(fs::u8path(faces_dir_), ec);
    const std::string path = face_path();
    const std::string tmp  = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) {
            error = "cannot open " + tmp + " for writing";
            return false;
        }
        out.write(image_bytes.data(), static_cast<std::streamsize>(image_bytes.size()));
        if (!out.good()) {
            error = "failed writing reference face";
            return false;
        }
    }
    fs::rename(fs::u8path(tmp), fs::u8path(path), ec);
    if (ec) {
        error = "cannot rename " + tmp + ": " + ec.message();
        return false;
    }
    return true;
}

bool FaceStudio::clear_reference_face(std::string & error) {
    std::error_code ec;
    const fs::path p = fs::u8path(face_path());
    if (fs::exists(p, ec)) {
        fs::remove(p, ec);
        if (ec) {
            error = "cannot remove " + p.u8string() + ": " + ec.message();
            return false;
        }
    }
    return true;
}

std::string FaceStudio::find_photomaker_weights() const {
    const std::string candidates[] = {
        (fs::u8path(models_dir_) / "photomaker-v1.safetensors").u8string(),
        (fs::u8path(models_dir_) / "photomaker-v2.safetensors").u8string(),
        "/data/MacheteAI/models/photomaker-v1.safetensors",
        "/data/MacheteAI/models/photomaker-v2.safetensors",
        "/data/PS5SD/models/photomaker-v1.safetensors",
        "/data/PS5SD/models/photomaker-v2.safetensors"
    };
    std::error_code ec;
    for (const auto & c : candidates) {
        if (fs::exists(fs::u8path(c), ec) && fs::is_regular_file(fs::u8path(c), ec)) {
            return c;
        }
    }
    return "";
}

std::string FaceStudio::status_json() const {
    const bool has = has_reference_face();
    uint64_t bytes = 0;
    std::error_code ec;
    if (has) {
        bytes = static_cast<uint64_t>(fs::file_size(fs::u8path(face_path()), ec));
    }
    nlohmann::json out = {
        { "has_face", has },
        { "face_ready", has },
        { "bytes", bytes }
    };
    return out.dump();
}

}  // namespace ps5sd
