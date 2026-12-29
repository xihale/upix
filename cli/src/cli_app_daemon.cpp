// Daemon CLI11 schema: `daemon {start, stop, status}` — the local warm-engine
// daemon. Split out of cli_app.cpp — see cli_app_internal.hpp for the split
// layout.

#include <CLI/CLI.hpp>

#include "args.hpp"
#include "cli_app.hpp"  // cmd_daemon
#include "cli_app_internal.hpp"
#include "common.hpp"  // default_models_dir
#include "core/config.hpp"  // kGpuIdMax

// ── daemon ────────────────────────────────────────────────────────────────
// Flags are shared by start/stop. We register them on each nested
// subcommand (binding the same field twice is fine) so `daemon start --cpu`
// and `daemon stop --socket X` both parse correctly. A bare `daemon` with no
// nested subcommand defaults to `start` (matches the legacy behavior).
static args::Daemon daemon_args;

void add_daemon_command(CLI::App& app) {
    daemon_args.models_dir = default_models_dir();  // env-aware (common.cpp)
    auto* daemon = app.add_subcommand("daemon", "Manage the warm-engine daemon");

    auto add_daemon_flags = [&](CLI::App* s) {
        s->add_option("--model", daemon_args.model_name, "Model name");
        s->add_option("--models-dir", daemon_args.models_dir, "Models directory")
            ->capture_default_str();
        s->add_option("--socket", daemon_args.socket_path, "Unix socket path");
        s->add_option("-g,--gpu-id", daemon_args.gpu_id,
                      "Pin warm daemon to a specific Vulkan GPU index (-1 = auto)")
            ->check(CLI::Range(-1, upix::kGpuIdMax));
        s->add_flag("--cpu", daemon_args.force_cpu, "Force CPU");
        s->add_flag("--fg", daemon_args.foreground, "Run in foreground");
        s->add_option("--idle-timeout,--idle-secs", daemon_args.idle_timeout_s,
                      "Exit after N idle seconds (0 = never)")
            ->check(CLI::Range(0, 86400))->capture_default_str();
    };

    auto* daemon_start = daemon->add_subcommand("start", "Start the daemon (default)");
    add_daemon_flags(daemon_start);
    daemon_start->callback([] { daemon_args.subcommand = "start";
                                g_exit_code = cmd_daemon(daemon_args); });

    auto* daemon_stop = daemon->add_subcommand("stop", "Stop the daemon");
    daemon_stop->add_option("--socket", daemon_args.socket_path, "Unix socket path");
    daemon_stop->add_flag("--json", daemon_args.json,
                          "Emit one JSON document: {stopped}");
    daemon_stop->callback([] { daemon_args.subcommand = "stop";
                               g_exit_code = cmd_daemon(daemon_args); });

    auto* daemon_status = daemon->add_subcommand("status", "Report whether the daemon is running");
    daemon_status->add_option("--socket", daemon_args.socket_path, "Unix socket path");
    daemon_status->add_flag("--json", daemon_args.json,
                            "Emit one JSON document: {running, pid, socket, socketMissing} | {running:false, stale}");
    daemon_status->callback([] { daemon_args.subcommand = "status";
                                 g_exit_code = cmd_daemon(daemon_args); });

    // Bare `daemon` (no nested subcommand) → default to start. Also accept the
    // shared flags directly on `daemon` so `daemon --cpu --fg` works without a verb.
    add_daemon_flags(daemon);
    daemon->callback([] {
        if (daemon_args.subcommand.empty()) {
            daemon_args.subcommand = "start";
            g_exit_code = cmd_daemon(daemon_args);
        }
    });
}
