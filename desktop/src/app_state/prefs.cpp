#include "app_state/internal.hpp"
#include "i18n.hpp"
#include "utils/platform.hpp"
#include "utils/yyjson_helpers.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

namespace upix::detail {

template <>
struct JsonMeta<upix::gui::WorkflowSettings> {
    using W = upix::gui::WorkflowSettings;
    static constexpr std::tuple fields{
        JsonField{"model", &W::model},
        JsonField{"format", &W::format},
        JsonField{"quality", &W::quality},
        JsonField{"jpeg_subsampling", &W::jpeg_subsampling},
        JsonField{"avif_subsampling", &W::avif_subsampling},
        JsonField{"avif_speed", &W::avif_speed},
        JsonField{"webp_lossless", &W::webp_lossless},
        JsonField{"webp_method", &W::webp_method},
        JsonField{"png_level", &W::png_level},
        JsonField{"bit_depth", &W::bit_depth},
        JsonField{"output_size_mode", &W::output_size_mode},
        JsonField{"output_scale", &W::output_scale},
        JsonField{"output_width", &W::output_width},
        JsonField{"output_height", &W::output_height},
        JsonField{"lock_aspect", &W::lock_aspect},
        JsonField{"custom_out_dir", &W::custom_out_dir},
        JsonField{"filename_template", &W::filename_template},
        JsonField{"overwrite_policy", &W::overwrite_policy},
        JsonField{"overwrite_original", &W::overwrite_original},
        JsonField{"backup_original", &W::backup_original},
        JsonField{"recursive", &W::recursive},
        JsonField{"tta_mode", &W::tta_mode},
        JsonField{"double_upscale", &W::double_upscale},
        JsonField{"force", &W::force},
    };
};

template <>
struct JsonMeta<upix::gui::detail::MachinePrefs> {
    using M = upix::gui::detail::MachinePrefs;
    static constexpr std::tuple fields{
        JsonField{"gpu", &M::gpu},
        JsonField{"gpu_id", &M::gpu_id},
        JsonField{"auto_multi_gpu", &M::auto_multi_gpu},
        JsonField{"gpu_ids", &M::gpu_ids},
        JsonField{"tile_size", &M::tile_size},
        JsonField{"dark_mode", &M::dark_mode},
        JsonField{"reduce_motion", &M::reduce_motion},
        JsonField{"language", &M::language},
        JsonField{"model_source", &M::model_source},
        JsonField{"host_port", &M::host_port},
        JsonField{"daemon_idle_secs", &M::daemon_idle_secs},
    };
};

} // namespace upix::detail

namespace upix::gui {

namespace fs = std::filesystem;

namespace {

constexpr std::string_view kBuiltinPrefix = "builtin:";
constexpr std::size_t kMaxPresetNameBytes = 64;

std::string trimWhitespace(std::string_view sv) {
    std::size_t start = 0;
    while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start]))) ++start;
    std::size_t end = sv.size();
    while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1]))) --end;
    return std::string(sv.substr(start, end - start));
}

std::string asciiLower(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

bool isBuiltinPresetId(std::string_view id) {
    return id.starts_with(kBuiltinPrefix);
}

bool hasPresetNameCollision(const std::vector<WorkflowPreset>& presets, std::string_view candidateName) {
    const std::string needle = asciiLower(candidateName);
    for (const auto& p : presets) {
        if (asciiLower(p.name) == needle) return true;
    }
    return false;
}

bool hasPresetIdCollision(const std::vector<WorkflowPreset>& presets, std::string_view candidateId) {
    for (const auto& p : presets) {
        if (p.id == candidateId) return true;
    }
    return false;
}

std::string generateCustomPresetId(std::string_view name, const std::vector<WorkflowPreset>& existing) {
    std::string slug;
    slug.reserve(name.size());
    bool lastDash = false;
    for (char c : name) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (std::isalnum(uc)) {
            slug.push_back(static_cast<char>(std::tolower(uc)));
            lastDash = false;
        } else if (!lastDash && !slug.empty()) {
            slug.push_back('-');
            lastDash = true;
        }
    }
    while (!slug.empty() && slug.back() == '-') slug.pop_back();
    if (slug.empty()) slug = "preset";

    std::string base = "custom:" + slug;
    if (!hasPresetIdCollision(existing, base)) return base;
    for (int i = 2; i < 10000; ++i) {
        std::string candidate = base + "-" + std::to_string(i);
        if (!hasPresetIdCollision(existing, candidate)) return candidate;
    }
    return base + "-" + std::to_string(existing.size() + 1);
}

std::string_view normalizeFormatForCompare(std::string_view fmt) noexcept {
    if (fmt == "jpeg") return "jpg";
    if (fmt == "tif") return "tiff";
    return fmt;
}

std::optional<upix::i18n::Key> builtinPresetNameKey(std::string_view id) noexcept {
    if (id == "builtin:anime-2x-webp") return upix::i18n::Key::InspectorPresetBuiltinAnime2xWebp;
    if (id == "builtin:photo-4x-png") return upix::i18n::Key::InspectorPresetBuiltinPhoto4xPng;
    if (id == "builtin:fast-batch-jpg") return upix::i18n::Key::InspectorPresetBuiltinFastBatchJpg;
    return std::nullopt;
}

void refreshBuiltinPresetNames(std::vector<WorkflowPreset>& presets) {
    for (auto& preset : presets) {
        if (!preset.builtin) continue;
        if (const auto key = builtinPresetNameKey(preset.id)) {
            preset.name = upix::i18n::tr(*key);
        }
    }
}

bool hasPresetNameCollisionExcluding(const std::vector<WorkflowPreset>& presets,
                                     std::string_view candidateName,
                                     std::string_view excludeId) {
    const std::string needle = asciiLower(candidateName);
    for (const auto& p : presets) {
        if (p.id == excludeId) continue;
        if (asciiLower(p.name) == needle) return true;
    }
    return false;
}

} // namespace

bool WorkflowSettings::equals(const WorkflowSettings& other) const noexcept {
    const std::string_view lhsFmt = overwrite_original ? std::string_view{} : normalizeFormatForCompare(format);
    const std::string_view rhsFmt = other.overwrite_original ? std::string_view{} : normalizeFormatForCompare(other.format);
    if (model != other.model ||
        overwrite_original != other.overwrite_original ||
        lhsFmt != rhsFmt ||
        output_size_mode != other.output_size_mode ||
        custom_out_dir != other.custom_out_dir ||
        filename_template != other.filename_template ||
        overwrite_policy != other.overwrite_policy ||
        tta_mode != other.tta_mode ||
        double_upscale != other.double_upscale ||
        force != other.force) {
        return false;
    }
    if (overwrite_original && backup_original != other.backup_original) {
        return false;
    }
    if (output_size_mode == "scale" && std::abs(output_scale - other.output_scale) > 1e-6) {
        return false;
    }
    if (output_size_mode == "custom" &&
        (output_width != other.output_width ||
         output_height != other.output_height ||
         lock_aspect != other.lock_aspect)) {
        return false;
    }

    if (lhsFmt == "png") {
        if (png_level != other.png_level || bit_depth != other.bit_depth) return false;
    } else if (lhsFmt == "jpg") {
        if (quality != other.quality || jpeg_subsampling != other.jpeg_subsampling) return false;
    } else if (lhsFmt == "webp") {
        if (webp_lossless != other.webp_lossless || webp_method != other.webp_method) return false;
        if (!webp_lossless && quality != other.quality) return false;
    } else if (lhsFmt == "avif") {
        if (quality != other.quality ||
            avif_subsampling != other.avif_subsampling ||
            avif_speed != other.avif_speed) {
            return false;
        }
    } else if (lhsFmt == "tiff") {
        if (bit_depth != other.bit_depth) return false;
    } else if (lhsFmt == "bmp") {
        // Lossless / uncompressed formats expose no codec parameters in the Inspector.
    } else if (!overwrite_original) {
        // Auto/Follow format (lhsFmt.empty()): compare codec parameters since effective format depends on input.
        if (quality != other.quality ||
            jpeg_subsampling != other.jpeg_subsampling ||
            avif_subsampling != other.avif_subsampling ||
            avif_speed != other.avif_speed ||
            webp_lossless != other.webp_lossless ||
            webp_method != other.webp_method ||
            png_level != other.png_level ||
            bit_depth != other.bit_depth) {
            return false;
        }
    } else if (bit_depth != other.bit_depth) {
        return false;
    }
    // `recursive` is intentionally ignored because the Workbench Inspector does not expose it.
    return true;
}

namespace detail {

WorkflowSettings sanitizeWorkflowSettings(WorkflowSettings s) {
    if (s.model.empty()) s.model = Snapshot::kDefaultModel;
    s.format = s.overwrite_original ? std::string{} : s.format;
    s.quality = std::clamp(s.quality, 1, 100);
    s.jpeg_subsampling = (s.jpeg_subsampling == 444 || s.jpeg_subsampling == 422) ? s.jpeg_subsampling : 420;
    s.avif_subsampling = (s.avif_subsampling == 444) ? 444 : 420;
    s.avif_speed = std::clamp(s.avif_speed, 0, 10);
    s.webp_method = std::clamp(s.webp_method, -1, 6);
    s.png_level = std::clamp(s.png_level, -1, 9);
    if (s.bit_depth != upix::BitDepth::Bit8 && s.bit_depth != upix::BitDepth::Bit16) {
        s.bit_depth = upix::BitDepth::Auto;
    }
    s.output_size_mode = (s.output_size_mode == "scale" || s.output_size_mode == "custom")
        ? s.output_size_mode
        : std::string("native");
    s.output_scale = (s.output_scale > 0.0 && s.output_scale <= upix::kOutputScaleMax)
        ? s.output_scale
        : 2.0;
    s.output_width = std::clamp(s.output_width, 0, upix::kOutputDimMax);
    s.output_height = std::clamp(s.output_height, 0, upix::kOutputDimMax);
    return s;
}

std::vector<WorkflowPreset> builtinWorkflowPresets() {
    std::vector<WorkflowPreset> list;
    list.reserve(3);

    {
        WorkflowSettings s;
        s.model = "Real-ESRGANv3-anime-x2";
        s.format = "webp";
        s.quality = 90;
        s.webp_lossless = false;
        s.webp_method = 4;
        s.output_size_mode = "native";
        s.tta_mode = false;
        s.double_upscale = false;
        s.overwrite_policy = upix::OverwritePolicy::Overwrite;
        s.recursive = false;
        s.force = false;
        list.push_back(WorkflowPreset{
            .id = "builtin:anime-2x-webp",
            .name = upix::i18n::tr(upix::i18n::Key::InspectorPresetBuiltinAnime2xWebp),
            .builtin = true,
            .settings = sanitizeWorkflowSettings(std::move(s)),
        });
    }
    {
        WorkflowSettings s;
        s.model = "Real-ESRGANv3-general-x4";
        s.format = "png";
        s.quality = 95;
        s.png_level = -1;
        s.output_size_mode = "native";
        s.tta_mode = true;
        s.double_upscale = false;
        s.overwrite_policy = upix::OverwritePolicy::Overwrite;
        s.recursive = false;
        s.force = false;
        list.push_back(WorkflowPreset{
            .id = "builtin:photo-4x-png",
            .name = upix::i18n::tr(upix::i18n::Key::InspectorPresetBuiltinPhoto4xPng),
            .builtin = true,
            .settings = sanitizeWorkflowSettings(std::move(s)),
        });
    }
    {
        WorkflowSettings s;
        s.model = "Real-ESRGANv3-anime-x2";
        s.format = "jpg";
        s.quality = 85;
        s.jpeg_subsampling = 420;
        s.output_size_mode = "native";
        s.tta_mode = false;
        s.double_upscale = false;
        s.overwrite_policy = upix::OverwritePolicy::Skip;
        s.recursive = true;
        s.force = false;
        list.push_back(WorkflowPreset{
            .id = "builtin:fast-batch-jpg",
            .name = upix::i18n::tr(upix::i18n::Key::InspectorPresetBuiltinFastBatchJpg),
            .builtin = true,
            .settings = sanitizeWorkflowSettings(std::move(s)),
        });
    }

    return list;
}

WorkflowSettings extractWorkflowSettings(const Snapshot& snap) {
    WorkflowSettings s;
    s.model = snap.model;
    s.format = snap.overwrite_original ? std::string{} : snap.format;
    s.quality = snap.quality;
    s.jpeg_subsampling = snap.jpeg_subsampling;
    s.avif_subsampling = snap.avif_subsampling;
    s.avif_speed = snap.avif_speed;
    s.webp_lossless = snap.webp_lossless;
    s.webp_method = snap.webp_method;
    s.png_level = snap.png_level;
    s.bit_depth = snap.bit_depth;
    s.output_size_mode = snap.output_size_mode;
    s.output_scale = snap.output_scale;
    s.output_width = snap.output_width;
    s.output_height = snap.output_height;
    s.lock_aspect = snap.lock_aspect;
    s.custom_out_dir = snap.custom_out_dir;
    s.filename_template = snap.filename_template;
    s.overwrite_policy = snap.overwrite_policy;
    s.overwrite_original = snap.overwrite_original;
    s.backup_original = snap.backup_original;
    s.recursive = snap.recursive;
    s.tta_mode = snap.tta_mode;
    s.double_upscale = snap.double_upscale;
    s.force = snap.force;
    return s;
}

void applyWorkflowSettingsToSnapshot(Snapshot& snap, const WorkflowSettings& raw) {
    const WorkflowSettings s = sanitizeWorkflowSettings(raw);
    const bool modelChanged = (snap.model != s.model);
    snap.model = s.model;
    snap.overwrite_original = s.overwrite_original;
    snap.format = snap.overwrite_original ? std::string{} : s.format;
    snap.quality = s.quality;
    snap.jpeg_subsampling = s.jpeg_subsampling;
    snap.avif_subsampling = s.avif_subsampling;
    snap.avif_speed = s.avif_speed;
    snap.webp_lossless = s.webp_lossless;
    snap.webp_method = s.webp_method;
    snap.png_level = s.png_level;
    snap.bit_depth = s.bit_depth;
    snap.output_size_mode = s.output_size_mode;
    snap.output_scale = s.output_scale;
    snap.output_width = s.output_width;
    snap.output_height = s.output_height;
    snap.lock_aspect = s.lock_aspect;
    snap.custom_out_dir = s.custom_out_dir;
    snap.filename_template = s.filename_template;
    snap.overwrite_policy = s.overwrite_policy;
    snap.backup_original = s.backup_original;
    snap.recursive = s.recursive;
    snap.tta_mode = s.tta_mode;
    snap.double_upscale = s.double_upscale;
    snap.force = s.force;

    if (modelChanged && !snap.job.missing_model.empty()) {
        snap.job.missing_model.clear();
        if (snap.job.phase == JobPhase::Error) {
            snap.job.phase = JobPhase::Idle;
            snap.job.message.clear();
            snap.job.diag_detail.clear();
        }
        for (std::size_t i = 0; i < snap.inputs.size(); ++i) {
            if (snap.inputs[i].status_kind == 3) {
                InputItem& inp = detail::cowMutateInputItem(snap.inputs, i);
                inp.status_kind = 0;
                inp.status_text = upix::i18n::tr(upix::i18n::Key::StatusPending);
                inp.error_message.clear();
                inp.error_detail.clear();
                if (snap.failed_count > 0) --snap.failed_count;
            }
        }
    }
}

} // namespace detail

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

void AppState::updatePresetDirtyLocked() {
    if (snap_.active_preset_id.empty()) {
        snap_.preset_modified = false;
        return;
    }
    const auto it = std::find_if(
        snap_.presets.begin(), snap_.presets.end(),
        [&](const WorkflowPreset& p) { return p.id == snap_.active_preset_id; });
    if (it == snap_.presets.end()) {
        snap_.active_preset_id.clear();
        snap_.preset_modified = false;
        return;
    }
    snap_.preset_modified = !detail::extractWorkflowSettings(snap_).equals(it->settings);
}

void AppState::loadPrefs() {
    std::vector<WorkflowPreset> presets = detail::builtinWorkflowPresets();
    detail::cowAssign(snap_.presets, presets);
    snap_.active_preset_id.clear();
    snap_.preset_modified = false;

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
    upix::detail::read_json_object_lenient(root, data.workflow);
    upix::detail::read_json_object_lenient(root, data.machine);

    const bool hasJpegSub = (yyjson_obj_get(root, "jpeg_subsampling") != nullptr);
    const bool hasAvifSub = (yyjson_obj_get(root, "avif_subsampling") != nullptr);
    if (!hasJpegSub || !hasAvifSub) {
        int legacyChroma = 420;
        std::string ignoredErr;
        if (yyjson_obj_get(root, "chroma") != nullptr &&
            upix::detail::read_json_field(root, "chroma", legacyChroma, ignoredErr)) {
            if (!hasJpegSub) data.workflow.jpeg_subsampling = legacyChroma;
            if (!hasAvifSub) data.workflow.avif_subsampling = legacyChroma;
        }
    }

    std::string ignoredErr;
    upix::detail::read_json_field(root, "schema_version", data.schema_version, ignoredErr);
    upix::detail::read_json_field(root, "active_preset_id", data.active_preset_id, ignoredErr);

    if (yyjson_val* presetsArr = yyjson_obj_get(root, "presets"); presetsArr && yyjson_is_arr(presetsArr)) {
        size_t idx = 0;
        size_t max = 0;
        yyjson_val* item = nullptr;
        yyjson_arr_foreach(presetsArr, idx, max, item) {
            if (!yyjson_is_obj(item)) continue;
            std::string rawId;
            std::string rawName;
            std::string fieldErr;
            if (!upix::detail::read_json_field(item, "id", rawId, fieldErr)) continue;
            if (!upix::detail::read_json_field(item, "name", rawName, fieldErr)) continue;

            const std::string trimmedName = trimWhitespace(rawName);
            const std::string trimmedId = trimWhitespace(rawId);
            if (trimmedName.empty() || trimmedName.size() > kMaxPresetNameBytes) continue;
            if (trimmedId.empty() || isBuiltinPresetId(trimmedId)) continue;
            if (hasPresetIdCollision(presets, trimmedId)) continue;
            if (hasPresetNameCollision(presets, trimmedName)) continue;

            WorkflowSettings presetSettings;
            if (yyjson_val* settingsObj = yyjson_obj_get(item, "settings");
                settingsObj && yyjson_is_obj(settingsObj)) {
                upix::detail::read_json_object_lenient(settingsObj, presetSettings);
            } else {
                upix::detail::read_json_object_lenient(item, presetSettings);
            }
            presets.push_back(WorkflowPreset{
                .id = trimmedId,
                .name = trimmedName,
                .builtin = false,
                .settings = detail::sanitizeWorkflowSettings(std::move(presetSettings)),
            });
        }
    }

    detail::applyWorkflowSettingsToSnapshot(snap_, data.workflow);

    snap_.gpu = data.machine.gpu;
    snap_.gpu_id = (data.machine.gpu_id >= -1 && data.machine.gpu_id <= upix::kGpuIdMax)
        ? data.machine.gpu_id
        : -1;
    snap_.auto_multi_gpu = data.machine.auto_multi_gpu;
    std::vector<int> cleanGpuIds;
    for (int id : data.machine.gpu_ids) {
        if (id >= 0 && id <= upix::kGpuIdMax &&
            std::find(cleanGpuIds.begin(), cleanGpuIds.end(), id) == cleanGpuIds.end()) {
            cleanGpuIds.push_back(id);
        }
    }
    if (snap_.auto_multi_gpu) {
        snap_.gpu_id = -1;
        cleanGpuIds.clear();
    } else if (!cleanGpuIds.empty()) {
        snap_.gpu_id = -1;
    }
    detail::cowAssign(snap_.gpu_ids, std::move(cleanGpuIds));
    snap_.tile_size = data.machine.tile_size;
    snap_.dark_mode = data.machine.dark_mode;
    snap_.reduce_motion = data.machine.reduce_motion;
    snap_.language = upix::i18n::lang_pref_id(upix::i18n::parse_lang_pref(data.machine.language));
    upix::i18n::set_preference(snap_.language);
    refreshBuiltinPresetNames(presets);
    detail::cowAssign(snap_.presets, std::move(presets));
    if (auto parsed = upix::parse_model_source(data.machine.model_source)) {
        snap_.model_source = std::string(upix::model_source_id(*parsed));
    }
    if (data.machine.host_port > 0 && data.machine.host_port <= 65535) {
        snap_.host.port = data.machine.host_port;
    }
    snap_.daemon.idle_secs = std::max(0, data.machine.daemon_idle_secs);

    if (!data.active_preset_id.empty() && hasPresetIdCollision(snap_.presets.vec(), data.active_preset_id)) {
        snap_.active_preset_id = data.active_preset_id;
    }
    updatePresetDirtyLocked();
}

void AppState::scheduleSavePrefs() {
    auto data = std::make_unique<detail::PrefsData>();
    data->schema_version = detail::PrefsData::kCurrentSchemaVersion;
    data->active_preset_id = snap_.active_preset_id;
    data->workflow = detail::extractWorkflowSettings(snap_);
    data->machine.gpu = snap_.gpu;
    data->machine.gpu_id = snap_.gpu_id;
    data->machine.auto_multi_gpu = snap_.auto_multi_gpu;
    data->machine.gpu_ids = snap_.gpu_ids.vec();
    data->machine.tile_size = snap_.tile_size;
    data->machine.dark_mode = snap_.dark_mode;
    data->machine.reduce_motion = snap_.reduce_motion;
    data->machine.language = snap_.language;
    data->machine.model_source = snap_.model_source;
    data->machine.host_port = snap_.host.port;
    data->machine.daemon_idle_secs = snap_.daemon.idle_secs;
    for (const auto& preset : snap_.presets) {
        if (!preset.builtin) {
            data->custom_presets.push_back(preset);
        }
    }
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

namespace detail {

void writePrefsToDisk(const PrefsData& data, const std::string& path) {
    upix::detail::YyjsonMutDocPtr doc(yyjson_mut_doc_new(nullptr));
    if (!doc) return;
    yyjson_mut_val* root = yyjson_mut_obj(doc.get());
    if (!root) return;
    yyjson_mut_doc_set_root(doc.get(), root);

    if (!upix::detail::write_json_field(doc.get(), root, "schema_version", data.schema_version)) {
        return;
    }
    if (!upix::detail::write_json_field(doc.get(), root, "active_preset_id", data.active_preset_id)) {
        return;
    }

    yyjson_mut_val* presetsArr = yyjson_mut_arr(doc.get());
    if (!presetsArr) return;
    for (const auto& preset : data.custom_presets) {
        if (preset.builtin) continue;
        yyjson_mut_val* entry = yyjson_mut_obj(doc.get());
        if (!entry) return;
        if (!upix::detail::write_json_field(doc.get(), entry, "id", preset.id) ||
            !upix::detail::write_json_field(doc.get(), entry, "name", preset.name) ||
            !upix::detail::write_json_field(doc.get(), entry, "settings", preset.settings)) {
            return;
        }
        if (!yyjson_mut_arr_append(presetsArr, entry)) return;
    }
    if (!yyjson_mut_obj_add_val(doc.get(), root, "presets", presetsArr)) {
        return;
    }

    if (!upix::detail::write_json_object(doc.get(), root, data.workflow)) {
        return;
    }
    if (!upix::detail::write_json_object(doc.get(), root, data.machine)) {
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

bool AppState::applyPreset(const std::string& presetId) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (isJobBusy()) return false;
    const auto it = std::find_if(
        snap_.presets.begin(), snap_.presets.end(),
        [&](const WorkflowPreset& p) { return p.id == presetId; });
    if (it == snap_.presets.end()) return false;

    const WorkflowSettings target = it->settings;
    detail::applyWorkflowSettingsToSnapshot(snap_, target);
    snap_.active_preset_id = it->id;
    snap_.preset_modified = false;
    scheduleSavePrefs();
    publishLocked();
    return true;
}

bool AppState::detachPreset() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (isJobBusy()) return false;
    if (snap_.active_preset_id.empty()) return false;

    snap_.active_preset_id.clear();
    snap_.preset_modified = false;
    scheduleSavePrefs();
    publishLocked();
    return true;
}

bool AppState::saveActivePreset() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (isJobBusy()) return false;
    if (snap_.active_preset_id.empty()) return false;
    const auto it = std::find_if(
        snap_.presets.begin(), snap_.presets.end(),
        [&](const WorkflowPreset& p) { return p.id == snap_.active_preset_id; });
    if (it == snap_.presets.end() || it->builtin) return false;

    const std::size_t idx = static_cast<std::size_t>(it - snap_.presets.begin());
    detail::cowMutate(snap_.presets)[idx].settings =
        detail::sanitizeWorkflowSettings(detail::extractWorkflowSettings(snap_));
    snap_.preset_modified = false;
    scheduleSavePrefs();
    publishLocked();
    return true;
}

bool AppState::savePresetAs(const std::string& rawName, std::string* errorOut) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (isJobBusy()) return false;
    const std::string trimmed = trimWhitespace(rawName);
    if (trimmed.empty()) {
        if (errorOut) *errorOut = upix::i18n::tr(upix::i18n::Key::InspectorPresetErrEmpty);
        return false;
    }
    if (trimmed.size() > kMaxPresetNameBytes) {
        if (errorOut) *errorOut = upix::i18n::tr(upix::i18n::Key::InspectorPresetErrTooLong);
        return false;
    }
    if (hasPresetNameCollision(snap_.presets.vec(), trimmed)) {
        if (errorOut) *errorOut = upix::i18n::tr(upix::i18n::Key::InspectorPresetErrDuplicate);
        return false;
    }

    const std::string id = generateCustomPresetId(trimmed, snap_.presets.vec());
    detail::cowMutate(snap_.presets)
        .push_back(WorkflowPreset{
            .id = id,
            .name = trimmed,
            .builtin = false,
            .settings = detail::sanitizeWorkflowSettings(detail::extractWorkflowSettings(snap_)),
        });
    snap_.active_preset_id = id;
    snap_.preset_modified = false;
    scheduleSavePrefs();
    publishLocked();
    return true;
}

bool AppState::renamePreset(const std::string& presetId, const std::string& rawName, std::string* errorOut) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (isJobBusy()) return false;
    const auto it = std::find_if(
        snap_.presets.begin(), snap_.presets.end(),
        [&](const WorkflowPreset& p) { return p.id == presetId; });
    if (it == snap_.presets.end() || it->builtin) return false;

    const std::string trimmed = trimWhitespace(rawName);
    if (trimmed.empty()) {
        if (errorOut) *errorOut = upix::i18n::tr(upix::i18n::Key::InspectorPresetErrEmpty);
        return false;
    }
    if (trimmed.size() > kMaxPresetNameBytes) {
        if (errorOut) *errorOut = upix::i18n::tr(upix::i18n::Key::InspectorPresetErrTooLong);
        return false;
    }
    if (hasPresetNameCollisionExcluding(snap_.presets.vec(), trimmed, it->id)) {
        if (errorOut) *errorOut = upix::i18n::tr(upix::i18n::Key::InspectorPresetErrDuplicate);
        return false;
    }
    if (it->name == trimmed) return true;

    const std::size_t idx = static_cast<std::size_t>(it - snap_.presets.begin());
    detail::cowMutate(snap_.presets)[idx].name = trimmed;
    scheduleSavePrefs();
    publishLocked();
    return true;
}

bool AppState::resetActivePreset() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (isJobBusy()) return false;
    if (snap_.active_preset_id.empty()) return false;
    const auto it = std::find_if(
        snap_.presets.begin(), snap_.presets.end(),
        [&](const WorkflowPreset& p) { return p.id == snap_.active_preset_id; });
    if (it == snap_.presets.end()) return false;

    const WorkflowSettings target = it->settings;
    detail::applyWorkflowSettingsToSnapshot(snap_, target);
    snap_.preset_modified = false;
    scheduleSavePrefs();
    publishLocked();
    return true;
}

bool AppState::deletePreset(const std::string& presetId) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (isJobBusy()) return false;
    const auto it = std::find_if(
        snap_.presets.begin(), snap_.presets.end(),
        [&](const WorkflowPreset& p) { return p.id == presetId; });
    if (it == snap_.presets.end() || it->builtin) return false;

    const std::size_t idx = static_cast<std::size_t>(it - snap_.presets.begin());
    const bool wasActive = (snap_.active_preset_id == it->id);
    auto& presets = detail::cowMutate(snap_.presets);
    presets.erase(presets.begin() + static_cast<std::ptrdiff_t>(idx));
    if (wasActive) {
        snap_.active_preset_id.clear();
        snap_.preset_modified = false;
    }
    scheduleSavePrefs();
    publishLocked();
    return true;
}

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
        resetFailedInputsLocked();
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

void AppState::setBitDepth(upix::BitDepth depth) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (snap_.job.phase == JobPhase::Running || snap_.job.phase == JobPhase::Cancelling) return;
    if (depth != upix::BitDepth::Bit8 && depth != upix::BitDepth::Bit16) {
        depth = upix::BitDepth::Auto;
    }
    snap_.bit_depth = depth;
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
    {
        std::lock_guard<std::mutex> lk(mtx_);
        snap_.gpu = g;
        scheduleSavePrefs();
        publishLocked();
    }
    if (g) {
        ensureGpuDevicesLoaded();
    }
}

void AppState::setGpuId(int id) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.gpu_id = (id >= -1 && id <= upix::kGpuIdMax) ? id : -1;
    snap_.auto_multi_gpu = false;
    detail::cowClear(snap_.gpu_ids);
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setAutoMultiGpu(bool enabled) {
    std::lock_guard<std::mutex> lk(mtx_);
    snap_.auto_multi_gpu = enabled;
    if (enabled) {
        snap_.gpu_id = -1;
        detail::cowClear(snap_.gpu_ids);
    }
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setGpuIds(std::vector<int> ids) {
    std::lock_guard<std::mutex> lk(mtx_);
    std::vector<int> clean;
    clean.reserve(ids.size());
    for (int id : ids) {
        if (id >= 0 && id <= upix::kGpuIdMax &&
            std::find(clean.begin(), clean.end(), id) == clean.end()) {
            clean.push_back(id);
        }
    }
    detail::cowAssign(snap_.gpu_ids, std::move(clean));
    snap_.auto_multi_gpu = false;
    if (!snap_.gpu_ids.empty()) {
        snap_.gpu_id = -1;
    }
    scheduleSavePrefs();
    publishLocked();
}

void AppState::setTtaMode(bool enabled) {
    std::lock_guard<std::mutex> lk(mtx_);
    if (isJobBusy()) return;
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
    refreshBuiltinPresetNames(detail::cowMutate(snap_.presets));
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
        for (std::size_t i = 0; i < snap_.inputs.size(); ++i) {
            const std::string& curStatus = snap_.inputs[i].status_text;
            for (const auto k : statusKeys) {
                if (curStatus == upix::i18n::tr_for(prevLoc, k)) {
                    detail::cowMutateInputItem(snap_.inputs, i).status_text = upix::i18n::tr_for(newLoc, k);
                    break;
                }
            }
        }
    }
    if (persist) scheduleSavePrefs();
    publishLocked();
}

} // namespace upix::gui
