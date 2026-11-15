// Completions CLI11 schema: `completions <bash|zsh|fish>`. Split out of
// cli_app.cpp — see cli_app_internal.hpp for the split layout.

#include <CLI/CLI.hpp>

#include "args.hpp"
#include "cli_app.hpp"  // cmd_completions
#include "cli_app_internal.hpp"

// ── completions ──────────────────────────────────────────────────────────
static args::Completions completions_args;

void add_completions_command(CLI::App& app) {
    auto* comp = app.add_subcommand(
        "completions", "Print or install a shell completion script (bash/zsh/fish)");
    comp->add_option("shell", completions_args.shell, "Target shell")
        ->required()
        ->check(CLI::IsMember({"bash", "zsh", "fish"}));
    comp->add_flag("-i,--install", completions_args.install,
                   "Write the script into this shell's user completion directory "
                   "instead of printing it");
    comp->callback([] { g_exit_code = cmd_completions(completions_args); });
}
