#include "app_state/internal.hpp"
#include "i18n.hpp"
#include "utils/platform.hpp"
#include "utils/yyjson_helpers.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

namespace upix::detail {

template <>
struct JsonMeta<upix::gui::detail::PrefsData> {
    using P = upix::gui::detail::PrefsData;
    static constexpr std::tuple fields{
        JsonField{"model", &P::model},
        JsonField{"format", &P::format},
        JsonField{"quality", &P::quality},
        JsonField{"jpeg_subsampling", &P::jpeg_subsampling},
        JsonField{"avif_subsampling", &P::avif_subsampling},
        JsonField{"avif_speed", &P::avif_speed},
        JsonField{"webp_lossless", &P::webp_lossless},
        JsonField{"webp_method", &P::webp_method},
        JsonField{"png_level", &P::png_level},
        JsonField{"output_size_mode", &P::output_size_mode},
        JsonField{"output_scale", &P::output_scale},
        JsonField{"output_width", &P::output_width},
        JsonField{"output_height", &P::output_height},
        JsonField{"lock_aspect", &P::lock_aspect},
        JsonField{"custom_out_dir", &P::custom_out_dir},
        JsonField{"filename_template", &P::filename_template},
        JsonField{"overwrite_policy", &P::overwrite_policy},
        JsonField{"overwrite_original", &P::overwrite_original},
        JsonField{"backup_original", &P::backup_original},
        JsonField{"recursive", &P::recursive},
        JsonField{"gpu", &P::gpu},
        JsonField{"gpu_id", &P::gpu_id},
        JsonField{"tile_size", &P::tile_size},
        JsonField{"tta_mode", &P::tta_mode},
        JsonField{"double_upscale", &P::double_upscale},
        JsonField{"force", &P::force},
        JsonField{"dark_mode", &P::dark_mode},
        JsonField{"reduce_motion", &P::reduce_motion},
        JsonField{"language", &P::language},
        JsonField{"model_source", &P::model_source},
        JsonField{"host_port", &P::host_port},
        JsonField{"daemon_idle_secs", &P::daemon_idle_secs},
    };
};

} // namespace upix::detail

namespace upix::gui {

namespace fs = std::filesystem;

std::string defaultLogsDir() {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        return (fs::path(xdg) / "upix" / "logs").string();
    }
    if (const char* home = upix::user_home(); home && *home) {
        return (fs::path(home) / ".config" / "upix" / "logs").string();
    }
    return "logs";
}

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
    publishLocked();
}

void AppState::loadPrefs() {
    const fs::path p = resolvePrefsPath();
    std::ifstream in(p, std::ios::binary);
    if (!in.is_open()) return;
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string content = ss.str();
    if (content.empty()) return;

    std::string parse_err;
    auto doc = upix::detail::parse_json_object(content, parse_err);
    if (!doc) return;
    yyjson_val* root = yyjson_doc_get_root(doc.get());

    detail::PrefsData data;
    upix::detail::read_json_object_lenient(root, data);

    const bool hasJpegSub = (yyjson_obj_get(root, "jpeg_subsampling") != nullptr);
    const bool hasAvifSub = (yyjson_obj_get(root, "avif_subsampling") != nullptr);
    if (!hasJpegSub || !hasAvifSub) {
        int legacyChroma = 420;
        std::string ignoredErr;
        if (yyjson_obj_get(root, "chroma") != nullptr &&
            upix::detail::read_json_field(root, "chroma", legacyChroma, ignoredErr)) {
            if (!hasJpegSub) data.jpeg_subsampling = legacyChroma;
            if (!hasAvifSub) data.avif_subsampling = legacyChroma;
        }
    }

    if (!data.model.empty()) snap_.model = data.model;
    snap_.overwrite_original = data.overwrite_original;
    snap_.format = snap_.overwrite_original ? std::string{} : data.format;
    snap_.quality = std::clamp(data.quality, 1, 100);
    snap_.jpeg_subsampling =
        (data.jpeg_subsampling == 444 || data.jpeg_subsampling == 422) ? data.jpeg_subsampling : 420;
    snap_.avif_subsampling = (data.avif_subsampling == 444) ? 444 : 420;
    snap_.avif_speed = std::clamp(data.avif_speed, 0, 10);
    snap_.webp_lossless = data.webp_lossless;
    snap_.webp_method = std::clamp(data.webp_method, -1, 6);
    snap_.png_level = std::clamp(data.png_level, -1, 9);
    snap_.output_size_mode = (data.output_size_mode == "scale" || data.output_size_mode == "custom")
        ? data.output_size_mode
        : std::string("native");
    snap_.output_scale = (data.output_scale > 0.0 && data.output_scale <= upix::kOutputScaleMax)
        ? data.output_scale
        : 2.0;
    snap_.output_width = std::clamp(data.output_width, 0, upix::kOutputDimMax);
    snap_.output_height = std::clamp(data.output_height, 0, upix::kOutputDimMax);
    snap_.lock_aspect = data.lock_aspect;
    snap_.custom_out_dir = data.custom_out_dir;
    snap_.filename_template = data.filename_template;
    snap_.overwrite_policy = data.overwrite_policy;
    snap_.backup_original = data.backup_original;
    snap_.recursive = data.recursive;
    snap_.gpu = data.gpu;
    snap_.gpu_id = (data.gpu_id >= -1) ? data.gpu_id : -1;
    snap_.tile_size = data.tile_size;
    snap_.tta_mode = data.tta_mode;
    snap_.double_upscale = data.double_upscale;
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

void AppState::scheduleSavePrefs() {
    auto data = std::make_unique<detail::PrefsData>();
    data->model = snap_.model;
    data->format = snap_.overwrite_original ? std::string{} : snap_.format;
    data->quality = snap_.quality;
    data->jpeg_subsampling = snap_.jpeg_subsampling;
    data->avif_subsampling = snap_.avif_subsampling;
    data->avif_speed = snap_.avif_speed;
    data->webp_lossless = snap_.webp_lossless;
    data->webp_method = snap_.webp_method;
    data->png_level = snap_.png_level;
    data->output_size_mode = snap_.output_size_mode;
    data->output_scale = snap_.output_scale;
    data->output_width = snap_.output_width;
    data->output_height = snap_.output_height;
    data->lock_aspect = snap_.lock_aspect;
    data->custom_out_dir = snap_.custom_out_dir;
    data->filename_template = snap_.filename_template;
    data->overwrite_policy = snap_.overwrite_policy;
    data->overwrite_original = snap_.overwrite_original;
    data->backup_original = snap_.backup_original;
    data->recursive = snap_.recursive;
    data->gpu = snap_.gpu;
    data->gpu_id = snap_.gpu_id;
    data->tile_size = snap_.tile_size;
    data->tta_mode = snap_.tta_mode;
    data->double_upscale = snap_.double_upscale;
    data->force = snap_.force;
    data->dark_mode = snap_.dark_mode;
    data->reduce_motion = snap_.reduce_motion;
    data->language = snap_.language;
    data->model_source = snap_.model_source;
    data->host_port = snap_.host.port;
    data->daemon_idle_secs = snap_.daemon.idle_secs;
    std::string path = resolvePrefsPath();

    {
        std::lock_guard<std::mutex> lk(prefs_mtx_);
        pending_prefs_ = std::move(data);
        pending_prefs_path_ = std::move(path);
        prefs_dirty_ = true;
        prefs_deadline_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
    }
    prefs_cv_.notify_one();
}

void AppState::savePrefs() {
    scheduleSavePrefs();
}

namespace detail {

void writePrefsToDisk(const PrefsData& data, const std::string& path) {
    upix::detail::YyjsonMutDocPtr doc(yyjson_mut_doc_new(nullptr));
    if (!doc) return;
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    if (!root) return;
    yyjson_mut_doc_set_root(doc.get(), root);

    if (!upix::detail::write_json_object(doc.get(), root, data)) {
        return;
    }

    size_t len = 0;
    upix::detail::YyjsonStrPtr json(yyjson_mut_write(doc.get(), 0, &len));
    if (!json) return;

    const fs::path p(path);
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

} // namespace detail

void AppState::setModel(const std::string& m) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    const bool modelChanged = (snap_.model != m);
    snap_.model = m;
    if (modelChanged && !snap_.job.missing_model.empty()) {
        snap_.job.missing_model.clear();
        if (snap_.job.phase == JobPhase::Error) {
            snap_.job.phase = JobPhase::Idle;
            snap_.job.message.clear();
            snap_.job.diag_detail.clear();
        }
        for (auto& inp : snap_.inputs) {
            if (inp.status_kind == 3) {
                inp.status_kind = 0;
                inp.status_text = upix::i18n::tr(upix::i18n::Key::StatusPending);
                inp.error_message.clear();
                inp.error_detail.clear();
            }
        }
    }
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setFormat(const std::string& f) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    if (snap_.overwrite_original) {
        snap_.format.clear();
    } else {
        snap_.format = f;
    }
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setQuality(int q) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.quality = std::clamp(q, 1, 100);
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setPngLevel(int level) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.png_level = std::clamp(level, -1, 9);
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setJpegSubsampling(int subsampling) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.jpeg_subsampling = (subsampling == 444 || subsampling == 422) ? subsampling : 420;
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setAvifSubsampling(int subsampling) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.avif_subsampling = (subsampling == 444) ? 444 : 420;
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setAvifSpeed(int s) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.avif_speed = std::clamp(s, 0, 10);
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setWebpLossless(bool lossless) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.webp_lossless = lossless;
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setWebpMethod(int method) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.webp_method = std::clamp(method, -1, 6);
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setOutputSizeMode(const std::string& mode) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    snap_.output_size_mode = (mode == "scale" || mode == "custom") ? mode : std::string("native");
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setOutputScale(double scale) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    if (scale > 0.0) {
        snap_.output_scale = std::clamp(scale, 0.01, upix::kOutputScaleMax);
    }
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setOutputWidth(int width) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    snap_.output_width = std::clamp(width, 0, upix::kOutputDimMax);
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setOutputHeight(int height) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    snap_.output_height = std::clamp(height, 0, upix::kOutputDimMax);
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setLockAspect(bool lock) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.lock_aspect = lock;
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setTileSize(int ts) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.tile_size = ts;
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setGpu(bool g) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.gpu = g;
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setGpuId(int id) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.gpu_id = (id >= -1) ? id : -1;
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setTtaMode(bool enabled) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.tta_mode = enabled;
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setDoubleUpscale(bool enabled) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    snap_.double_upscale = enabled;
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setForce(bool f) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.force = f;
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setOverwriteOriginal(bool ov) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    snap_.overwrite_original = ov;
    if (ov) {
        snap_.format.clear();
    }
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setBackupOriginal(bool b) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.backup_original = b;
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setRecursive(bool r) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.recursive = r;
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setCustomOutDir(const std::string& dir) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.custom_out_dir = dir;
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setFilenameTemplate(const std::string& tmpl) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    snap_.filename_template = tmpl;
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setOverwritePolicy(upix::OverwritePolicy policy) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    snap_.overwrite_policy = policy;
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setDarkMode(bool dark, bool persist) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.dark_mode = dark;
    if (persist) scheduleSavePrefs();
    publishLocked();
}

void AppState::setReduceMotion(bool reduce) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.reduce_motion = reduce;
    scheduleSavePrefs();
    publishLocked();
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
    if (persist) scheduleSavePrefs();
    publishLocked();
}

} // namespace upix::gui
