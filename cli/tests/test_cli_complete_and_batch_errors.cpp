// Unit tests for:
//   1. upix::run_batch typed BatchSetupError classification (NoModelsFound,
//      ModelNotFound, OutputCollision, InvalidConfig).
//   2. Dynamic shell completions (`cmd_complete`) for all constrained options
//      including --bit-depth, --overwrite-policy, --resize-filter, -g/--gpu-id,
//      and `model {list-remote,download} --source`.
//   3. CLI11 schema validation & `--list-gpus [--json]` output contract.

#include "args.hpp"
#include "cli_app.hpp"
#include "cli_option_choices.hpp"
#include "common.hpp"
#include "core/batch.hpp"
#include "utils/image.hpp"
#include "utils/logger.hpp"
#include "utils/sr_marker.hpp"

#include <CLI/CLI.hpp>
#include <yyjson.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::cerr << "CHECK failed at " << __LINE__ << ": " #cond "\n";  \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

auto capture_stdout(const std::function<void()>& fn) -> std::string {
    std::fflush(stdout);
    const fs::path tmp = fs::temp_directory_path() /
        ("upix-stdout-cap-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
         ".txt");
#ifdef _WIN32
    const int saved = ::_dup(1);
    FILE* f = std::fopen(tmp.string().c_str(), "wb");
    if (saved >= 0 && f != nullptr) {
        (void)::_dup2(::_fileno(f), 1);
        std::fclose(f);
        fn();
        std::fflush(stdout);
        (void)::_dup2(saved, 1);
        ::_close(saved);
    }
#else
    const int saved = ::dup(STDOUT_FILENO);
    FILE* f = std::fopen(tmp.string().c_str(), "wb");
    if (saved >= 0 && f != nullptr) {
        (void)::dup2(fileno(f), STDOUT_FILENO);
        std::fclose(f);
        fn();
        std::fflush(stdout);
        (void)::dup2(saved, STDOUT_FILENO);
        ::close(saved);
    }
#endif
    std::ifstream in(tmp, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    std::error_code ec;
    fs::remove(tmp, ec);
    return ss.str();
}

auto split_lines(const std::string& text) -> std::vector<std::string> {
    std::vector<std::string> lines;
    std::istringstream ss(text);
    std::string line;
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
    }
    return lines;
}

auto run_complete_words(std::vector<std::string> words) -> std::vector<std::string> {
    std::vector<char*> argv;
    argv.reserve(words.size());
    for (auto& w : words) {
        argv.push_back(w.data());
    }
    const std::string out = capture_stdout([&] {
        const int rc = cmd_complete(static_cast<int>(argv.size()), argv.data());
        CHECK(rc == 0);
    });
    return split_lines(out);
}

auto extract_candidate_values(const std::vector<std::string>& lines) -> std::vector<std::string> {
    std::vector<std::string> values;
    values.reserve(lines.size());
    for (const auto& line : lines) {
        const auto tab = line.find('\t');
        CHECK(tab != std::string::npos);
        values.push_back(line.substr(0, tab));
    }
    return values;
}

void test_batch_setup_error_classification() {
    const fs::path tmp = fs::temp_directory_path() /
        ("upix-batch-err-test-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const fs::path empty_models = tmp / "empty_models";
    const fs::path populated_models = tmp / "models";
    fs::create_directories(empty_models);
    fs::create_directories(populated_models);

    // Dummy model pair so ModelManager::scan_models finds one model.
    {
        std::ofstream p(populated_models / "DummyModel-x2.param");
        p << "7767517\n0 0\n";
        std::ofstream b(populated_models / "DummyModel-x2.bin", std::ios::binary);
        b << "0000";
    }

    const std::atomic<bool> cancel{false};
    const upix::BatchCallbacks callbacks{};

    // 1. NoModelsFound
    {
        upix::BatchRequest req;
        req.tasks = {{(tmp / "a.png").string(), (tmp / "out" / "a.png").string()}};
        req.models_dir = empty_models.string();
        req.use_gpu = false;
        auto res = upix::run_batch(req, callbacks, cancel);
        CHECK(!res.has_value());
        CHECK(res.error().kind == upix::BatchSetupErrorKind::NoModelsFound);
        CHECK(!res.error().message.empty());
    }

    // 2. ModelNotFound
    {
        upix::BatchRequest req;
        req.tasks = {{(tmp / "a.png").string(), (tmp / "out" / "a.png").string()}};
        req.models_dir = populated_models.string();
        req.model_name = "DoesNotExist-x4";
        req.use_gpu = false;
        auto res = upix::run_batch(req, callbacks, cancel);
        CHECK(!res.has_value());
        CHECK(res.error().kind == upix::BatchSetupErrorKind::ModelNotFound);
    }

    // 3. OutputCollision
    {
        upix::BatchRequest req;
        req.tasks = {
            {(tmp / "a.jpg").string(), (tmp / "out" / "a.jpg").string()},
            {(tmp / "a.png").string(), (tmp / "out" / "a.png").string()},
        };
        req.models_dir = populated_models.string();
        req.model_name = "DummyModel-x2";
        req.config.output_format = "png";
        req.use_gpu = false;
        auto res = upix::run_batch(req, callbacks, cancel);
        CHECK(!res.has_value());
        CHECK(res.error().kind == upix::BatchSetupErrorKind::OutputCollision);
    }

    // 4. InvalidConfig
    {
        upix::BatchRequest req;
        req.tasks = {{(tmp / "a.png").string(), (tmp / "out" / "a.png").string()}};
        req.models_dir = populated_models.string();
        req.model_name = "DummyModel-x2";
        req.config.tile_size = 1;  // below minimum valid tile size
        req.use_gpu = false;
        auto res = upix::run_batch(req, callbacks, cancel);
        CHECK(!res.has_value());
        CHECK(res.error().kind == upix::BatchSetupErrorKind::InvalidConfig);
    }

    std::error_code ec;
    fs::remove_all(tmp, ec);
}

void test_completions() {
    auto expect_exact = [](std::vector<std::string> words, const std::vector<std::string>& expected) {
        const auto lines = run_complete_words(std::move(words));
        const auto vals = extract_candidate_values(lines);
        CHECK(vals == expected);
    };

    expect_exact({"--bit-depth", ""}, {"auto", "8", "16"});
    expect_exact({"--bit-depth", "a"}, {"auto"});
    expect_exact({"--overwrite-policy", ""}, {"overwrite", "skip", "rename"});
    expect_exact({"--resize-filter", ""}, {"lanczos", "lanczos3", "bicubic"});
    expect_exact({"--jpeg-subsampling", ""}, {"420", "422", "444"});
    expect_exact({"--avif-subsampling", ""}, {"420", "444"});
    expect_exact({"model", "download", "--source", ""}, {"hf-mirror", "hf", "github"});
    expect_exact({"model", "list-remote", "--source", ""}, {"hf-mirror", "hf", "github"});

    // --output-format always includes core formats (avif depends on runtime libavif).
    {
        const auto vals = extract_candidate_values(run_complete_words({"--output-format", ""}));
        CHECK(std::ranges::find(vals, "png") != vals.end());
        CHECK(std::ranges::find(vals, "webp") != vals.end());
        CHECK(std::ranges::find(vals, "gif") != vals.end());
    }

    // -g and --gpu-id must always include -1 and auto, and every line must be
    // well-formed "candidate\tdescription" with no leaked engine diagnostics.
    for (const char* flag : {"-g", "--gpu-id"}) {
        const auto lines = run_complete_words({flag, ""});
        const auto vals = extract_candidate_values(lines);
        CHECK(std::ranges::find(vals, "-1") != vals.end());
        CHECK(std::ranges::find(vals, "auto") != vals.end());
        for (const auto& v : vals) {
            const bool valid = (v == "-1" || v == "auto" ||
                                (!v.empty() && std::all_of(v.begin(), v.end(), [](unsigned char c) {
                                     return c >= '0' && c <= '9';
                                 })));
            CHECK(valid);
        }
    }
}

void test_cli_validators_and_list_gpus() {
    // Model --source validator rejects unknown sources.
    {
        auto app = build_app();
        std::vector<std::string> args = {"model", "download", "SomeModel", "--source", "bogus"};
        std::reverse(args.begin(), args.end());
        bool threw = false;
        try {
            app->parse(args);
        } catch (const CLI::ParseError&) {
            threw = true;
        }
        CHECK(threw);
    }

    // Plain-text default for cmd_list_gpus(false) (must run before json mode enables global machine output).
    {
        const std::string plain = capture_stdout([] {
            const int rc = cmd_list_gpus(false);
            CHECK(rc == 0);
        });
        CHECK(!plain.empty());
        CHECK(plain.front() != '{');
    }

    // JSON output for cmd_list_gpus(true).
    {
        const std::string json_out = capture_stdout([] {
            const int rc = cmd_list_gpus(true);
            CHECK(rc == 0);
        });
        const auto lines = split_lines(json_out);
        CHECK(lines.size() == 1);
        yyjson_doc* doc = yyjson_read(lines[0].data(), lines[0].size(), 0);
        CHECK(doc != nullptr);
        if (doc != nullptr) {
            yyjson_val* root = yyjson_doc_get_root(doc);
            yyjson_val* gpus = yyjson_obj_get(root, "gpus");
            CHECK(gpus != nullptr && yyjson_is_arr(gpus));
            yyjson_doc_free(doc);
        }
    }

    // CLI11 parses `--list-gpus --json` cleanly and writes valid JSON to stdout.
    {
        auto app = build_app();
        const std::string json_out = capture_stdout([&] {
            std::vector<std::string> args = {"--json", "--list-gpus"};
            app->parse(args);
        });
        const auto lines = split_lines(json_out);
        CHECK(lines.size() == 1);
        yyjson_doc* doc = yyjson_read(lines[0].data(), lines[0].size(), 0);
        CHECK(doc != nullptr);
        if (doc != nullptr) {
            yyjson_val* root = yyjson_doc_get_root(doc);
            yyjson_val* gpus = yyjson_obj_get(root, "gpus");
            CHECK(gpus != nullptr && yyjson_is_arr(gpus));
            yyjson_doc_free(doc);
        }
    }
}

void test_inline_sr_marker_skip_json() {
    const fs::path tmp = fs::temp_directory_path() /
        ("upix-sr-skip-test-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(tmp);
    const fs::path marked_png = tmp / "already_done.png";
    upix::Image img(4, 4, 3);
    const std::string xmp = upix::sr_marker::build_xmp("DummyModel-x2", 2, 1700000000);
    CHECK(img.save(marked_png, 90, xmp).has_value());

    enable_machine_output();
    args::Process a;
    a.input_path = marked_png.string();
    a.output_path = (tmp / "out.png").string();
    a.model_name = "DummyModel-x2";
    a.use_cpu = true;
    a.no_daemon = true;

    int rc = -1;
    const std::string out = capture_stdout([&] { rc = cmd_process(a); });
    CHECK(rc == 0);
    const auto lines = split_lines(out);
    CHECK(lines.size() == 1);
    if (!lines.empty()) {
        yyjson_doc* doc = yyjson_read(lines[0].data(), lines[0].size(), 0);
        CHECK(doc != nullptr);
        if (doc != nullptr) {
            yyjson_val* root = yyjson_doc_get_root(doc);
            yyjson_val* t = yyjson_obj_get(root, "t");
            yyjson_val* f = yyjson_obj_get(root, "file");
            yyjson_val* r = yyjson_obj_get(root, "reason");
            CHECK(t != nullptr && std::string_view(yyjson_get_str(t)) == "skipped");
            CHECK(f != nullptr && std::string_view(yyjson_get_str(f)) == "already_done.png");
            CHECK(r != nullptr && std::string_view(yyjson_get_str(r)) == "already_upscaled");
            yyjson_doc_free(doc);
        }
    }

    std::error_code ec;
    fs::remove_all(tmp, ec);
}

}  // namespace

int main() {
    upix::Logger::instance().set_output_stderr(true);
    test_batch_setup_error_classification();
    test_completions();
    test_cli_validators_and_list_gpus();
    test_inline_sr_marker_skip_json();
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "test_cli_complete_and_batch_errors: all checks passed\n";
    return 0;
}
