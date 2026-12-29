// `upix __complete WORDS...` — the dynamic shell-completion engine.
//
// Cobra/clap-style protocol: the bash/zsh/fish scripts emitted by
// cmd_completions.cpp are thin adapters that replay the command line being
// completed into this hidden command and print what it returns (one
// "candidate\tdescription" line per candidate). All context logic lives here,
// so the per-shell scripts stay trivial and can never drift:
//
//   - sub-commands and flags come straight from build_app()'s CLI11 tree —
//     an option added in cli_app.cpp completes everywhere automatically;
//   - model names come from ModelManager against the models dir in effect
//     (--models/--models-dir seen on the line wins over $UPIX_MODELS_DIR);
//   - input-file candidates are filtered to the decoders this binary actually
//     ships: png/jpg/jpeg/webp always, avif only when system libavif loads
//     (avif_decode_available()).
//
// main.cpp dispatches argv[1] == "__complete" here before any CLI11 parsing.
// The last WORD is the partial word under the cursor (may be empty). Output is
// stdout lines only; diagnostics must never reach it, so nothing here logs and
// every filesystem/library probe fails silent.
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <print>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#include <CLI/CLI.hpp>

#include "cli_app.hpp"
#include "cli_option_choices.hpp"
#include "common.hpp"  // default_models_dir
#include "core/engine.hpp"
#include "core/model_manager.hpp"
#include "utils/image_avif.hpp"
#include "utils/logger.hpp"

namespace fs = std::filesystem;

namespace {

struct Cand {
    std::string value;
    std::string desc;
};

std::vector<Cand> g_out;

void emit(std::string value, std::string desc = {}) {
    g_out.push_back({std::move(value), std::move(desc)});
}

auto lower(std::string s) -> std::string {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// ── decoder/format knowledge ────────────────────────────────────────────────

// Input extensions this binary can decode. avif joins only when the system
// libavif loads right now — the "还得看情况" case, resolved at TAB time.
auto image_exts() -> const std::set<std::string>& {
    static const std::set<std::string> exts = [] {
        std::set<std::string> s{"png", "jpg", "jpeg", "webp", "tif", "tiff", "bmp", "gif"};
        if (upix::avif_codec::avif_decode_available()) s.insert("avif");
        return s;
    }();
    return exts;
}

void complete_choices(std::span<const cli_options::OptionChoice> choices,
                      std::string_view cur) {
    for (const auto& c : choices) {
        if (cur.empty() || c.value.starts_with(cur)) {
            emit(std::string(c.value), std::string(c.description));
        }
    }
}

void complete_output_formats(std::string_view cur) {
    const bool avif_ok = upix::avif_codec::avif_encode_available();
    for (const auto& c : cli_options::kOutputFormatChoices) {
        if (c.value == "avif" && !avif_ok) continue;
        if (cur.empty() || c.value.starts_with(cur)) {
            emit(std::string(c.value), std::string(c.description));
        }
    }
}

// Temporarily redirect fd 1 (stdout) to /dev/null (or NUL on Windows) so
// Vulkan/ncnn initialization diagnostics can never corrupt completion output.
class ScopedSilenceStdout {
public:
    ScopedSilenceStdout() {
        std::fflush(stdout);
#ifdef _WIN32
        saved_fd_ = ::_dup(1);
        if (saved_fd_ >= 0) {
            const int null_fd = ::_open("NUL", _O_WRONLY);
            if (null_fd >= 0) {
                (void)::_dup2(null_fd, 1);
                ::_close(null_fd);
                silenced_ = true;
            }
        }
#else
        saved_fd_ = ::dup(STDOUT_FILENO);
        if (saved_fd_ >= 0) {
            const int null_fd = ::open("/dev/null", O_WRONLY);
            if (null_fd >= 0) {
                (void)::dup2(null_fd, STDOUT_FILENO);
                ::close(null_fd);
                silenced_ = true;
            }
        }
#endif
    }

    ~ScopedSilenceStdout() {
        if (silenced_) {
            std::fflush(stdout);
#ifdef _WIN32
            (void)::_dup2(saved_fd_, 1);
#else
            (void)::dup2(saved_fd_, STDOUT_FILENO);
#endif
        }
        if (saved_fd_ >= 0) {
#ifdef _WIN32
            ::_close(saved_fd_);
#else
            ::close(saved_fd_);
#endif
        }
    }

    ScopedSilenceStdout(const ScopedSilenceStdout&) = delete;
    ScopedSilenceStdout& operator=(const ScopedSilenceStdout&) = delete;

private:
    int saved_fd_ = -1;
    bool silenced_ = false;
};

void complete_gpu_ids(std::string_view cur) {
    auto emit_if_match = [cur](std::string val, std::string desc) {
        if (cur.empty() || val.starts_with(cur)) {
            emit(std::move(val), std::move(desc));
        }
    };
    emit_if_match("-1", "default auto GPU");
    emit_if_match("auto", "all eligible GPUs");

    std::vector<upix::DeviceCapability> devices;
    try {
        ScopedSilenceStdout silence;
        auto engine = upix::create_ncnn_engine();
        if (engine) {
            devices = engine->list_devices();
        }
    } catch (...) {
        return;
    }

    for (const auto& d : devices) {
        if (d.type == upix::DeviceType::GPU_VULKAN && d.device_index >= 0) {
            emit_if_match(std::to_string(d.device_index), d.name);
        }
    }
}

// ── file enumeration ────────────────────────────────────────────────────────

// Directory entries matching the typed prefix; directories always offered with
// a trailing '/' so paths stay navigable, files filtered by `exts` (null =
// any file). A leading "~" round-trips so home-relative typing keeps working.
void complete_files(const std::string& typed_prefix, const std::set<std::string>* exts,
                    bool dirs_only = false) {
    std::string real = typed_prefix;
    bool tilde = real.starts_with('~');
    if (tilde) {
        const char* home = std::getenv("HOME");
        if (home == nullptr || *home == '\0') return;
        real = std::string(home) + real.substr(1);  // "~/ab" → "$HOME/ab", "~" → "$HOME"
    }

    std::string dir_real, stem;
    const auto slash = real.rfind('/');
    if (slash == std::string::npos) {
        stem = real;
    } else {
        dir_real = real.substr(0, slash + 1);
        stem = real.substr(slash + 1);
    }

    // What to echo back in front of each name: exactly what the user typed,
    // with $HOME mapped back to ~ when applicable.
    std::string shown_dir = dir_real;
    if (tilde && !shown_dir.empty()) {
        const std::string home = std::getenv("HOME");
        if (shown_dir.starts_with(home)) shown_dir = "~" + shown_dir.substr(home.size());
    }

    const fs::path dir = dir_real.empty() ? fs::path(".") : fs::path(dir_real);
    std::error_code ec;
    fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
    if (ec) return;

    std::vector<Cand> hits;
    for (const fs::directory_iterator end; it != end; it.increment(ec)) {
        if (ec) break;
        const fs::path p = it->path();
        const std::string name = p.filename().string();
        ec.clear();
        if (!name.starts_with(stem)) continue;
        if (stem.empty() && !name.empty() && name[0] == '.') continue;  // hide dotfiles
        const bool is_dir = it->is_directory(ec);
        ec.clear();
        if (!is_dir && !dirs_only && exts != nullptr) {
            std::string ext = lower(p.extension().string());  // ".png"
            if (ext.size() < 2 || exts->count(ext.substr(1)) == 0) continue;
        }
        hits.push_back({shown_dir + name + (is_dir ? "/" : ""), ""});
    }

    std::sort(hits.begin(), hits.end(),
              [](const Cand& a, const Cand& b) { return a.value < b.value; });
    for (Cand& c : hits) g_out.push_back(std::move(c));
}

// ── model names ─────────────────────────────────────────────────────────────

// Installed models for -m/--model. Pre-checking the directory keeps
// ModelManager's stdout warning out of the candidate stream.
void complete_models(const std::string& models_dir_override) {
    const fs::path dir = models_dir_override.empty()
                             ? fs::path(default_models_dir())
                             : fs::path(models_dir_override);
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return;
    upix::ModelManager manager(dir);
    auto models = manager.scan_models();
    if (!models.has_value()) return;
    for (const auto& m : *models) {
        emit(m.name, m.scale_factor > 0 ? std::format("{}x", m.scale_factor) : "");
    }
}

// ── CLI11 tree walking ──────────────────────────────────────────────────────

bool opt_is(const CLI::Option* o, std::initializer_list<const char*> longs,
            std::initializer_list<const char*> shorts = {}) {
    if (o == nullptr) return false;
    for (const char* l : longs)
        if (o->check_lname(l)) return true;
    for (const char* s : shorts)
        if (o->check_sname(s)) return true;
    return false;
}

// Flags consume no value token; everything registered via add_option does
// (including ->expected(0,1) optionals like input/output).
bool takes_value(const CLI::Option* o) { return o->get_expected_max() >= 1; }

const CLI::Option* find_option(const CLI::App* node, const std::string& tok) {
    const auto eq = tok.find('=');
    const std::string t = tok.substr(0, eq);
    if (t.starts_with("--") && t.size() > 2) {
        const std::string lname = t.substr(2);
        for (const CLI::Option* o : node->get_options())
            if (o->check_lname(lname)) return o;
    } else if (t.size() >= 2 && t[0] == '-') {
        const std::string sname = t.substr(1);
        for (const CLI::Option* o : node->get_options())
            if (o->check_sname(sname)) return o;
    }
    return nullptr;
}

const CLI::App* find_subcommand(const CLI::App* node, const std::string& name) {
    for (const CLI::App* s :
         node->get_subcommands([](const CLI::App*) { return true; })) {
        if (s->get_name() == name) return s;
    }
    return nullptr;
}

void complete_subcommands(const CLI::App* node, const std::string& cur) {
    for (const CLI::App* s :
         node->get_subcommands([](const CLI::App*) { return true; })) {
        // group("") hides a subcommand from help; keep it out of completions too.
        if (s->get_group().empty() || s->get_name().empty()) continue;
        if (cur.empty() || s->get_name().starts_with(cur)) {
            emit(s->get_name(), s->get_description());
        }
    }
}

void complete_option_names(const CLI::App* node, const std::string& cur) {
    for (const CLI::Option* o : node->get_options()) {
        if (o->get_group().empty()) continue;
        const std::string all = o->get_name(false, true);  // "-i,--input"
        for (size_t start = 0; start < all.size();) {
            const size_t comma = all.find(',', start);
            const std::string name =
                all.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
            if (!name.empty() && name.starts_with('-') && name.starts_with(cur)) {
                emit(name, o->get_description());
            }
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    }
}

// Value completion for the option whose value is being typed.
void complete_option_value(const CLI::Option* o, const std::string& cur,
                           const std::string& models_dir_override) {
    if (opt_is(o, {"model"}, {"m"})) {
        complete_models(models_dir_override);
    } else if (opt_is(o, {"input"}, {"i"})) {
        complete_files(cur, &image_exts());
    } else if (opt_is(o, {"models", "models-dir"})) {
        complete_files(cur, nullptr, /*dirs_only=*/true);
    } else if (opt_is(o, {"output-format"})) {
        complete_output_formats(cur);
    } else if (opt_is(o, {"jpeg-subsampling"})) {
        complete_choices(cli_options::kJpegSubsamplingChoices, cur);
    } else if (opt_is(o, {"avif-subsampling"})) {
        complete_choices(cli_options::kAvifSubsamplingChoices, cur);
    } else if (opt_is(o, {"bit-depth"})) {
        complete_choices(cli_options::kBitDepthChoices, cur);
    } else if (opt_is(o, {"overwrite-policy"})) {
        complete_choices(cli_options::kOverwritePolicyChoices, cur);
    } else if (opt_is(o, {"resize-filter"})) {
        complete_choices(cli_options::kResizeFilterChoices, cur);
    } else if (opt_is(o, {"source"})) {
        complete_choices(cli_options::kModelSourceChoices, cur);
    } else if (opt_is(o, {"gpu-id"}, {"g"})) {
        complete_gpu_ids(cur);
    } else if (opt_is(o, {"output", "out", "config", "socket"}, {"o"})) {
        complete_files(cur, nullptr);  // plain paths: let every entry through
    }
    // Free-form values (ports, tile sizes, durations, repo, …): no candidates.
}

int cmd_complete_impl(int argc, char* argv[]) {
    g_out.clear();
    upix::Logger::instance().set_output_stderr(true);
    std::vector<std::string> words(argv, argv + argc);
    const std::string cur = words.empty() ? std::string{} : words.back();
    if (!words.empty()) words.pop_back();

    auto app_holder = build_app();
    const CLI::App* root = app_holder.get();

    const CLI::App* node = root;          // deepest subcommand reached
    const CLI::App* parent = nullptr;     // one level up (for model import/download)
    const CLI::Option* pending = nullptr; // option awaiting its value
    int positionals = 0;                  // positional words at the current node
    bool only_positional = false;         // seen "--"
    std::string models_dir_override;

    for (const std::string& tok : words) {
        if (pending != nullptr) {
            if (opt_is(pending, {"models", "models-dir"}) && !tok.empty()) {
                models_dir_override = tok;
            }
            pending = nullptr;
            continue;
        }
        if (!only_positional && tok == "--") {
            only_positional = true;
            continue;
        }
        if (!only_positional && tok.size() >= 2 && tok[0] == '-') {
            const CLI::Option* o = find_option(node, tok);
            if (o != nullptr && takes_value(o)) {
                const auto eq = tok.find('=');
                if (eq == std::string::npos) {
                    pending = o;  // bare "--x": value is the next word
                } else if (opt_is(o, {"models", "models-dir"})) {
                    models_dir_override = tok.substr(eq + 1);  // inline "--x=v"
                }
            }
            continue;
        }
        if (const CLI::App* sub = find_subcommand(node, tok)) {
            parent = node;
            node = sub;
            positionals = 0;
        } else {
            ++positionals;
        }
    }

    if (pending != nullptr) {
        complete_option_value(pending, cur, models_dir_override);
    } else if (!only_positional && !cur.empty() && cur[0] == '-') {
        complete_option_names(node, cur);
    } else if (node == root) {
        if (positionals == 0) {
            // Root, first word: sub-command or input image (`upix img.png`
            // upscales directly).
            complete_subcommands(root, cur);
            complete_files(cur, &image_exts());
        } else {
            complete_files(cur, nullptr);  // later root positionals: output path
        }
    } else if (node->get_name() == "completions") {
        if (positionals == 0) {
            emit("bash"); emit("zsh"); emit("fish");
        }
    } else if (node->get_name() == "import" && parent != nullptr &&
               parent->get_name() == "model") {
        static const std::set<std::string> ncnn_exts{"param", "bin"};
        complete_files(cur, &ncnn_exts);
    } else if (positionals == 0) {
        // Nested verb slots: model/host/daemon sub-subcommands.
        complete_subcommands(node, cur);
    }
    // Everything else (daemon/host verbs, `model download`'s remote
    // catalog): no candidates rather than misleading ones.

    for (const Cand& c : g_out) {
        std::println("{}\t{}", c.value, c.desc);
    }
    return 0;
}

}  // namespace

int cmd_complete(int argc, char* argv[]) {
    try {
        return cmd_complete_impl(argc, argv);
    } catch (...) {
        return 0;  // a completion query must never surface an error
    }
}
