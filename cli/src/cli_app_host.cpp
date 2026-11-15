// Host CLI11 schema: `host {start, info}` — the coordination server phones
// pair with. Split out of cli_app.cpp — see cli_app_internal.hpp for the
// split layout.

#include <CLI/CLI.hpp>

#include "args.hpp"
#include "cli_app.hpp"  // cmd_host
#include "cli_app_internal.hpp"
#include "common.hpp"  // default_models_dir

// ── host ────────────────────────────────────────────────────────────────────
// The coordination server phones pair with (TCP + QR invite). Distinct from
// `daemon`, which is the local warm-engine process `process` delegates to.
static args::Host host_args;

void add_host_command(CLI::App& app) {
    host_args.models_dir = default_models_dir();  // env-aware (common.cpp)
    auto* host = app.add_subcommand("host", "Start or query the coordinator for phones");
    auto add_host_start_flags = [&](CLI::App* s) {
        s->add_option("-p,--port", host_args.port, "Port")->capture_default_str();
        s->add_option("--models-dir", host_args.models_dir, "Models directory")
            ->capture_default_str();
        s->add_flag("--auto-approve", host_args.auto_approve,
                    "Auto-approve all pairing requests without prompting (for automated testing/CI)");
        s->add_flag("--json", host_args.json,
                    "Emit JSON events (card/pairing/task) on stdout; logs to stderr");
    };
    auto* hstart = host->add_subcommand("start", "Start the coordinator (accepts one phone, upscales submitted images)");
    add_host_start_flags(hstart);
    hstart->callback([] { host_args.subcommand = "start";
                          g_exit_code = cmd_host(host_args); });
    auto* hinfo = host->add_subcommand("info", "Print the connection card (IP/QR/key)");
    hinfo->add_option("-p,--port", host_args.port, "Port")->capture_default_str();
    hinfo->add_flag("--json", host_args.json,
                    "Emit one JSON document: {ips, port, fingerprint, qr}");
    hinfo->callback([] { host_args.subcommand = "info";
                         g_exit_code = cmd_host(host_args); });

    // Bare `host` (no nested subcommand) → default to start (same as daemon).
    add_host_start_flags(host);
    host->callback([] {
        if (host_args.subcommand.empty()) {
            host_args.subcommand = "start";
            g_exit_code = cmd_host(host_args);
        }
    });
}
