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
# r4-exempt: cardDivider: visual primitive
# r4-exempt: dangerQuietButton: alias of quietButton (danger variant)
# r4-exempt: decodeUtf8: text helper
# r4-exempt: drawBox: draw primitive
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
# r4-exempt: groupCard: display-only container (no interaction surface)
# r4-exempt: hairlineRule: visual primitive
# r4-exempt: hHairline: visual primitive
# r4-exempt: hoverWash: draw primitive
# r4-exempt: hoverWashAlpha: draw primitive constant
# r4-exempt: iconButton: alias of iconAction
# r4-exempt: inputFocusHalo: draw primitive
# r4-exempt: metaChipWidth: text measure helper
# r4-exempt: mouseIn: geometry query primitive
# r4-exempt: parseSceneTags: scene tag parsing helper
# r4-exempt: primaryButton: alias of primaryCta
# r4-exempt: progressSpring: motion helper
# r4-exempt: qualityInput: alias of qualityField
# r4-exempt: recChipWidth: text measure helper
# r4-exempt: salt: id helper
# r4-exempt: scaled: dpi helper
# r4-exempt: sceneDotColor: color helper
# r4-exempt: segmentedLocked: locked preset of segmented
# r4-exempt: selectionSpring: motion helper
# r4-exempt: shade: color helper
# r4-exempt: shadowBlack: color helper
# r4-exempt: shadowWhite: color helper
# r4-exempt: sliderRow: composite row (slider driven via qualitySlider row)
# r4-exempt: snapSliderFrac: motion helper
# r4-exempt: switchKnob: draw primitive
# r4-exempt: textOpticalMidOffset: text measure helper
# r4-exempt: toggleSwitch: alias of toggle
# r4-exempt: vHairline: visual primitive
# r4-exempt: washOverlay: draw primitive
# r4-exempt: withAlpha: color helper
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

# R4: registry completeness (see header). Test file and controls headers.
TESTFILE="$ROOT/desktop/tests/test_gui_math_and_motion.cpp"
if [ ! -f "$TESTFILE" ]; then
    VIOLATIONS+="R4 (registry test file missing): $TESTFILE"$'\n'
else
    # (a) every registry row name must exist in controls/ headers.
    # (process substitution everywhere: piped while-loops lose VIOLATIONS+=
    # to a subshell — the same trap R1 avoided.)
    while IFS= read -r name; do
        rg -qw "$name" "$SCOPE/ui/controls" \
            || VIOLATIONS+="R4a (registry row not found in ui/controls/): $name"$'\n'
    done < <(rg -o '\.name = "([A-Za-z0-9_]+)"' -r '$1' "$TESTFILE" | sort -u)
    # (b) every public inline function in controls/ must appear in the test
    # file (registry row or display-only note), or be r4-exempt with a reason.
    EXEMPT="$(sed -nE 's/^# r4-exempt: ([A-Za-z0-9_]+):.*/\1/p' "${BASH_SOURCE[0]}")"
    for f in "$SCOPE"/ui/controls/*.hpp; do
        while IFS= read -r name; do
            grep -Fxq "$name" <<<"$EXEMPT" && continue
            rg -qw "$name" "$TESTFILE" \
                || VIOLATIONS+="R4b (controls/ symbol absent from the matrix test): $name (${f##*/})"$'\n'
        done < <(rg -o '^\s*inline\s+[A-Za-z_][A-Za-z0-9_:<> ]*?\b([a-z][A-Za-z0-9]*)\s*\(' -r '$1' "$f")
    done
fi

if [ -n "$VIOLATIONS" ]; then
    echo "test_ui_lint: FAIL — control-contract violations:"
    printf '%s' "$VIOLATIONS"
    exit 1
fi
echo "test_ui_lint: PASS"
