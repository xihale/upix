#!/usr/bin/env bash
# Architectural conformance lint for the desktop control-library contracts
# (spec: docs/ryugi/specs/2026-11-14-ui-contract-generalization-design.md, ③).
#
# Turns "code bypassing the ctl contracts" into a red test:
#   R1  ImGui::SetMouseCursor may appear ONLY under desktop/src/ui/controls/
#       (cursor requests go through ctl::cursorFor / ctl::hoverCursor).
#   R2  ImGuiKey_Escape may appear ONLY under desktop/src/ui/controls/
#       (views dismiss via ctl::modalDismiss; widget-level Esc semantics
#       inside controls/ are allowed).
#   R3  desktop/src/views/ must not hand-roll outside-click dismissal:
#       IsMouseClicked/IsMouseReleased(ImGuiMouseButton_Left) negated with a
#       mouseIn() call in the same statement — outside clicks go through
#       ctl::modalDismiss. Deliberately line-scoped (one statement) to stay
#       conservative; multi-line shapes are out of scope.
#   R4: registry completeness — lands after the matrix registry merges;
#       parses the '// registry:' table in desktop/tests/test_gui_math_and_motion.cpp
#
# Usage: lint_ui.sh [ROOT]
#   ROOT defaults to this script's repo root. Pass a scratch copy of the tree
#   to self-test the rules: inject a violation there, each rule must fail with
#   a clear message; the untouched copy must PASS.
#
# False positive? Add a whitelist line here instead of weakening the rule:
#   whitelist: <file-relative-to-repo-root>: <reason>
# Whitelisted files are skipped for all rules.
# whitelist:
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
if [ "$#" -ge 1 ]; then
    ROOT="$(cd "$1" 2>/dev/null && pwd)" \
        || { echo "test_ui_lint: FAIL (root not found: $1)"; exit 2; }
fi
SCOPE="$ROOT/desktop/src"
[ -d "$SCOPE" ] || { echo "test_ui_lint: FAIL (scope missing: $SCOPE)"; exit 2; }

VIOLATIONS=""

# Files whitelisted via '# whitelist:' lines above.
in_whitelist() {
    local rel="$1"
    sed -nE 's/^# whitelist:[[:space:]]*([^:]+):.*/\1/p' "${BASH_SOURCE[0]}" \
        | grep -Fxq "$rel"
}

# report_rule <rule-line> <rg output>
# Filters out matches under ui/controls/ (the contract layer, R1/R2) and
# whitelisted files. rg -g globs match cwd-relative paths, so exclusion is
# done on the output path here instead — robust from any cwd.
report_rule() {
    local rule="$1" line path
    while IFS= read -r line; do
        [ -n "$line" ] || continue
        path="${line%%:[0-9]*}"
        case "$path" in *"/ui/controls/"*) continue ;; esac
        if in_whitelist "${path#"$ROOT"/}"; then
            echo "test_ui_lint: skip (whitelisted) ${path#"$ROOT"/}"
            continue
        fi
        VIOLATIONS+="$rule $line"$'\n'
    done
}

# R1: cursor decisions live only in the contract layer.
# (Process substitution, not a pipe: a pipeline would run report_rule in a
# subshell and VIOLATIONS+= would be lost.)
report_rule "R1 (SetMouseCursor outside ui/controls/):" \
    < <(rg -n --no-heading 'ImGui::SetMouseCursor' "$SCOPE")

# R2: Escape handling lives only in the contract layer.
report_rule "R2 (ImGuiKey_Escape outside ui/controls/):" \
    < <(rg -n --no-heading 'ImGuiKey_Escape' "$SCOPE")

# R3: no hand-rolled outside-click dismissal in views/ (both statement orders).
R3_PAT='IsMouse(Clicked|Released)\(ImGuiMouseButton_Left\).*!\s*([A-Za-z_][A-Za-z0-9_]*::)*mouseIn\(|!\s*([A-Za-z_][A-Za-z0-9_]*::)*mouseIn\(.*IsMouse(Clicked|Released)\(ImGuiMouseButton_Left\)'
report_rule "R3 (hand-rolled outside-click dismissal in views/):" \
    < <(rg -n --no-heading "$R3_PAT" "$SCOPE/views")

if [ -n "$VIOLATIONS" ]; then
    echo "test_ui_lint: FAIL — control-contract violations:"
    printf '%s' "$VIOLATIONS"
    exit 1
fi
echo "test_ui_lint: PASS"
