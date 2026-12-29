// views/workbench/inspector/internal.hpp — shared section contracts for the Workbench Inspector.
#pragma once

#include "views/workbench/internal.hpp"

#include <algorithm>
#include <array>
#include <expected>
#include <string>
#include <string_view>

namespace upix::views::detail {
inline namespace wb {

struct ActiveModelInfo {
    const char* displayShort = nullptr;
    const char* scene = "";
    int scale = 4;
    bool recommended = false;
    bool installed = false;
    bool downloading = false;
    std::string size;
};

struct OutputFormatSpec {
    std::string_view effectiveFmt;
    bool showBitDepth = false;
    bool showPngLevel = false;
    bool showWebpLossless = false;
    bool showWebpMethod = false;
    bool showQuality = false;
    bool showJpegChroma = false;
    bool showAvifChroma = false;
    bool showSpeed = false;
};

ActiveModelInfo inspectActiveModel(const upix::gui::Snapshot& snap);
OutputFormatSpec resolveOutputFormat(const upix::gui::Snapshot& snap,
                                     const upix::gui::InputItem* activeItem);

struct InspectorCtx {
    ImDrawList* dl = nullptr;
    const upix::ui::flex::Layout* fx = nullptr;
    const upix::ui::flex::Rect* scrollViewport = nullptr;
    float maxInspScroll = 0.0f;
    bool mouseOutsideScroll = false;
    bool modal = false;
    bool isRunning = false;
    bool dark = false;

    ImFont* sansFont = nullptr;
    ImFont* mediumFont = nullptr;
    ImFont* monoFont = nullptr;

    float bodyFs = 0.0f;
    float smallFs = 0.0f;
    float labelFs = 0.0f;
    float monoFs = 0.0f;
    float rMd = 0.0f;
    float spSm = 0.0f;
    float spMd = 0.0f;
    float metaChipH = 0.0f;
    float segPad = 0.0f;
    float segHCompact = 0.0f;

    UiViewState* ui = nullptr;
    upix::gui::AppState* app = nullptr;
    const upix::gui::Snapshot* snap = nullptr;
    const upix::gui::InputItem* activeItem = nullptr;
    SDL_Window* window = nullptr;
    DialogBridge* dlgOutDir = nullptr;
    InspectorState* state = nullptr;
    ModelPickerState* pickerState = nullptr;

    void ensureVisibleOnFocus(const upix::ui::flex::Rect& r) const {
        ImGuiIO& io = ImGui::GetIO();
        if ((ImGui::IsItemActive() || (ImGui::IsItemFocused() && io.NavVisible)) && maxInspScroll > 0.0f) {
            if (r.y < scrollViewport->y) {
                state->scrollTarget = std::max(0.0f, state->scrollTarget - (scrollViewport->y - r.y) - spMd);
            } else if (r.bottom() > scrollViewport->bottom()) {
                state->scrollTarget = std::min(
                    maxInspScroll, state->scrollTarget + (r.bottom() - scrollViewport->bottom()) + spMd);
            }
        }
    }
};

struct PresetsSectionSlots {
    const upix::gui::WorkflowPreset* activePreset = nullptr;
    bool presetHasActive = false;
    bool presetIsCustom = false;
    bool presetIsBuiltin = false;
    bool presetCanSave = false;
    bool presetCanReset = false;
    bool presetCanRename = false;
    bool presetCanDelete = false;
    bool showDeleteConfirm = false;
    const char* presetModText = nullptr;
    char presetDelPromptBuf[128] = {};
    const char* presetDelPrompt = "";
    ImVec2 delPromptSz{};
    ImVec2 presetErrSz{};
    float presetActH = 0.0f;

    upix::ui::flex::Slot hdrSlot;
    upix::ui::flex::Slot selSlot;
    upix::ui::flex::Slot actRow;
    upix::ui::flex::Slot saveSlot;
    upix::ui::flex::Slot saveAsSlot;
    upix::ui::flex::Slot resetSlot;
    upix::ui::flex::Slot renameSlot;
    upix::ui::flex::Slot delSlot;
    upix::ui::flex::Slot delConfirmRow;
    upix::ui::flex::Slot delPromptSlot;
    upix::ui::flex::Slot delConfirmBtnSlot;
    upix::ui::flex::Slot delCancelBtnSlot;
    upix::ui::flex::Slot saveAsCol;
    upix::ui::flex::Slot nameInSlot;
    upix::ui::flex::Slot confirmSaveSlot;
    upix::ui::flex::Slot cancelSaveSlot;
    upix::ui::flex::Slot saveAsErrSlot;
    upix::ui::flex::Slot ruleSlot;
};

PresetsSectionSlots buildInspectorPresets(upix::ui::flex::Container& body, const InspectorCtx& ctx);
void drawInspectorPresets(const InspectorCtx& ctx, const PresetsSectionSlots& s);

struct ModelSectionSlots {
    const char* headRight = nullptr;
    char headRightBuf[32] = {};
    char scaleBuf[16] = {};
    char sceneBuf[64] = {};
    upix::ui::ctl::SceneTagList sceneTags{};
    float chipPadX = 0.0f;
    float dlCancelBox = 0.0f;
    float dlBarH = 0.0f;
    ImVec2 nameSz{};

    upix::ui::flex::Slot hdrSlot;
    upix::ui::flex::Slot cancelSlot;
    upix::ui::flex::Slot trigCol;
    upix::ui::flex::Slot nameSlot;
    upix::ui::flex::Slot chevSlot;
    upix::ui::flex::Slot scaleSlot;
    std::array<upix::ui::flex::Slot, upix::ui::ctl::SceneTagList::kMaxTags> sceneSlots{};
    upix::ui::flex::Slot recSlot;
    upix::ui::flex::Slot barSlot;
};

ModelSectionSlots buildInspectorModel(upix::ui::flex::Container& body, const InspectorCtx& ctx,
                                      const ActiveModelInfo& mod);
void drawInspectorModel(const InspectorCtx& ctx, const ActiveModelInfo& mod, const ModelSectionSlots& s);

struct OutputSectionSlots {
    bool sizeModeScale = false;
    bool sizeModeCustom = false;
    bool hasActiveDims = false;
    const char* sizeResLabel = nullptr;
    bool sizeResInvalid = false;
    const char* switchTargetFmt = "gif";
    char animHintBuf[160] = {};
    char animWarnBuf[224] = {};
    char animSwitchBtnBuf[64] = {};

    upix::ui::flex::Slot hdrSlot;
    upix::ui::flex::Slot fmtSegSlot;
    upix::ui::flex::Slot animHintSlot;
    upix::ui::flex::Slot animWarnCard;
    upix::ui::flex::Slot animWarnTxtSlot;
    upix::ui::flex::Slot animWarnBtnSlot;

    upix::ui::flex::Slot sizeLblSlot;
    upix::ui::flex::Slot sizeResSlot;
    upix::ui::flex::Slot sizeModeSegSlot;
    upix::ui::flex::Slot sizeScaleSegSlot;
    upix::ui::flex::Slot sizeCustomCol;
    upix::ui::flex::Slot wLblSlot;
    upix::ui::flex::Slot wInSlot;
    upix::ui::flex::Slot hLblSlot;
    upix::ui::flex::Slot hInSlot;
    upix::ui::flex::Slot lockLblSlot;
    upix::ui::flex::Slot lockSwSlot;
    upix::ui::flex::Slot doubleLblSlot;
    upix::ui::flex::Slot doubleSwSlot;
    upix::ui::flex::Slot ttaLblSlot;
    upix::ui::flex::Slot ttaSwSlot;

    upix::ui::flex::Slot bitDepthGroup;
    upix::ui::flex::Slot bitDepthLblSlot;
    upix::ui::flex::Slot bitDepthSegSlot;
    upix::ui::flex::Slot pngRow;
    upix::ui::flex::Slot pngLblSlot;
    upix::ui::flex::Slot pngSelSlot;
    upix::ui::flex::Slot webpLosslessRow;
    upix::ui::flex::Slot webpLosslessLblSlot;
    upix::ui::flex::Slot webpLosslessSwSlot;
    upix::ui::flex::Slot qGroup;
    upix::ui::flex::Slot qLblSlot;
    upix::ui::flex::Slot qInSlot;
    upix::ui::flex::Slot qSliderSlot;
    upix::ui::flex::Slot webpEffortGroup;
    upix::ui::flex::Slot webpEffortLblSlot;
    upix::ui::flex::Slot webpEffortSegSlot;
    upix::ui::flex::Slot jpegChromaGroup;
    upix::ui::flex::Slot jpegChromaLblSlot;
    upix::ui::flex::Slot jpegChromaSegSlot;
    upix::ui::flex::Slot avifChromaRow;
    upix::ui::flex::Slot avifChromaLblSlot;
    upix::ui::flex::Slot avifChromaSegSlot;
    upix::ui::flex::Slot speedRow;
    upix::ui::flex::Slot speedLblSlot;
    upix::ui::flex::Slot speedSegSlot;
};

OutputSectionSlots buildInspectorOutput(upix::ui::flex::Container& body, const InspectorCtx& ctx,
                                        const OutputFormatSpec& fmtSpec,
                                        bool sizeModeScale, bool sizeModeCustom, bool hasActiveDims,
                                        const char* sizeResLabel, bool sizeResInvalid,
                                        float scrollViewportW);
void drawInspectorOutput(const InspectorCtx& ctx, const ActiveModelInfo& mod,
                         const OutputSectionSlots& s);

struct ExportSectionSlots {
    bool dirLocked = false;
    bool hasCustom = false;
    char outBuf[256] = {};
    const char* outLabel = "";
    ImFont* outFont = nullptr;
    float outFontPx = 0.0f;
    ImVec2 outSz{};

    const char* skipTitle = "";
    const char* ovTitle = "";
    const char* bkTitle = "";
    ImVec2 skipTSz{};
    ImVec2 ovTSz{};
    ImVec2 bkTSz{};

    std::string tmplPreviewText;
    ImVec2 tmplPreviewSz{};

    upix::ui::flex::Slot accRuleSlot;
    upix::ui::flex::Slot dirBox;
    upix::ui::flex::Slot dirIconSlot;
    upix::ui::flex::Slot dirPathSlot;
    upix::ui::flex::Slot dirResetSlot;
    upix::ui::flex::Slot tmplLblSlot;
    upix::ui::flex::Slot tmplInSlot;
    upix::ui::flex::Slot tmplPreviewSlot;
    upix::ui::flex::Slot policyLblSlot;
    upix::ui::flex::Slot policySegSlot;
    upix::ui::flex::Slot skipRow;
    upix::ui::flex::Slot skipTitleSlot;
    upix::ui::flex::Slot skipSwSlot;
    upix::ui::flex::Slot ovRow;
    upix::ui::flex::Slot ovTitleSlot;
    upix::ui::flex::Slot ovSwSlot;
    upix::ui::flex::Slot bkRow;
    upix::ui::flex::Slot bkTitleSlot;
    upix::ui::flex::Slot bkSwSlot;
};

ExportSectionSlots buildInspectorExport(upix::ui::flex::Container& body, const InspectorCtx& ctx,
                                        const ActiveModelInfo& mod, bool sizeModeScale, bool sizeModeCustom,
                                        int previewInW, int previewInH,
                                        const std::expected<upix::ResolvedOutputSize, std::string>& previewResolved);
void drawInspectorExport(const InspectorCtx& ctx, const ExportSectionSlots& s);

} // namespace wb
} // namespace upix::views::detail
