#pragma once

// Internal declarations shared by the split cli_app_* translation units.
//
// cli_app.cpp used to register every subcommand's options, validators, and
// callbacks in a single TU; the schema now lives one group per TU
// (cli_app_<group>.cpp) and cli_app.cpp only assembles the App. The groups
// share nothing beyond these builder declarations and the g_exit_code
// channel (set inside subcommand callbacks, read by main() — see cli_app.hpp).

#include <optional>

namespace CLI { class App; }

// Defined in cli_app.cpp; carries the selected subcommand's exit code.
extern std::optional<int> g_exit_code;

// ── One builder per subcommand group (defined in cli_app_<group>.cpp) ──────
void add_upscale_command(CLI::App& app);
void add_model_command(CLI::App& app);
void add_host_command(CLI::App& app);
void add_daemon_command(CLI::App& app);
void add_completions_command(CLI::App& app);
