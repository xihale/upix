// views/settings/internal.hpp — shared layout constants, helpers, and section contracts for Settings.
#pragma once

#include "views/common.hpp"
#include "i18n.hpp"
#include "ui/flex.hpp"

#include "imgui.h"

#include <cstddef>
#include <string>
#include <vector>

namespace upix::views::detail::settings {

inline constexpr float kPagePad = 32.0f;
inline constexpr float kColMax = 640.0f;
inline constexpr float kSectionGap = 24.0f;
inline constexpr float kHeaderGap = 4.0f;
inline constexpr float kRowPadY = 12.0f;
inline constexpr float kRowMinH = 56.0f;
inline constexpr float kCardPadX = 18.0f;
inline constexpr float kCardPadTop = 14.0f;
inline constexpr float kCardPadBottom = 6.0f;
inline constexpr float kCtrlW = 180.0f;
inline constexpr float kSelectH = 34.0f;
inline constexpr float kSectionTitlePx = 15.0f;

struct DiagViewState {
    bool logsExpanded = true;
    float logScroll = 0.0f;
    float logScrollTarget = 0.0f;
    upix::ui::flex::Rect wellLastRect{};
    bool wellLastScrollable = false;
};

struct ScrollCtx {
    float paneY = 0.0f;
    float paneH = 0.0f;
    float maxScroll = 0.0f;
    bool interactive = true;
};

struct TitleSubSlots {
    upix::ui::flex::Container col;
    upix::ui::flex::Slot title;
    upix::ui::flex::Slot sub;
};

struct ControlRowSlots {
    upix::ui::flex::Container row;
    TitleSubSlots text;
    upix::ui::flex::Slot control;
    bool enabled = true;
};

struct SectionSlots {
    upix::ui::flex::Container card;
    upix::ui::flex::Slot header;
    upix::ui::flex::Container list;
};

ImU32 settingsPageBg();
ImU32 settingsCardBg();
ImFont* subFontFor(const UiViewState& ui, ImFont* fallback);

TitleSubSlots addTitleSubCol(upix::ui::flex::Container& parent, ImFont* titleFont, ImFont* subFont,
                             const char* title, const char* sub,
                             upix::ui::flex::Len widthSpec = upix::ui::flex::Grow(1.0f).min(upix::ui::dp(48.0f)));
void drawTitleSub(ImDrawList* dl, ImFont* titleFont, ImFont* subFont, const upix::ui::flex::Layout& fx,
                  const TitleSubSlots& slots, const char* title, const char* sub, bool enabled = true);
ControlRowSlots addControlRow(upix::ui::flex::Container& list, ImFont* titleFont, ImFont* subFont,
                              const char* title, const char* sub,
                              upix::ui::flex::Len ctrlW, upix::ui::flex::Len ctrlH,
                              bool visible = true, bool enabled = true);
SectionSlots addSection(upix::ui::flex::Container& page, ImFont* headFont, const char* label);
void drawSectionCard(ImDrawList* dl, const SectionSlots& sec);
void drawSectionTitle(ImDrawList* dl, ImFont* font, const upix::ui::flex::Layout& fx,
                      const upix::ui::flex::Slot& slot, const char* label);
void drawRowHover(ImDrawList* dl, const upix::ui::flex::Layout& fx, upix::ui::flex::Slot row,
                  const char* idKey, const ScrollCtx& sc, bool enabled = true);
void keepNavFocusInView(const upix::ui::flex::Rect& r, const ScrollCtx& sc);

template <typename T, size_t N>
inline int findOptionIndex(const T (&vals)[N], const T& current, int fallback = 0) {
    for (size_t i = 0; i < N; ++i) {
        if (current == vals[i]) return static_cast<int>(i);
    }
    return fallback;
}

// Engine
struct EngineSection {
    SectionSlots sec;
    ControlRowSlots gpu;
    ControlRowSlots gpu_mode;
    ControlRowSlots gpu_device;
    upix::ui::flex::Slot gpu_detect_btn;
    bool showGpuDetectBtn = false;
    upix::ui::flex::Container gpu_multi_panel;
    upix::ui::flex::Container gpu_multi_head;
    upix::ui::flex::Slot gpu_multi_title;
    upix::ui::flex::Slot gpu_multi_auto_lbl;
    upix::ui::flex::Slot gpu_multi_auto_sw;
    std::vector<upix::ui::flex::Container> gpu_item_rows;
    std::vector<upix::ui::flex::Slot> gpu_item_checks;
    std::vector<upix::ui::flex::Slot> gpu_item_labels;
    std::vector<std::string> gpu_item_texts;
    upix::ui::flex::Slot gpu_multi_footer;
    std::string gpu_multi_footer_text;
    ControlRowSlots tile;
    ControlRowSlots tta;
    ControlRowSlots daemon;
    ControlRowSlots idle;
    std::string daemonSub;
    bool multiGpuHost = false;
    int gpuMode = 0;
};

EngineSection buildEngineSection(upix::ui::flex::Container& page, const UiViewState& ui,
                                 const upix::gui::Snapshot& snap, ImFont* sansMed);
void drawEngineSection(ImDrawList* dl, const upix::ui::flex::Layout& fx, const EngineSection& s,
                       const UiViewState& ui, upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                       ImFont* sansMed, const ScrollCtx& sc);

// Encoding & batch
struct EncodingSection {
    SectionSlots sec;
    ControlRowSlots fmt;
    ControlRowSlots bit_depth;
    ControlRowSlots webp_lossless;
    ControlRowSlots quality;
    ControlRowSlots png_level;
    ControlRowSlots webp_method;
    ControlRowSlots chroma;
    ControlRowSlots speed;
    ControlRowSlots rec;
    ControlRowSlots force;
};

EncodingSection buildEncodingSection(upix::ui::flex::Container& page, const UiViewState& ui,
                                     const upix::gui::Snapshot& snap, ImFont* sansMed);
void drawEncodingSection(ImDrawList* dl, const upix::ui::flex::Layout& fx, const EncodingSection& s,
                         const UiViewState& ui, upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                         ImFont* sansMed, const ScrollCtx& sc);

// Appearance & behavior
struct AppearanceSection {
    SectionSlots sec;
    ControlRowSlots language;
    ControlRowSlots theme;
    ControlRowSlots motion;
};

AppearanceSection buildAppearanceSection(upix::ui::flex::Container& page, const UiViewState& ui,
                                         ImFont* sansMed);
void drawAppearanceSection(ImDrawList* dl, const upix::ui::flex::Layout& fx, const AppearanceSection& s,
                           UiViewState& ui, upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                           ImFont* sansMed, const ScrollCtx& sc);

// Diagnostics
struct DiagnosticsSection {
    SectionSlots sec;
    upix::ui::flex::Container actionRow;
    TitleSubSlots actionText;
    upix::ui::flex::Slot copyBtn;
    upix::ui::flex::Slot openBtn;
    upix::ui::flex::Container logsWrap;
    upix::ui::flex::Container discRow;
    upix::ui::flex::Slot discIcon;
    upix::ui::flex::Slot discLabel;
    upix::ui::flex::Container logWell;
    std::string recentLabel;
    float lineH = 0.0f;
    float boxPadY = 0.0f;
    float totalLogH = 0.0f;
};

DiagnosticsSection buildDiagnosticsSection(upix::ui::flex::Container& page, const UiViewState& ui,
                                           ImFont* sansMed, const DiagViewState& diagState);
void drawDiagnosticsSection(ImDrawList* dl, const upix::ui::flex::Layout& fx,
                            const DiagnosticsSection& s, const UiViewState& ui,
                            upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                            ImFont* sansMed, const ScrollCtx& sc, DiagViewState& diagState);

// Storage & about
struct AboutSection {
    SectionSlots sec;
    upix::ui::flex::Container dirRow;
    TitleSubSlots dirText;
    upix::ui::flex::Slot dirBtn;
    upix::ui::flex::Container dirWell;
    upix::ui::flex::Slot dirIcon;
    upix::ui::flex::Slot dirPath;
    upix::ui::flex::Container aboutRow;
    upix::ui::flex::Slot aboutTitle;
    upix::ui::flex::Slot aboutVer;
    std::string verStr;
};

AboutSection buildAboutSection(upix::ui::flex::Container& page, const UiViewState& ui,
                               const upix::gui::Snapshot& snap, ImFont* sansMed);
void drawAboutSection(ImDrawList* dl, const upix::ui::flex::Layout& fx, const AboutSection& s,
                      const UiViewState& ui, const upix::gui::Snapshot& snap,
                      ImFont* sansMed, const ScrollCtx& sc);

} // namespace upix::views::detail::settings
