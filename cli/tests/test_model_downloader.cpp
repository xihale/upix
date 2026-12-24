// End-to-end checks for staged model downloads through curl's file:// protocol.
// Run: xmake build test_model_downloader && cli/build/test_model_downloader
#include <atomic>
#include <filesystem>
#include <format>
#include <fstream>
#include <print>
#include <string>
#include <utility>
#include <vector>

#include <openssl/evp.h>
#include <zip.h>

#include "core/model_downloader.hpp"

namespace fs = std::filesystem;
using upix::RemoteModel;
using Entry = std::pair<std::string, std::string>;

static void write_file(const fs::path& p, const std::string& data) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << data;
}

static std::string read_file(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

static std::string sha256_hex(const fs::path& p) {
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr);
    std::string bytes = read_file(p);
    EVP_DigestUpdate(ctx, bytes.data(), bytes.size());
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    EVP_DigestFinal_ex(ctx, digest, &len);
    EVP_MD_CTX_free(ctx);
    std::string hex;
    hex.reserve(len * 2);
    for (unsigned int i = 0; i < len; ++i) hex += std::format("{:02x}", digest[i]);
    return hex;
}

static bool make_zip(const fs::path& path, const std::vector<Entry>& entries) {
    int error = 0;
    const std::string path_str = path.string();
    zip_t* zip = zip_open(path_str.c_str(), ZIP_CREATE | ZIP_TRUNCATE, &error);
    if (!zip) return false;
    for (const auto& [name, data] : entries) {
        zip_source_t* source = zip_source_buffer(zip, data.data(), data.size(), 0);
        if (!source || zip_file_add(zip, name.c_str(), source, ZIP_FL_ENC_UTF_8) < 0) {
            if (source) zip_source_free(source);
            zip_discard(zip);
            return false;
        }
    }
    return zip_close(zip) == 0;
}

static RemoteModel model_for(const std::string& name, const fs::path& zip) {
    return {name, 2, fs::file_size(zip), sha256_hex(zip), "file://" + zip.string()};
}

// This suite builds its zips locally and "downloads" them over file://, which
// is exactly what the production default (UrlPolicy::HttpsOnly) refuses — a
// manifest's url is remote input, so an unfiltered scheme would let a hostile
// repo copy an arbitrary local file into the models dir.
static constexpr upix::UrlPolicy kPolicy =
    upix::UrlPolicy::AllowLocalFileForTests;

static bool no_stage_residue(const fs::path& dir) {
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().filename().string().starts_with(".upix-model-stage-")) return false;
    }
    return true;
}

int main() {
    fs::path tmp = fs::temp_directory_path() / "upix-dl-test";
    fs::remove_all(tmp);
    fs::path models_dir = tmp / "models";
    fs::create_directories(models_dir);

    fs::path valid_zip = tmp / "valid.zip";
    if (!make_zip(valid_zip, {{"foo.param", "param-one"}, {"foo.bin", "bin-one"},
                              {"metadata/readme.txt", "ignored"}})) {
        std::println("valid zip build failed");
        return 1;
    }
    RemoteModel valid = model_for("foo", valid_zip);
    auto first = upix::download_model(valid, models_dir.string(), {}, kPolicy);
    if (!first.ok || read_file(models_dir / "foo.param") != "param-one" ||
        read_file(models_dir / "foo.bin") != "bin-one" || !no_stage_residue(models_dir)) {
        std::println(stderr, "valid install failed: {}", first.message);
        return 1;
    }

    fs::path replacement_zip = tmp / "replacement.zip";
    if (!make_zip(replacement_zip, {{"foo.param", "param-two"}, {"foo.bin", "bin-two"}})) {
        std::println("replacement zip build failed");
        return 1;
    }
    auto replacement = upix::download_model(model_for("foo", replacement_zip),
                                                   models_dir.string(), {}, kPolicy);
    if (!replacement.ok || read_file(models_dir / "foo.param") != "param-two" ||
        read_file(models_dir / "foo.bin") != "bin-two" || !no_stage_residue(models_dir)) {
        std::println("valid replacement failed");
        return 1;
    }

    const std::vector<std::vector<Entry>> invalid_archives = {
        {{"foo.param", "only-param"}},
        {{"foo.param", "p"}, {"other.param", "extra-p"}, {"foo.bin", "b"}},
        {{"other.param", "wrong-name"}, {"foo.bin", "b"}},
        {{"foo.param", "p1"}, {"nested/foo.param", "p2"}, {"foo.bin", "b"}},
        {{"FOO.param", "case-variant"}, {"foo.bin", "b"}},
        {{"foo.PARAM", "case-variant-extension"}, {"foo.bin", "b"}},
    };
    for (std::size_t i = 0; i < invalid_archives.size(); ++i) {
        fs::path invalid_zip = tmp / ("invalid-" + std::to_string(i) + ".zip");
        if (!make_zip(invalid_zip, invalid_archives[i])) {
            std::println("invalid zip build failed");
            return 1;
        }
        auto rejected = upix::download_model(model_for("foo", invalid_zip),
                                                    models_dir.string(), {}, kPolicy);
        if (rejected.ok || read_file(models_dir / "foo.param") != "param-two" ||
            read_file(models_dir / "foo.bin") != "bin-two" || !no_stage_residue(models_dir)) {
            std::println("invalid archive changed installed model or left residue");
            return 1;
        }
    }

    RemoteModel bad_sha = valid;
    bad_sha.sha256 = "deadbeef";
    auto rejected_sha = upix::download_model(bad_sha, models_dir.string(), {}, kPolicy);
    if (rejected_sha.ok || read_file(models_dir / "foo.param") != "param-two" ||
        read_file(models_dir / "foo.bin") != "bin-two" || !no_stage_residue(models_dir)) {
        std::println("bad sha changed installed model or left residue");
        return 1;
    }

    const fs::path outside_param = tmp / "escaped.param";
    const fs::path outside_bin = tmp / "escaped.bin";
    write_file(outside_param, "outside-param");
    write_file(outside_bin, "outside-bin");
    const fs::path path_zip = tmp / "path-name.zip";
    if (!make_zip(path_zip, {{"../escaped.param", "new-param"}, {"../escaped.bin", "new-bin"}})) {
        std::println("path-name zip build failed");
        return 1;
    }
    auto rejected_path = upix::download_model(model_for("../escaped", path_zip),
                                                  models_dir.string(), {}, kPolicy);
    if (rejected_path.ok || read_file(outside_param) != "outside-param" ||
        read_file(outside_bin) != "outside-bin" || !no_stage_residue(models_dir)) {
        std::println("model name escaped installation directory");
        return 1;
    }

    fs::remove(models_dir / "foo.bin");
    fs::create_directories(models_dir / "foo.bin");
    write_file(models_dir / "foo.bin" / "keep.txt", "unrelated contents");
    auto rejected_destination = upix::download_model(
        model_for("foo", replacement_zip), models_dir.string(), {}, kPolicy);
    if (rejected_destination.ok || read_file(models_dir / "foo.param") != "param-two" ||
        read_file(models_dir / "foo.bin" / "keep.txt") != "unrelated contents" ||
        !no_stage_residue(models_dir)) {
        std::println("nonregular destination was changed or left stage residue");
        return 1;
    }

    // Pre-cancelled download aborts immediately without installing or leaving staging residue.
    {
        fs::path cancel_dir = tmp / "models-cancel-pre";
        fs::create_directories(cancel_dir);
        bool progress_called = false;
        auto pre_cancelled = upix::download_model(
            valid, cancel_dir.string(),
            [&](const upix::DownloadProgress&) { progress_called = true; },
            kPolicy,
            []() { return true; });
        if (pre_cancelled.ok || !pre_cancelled.cancelled || progress_called ||
            fs::exists(cancel_dir / "foo.param") || fs::exists(cancel_dir / "foo.bin") ||
            !no_stage_residue(cancel_dir)) {
            std::println(stderr, "pre-cancelled download did not abort cleanly");
            return 1;
        }
    }

    // Mid-transfer cancellation aborts libcurl write callback, sets cancelled=true,
    // preserves untouched destination, and cleans up staging directory.
    {
        fs::path cancel_dir = tmp / "models-cancel-mid";
        fs::create_directories(cancel_dir);
        // Build a large enough payload (>64 KB uncompressed) to span multiple libcurl write chunks.
        std::string big_bin(256 * 1024, '\0');
        for (std::size_t i = 0; i < big_bin.size(); ++i) {
            big_bin[i] = static_cast<char>((i * 31u + 17u) & 0xFFu);
        }
        fs::path big_zip = tmp / "big.zip";
        if (!make_zip(big_zip, {{"bar.param", "param-big"}, {"bar.bin", big_bin}})) {
            std::println(stderr, "big zip build failed");
            return 1;
        }
        std::atomic<bool> cancel_flag{false};
        int progress_calls = 0;
        auto mid_cancelled = upix::download_model(
            model_for("bar", big_zip), cancel_dir.string(),
            [&](const upix::DownloadProgress&) {
                ++progress_calls;
                cancel_flag.store(true, std::memory_order_release);
            },
            kPolicy,
            [&]() { return cancel_flag.load(std::memory_order_acquire); });
        if (mid_cancelled.ok || !mid_cancelled.cancelled || progress_calls < 1 ||
            fs::exists(cancel_dir / "bar.param") || fs::exists(cancel_dir / "bar.bin") ||
            !no_stage_residue(cancel_dir)) {
            std::println(stderr, "mid-transfer cancel failed: ok={} cancelled={} calls={} msg={}",
                         mid_cancelled.ok, mid_cancelled.cancelled, progress_calls, mid_cancelled.message);
            return 1;
        }
    }

    // Verify 3-source contract: parsing, IDs, fallback chains, and manifest_url.
    if (upix::parse_model_source("hf-mirror") != upix::ModelSource::HfMirror ||
        upix::parse_model_source("hf") != upix::ModelSource::HuggingFace ||
        upix::parse_model_source("huggingface") != upix::ModelSource::HuggingFace ||
        upix::parse_model_source("github") != upix::ModelSource::GitHub ||
        upix::parse_model_source("invalid").has_value()) {
        std::println("parse_model_source contract check failed");
        return 1;
    }
    if (upix::model_source_id(upix::ModelSource::HfMirror) != "hf-mirror" ||
        upix::model_source_id(upix::ModelSource::HuggingFace) != "hf" ||
        upix::model_source_id(upix::ModelSource::GitHub) != "github") {
        std::println("model_source_id contract check failed");
        return 1;
    }
    const auto hf_mirror_chain = upix::model_source_chain(upix::ModelSource::HfMirror);
    const auto hf_chain = upix::model_source_chain(upix::ModelSource::HuggingFace);
    const auto gh_chain = upix::model_source_chain(upix::ModelSource::GitHub);
    if (hf_mirror_chain != std::vector<upix::ModelSource>{
            upix::ModelSource::HfMirror, upix::ModelSource::HuggingFace, upix::ModelSource::GitHub} ||
        hf_chain != std::vector<upix::ModelSource>{
            upix::ModelSource::HuggingFace, upix::ModelSource::GitHub} ||
        gh_chain != std::vector<upix::ModelSource>{
            upix::ModelSource::GitHub, upix::ModelSource::HuggingFace}) {
        std::println("model_source_chain ordering check failed");
        return 1;
    }
    if (upix::manifest_url("", upix::ModelSource::HfMirror) !=
            std::string(upix::kHfMirrorBaseUrl) + "/manifest.json" ||
        upix::manifest_url("", upix::ModelSource::HuggingFace) !=
            std::string(upix::kHfBaseUrl) + "/manifest.json" ||
        upix::manifest_url("", upix::ModelSource::GitHub) !=
            std::string(upix::kGithubReleaseBaseUrl) + "/manifest.json" ||
        upix::manifest_url("fork/upix", upix::ModelSource::HfMirror) !=
            "https://github.com/fork/upix/releases/download/models/manifest.json") {
        std::println("manifest_url(repo, source) check failed");
        return 1;
    }

    fs::remove_all(tmp);
    std::println("test_model_downloader: all OK");
    return 0;
}
