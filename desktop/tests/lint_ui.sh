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
#   R4  registry completeness, both directions:
#       (a) every `.name = "X"` row in the '// registry:' table of
#           desktop/tests/test_gui_math_and_motion.cpp must name a public
#           function in desktop/src/ui/controls/ (no drift, no typos);
#       (b) every public `inline` function in desktop/src/ui/controls/ must
#           appear in the matrix test file — as a registry row or in its
#           documented display-only note. Untestable-but-public helpers go on
#           the annotated `r4-exempt:` list below (reason required).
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

# R4(b) exemptions — public controls/ helpers that are not interactive
# components. One `r4-exempt: <name>: <reason>` line each; keep reasons real.
# r4-exempt: asciiUpperCopy: text measure helper
# r4-exempt: busyArc: visual primitive (busy spinner)
# r4-exempt: decodeUtf8: text helper
# r4-exempt: drawIconLabelCentered: draw primitive
# r4-exempt: drawInner: draw primitive
# r4-exempt: drawOuter: draw primitive
# r4-exempt: drawRaisedFace: draw primitive
# r4-exempt: drawRegistrationMarks: draw primitive
# r4-exempt: drawShadow: draw primitive
# r4-exempt: drawText: draw primitive
# r4-exempt: drawTextCentered: draw primitive
# r4-exempt: drawTextCenteredY: draw primitive
# r4-exempt: drawTextPosYCentered: draw primitive
# r4-exempt: drawTrackedText: draw primitive
# r4-exempt: ellipsisText: text measure helper
# r4-exempt: ellipsisTextCentered: text measure helper
# r4-exempt: finish: enum/type helper
# r4-exempt: fitTextEllipsis: text measure helper
# r4-exempt: flatSection: display-only container (no interaction surface)
# r4-exempt: focusRing: draw primitive
# r4-exempt: hairlineRule: visual primitive
# r4-exempt: hHairline: visual primitive
# r4-exempt: hoverWashAlpha: draw primitive constant
# r4-exempt: inputFocusHalo: draw primitive
# r4-exempt: metaChipWidth: text measure helper
# r4-exempt: mouseIn: geometry query primitive
# r4-exempt: numericField: private shared helper for qualityField and dimensionInput
# r4-exempt: parseSceneTags: scene tag parsing helper
# r4-exempt: primaryButton: alias of primaryCta
# r4-exempt: progressSpring: motion helper
# r4-exempt: qualityInput: alias of qualityField
# r4-exempt: recChipWidth: text measure helper
# r4-exempt: salt: id helper
# r4-exempt: scaled: dpi helper
# r4-exempt: selectionSpring: motion helper
# r4-exempt: shade: color helper
# r4-exempt: shadowBlack: color helper
# r4-exempt: shadowWhite: color helper
# r4-exempt: snapSliderFrac: motion helper
# r4-exempt: switchKnob: draw primitive
# r4-exempt: toggleSwitch: alias of toggle
# r4-exempt: vHairline: visual primitive
# r4-exempt: washOverlay: draw primitive
# r4-exempt: withAlpha: color helper
set -euo pipefail
shopt -s nullglob

command -v rg >/dev/null 2>&1 \
    || { echo "test_ui_lint: FAIL (rg not found)"; exit 2; }

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
if [ "$#" -ge 1 ]; then
    ROOT="$(cd "$1" 2>/dev/null && pwd)" \
        || { echo "test_ui_lint: FAIL (root not found: $1)"; exit 2; }
fi
SCOPE="$ROOT/desktop/src"
[ -d "$SCOPE" ] || { echo "test_ui_lint: FAIL (scope missing: $SCOPE)"; exit 2; }
[ -d "$SCOPE/views" ] || { echo "test_ui_lint: FAIL (views dir missing: $SCOPE/views)"; exit 2; }
[ -d "$SCOPE/ui/controls" ] || { echo "test_ui_lint: FAIL (controls dir missing: $SCOPE/ui/controls)"; exit 2; }

CONTROL_HEADERS=("$SCOPE"/ui/controls/*.hpp)
[ "${#CONTROL_HEADERS[@]}" -gt 0 ] \
    || { echo "test_ui_lint: FAIL (no control headers found: $SCOPE/ui/controls/*.hpp)"; exit 2; }

VIOLATIONS=""

# Files whitelisted via '# whitelist:' lines above.
WHITELIST="$(sed -nE 's/^# whitelist:[[:space:]]*([^:]+):.*/\1/p' "${BASH_SOURCE[0]}")"
in_whitelist() {
    local rel="$1"
    [ -n "$WHITELIST" ] && grep -Fxq "$rel" <<<"$WHITELIST"
}

# Run rg and store stdout into the variable named by $1.
# Accepts exit code 0 (matches) or 1 (no matches); exits 2 on rg errors (>=2).
rg_capture() {
    local __out_var="$1"
    shift
    local __out="" __rc=0
    __out="$(rg "$@")" || __rc=$?
    if [ "$__rc" -ge 2 ]; then
        echo "test_ui_lint: FAIL (rg exited with status $__rc)"
        exit 2
    fi
    printf -v "$__out_var" '%s' "$__out"
}

# Run rg -qw and return 0 (match) or 1 (no match); exits 2 on rg errors (>=2).
rg_has_word() {
    local rc=0
    rg -qw "$@" || rc=$?
    if [ "$rc" -ge 2 ]; then
        echo "test_ui_lint: FAIL (rg exited with status $rc)"
        exit 2
    fi
    return "$rc"
}

# report_rule <rule-line> <rg-args...>
# Runs rg via rg_capture and filters out matches under ui/controls/ (the
# contract layer, R1/R2) and whitelisted files. rg -g globs match cwd-relative
# paths, so exclusion is done on the output path here instead — robust from any
# cwd.
report_rule() {
    local rule="$1"
    shift
    local matches="" line path
    rg_capture matches "$@"
    [ -n "$matches" ] || return 0
    while IFS= read -r line; do
        [ -n "$line" ] || continue
        path="${line%%:[0-9]*}"
        case "$path" in *"/ui/controls/"*) continue ;; esac
        if in_whitelist "${path#"$ROOT"/}"; then
            echo "test_ui_lint: skip (whitelisted) ${path#"$ROOT"/}"
            continue
        fi
        VIOLATIONS+="$rule $line"$'\n'
    done <<<"$matches"
}

# R1: cursor decisions live only in the contract layer.
report_rule "R1 (SetMouseCursor outside ui/controls/):" \
    -n --no-heading 'ImGui::SetMouseCursor' "$SCOPE"

# R2: Escape handling lives only in the contract layer.
report_rule "R2 (ImGuiKey_Escape outside ui/controls/):" \
    -n --no-heading 'ImGuiKey_Escape' "$SCOPE"

# R3: no hand-rolled outside-click dismissal in views/ (both statement orders).
R3_PAT='IsMouse(Clicked|Released)\(ImGuiMouseButton_Left\).*!\s*([A-Za-z_][A-Za-z0-9_]*::)*mouseIn\(|!\s*([A-Za-z_][A-Za-z0-9_]*::)*mouseIn\(.*IsMouse(Clicked|Released)\(ImGuiMouseButton_Left\)'
report_rule "R3 (hand-rolled outside-click dismissal in views/):" \
    -n --no-heading "$R3_PAT" "$SCOPE/views"

# R4: registry completeness (see header). Test file and controls headers.
TESTFILE="$ROOT/desktop/tests/test_gui_math_and_motion.cpp"
if [ ! -f "$TESTFILE" ]; then
    VIOLATIONS+="R4 (registry test file missing): $TESTFILE"$'\n'
else
    # (a) every registry row name must exist in controls/ headers.
    r4a_raw=""
    rg_capture r4a_raw -o '\.name = "([A-Za-z0-9_]+)"' -r "\$1" "$TESTFILE"
    if [ -n "$r4a_raw" ]; then
        r4a_names="$(sort -u <<<"$r4a_raw")"
        while IFS= read -r name; do
            [ -n "$name" ] || continue
            if ! rg_has_word "$name" "$SCOPE/ui/controls"; then
                VIOLATIONS+="R4a (registry row not found in ui/controls/): $name"$'\n'
            fi
        done <<<"$r4a_names"
    fi
    # (b) every public inline function in controls/ must appear in the test
    # file (registry row or display-only note), or be r4-exempt with a reason.
    EXEMPT="$(sed -nE 's/^# r4-exempt: ([A-Za-z0-9_]+):.*/\1/p' "${BASH_SOURCE[0]}")"
    for f in "${CONTROL_HEADERS[@]}"; do
        r4b_names=""
        rg_capture r4b_names -o '^\s*inline\s+[A-Za-z_][A-Za-z0-9_:<> ]*?\b([a-z][A-Za-z0-9]*)\s*\(' -r "\$1" "$f"
        [ -n "$r4b_names" ] || continue
        while IFS= read -r name; do
            [ -n "$name" ] || continue
            if [ -n "$EXEMPT" ] && grep -Fxq "$name" <<<"$EXEMPT"; then
                continue
            fi
            if ! rg_has_word "$name" "$TESTFILE"; then
                VIOLATIONS+="R4b (controls/ symbol absent from the matrix test): $name (${f##*/})"$'\n'
            fi
        done <<<"$r4b_names"
    done
fi

if [ -n "$VIOLATIONS" ]; then
    echo "test_ui_lint: FAIL — control-contract violations:"
    printf '%s' "$VIOLATIONS"
    exit 1
fi
echo "test_ui_lint: PASS"
