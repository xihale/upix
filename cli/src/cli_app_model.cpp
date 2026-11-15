// Model CLI11 schema: `model {list, list-remote, download, import}`. Split
// out of cli_app.cpp — see cli_app_internal.hpp for the split layout.

#include <CLI/CLI.hpp>

#include "args.hpp"
#include "cli_app.hpp"  // cmd_model
#include "cli_app_internal.hpp"
#include "common.hpp"  // default_models_dir

// ── model ───────────────────────────────────────────────────────────────
// One Model instance per nested subcommand so each carries its
// own models_dir/repo. `repo` is bound on the subcommands that hit the
// network (list-remote/download); list/import are purely local.
static args::Model model_list_args;
static args::Model model_remote_args;
static args::Model model_dl_args;
static args::Model model_imp_args;

void add_model_command(CLI::App& app) {
    auto* model = app.add_subcommand("model", "Manage models (list, download, import)");

    model_list_args.models_dir = default_models_dir();  // env-aware (common.cpp)
    auto* mlist = model->add_subcommand("list", "List installed models");
    mlist->add_option("--models-dir", model_list_args.models_dir,
                      "Models directory (default: " + default_models_dir() + ")");
    mlist->add_flag("--names-only", model_list_args.names_only,
                    "Print model names only, one per line (for scripts/completions)");
    mlist->add_flag("--json", model_list_args.json,
                    "Emit one JSON document: {modelsDir, installed:[…]}");
    mlist->callback([] { model_list_args.subcommand = "list";
                         g_exit_code = cmd_model(model_list_args); });

    model_remote_args.models_dir = default_models_dir();  // env-aware (common.cpp)
    auto* mremote = model->add_subcommand("list-remote", "List models in the GitHub release");
    mremote->add_option("--repo", model_remote_args.repo,
                        "GitHub repo owner/name (default: upstream release)");
    mremote->add_flag("--json", model_remote_args.json,
                      "Emit one JSON document: {manifestUrl, remote:[…]}");
    mremote->callback([] { model_remote_args.subcommand = "list-remote";
                           g_exit_code = cmd_model(model_remote_args); });

    model_dl_args.models_dir = default_models_dir();  // env-aware (common.cpp)
    auto* mdl = model->add_subcommand("download", "Download model(s) from the release");
    mdl->add_option("names", model_dl_args.names, "Model name(s), see list-remote")
        ->required();
    mdl->add_option("--models-dir", model_dl_args.models_dir,
                    "Models directory (default: " + default_models_dir() + ")");
    mdl->add_option("--repo", model_dl_args.repo,
                    "GitHub repo owner/name (default: upstream release)");
    mdl->add_flag("--json", model_dl_args.json,
                  "Emit JSON download events: {\"t\":\"download\",name,pct}");
    mdl->callback([] { model_dl_args.subcommand = "download";
                       g_exit_code = cmd_model(model_dl_args); });

    model_imp_args.models_dir = default_models_dir();  // env-aware (common.cpp)
    auto* mimp = model->add_subcommand("import", "Import local .param/.bin files");
    mimp->add_option("files", model_imp_args.files, "Local .param/.bin file path(s)")
        ->required();
    mimp->add_option("--models-dir", model_imp_args.models_dir,
                     "Models directory (default: " + default_models_dir() + ")");
    mimp->add_flag("--json", model_imp_args.json,
                   "Emit one JSON document: {ok, imported:[…] | error}");
    mimp->callback([] { model_imp_args.subcommand = "import";
                        g_exit_code = cmd_model(model_imp_args); });
}
