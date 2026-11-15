// upix-cli CLI11 schema glue: App construction, version flag, and footer.
// Each subcommand group registers its own options, validators, and callback
// from a builder in cli_app_<group>.cpp (see cli_app_internal.hpp), so the
// option graph compiles as several small TUs instead of one fat one.
//
// Callbacks are std::function<void()> in CLI11, so the cmd_* exit code is
// stashed in g_exit_code and main() reads it after CLI11_PARSE. CLI11 itself
// returns 0/non-zero from parse() for usage errors; g_exit_code covers the
// subcommand-business-logic exit code on successful parse.
#include "cli_app.hpp"

#include <CLI/CLI.hpp>
#include <optional>

#include "cli_app_internal.hpp"

// Injected by the build (-DUPIX_VERSION=...); xmake.lua's set_version()
// is the single source of truth. "dev" covers direct compiler invocations.
#ifndef UPIX_VERSION
#define UPIX_VERSION "dev"
#endif

// Set by a subcommand callback; read by main(). std::nullopt means "no
// subcommand ran" (e.g. bare --help, or no verb given).
std::optional<int> g_exit_code;

auto build_app() -> std::unique_ptr<CLI::App> {
    auto app = std::make_unique<CLI::App>(
        "Upix - Distributed Image Super-Resolution", "upix");

    app->set_version_flag("--version,-V", UPIX_VERSION);

    // One builder per subcommand group (cli_app_<group>.cpp).
    add_upscale_command(*app);
    add_model_command(*app);
    add_host_command(*app);
    add_daemon_command(*app);
    add_completions_command(*app);

    app->footer(
        "Environment:\n"
        "  UPIX_LOG_LEVEL   debug|info|warn|error (default: info)\n"
        "  UPIX_PROGRESS    =1 per-tile log lines; =json JSON events on stdout\n"
        "  UPIX_MODELS_DIR  default model directory\n"
        "  NO_COLOR         non-empty disables color output");

    return app;
}
