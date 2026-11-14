#include "app_state/internal.hpp"
#include "i18n.hpp"
#include "utils/platform.hpp"

#include <yyjson.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>

namespace upix::gui {

namespace fs = std::filesystem;

namespace {

struct YyjsonDocDeleter {
    void operator()(yyjson_doc* d) const {
        if (d) yyjson_doc_free(d);
    }
};

struct YyjsonMutDocDeleter {
    void operator()(yyjson_mut_doc* d) const {
        if (d) yyjson_mut_doc_free(d);
    }
};

struct FreeDeleter {
    void operator()(char* p) const {
        std::free(p);
    }
};

} // namespace

std::string AppState::resolvePrefsPath() const {
    if (!prefs_path_.empty()) return prefs_path_;
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        return (fs::path(xdg) / "upix" / "gui-prefs.json").string();
    }
    if (const char* home = upix::user_home(); home && *home) {
        return (fs::path(home) / ".config" / "upix" / "gui-prefs.json").string();
    }
    return "gui-prefs.json";
}

void AppState::setPrefsPath(const std::string& path) {
    std::lock_guard<std::mutex> lk(mtx_);
    prefs_path_ = path;
}

void AppState::loadPrefs() {
    const fs::path p = resolvePrefsPath();
    std::ifstream in(p, std::ios::binary);
    if (!in.is_open()) return;
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string content = ss.str();
    if (content.empty()) return;

    std::unique_ptr<yyjson_doc, YyjsonDocDeleter> doc(
        yyjson_read(content.data(), content.size(), 0));
    if (!doc) return;
    yyjson_val* root = yyjson_doc_get_root(doc.get());
    if (!yyjson_is_obj(root)) return;

    detail::PrefsData data;
    auto readStr = [&](const char* key, std::string& dst) {
        if (yyjson_val* v = yyjson_obj_get(root, key); yyjson_is_str(v)) {
            if (const char* s = yyjson_get_str(v)) {
                dst.assign(s, yyjson_get_len(v));
            }
        }
    };
    auto readInt = [&](const char* key, int& dst) {
        if (yyjson_val* v = yyjson_obj_get(root, key); yyjson_is_int(v)) {
            dst = yyjson_get_int(v);
        }
    };
    auto readBool = [&](const char* key, bool& dst) {
        if (yyjson_val* v = yyjson_obj_get(root, key); yyjson_is_bool(v)) {
            dst = yyjson_get_bool(v);
        }
    };

    readStr("model", data.model);
    readStr("format", data.format);
    readInt("quality", data.quality);
    readInt("chroma", data.chroma);
    readInt("avif_speed", data.avif_speed);
    readBool("webp_lossless", data.webp_lossless);
    readInt("png_level", data.png_level);
    readStr("custom_out_dir", data.custom_out_dir);
    readBool("overwrite_original", data.overwrite_original);
    readBool("backup_original", data.backup_original);
    readBool("recursive", data.recursive);
    readBool("gpu", data.gpu);
    readInt("tile_size", data.tile_size);
    readBool("force", data.force);
    readBool("dark_mode", data.dark_mode);
    readBool("reduce_motion", data.reduce_motion);
    readStr("language", data.language);
    readStr("model_source", data.model_source);
    readInt("host_port", data.host_port);
    readInt("daemon_idle_secs", data.daemon_idle_secs);

    if (!data.model.empty()) snap_.model = data.model;
    snap_.overwrite_original = data.overwrite_original;
    snap_.format = snap_.overwrite_original ? std::string{} : data.format;
    snap_.quality = std::clamp(data.quality, 1, 100);
    snap_.chroma = (data.chroma == 444) ? 444 : 420;
    snap_.avif_speed = std::clamp(data.avif_speed, 0, 10);
    snap_.webp_lossless = data.webp_lossless;
    snap_.png_level = std::clamp(data.png_level, 0, 9);
    snap_.custom_out_dir = data.custom_out_dir;
    snap_.backup_original = data.backup_original;
    snap_.recursive = data.recursive;
    snap_.gpu = data.gpu;
    snap_.tile_size = data.tile_size;
    snap_.force = data.force;
    snap_.dark_mode = data.dark_mode;
    snap_.reduce_motion = data.reduce_motion;
    snap_.language = upix::i18n::lang_pref_id(upix::i18n::parse_lang_pref(data.language));
    upix::i18n::set_preference(snap_.language);
    if (auto parsed = upix::parse_model_source(data.model_source)) {
        snap_.model_source = std::string(upix::model_source_id(*parsed));
    }
    if (data.host_port > 0 && data.host_port <= 65535) {
        snap_.host.port = data.host_port;
    }
    snap_.daemon.idle_secs = std::max(0, data.daemon_idle_secs);
}

void AppState::savePrefs() {
    detail::PrefsData data;
    data.model = snap_.model;
    data.format = snap_.overwrite_original ? std::string{} : snap_.format;
    data.quality = snap_.quality;
    data.chroma = snap_.chroma;
    data.avif_speed = snap_.avif_speed;
    data.webp_lossless = snap_.webp_lossless;
    data.png_level = snap_.png_level;
    data.custom_out_dir = snap_.custom_out_dir;
    data.overwrite_original = snap_.overwrite_original;
    data.backup_original = snap_.backup_original;
    data.recursive = snap_.recursive;
    data.gpu = snap_.gpu;
    data.tile_size = snap_.tile_size;
    data.force = snap_.force;
    data.dark_mode = snap_.dark_mode;
    data.reduce_motion = snap_.reduce_motion;
    data.language = snap_.language;
    data.model_source = snap_.model_source;
    data.host_port = snap_.host.port;
    data.daemon_idle_secs = snap_.daemon.idle_secs;

    std::unique_ptr<yyjson_mut_doc, YyjsonMutDocDeleter> doc(yyjson_mut_doc_new(nullptr));
    if (!doc) return;
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    if (!root) return;
    yyjson_mut_doc_set_root(doc.get(), root);

    auto addStr = [&](const char* key, const std::string& val) {
        return yyjson_mut_obj_add_strncpy(doc.get(), root, key, val.data(), val.size());
    };
    auto addInt = [&](const char* key, int val) {
        return yyjson_mut_obj_add_int(doc.get(), root, key, val);
    };
    auto addBool = [&](const char* key, bool val) {
        return yyjson_mut_obj_add_bool(doc.get(), root, key, val);
    };

    if (!addStr("model", data.model) ||
        !addStr("format", data.format) ||
        !addInt("quality", data.quality) ||
        !addInt("chroma", data.chroma) ||
        !addInt("avif_speed", data.avif_speed) ||
        !addBool("webp_lossless", data.webp_lossless) ||
        !addInt("png_level", data.png_level) ||
        !addStr("custom_out_dir", data.custom_out_dir) ||
        !addBool("overwrite_original", data.overwrite_original) ||
        !addBool("backup_original", data.backup_original) ||
        !addBool("recursive", data.recursive) ||
        !addBool("gpu", data.gpu) ||
        !addInt("tile_size", data.tile_size) ||
        !addBool("force", data.force) ||
        !addBool("dark_mode", data.dark_mode) ||
        !addBool("reduce_motion", data.reduce_motion) ||
        !addStr("language", data.language) ||
        !addStr("model_source", data.model_source) ||
        !addInt("host_port", data.host_port) ||
        !addInt("daemon_idle_secs", data.daemon_idle_secs)) {
        return;
    }

    size_t len = 0;
    std::unique_ptr<char, FreeDeleter> json(yyjson_mut_write(doc.get(), 0, &len));
    if (!json) return;

    const fs::path p = resolvePrefsPath();
    std::error_code ec;
    if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
    const fs::path tmp = fs::path(p.string() + ".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return;
        out.write(json.get(), static_cast<std::streamsize>(len));
        out.put('\n');
        if (!out.good()) {
            out.close();
            fs::remove(tmp, ec);
            return;
        }
    }
    fs::rename(tmp, p, ec);
    if (ec) fs::remove(tmp, ec);
}

void AppState::setModel(const std::string& m) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    snap_.model = m;
    savePrefs();
    dirty_.store(true);
}

void AppState::setFormat(const std::string& f) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    if (snap_.overwrite_original) {
        snap_.format.clear();
    } else {
        snap_.format = f;
    }
    savePrefs();
    dirty_.store(true);
}

void AppState::setQuality(int q) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.quality = std::clamp(q, 1, 100);
    savePrefs();
    dirty_.store(true);
}

void AppState::setChroma(int c) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.chroma = (c == 444) ? 444 : 420;
    savePrefs();
    dirty_.store(true);
}

void AppState::setAvifSpeed(int s) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.avif_speed = std::clamp(s, 0, 10);
    savePrefs();
    dirty_.store(true);
}

void AppState::setTileSize(int ts) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.tile_size = ts;
    savePrefs();
    dirty_.store(true);
}

void AppState::setGpu(bool g) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.gpu = g;
    savePrefs();
    dirty_.store(true);
}

void AppState::setForce(bool f) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.force = f;
    savePrefs();
    dirty_.store(true);
}

void AppState::setOverwriteOriginal(bool ov) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    snap_.overwrite_original = ov;
    if (ov) {
        snap_.format.clear();
    }
    savePrefs();
    dirty_.store(true);
}

void AppState::setBackupOriginal(bool b) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.backup_original = b;
    savePrefs();
    dirty_.store(true);
}

void AppState::setRecursive(bool r) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.recursive = r;
    savePrefs();
    dirty_.store(true);
}

void AppState::setCustomOutDir(const std::string& dir) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.custom_out_dir = dir;
    savePrefs();
    dirty_.store(true);
}

void AppState::setDarkMode(bool dark, bool persist) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.dark_mode = dark;
    if (persist) savePrefs();
    dirty_.store(true);
}

void AppState::setReduceMotion(bool reduce) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.reduce_motion = reduce;
    savePrefs();
    dirty_.store(true);
}

void AppState::setLanguage(const std::string& lang, bool persist) {
    std::lock_guard<std::mutex> lk(mtx_);
    const auto prevLoc = upix::i18n::current_locale();
    snap_.language = upix::i18n::lang_pref_id(upix::i18n::parse_lang_pref(lang));
    upix::i18n::set_preference(snap_.language);
    const auto newLoc = upix::i18n::current_locale();
    if (!snap_.daemon.loading) {
        snap_.daemon.label = upix::i18n::tr(
            snap_.daemon.running ? upix::i18n::Key::DaemonReady : upix::i18n::Key::DaemonStopped);
    } else {
        snap_.daemon.label = upix::i18n::tr(
            snap_.daemon.running ? upix::i18n::Key::DaemonStopping : upix::i18n::Key::DaemonStarting);
    }
    if (prevLoc != newLoc) {
        rebuildModelGroups();
        const upix::i18n::Key statusKeys[] = {
            upix::i18n::Key::StatusPending,
            upix::i18n::Key::StatusInferring,
            upix::i18n::Key::StatusBatchDone,
            upix::i18n::Key::StatusSkipped,
            upix::i18n::Key::StatusFailed,
            upix::i18n::Key::StatusError,
            upix::i18n::Key::StatusCancelled,
            upix::i18n::Key::StatusDone,
            upix::i18n::Key::StatusMissingModel,
        };
        for (auto& inp : snap_.inputs) {
            for (const auto k : statusKeys) {
                if (inp.status_text == upix::i18n::tr_for(prevLoc, k)) {
                    inp.status_text = upix::i18n::tr_for(newLoc, k);
                    break;
                }
            }
        }
    }
    if (persist) savePrefs();
    dirty_.store(true);
}

} // namespace upix::gui
