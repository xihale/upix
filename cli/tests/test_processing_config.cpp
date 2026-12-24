#include "args.hpp"
#include "common.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

namespace {

int fail(const char* message) {
    std::cerr << "FAIL processing config precedence: " << message << '\n';
    return 1;
}

}  // namespace

int main() {
    const auto config_path = std::filesystem::temp_directory_path() /
        ("upix-config-precedence-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
         ".json");
    {
        std::ofstream config_file(config_path);
        config_file << R"({
            "tile_size": 64,
            "tile_overlap": 0,
            "batch_size": 3,
            "auto_tile_size": false,
            "min_tile_size": 64,
            "max_tile_size": 512,
            "output_format": "webp",
            "output_quality": 77
        })";
        if (!config_file) return fail("could not write temporary config file");
    }

    args::Process args;
    auto defaults = resolve_processing_config(args);
    if (!defaults || !defaults->recommend_tile_size ||
        defaults->config.tile_size != upix::kDefaultTileSize ||
        defaults->config.tile_overlap != upix::kDefaultTileOverlap ||
        defaults->config.batch_size != upix::kDefaultBatchSize) {
        std::filesystem::remove(config_path);
        return fail("no-config defaults or recommendation changed");
    }

    args.config_file = config_path.string();
    auto from_file = resolve_processing_config(args);
    if (!from_file || from_file->recommend_tile_size || from_file->config.tile_size != 64 ||
        from_file->config.tile_overlap != 0 || from_file->config.batch_size != 3 ||
        from_file->config.output_format != "webp" ||
        from_file->config.output_quality != 77) {
        std::filesystem::remove(config_path);
        return fail("JSON values were not retained without CLI overrides");
    }

    args.tile_size = 128;
    args.tile_size_explicit = true;
    args.tile_overlap = 12;
    args.tile_overlap_explicit = true;
    args.batch_size = 4;
    args.batch_size_explicit = true;
    args.auto_tile = true;
    args.auto_tile_explicit = true;
    args.min_tile = 128;
    args.min_tile_explicit = true;
    args.max_tile = 256;
    args.max_tile_explicit = true;
    args.output_format = "jpg";
    auto overridden = resolve_processing_config(args);
    if (!overridden || overridden->recommend_tile_size || overridden->config.tile_size != 128 ||
        overridden->config.tile_overlap != 12 || overridden->config.batch_size != 4 ||
        !overridden->config.auto_tile_size || overridden->config.min_tile_size != 128 ||
        overridden->config.max_tile_size != 256 ||
        overridden->config.output_format != "jpg" ||
        overridden->config.output_quality != 77) {
        std::filesystem::remove(config_path);
        return fail("explicit CLI values did not override JSON while preserving other keys");
    }

    args::Process pinned;
    pinned.tile_size = 192;
    pinned.tile_size_explicit = true;
    auto explicit_tile = resolve_processing_config(pinned);
    if (!explicit_tile || explicit_tile->recommend_tile_size ||
        explicit_tile->config.tile_size != 192) {
        std::filesystem::remove(config_path);
        return fail("explicit tile size did not suppress the derived recommendation");
    }

    // Direct ProcessingConfig::load checks: unknown keys ignored, nested encoder
    // options parsed, missing fields keep defaults, and invalid types fail.
    {
        std::ofstream ext_file(config_path);
        ext_file << R"({
            "unknown_top_level": {"nested": [1, 2, 3]},
            "tile_size": 128,
            "output_format": ".JPEG ",
            "encoder": {
                "unknown_encoder_key": true,
                "png_level": 5,
                "jpeg_subsampling": 444,
                "webp_lossless": true,
                "avif_speed": 4
            }
        })";
        if (!ext_file) {
            std::filesystem::remove(config_path);
            return fail("could not write extended config file");
        }
    }
    auto loaded_ext = upix::ProcessingConfig::load(config_path);
    if (!loaded_ext.has_value() || loaded_ext->tile_size != 128 ||
        loaded_ext->tile_overlap != upix::kDefaultTileOverlap ||
        loaded_ext->output_format != "jpeg" ||
        loaded_ext->encoder.png_level != 5 ||
        loaded_ext->encoder.jpeg_subsampling != 444 ||
        !loaded_ext->encoder.webp_lossless ||
        loaded_ext->encoder.webp_method != -1 ||
        loaded_ext->encoder.avif_speed != 4 ||
        loaded_ext->encoder.avif_subsampling != 420) {
        std::filesystem::remove(config_path);
        return fail("ProcessingConfig::load failed unknown-key/nested-encoder/default check");
    }

    {
        std::ofstream bad_file(config_path);
        bad_file << R"({"tile_size": "not-an-int"})";
    }
    auto loaded_bad = upix::ProcessingConfig::load(config_path);
    if (loaded_bad.has_value()) {
        std::filesystem::remove(config_path);
        return fail("ProcessingConfig::load should reject wrong field type");
    }
    {
        args::Process bad_cfg_args;
        bad_cfg_args.config_file = config_path.string();
        if (resolve_processing_config(bad_cfg_args).has_value()) {
            std::filesystem::remove(config_path);
            return fail("resolve_processing_config should fail on malformed --config");
        }

        args::Process missing_cfg_args;
        missing_cfg_args.config_file = (config_path.string() + ".does-not-exist");
        if (resolve_processing_config(missing_cfg_args).has_value()) {
            std::filesystem::remove(config_path);
            return fail("resolve_processing_config should fail on missing --config");
        }
    }

    // Output sizing JSON parsing, CLI precedence, validation, and dimension resolution.
    {
        std::ofstream size_file(config_path);
        size_file << R"({
            "output_scale": 2.0,
            "resize_filter": "bicubic"
        })";
        if (!size_file) {
            std::filesystem::remove(config_path);
            return fail("could not write sizing config file");
        }
    }
    {
        args::Process size_args;
        size_args.config_file = config_path.string();
        auto from_size_json = resolve_processing_config(size_args);
        if (!from_size_json || from_size_json->config.output_scale != 2.0 ||
            from_size_json->config.resize_filter != "bicubic" ||
            !from_size_json->config.has_custom_output_size()) {
            std::filesystem::remove(config_path);
            return fail("output_scale / resize_filter did not load from JSON");
        }

        // Explicit CLI --width overrides JSON output_scale and clears conflict.
        size_args.output_width = 3840;
        size_args.output_width_explicit = true;
        auto cli_width = resolve_processing_config(size_args);
        if (!cli_width || cli_width->config.output_scale != 0.0 ||
            cli_width->config.output_width != 3840 ||
            cli_width->config.resize_filter != "bicubic" ||
            !cli_width->config.validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("explicit CLI --width did not override JSON output_scale");
        }

        // Explicit CLI --resize-filter overrides JSON resize_filter.
        size_args.resize_filter = "lanczos3";
        size_args.resize_filter_explicit = true;
        auto cli_filter = resolve_processing_config(size_args);
        if (!cli_filter || cli_filter->config.resize_filter != "lanczos3" ||
            !cli_filter->config.validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("explicit CLI --resize-filter did not override JSON resize_filter");
        }
    }

    // Validation bounds & conflict checks.
    {
        upix::ProcessingConfig bad_scale;
        bad_scale.output_scale = -1.5;
        if (bad_scale.validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("validate() should reject negative output_scale");
        }

        upix::ProcessingConfig conflict;
        conflict.output_scale = 2.0;
        conflict.output_width = 1920;
        if (conflict.validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("validate() should reject output_scale combined with output_width");
        }

        upix::ProcessingConfig over_dim;
        over_dim.output_width = upix::kOutputDimMax + 1;
        if (over_dim.validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("validate() should reject output_width above kOutputDimMax");
        }

        upix::ProcessingConfig bad_filter;
        bad_filter.resize_filter = "nearest";
        if (bad_filter.validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("validate() should reject unknown resize_filter");
        }
    }

    // resolve_output_dimensions checks.
    {
        upix::ProcessingConfig native_cfg;
        auto nat = upix::resolve_output_dimensions(1000, 500, 4, native_cfg);
        if (!nat || nat->width != 4000 || nat->height != 2000 ||
            nat->needs_resize || nat->effective_scale != 4.0) {
            std::filesystem::remove(config_path);
            return fail("native resolve_output_dimensions mismatch");
        }

        upix::ProcessingConfig scale2_cfg;
        scale2_cfg.output_scale = 2.0;
        auto s2 = upix::resolve_output_dimensions(1000, 500, 4, scale2_cfg);
        if (!s2 || s2->width != 2000 || s2->height != 1000 ||
            !s2->needs_resize || s2->effective_scale != 2.0) {
            std::filesystem::remove(config_path);
            return fail("2x scale on 4x model resolve_output_dimensions mismatch");
        }

        // Custom scale equal to native scale bypasses resize stage.
        upix::ProcessingConfig scale4_cfg;
        scale4_cfg.output_scale = 4.0;
        auto s4 = upix::resolve_output_dimensions(1000, 500, 4, scale4_cfg);
        if (!s4 || s4->width != 4000 || s4->height != 2000 || s4->needs_resize) {
            std::filesystem::remove(config_path);
            return fail("scale matching native output should bypass resize");
        }

        // Exact 4K width preserves 16:9 aspect ratio.
        upix::ProcessingConfig w4k_cfg;
        w4k_cfg.output_width = 3840;
        auto w4k = upix::resolve_output_dimensions(1920, 1080, 4, w4k_cfg);
        if (!w4k || w4k->width != 3840 || w4k->height != 2160 ||
            !w4k->needs_resize || w4k->effective_scale != 2.0) {
            std::filesystem::remove(config_path);
            return fail("--width 3840 proportional height calculation mismatch");
        }

        // Exact height preserves aspect ratio.
        upix::ProcessingConfig h_cfg;
        h_cfg.output_height = 720;
        auto h720 = upix::resolve_output_dimensions(1920, 1080, 2, h_cfg);
        if (!h720 || h720->width != 1280 || h720->height != 720 || !h720->needs_resize) {
            std::filesystem::remove(config_path);
            return fail("--height 720 proportional width calculation mismatch");
        }

        // Edge limit enforcement.
        upix::ProcessingConfig huge_cfg;
        huge_cfg.output_scale = 16.0;
        auto huge = upix::resolve_output_dimensions(2000, 1000, 4, huge_cfg);
        if (huge.has_value()) {
            std::filesystem::remove(config_path);
            return fail("resolve_output_dimensions should reject >16384 px edge");
        }

        // Double-upscale: 4x model -> 16x native two-pass output without resize.
        upix::ProcessingConfig dbl_cfg;
        dbl_cfg.double_upscale = true;
        auto dbl16 = upix::resolve_output_dimensions(512, 256, 4, dbl_cfg);
        if (!dbl16 || dbl16->width != 8192 || dbl16->height != 4096 ||
            dbl16->needs_resize || dbl16->effective_scale != 16.0) {
            std::filesystem::remove(config_path);
            return fail("double_upscale 4x->16x resolve_output_dimensions mismatch");
        }

        // Double-upscale + --scale 8 on 4x model: two passes (16x) then Lanczos downscale to 8x.
        upix::ProcessingConfig dbl_s8_cfg;
        dbl_s8_cfg.double_upscale = true;
        dbl_s8_cfg.output_scale = 8.0;
        auto dbl8 = upix::resolve_output_dimensions(512, 256, 4, dbl_s8_cfg);
        if (!dbl8 || dbl8->width != 4096 || dbl8->height != 2048 ||
            !dbl8->needs_resize || dbl8->effective_scale != 8.0) {
            std::filesystem::remove(config_path);
            return fail("double_upscale + scale 8 should set needs_resize");
        }

        // Double-upscale + --scale 16 on 4x model: matches two-pass native, so no resize.
        upix::ProcessingConfig dbl_s16_cfg;
        dbl_s16_cfg.double_upscale = true;
        dbl_s16_cfg.output_scale = 16.0;
        auto dbl_eq = upix::resolve_output_dimensions(512, 256, 4, dbl_s16_cfg);
        if (!dbl_eq || dbl_eq->width != 8192 || dbl_eq->height != 4096 ||
            dbl_eq->needs_resize) {
            std::filesystem::remove(config_path);
            return fail("double_upscale + scale 16 on 4x model should bypass resize");
        }

        // Double-upscale rejects inputs whose two-pass dimensions exceed 16384 px.
        upix::ProcessingConfig dbl_huge_cfg;
        dbl_huge_cfg.double_upscale = true;
        auto dbl_huge = upix::resolve_output_dimensions(1025, 512, 4, dbl_huge_cfg);
        if (dbl_huge.has_value()) {
            std::filesystem::remove(config_path);
            return fail("double_upscale should reject >16384 px two-pass output");
        }

        // Double-upscale + --scale 8 still rejects if the intermediate 16x pass exceeds 16384 px.
        upix::ProcessingConfig dbl_huge_s8_cfg;
        dbl_huge_s8_cfg.double_upscale = true;
        dbl_huge_s8_cfg.output_scale = 8.0;
        auto dbl_huge_s8 = upix::resolve_output_dimensions(1025, 512, 4, dbl_huge_s8_cfg);
        if (dbl_huge_s8.has_value()) {
            std::filesystem::remove(config_path);
            return fail("double_upscale + scale 8 should reject when 16x neural pass > 16384 px");
        }
    }

    // tta_mode and double_upscale JSON parsing and CLI override precedence.
    {
        std::ofstream tta_file(config_path);
        tta_file << R"({
            "tta_mode": true,
            "double_upscale": true
        })";
        if (!tta_file) {
            std::filesystem::remove(config_path);
            return fail("could not write TTA/double-upscale config file");
        }
    }
    {
        auto loaded = upix::ProcessingConfig::load(config_path);
        if (!loaded.has_value() || !loaded->tta_mode || !loaded->double_upscale) {
            std::filesystem::remove(config_path);
            return fail("tta_mode / double_upscale did not load from JSON");
        }

        args::Process tta_args;
        tta_args.config_file = config_path.string();
        auto from_json = resolve_processing_config(tta_args);
        if (!from_json || !from_json->config.tta_mode || !from_json->config.double_upscale) {
            std::filesystem::remove(config_path);
            return fail("resolve_processing_config did not preserve JSON tta_mode/double_upscale");
        }

        args::Process cli_only;
        cli_only.tta_mode = true;
        cli_only.tta_mode_explicit = true;
        cli_only.double_upscale = true;
        cli_only.double_upscale_explicit = true;
        auto from_cli = resolve_processing_config(cli_only);
        if (!from_cli || !from_cli->config.tta_mode || !from_cli->config.double_upscale) {
            std::filesystem::remove(config_path);
            return fail("resolve_processing_config did not apply explicit CLI tta_mode/double_upscale");
        }
    }

    // TIFF, BMP, and GIF format validation, inference, and extension normalization.
    {
        for (const char* fmt : {"tif", "tiff", "bmp", "gif"}) {
            upix::ProcessingConfig cfg;
            cfg.output_format = fmt;
            if (!cfg.validate().empty()) {
                std::filesystem::remove(config_path);
                return fail("validate() should accept tif, tiff, bmp, and gif output formats");
            }
        }
        if (upix::infer_format_from_extension("scan.TIF") != "tiff" ||
            upix::infer_format_from_extension("scan.tiff") != "tiff" ||
            upix::infer_format_from_extension("tex.BMP") != "bmp" ||
            upix::infer_format_from_extension("anim.GIF") != "gif") {
            std::filesystem::remove(config_path);
            return fail("infer_format_from_extension mismatch for tif/tiff/bmp/gif");
        }
        upix::ProcessingConfig tif_cfg;
        tif_cfg.output_format = "tif";
        if (upix::resolve_output_path("out.png", tif_cfg) != std::filesystem::path("out.tiff")) {
            std::filesystem::remove(config_path);
            return fail("resolve_output_path should normalize tif -> .tiff");
        }
        upix::ProcessingConfig bmp_cfg;
        bmp_cfg.output_format = "bmp";
        if (upix::resolve_output_path("out.png", bmp_cfg) != std::filesystem::path("out.bmp")) {
            std::filesystem::remove(config_path);
            return fail("resolve_output_path should emit .bmp");
        }
        upix::ProcessingConfig gif_cfg;
        gif_cfg.output_format = "gif";
        if (upix::resolve_output_path("out.webp", gif_cfg) != std::filesystem::path("out.gif")) {
            std::filesystem::remove(config_path);
            return fail("resolve_output_path should emit .gif");
        }
    }

    // filename_template & overwrite_policy JSON loading, validation, and CLI precedence.
    {
        std::ofstream policy_file(config_path);
        policy_file << R"({
            "filename_template": "{stem}_{model}_x{scale}",
            "overwrite_policy": "rename"
        })";
        if (!policy_file) {
            std::filesystem::remove(config_path);
            return fail("could not write policy config file");
        }
    }
    {
        args::Process policy_args;
        policy_args.config_file = config_path.string();
        auto from_json = resolve_processing_config(policy_args);
        if (!from_json || from_json->config.filename_template != "{stem}_{model}_x{scale}" ||
            from_json->config.overwrite_policy != upix::OverwritePolicy::Rename ||
            !from_json->config.validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("filename_template / overwrite_policy did not load from JSON");
        }

        // Explicit CLI --skip-existing and --filename-template override JSON.
        policy_args.filename_template = "{stem}_{w}x{h}";
        policy_args.filename_template_explicit = true;
        policy_args.skip_existing = true;
        auto cli_skip = resolve_processing_config(policy_args);
        if (!cli_skip || cli_skip->config.filename_template != "{stem}_{w}x{h}" ||
            cli_skip->config.overwrite_policy != upix::OverwritePolicy::Skip) {
            std::filesystem::remove(config_path);
            return fail("CLI --skip-existing / --filename-template did not override JSON");
        }

        // Explicit CLI --overwrite-policy overrides JSON.
        policy_args.skip_existing = false;
        policy_args.overwrite_policy = "overwrite";
        policy_args.overwrite_policy_explicit = true;
        auto cli_ov = resolve_processing_config(policy_args);
        if (!cli_ov || cli_ov->config.overwrite_policy != upix::OverwritePolicy::Overwrite) {
            std::filesystem::remove(config_path);
            return fail("CLI --overwrite-policy did not override JSON");
        }
    }

    // Invalid JSON overwrite_policy rejected.
    {
        std::ofstream bad_policy(config_path);
        bad_policy << R"({"overwrite_policy": "clobber"})";
    }
    if (upix::ProcessingConfig::load(config_path).has_value()) {
        std::filesystem::remove(config_path);
        return fail("ProcessingConfig::load should reject unknown overwrite_policy");
    }

    // Validation rejects path traversal and empty-stem templates.
    {
        upix::ProcessingConfig traversal_cfg;
        traversal_cfg.filename_template = "../{stem}";
        if (traversal_cfg.validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("validate() should reject '..' or path separators in filename_template");
        }

        upix::ProcessingConfig slash_cfg;
        slash_cfg.filename_template = "sub/{stem}";
        if (slash_cfg.validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("validate() should reject '/' in filename_template");
        }

        upix::ProcessingConfig empty_stem_cfg;
        empty_stem_cfg.filename_template = "   ...  ";
        if (empty_stem_cfg.validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("validate() should reject whitespace/dot-only filename_template");
        }
    }

    // gpu_id JSON parsing, CLI precedence, validation, and engine selection errors.
    {
        {
            std::ofstream gpu_file(config_path);
            gpu_file << R"({"gpu_id": 1})";
            if (!gpu_file) {
                std::filesystem::remove(config_path);
                return fail("could not write gpu_id config file");
            }
        }
        args::Process gpu_args;
        gpu_args.config_file = config_path.string();
        auto from_gpu_json = resolve_processing_config(gpu_args);
        if (!from_gpu_json || from_gpu_json->config.gpu_id != 1 ||
            !from_gpu_json->config.validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("gpu_id did not load cleanly from JSON");
        }

        gpu_args.gpu_id = 0;
        gpu_args.gpu_id_explicit = true;
        auto from_gpu_cli = resolve_processing_config(gpu_args);
        if (!from_gpu_cli || from_gpu_cli->config.gpu_id != 0) {
            std::filesystem::remove(config_path);
            return fail("explicit CLI --gpu-id did not override JSON gpu_id");
        }

        upix::ProcessingConfig bad_gpu;
        bad_gpu.gpu_id = -2;
        if (bad_gpu.validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("validate() should reject gpu_id < -1");
        }

        auto engine = upix::create_ncnn_engine();
        auto bad_neg = engine->initialize(upix::DeviceType::GPU_VULKAN, -2);
        if (bad_neg.has_value()) {
            std::filesystem::remove(config_path);
            return fail("Engine::initialize should reject gpu_id < -1");
        }
        auto out_of_range = engine->initialize(upix::DeviceType::GPU_VULKAN, 9999);
        if (out_of_range.has_value()) {
            std::filesystem::remove(config_path);
            return fail("Engine::initialize should reject out-of-range explicit gpu_id without CPU fallback");
        }
        auto devices = engine->list_devices();
        bool has_cpu = false;
        for (const auto& d : devices) {
            if (d.type == upix::DeviceType::CPU && d.device_index == -1) {
                has_cpu = true;
            }
            if (d.type == upix::DeviceType::GPU_VULKAN && d.device_index < 0) {
                std::filesystem::remove(config_path);
                return fail("list_devices() returned Vulkan GPU with negative device_index");
            }
        }
        if (!has_cpu) {
            std::filesystem::remove(config_path);
            return fail("list_devices() should include CPU with device_index == -1");
        }
    }

    // Multi-GPU `-g` string parsing (`parse_gpu_id_spec`).
    {
        auto p_default = upix::parse_gpu_id_spec("-1");
        if (!p_default.has_value() || p_default->gpu_id != -1 ||
            !p_default->gpu_ids.empty() || p_default->auto_multi_gpu) {
            std::filesystem::remove(config_path);
            return fail("parse_gpu_id_spec(\"-1\") did not match default single-GPU auto");
        }

        auto p_single = upix::parse_gpu_id_spec("0");
        if (!p_single.has_value() || p_single->gpu_id != 0 ||
            !p_single->gpu_ids.empty() || p_single->auto_multi_gpu) {
            std::filesystem::remove(config_path);
            return fail("parse_gpu_id_spec(\"0\") did not match single GPU 0");
        }

        auto p_list = upix::parse_gpu_id_spec("0, 1, 2");
        if (!p_list.has_value() || p_list->gpu_id != 0 ||
            p_list->gpu_ids != std::vector<int>({0, 1, 2}) || p_list->auto_multi_gpu) {
            std::filesystem::remove(config_path);
            return fail("parse_gpu_id_spec(\"0, 1, 2\") did not parse multi-GPU list");
        }

        auto p_auto = upix::parse_gpu_id_spec("AUTO");
        if (!p_auto.has_value() || p_auto->gpu_id != -1 ||
            !p_auto->gpu_ids.empty() || !p_auto->auto_multi_gpu) {
            std::filesystem::remove(config_path);
            return fail("parse_gpu_id_spec(\"AUTO\") did not enable auto_multi_gpu");
        }

        const char* invalid_specs[] = {
            "", "   ", "0,,1", ",0", "0,", "0, ,1",
            "-1,0", "0,-1", "-1,-1", "-2",
            "0,0", "1,2,1", "65", "0,65",
            "0,auto", "auto,0", "abc"
        };
        for (const char* bad : invalid_specs) {
            if (upix::parse_gpu_id_spec(bad).has_value()) {
                std::filesystem::remove(config_path);
                const std::string msg = std::string("parse_gpu_id_spec should reject: ") + bad;
                return fail(msg.c_str());
            }
        }
    }

    // Multi-GPU JSON compatibility, round-trip, validation, and CLI precedence.
    {
        {
            std::ofstream f(config_path);
            f << R"({"gpu_ids": [0, 1]})";
        }
        auto loaded_multi = upix::ProcessingConfig::load(config_path);
        if (!loaded_multi.has_value() ||
            loaded_multi->gpu_ids != std::vector<int>({0, 1}) ||
            loaded_multi->effective_gpu_ids() != std::vector<int>({0, 1}) ||
            loaded_multi->primary_gpu_id() != 0 ||
            !loaded_multi->has_explicit_gpu_selection() ||
            !loaded_multi->validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("JSON gpu_ids [0, 1] did not load and validate cleanly");
        }

        // JSON serialize -> load round-trip preserves both gpu_id and gpu_ids.
        {
            upix::ProcessingConfig rt;
            rt.gpu_id = 0;
            rt.gpu_ids = {0, 1};
            const std::string serialized = rt.to_json();
            if (serialized.empty()) {
                std::filesystem::remove(config_path);
                return fail("ProcessingConfig::to_json() returned empty string");
            }
            {
                std::ofstream f(config_path);
                f << serialized;
            }
            auto reloaded = upix::ProcessingConfig::load(config_path);
            if (!reloaded.has_value() ||
                reloaded->gpu_id != 0 ||
                reloaded->gpu_ids != std::vector<int>({0, 1}) ||
                !reloaded->validate().empty()) {
                std::filesystem::remove(config_path);
                return fail("ProcessingConfig JSON round-trip did not preserve gpu_id and gpu_ids");
            }
        }

        // Legacy JSON {"gpu_id": 0} stays backward compatible.
        {
            std::ofstream f(config_path);
            f << R"({"gpu_id": 0})";
        }
        auto loaded_legacy = upix::ProcessingConfig::load(config_path);
        if (!loaded_legacy.has_value() ||
            loaded_legacy->gpu_id != 0 ||
            !loaded_legacy->gpu_ids.empty() ||
            loaded_legacy->effective_gpu_ids() != std::vector<int>({0}) ||
            loaded_legacy->primary_gpu_id() != 0 ||
            !loaded_legacy->validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("legacy JSON gpu_id 0 did not preserve single-GPU behavior");
        }

        // CLI `-g 0,1` overrides legacy JSON `gpu_id`.
        args::Process multi_args;
        multi_args.config_file = config_path.string();
        multi_args.gpu_id_spec = "0,1";
        multi_args.gpu_id_explicit = true;
        auto from_multi_cli = resolve_processing_config(multi_args);
        if (!from_multi_cli ||
            from_multi_cli->config.gpu_ids != std::vector<int>({0, 1}) ||
            from_multi_cli->config.gpu_id != 0 ||
            from_multi_cli->config.auto_multi_gpu) {
            std::filesystem::remove(config_path);
            return fail("explicit CLI -g 0,1 did not override JSON gpu_id");
        }

        // CLI `-g auto` overrides JSON `gpu_ids`.
        {
            std::ofstream f(config_path);
            f << R"({"gpu_ids": [0, 1]})";
        }
        args::Process auto_args;
        auto_args.config_file = config_path.string();
        auto_args.gpu_id_spec = "auto";
        auto_args.gpu_id_explicit = true;
        auto from_auto_cli = resolve_processing_config(auto_args);
        if (!from_auto_cli ||
            !from_auto_cli->config.auto_multi_gpu ||
            !from_auto_cli->config.gpu_ids.empty() ||
            from_auto_cli->config.gpu_id != -1) {
            std::filesystem::remove(config_path);
            return fail("explicit CLI -g auto did not override JSON gpu_ids");
        }

        // Validation rejects negative, duplicate, and out-of-range gpu_ids.
        upix::ProcessingConfig bad_neg_list;
        bad_neg_list.gpu_ids = {-1, 0};
        if (bad_neg_list.validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("validate() should reject negative entry in gpu_ids");
        }
        upix::ProcessingConfig bad_dup_list;
        bad_dup_list.gpu_ids = {1, 1};
        if (bad_dup_list.validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("validate() should reject duplicate entries in gpu_ids");
        }
        upix::ProcessingConfig bad_range_list;
        bad_range_list.gpu_ids = {0, upix::kGpuIdMax + 1};
        if (bad_range_list.validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("validate() should reject out-of-range entries in gpu_ids");
        }
    }

    // `resolve_batch_gpu_targets` device selection and hybrid discrete preference.
    {
        const std::vector<upix::DeviceCapability> hybrid_devices{
            upix::DeviceCapability{upix::DeviceType::CPU, "CPU", 8, 0, 1.0f, -1, -1},
            upix::DeviceCapability{upix::DeviceType::GPU_VULKAN, "RTX 4090", 2, 24576, 10.0f, 0, 0},
            upix::DeviceCapability{upix::DeviceType::GPU_VULKAN, "Intel iGPU", 1, 4096, 5.0f, 1, 1},
            upix::DeviceCapability{upix::DeviceType::GPU_VULKAN, "RTX 4080", 2, 16384, 10.0f, 2, 0},
        };

        // `-g auto` prefers discrete GPUs only on hybrid systems.
        upix::ProcessingConfig auto_cfg;
        auto_cfg.auto_multi_gpu = true;
        auto auto_res = upix::resolve_batch_gpu_targets(auto_cfg, hybrid_devices);
        if (!auto_res.has_value() || *auto_res != std::vector<int>({0, 2})) {
            std::filesystem::remove(config_path);
            return fail("-g auto should select discrete GPUs [0, 2] on hybrid host");
        }

        // Explicit list [0, 1] honors user choice including iGPU.
        upix::ProcessingConfig explicit_cfg;
        explicit_cfg.gpu_ids = {0, 1};
        auto explicit_res = upix::resolve_batch_gpu_targets(explicit_cfg, hybrid_devices);
        if (!explicit_res.has_value() || *explicit_res != std::vector<int>({0, 1})) {
            std::filesystem::remove(config_path);
            return fail("explicit gpu_ids [0, 1] should resolve to [0, 1]");
        }

        // Out-of-range explicit index fails cleanly.
        upix::ProcessingConfig oor_cfg;
        oor_cfg.gpu_ids = {0, 5};
        if (upix::resolve_batch_gpu_targets(oor_cfg, hybrid_devices).has_value()) {
            std::filesystem::remove(config_path);
            return fail("out-of-range explicit gpu_id 5 should fail");
        }

        // Integrated-only host falls back to integrated GPU for `-g auto`.
        const std::vector<upix::DeviceCapability> igpu_only{
            upix::DeviceCapability{upix::DeviceType::CPU, "CPU", 8, 0, 1.0f, -1, -1},
            upix::DeviceCapability{upix::DeviceType::GPU_VULKAN, "Apple/Intel iGPU", 1, 4096, 5.0f, 0, 1},
        };
        auto igpu_res = upix::resolve_batch_gpu_targets(auto_cfg, igpu_only);
        if (!igpu_res.has_value() || *igpu_res != std::vector<int>({0})) {
            std::filesystem::remove(config_path);
            return fail("-g auto should fall back to integrated GPU [0] when no discrete GPU exists");
        }

        // Default single-GPU auto (-1) preserves exact {-1} target.
        upix::ProcessingConfig default_cfg;
        auto def_res = upix::resolve_batch_gpu_targets(default_cfg, hybrid_devices);
        if (!def_res.has_value() || *def_res != std::vector<int>({-1})) {
            std::filesystem::remove(config_path);
            return fail("default config should resolve to {-1}");
        }
    }

    // Bit-depth JSON parsing, CLI precedence, and format resolution.
    {
        std::ofstream bd_file(config_path);
        bd_file << R"({
            "bit_depth": "16"
        })";
        if (!bd_file) {
            std::filesystem::remove(config_path);
            return fail("could not write bit_depth config file");
        }
    }
    {
        args::Process bd_args;
        bd_args.config_file = config_path.string();
        auto from_bd_json = resolve_processing_config(bd_args);
        if (!from_bd_json.has_value() ||
            from_bd_json->config.bit_depth != upix::BitDepth::Bit16 ||
            from_bd_json->config.encoder.bit_depth != upix::BitDepth::Bit16 ||
            !from_bd_json->config.validate().empty()) {
            std::filesystem::remove(config_path);
            return fail("bit_depth did not load cleanly from JSON");
        }

        bd_args.bit_depth = "8";
        bd_args.bit_depth_explicit = true;
        auto from_bd_cli = resolve_processing_config(bd_args);
        if (!from_bd_cli.has_value() ||
            from_bd_cli->config.bit_depth != upix::BitDepth::Bit8 ||
            from_bd_cli->config.encoder.bit_depth != upix::BitDepth::Bit8) {
            std::filesystem::remove(config_path);
            return fail("explicit CLI --bit-depth did not override JSON bit_depth");
        }
    }
    {
        {
            std::ofstream bd_nested(config_path);
            bd_nested << R"({"encoder": {"bit_depth": "8"}})";
        }
        auto loaded_nested = upix::ProcessingConfig::load(config_path);
        if (!loaded_nested.has_value() ||
            loaded_nested->bit_depth != upix::BitDepth::Bit8 ||
            loaded_nested->encoder.bit_depth != upix::BitDepth::Bit8) {
            std::filesystem::remove(config_path);
            return fail("nested encoder.bit_depth did not sync to ProcessingConfig::bit_depth");
        }

        {
            std::ofstream bd_bad(config_path);
            bd_bad << R"({"bit_depth": "32"})";
        }
        auto loaded_bad_bd = upix::ProcessingConfig::load(config_path);
        if (loaded_bad_bd.has_value()) {
            std::filesystem::remove(config_path);
            return fail("ProcessingConfig::load should reject invalid bit_depth value");
        }

        if (!upix::format_supports_16bit("png") || !upix::format_supports_16bit(".TIFF") ||
            !upix::format_supports_16bit("tif") || upix::format_supports_16bit("jpg") ||
            upix::format_supports_16bit("webp") || upix::format_supports_16bit("bmp")) {
            std::filesystem::remove(config_path);
            return fail("format_supports_16bit returned unexpected result");
        }
        if (upix::resolve_output_bit_depth(16, upix::BitDepth::Auto, "png") != 16 ||
            upix::resolve_output_bit_depth(8, upix::BitDepth::Auto, "png") != 8 ||
            upix::resolve_output_bit_depth(8, upix::BitDepth::Bit16, "tiff") != 16 ||
            upix::resolve_output_bit_depth(16, upix::BitDepth::Bit8, "png") != 8 ||
            upix::resolve_output_bit_depth(16, upix::BitDepth::Bit16, "jpg") != 8) {
            std::filesystem::remove(config_path);
            return fail("resolve_output_bit_depth returned unexpected result");
        }
    }

    std::filesystem::remove(config_path);
    return 0;
}
