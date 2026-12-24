#include "core/batch.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <format>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "utils/logger.hpp"

namespace fs = std::filesystem;

namespace upix {

auto gather_directory_tasks(const std::string& input_dir,
                            const std::string& output_dir,
                            std::string& error,
                            bool recursive,
                            std::string_view filename_template,
                            std::string_view model_name,
                            double scale)
    -> std::optional<std::vector<std::pair<std::string, std::string>>> {
    if (fs::exists(output_dir) && !fs::is_directory(output_dir)) {
        error = "output path must be a directory when the input is a directory";
        return std::nullopt;
    }
    // `upix imgs -o imgs` writes every result over its own input (the
    // relative name is preserved), destroying the originals with no
    // backup. Compare the canonical forms so a symlink or a "./imgs"
    // spelling cannot slip past.
    {
        std::error_code canon_ec;
        const fs::path in_canon = fs::weakly_canonical(input_dir, canon_ec);
        const fs::path out_canon =
            canon_ec ? fs::path{} : fs::weakly_canonical(output_dir, canon_ec);
        if (!canon_ec && in_canon == out_canon) {
            error = "output directory must differ from the input directory — "
                    "results would overwrite the inputs";
            return std::nullopt;
        }
    }

    // Gather image files. Must mirror the decoders Image::load actually ships
    // (share/utils/image.cpp). Skip `upix_*` output and `upix_orig/` backup
    // directories so re-running a folder never re-ingests prior results or backups.
    static constexpr std::array<std::string_view, 9> kExtensions = {
        ".png", ".jpg", ".jpeg", ".webp", ".avif", ".tif", ".tiff", ".bmp", ".gif"
    };
    std::vector<std::pair<std::string, std::string>> tasks;
    std::error_code iter_ec;
    for (fs::recursive_directory_iterator it(
             input_dir, fs::directory_options::skip_permission_denied, iter_ec),
         end;
         it != end; it.increment(iter_ec)) {
        if (iter_ec) {
            LOG_WARNING("CLI", "Skipping unreadable directory entry: {}",
                        iter_ec.message());
            iter_ec.clear();
            continue;
        }
        const fs::directory_entry& entry = *it;
        std::error_code st_ec;
        if (entry.is_directory(st_ec)) {
            if (!recursive ||
                entry.path().filename().string().starts_with("upix_")) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (st_ec || !entry.is_regular_file(st_ec) || st_ec) continue;
        std::string ext = entry.path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        if (!std::ranges::contains(kExtensions, std::string_view(ext))) continue;
        // Lexical, not fs::relative(): that one canonicalizes both sides,
        // so a symlinked input pointing outside the tree would produce a
        // ".."-laden relative path and the result would be written outside
        // the output directory.
        const fs::path rel_path =
            entry.path().lexically_relative(fs::path(input_dir));
        if (rel_path.empty() || *rel_path.begin() == "..") {
            LOG_WARNING("CLI", "Skipping an entry outside the input tree: {}",
                        entry.path().string());
            continue;
        }
        fs::path out_rel = rel_path;
        if (!filename_template.empty() && !template_uses_dimensions(filename_template)) {
            const std::string formatted = format_output_filename(
                filename_template,
                FilenameTemplateContext{
                    .stem = entry.path().stem().string(),
                    .model = model_name,
                    .scale = scale,
                });
            out_rel = rel_path.parent_path() / (formatted + entry.path().extension().string());
        }
        std::string out_file = (fs::path(output_dir) / out_rel).string();
        tasks.emplace_back(entry.path().string(), out_file);
    }

    if (!tasks.empty()) {
        std::error_code mkdir_ec;
        fs::create_directories(output_dir, mkdir_ec);
        if (mkdir_ec) {
            error = std::format("cannot create output directory {}: {}",
                                output_dir, mkdir_ec.message());
            return std::nullopt;
        }
    }
    return tasks;
}

auto batch_out_dir(const BatchInput& in,
                   const std::string& model_name,
                   const std::string& custom_out_dir)
    -> std::optional<std::filesystem::path> {
    if (in.batch_root.empty()) {
        return std::nullopt;
    }
    const fs::path in_path(in.path);
    const fs::path root_path(in.batch_root);
    const fs::path parent = in_path.parent_path();
    fs::path rel = parent.lexically_relative(root_path);
    if (rel.empty() || rel == "." || *rel.begin() == "..") {
        rel.clear();
    }
    const std::string tag = model_name.empty()
                                ? "upix"
                                : "upix_" + sanitize_model_for_filename(model_name);
    fs::path base = custom_out_dir.empty()
                        ? (root_path / tag)
                        : fs::path(custom_out_dir);
    return rel.empty() ? base : (base / rel);
}

auto compute_batch_output_path(const BatchInput& in,
                               const std::string& model_name,
                               const ProcessingConfig& cfg,
                               const std::string& custom_out_dir,
                               bool overwrite_original,
                               double scale,
                               int width,
                               int height) -> std::filesystem::path {
    const fs::path in_path(in.path);
    if (overwrite_original) {
        return in_path;
    }

    const std::string stem = in_path.stem().empty()
                                 ? std::string("output")
                                 : in_path.stem().string();
    std::string ext;
    const std::string norm_fmt = normalize_output_format(cfg.output_format);
    if (!norm_fmt.empty()) {
        if (norm_fmt == "jpeg") {
            ext = ".jpg";
        } else if (norm_fmt == "tif") {
            ext = ".tiff";
        } else {
            ext = "." + norm_fmt;
        }
    } else {
        std::string raw_ext = in_path.extension().string();
        std::transform(raw_ext.begin(), raw_ext.end(), raw_ext.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        if (raw_ext == ".png" || raw_ext == ".jpg" || raw_ext == ".jpeg" ||
            raw_ext == ".webp" || raw_ext == ".avif" || raw_ext == ".tif" ||
            raw_ext == ".tiff" || raw_ext == ".bmp" || raw_ext == ".gif") {
            ext = raw_ext;
        } else {
            ext = ".png";
        }
    }

    const auto folder_dir = batch_out_dir(in, model_name, custom_out_dir);
    const fs::path target_dir = folder_dir
                                    ? *folder_dir
                                    : (!custom_out_dir.empty()
                                           ? fs::path(custom_out_dir)
                                           : in_path.parent_path());

    if (!cfg.filename_template.empty()) {
        const std::string formatted = format_output_filename(
            cfg.filename_template,
            FilenameTemplateContext{
                .stem = stem,
                .model = model_name,
                .scale = scale,
                .width = width,
                .height = height,
            });
        return target_dir / (formatted + ext);
    }

    if (folder_dir) {
        return target_dir / (stem + ext);
    }
    const std::string suffix = model_name.empty()
                                   ? std::string("upix")
                                   : sanitize_model_for_filename(model_name);
    const std::string filename = stem + "_" + suffix + ext;
    return target_dir / filename;
}

auto backup_original_once(const std::filesystem::path& src,
                          std::string& err) -> bool {
    err.clear();
    std::error_code ec;
    if (!fs::is_regular_file(src, ec) || ec) {
        err = std::format("cannot backup missing original {}: {}",
                          src.string(), ec ? ec.message() : "not a regular file");
        return false;
    }
    const fs::path orig_dir = src.parent_path() / "upix_orig";
    const fs::path dst = orig_dir / src.filename();
    if (fs::exists(dst, ec)) {
        // Backup already present from an earlier run — keep the true original untouched.
        return true;
    }
    fs::create_directories(orig_dir, ec);
    if (ec) {
        err = std::format("cannot create backup directory {}: {}",
                          orig_dir.string(), ec.message());
        return false;
    }
    const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmp = orig_dir / std::format(".{}.{}.tmp", src.filename().string(), tick);
    fs::copy_file(src, tmp, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        std::error_code rm_ec;
        fs::remove(tmp, rm_ec);
        err = std::format("cannot copy original to {}: {}", dst.string(), ec.message());
        return false;
    }
    fs::rename(tmp, dst, ec);
    if (ec) {
        std::error_code rm_ec;
        fs::remove(tmp, rm_ec);
        err = std::format("cannot finalize backup {}: {}", dst.string(), ec.message());
        return false;
    }
    return true;
}

}  // namespace upix
