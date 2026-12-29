#include "views/common.hpp"
#include "i18n.hpp"
#include "views/models/grouping.hpp"
#include "views/models/model_row.hpp"

#include "ui/flex.hpp"

#include "imgui.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <format>
#include <string>
#include <unordered_set>
#include <vector>

namespace upix::views {
namespace {

constexpr float kPagePad = upix::ui::geist::space::XXXL;
constexpr float kColMax = 820.0f;

float gScroll = 0.0f;
float gScrollTarget = 0.0f;
float gContentH = 0.0f;
std::string gDismissedBannerStatus;
std::string gDismissedRemoteError;
bool gOptionsOpen = false;

struct EmptyStateSlots {
    upix::ui::flex::Slot icon;
    upix::ui::flex::Slot title;
    upix::ui::flex::Slot button;
};

struct CatalogErrorCardSlots {
    upix::ui::flex::Container card;
    upix::ui::flex::Slot icon;
    upix::ui::flex::Slot title;
    upix::ui::flex::Slot detail;
    upix::ui::flex::Slot sourceSeg;
    upix::ui::flex::Slot retryBtn;
    upix::ui::flex::Slot importBtn;
};

CatalogErrorCardSlots addCatalogErrorCard(upix::ui::flex::Container& parent, ImFont* sans, ImFont* sansMed,
                                          float colW, float sourceSegW, const char* errorMsg, bool visible) {
    using namespace upix::ui;
    using upix::i18n::Key;
    using upix::i18n::tr;

    const float bodyFs = dp(geist::type::BODY);
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float snappedSmallFs = snapFontPx(smallFs);
    const float cardW = std::min(dp(460.0f), colW);
    const float padX = dp(28.0f);
    const float padY = dp(28.0f);
    const float innerW = std::max(dp(160.0f), cardW - padX * 2.0f);

    const char* titleStr = tr(Key::ModelsCatalogErrTitle);
    const char* detailStr = (errorMsg && errorMsg[0]) ? errorMsg : "";
    const char* retryStr = tr(Key::ModelsRetry);
    const char* importStr = tr(Key::ModelsImportLocal);

    const ImVec2 titleSz = calcText(sansMed, bodyFs, titleStr);
    const ImVec2 detailSz = (sans && detailStr[0])
        ? sans->CalcTextSizeA(snappedSmallFs, FLT_MAX, innerW, detailStr)
        : ImVec2(0.0f, 0.0f);
    const float btnH = std::max(dp(34.0f), std::ceil(calcText(sansMed, smallFs, retryStr).y) + dp(14.0f));
    const float retryW = std::max(dp(84.0f), std::ceil(calcText(sansMed, smallFs, retryStr).x) + dp(32.0f));
    const float importW = std::max(dp(120.0f), std::ceil(calcText(sansMed, smallFs, importStr).x) + dp(28.0f));
    const float segW = std::min(innerW, sourceSegW);
    const float segH = dp(ctl::geom::SEG_H_COMPACT);

    auto wrap = parent.col({
        .padding = flex::Edges::xy(0.0f, dp(geist::space::XXL)),
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
        .width = flex::Fixed(colW),
        .visible = visible,
    });
    auto card = wrap.col({
        .padding = flex::Edges::xy(padX, padY),
        .gap = dp(geist::space::SM),
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
        .width = flex::Fixed(cardW),
    });
    const auto iconSlot = card.slot(flex::Fixed(dp(40.0f)), flex::Fixed(dp(40.0f)),
                                    flex::AlignSelf::Center,
                                    flex::Edges::only(0.0f, 0.0f, 0.0f, dp(geist::space::XS)));
    const auto titleSlot = card.slot(flex::Fixed(innerW), flex::Fixed(std::ceil(titleSz.y) + dp(2.0f)));
    const auto detailSlot = card.slot(flex::Fixed(innerW),
                                      flex::Fixed(detailStr[0] ? (std::ceil(detailSz.y) + dp(2.0f)) : 0.0f),
                                      flex::AlignSelf::Center,
                                      flex::Edges::only(0.0f, 0.0f, 0.0f, dp(geist::space::SM)),
                                      detailStr[0] != '\0');
    const auto sourceSegSlot = card.slot(flex::Fixed(segW), flex::Fixed(segH),
                                         flex::AlignSelf::Center,
                                         flex::Edges::only(0.0f, 0.0f, 0.0f, dp(geist::space::SM)));
    auto btnRow = card.row({
        .gap = dp(geist::space::SM),
        .rowGap = dp(geist::space::SM),
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
        .wrap = flex::Wrap::Wrap,
        .width = flex::Fixed(innerW),
    });
    const auto retrySlot = btnRow.slot(flex::Fixed(retryW), flex::Fixed(btnH));
    const auto importSlot = btnRow.slot(flex::Fixed(importW), flex::Fixed(btnH));

    return {card, iconSlot, titleSlot, detailSlot, sourceSegSlot, retrySlot, importSlot};
}

EmptyStateSlots addEmptyState(upix::ui::flex::Container& parent, ImFont* sans, ImFont* sansMed,
                              float colW, const char* title, bool withClearFilter, bool visible) {
    using namespace upix::ui;
    const ImVec2 tsz = calcText(sansMed, dp(geist::type::BODY), title);
    const ImVec2 bsz = calcText(sans, dp(geist::type::BODY_SMALL), upix::i18n::tr(upix::i18n::Key::ModelsClearFilters));
    const float btnW = std::ceil(bsz.x) + dp(28.0f);
    const float btnH = std::max(dp(32.0f), std::ceil(bsz.y) + dp(14.0f));

    auto box = parent.col({
        .padding = flex::Edges::xy(dp(geist::space::LG), dp(geist::space::XXXL)),
        .gap = dp(geist::space::SM),
        .justify = flex::Justify::Center,
        .align = flex::Align::Center,
        .width = flex::Fixed(colW),
        .visible = visible,
    });
    const auto iconSlot = box.slot(flex::Fixed(dp(20.0f)), flex::Fixed(dp(20.0f)));
    const auto titleSlot = box.slot(flex::Auto(std::ceil(tsz.x) + dp(4.0f)),
                                    flex::Fixed(std::ceil(tsz.y) + dp(2.0f)));
    const auto btnSlot = box.slot(flex::Fixed(btnW), flex::Fixed(btnH), flex::AlignSelf::Center,
                                  flex::Edges::only(0.0f, dp(geist::space::XS), 0.0f, 0.0f), withClearFilter);
    return {iconSlot, titleSlot, btnSlot};
}

bool drawEmptyState(ImDrawList* dl, const upix::ui::flex::Layout& fx, const EmptyStateSlots& slots,
                    ImFont* sans, ImFont* sansMed, ImGuiID btnId,
                    const char* title, bool withClearFilter) {
    using namespace upix::ui;
    const auto& t = geist::tokens();
    drawIcon(dl, "layers", fx.rect(slots.icon).center(), dp(18.0f), t.mute);
    drawTextCentered(dl, sansMed, dp(geist::type::BODY), fx.p0(slots.title), fx.p1(slots.title), t.ink, title);
    if (withClearFilter && fx.isVisible(slots.button)) {
        return ctl::secondaryButton(dl, btnId, upix::i18n::tr(upix::i18n::Key::ModelsClearFilters),
                                    sans, fx.p0(slots.button), fx.p1(slots.button));
    }
    return false;
}

struct GroupSlots {
    upix::ui::flex::Slot head;
    std::vector<upix::ui::flex::Slot> rows;
};

} // namespace

void renderModelsPage(ImDrawList* /*dl*/, ImVec2 winSize, UiViewState& ui,
                      upix::gui::AppState& app, const upix::gui::Snapshot& snap,
                      SDL_Window* window, DialogBridge* dlgImport) {
    using namespace upix::ui;
    using namespace upix::views::models_detail;
    const auto& t = geist::tokens();
    ImFont* sans = ui.fontSans;
    ImFont* sansMed = ui.fontSansMedium ? ui.fontSansMedium : ui.fontSans;
    ImFont* mono = ui.fontMono;

    const float bodyFs = dp(geist::type::BODY);
    const float smallFs = dp(geist::type::BODY_SMALL);
    const float labelFs = dp(geist::type::LABEL);
    const float monoFs = dp(geist::type::MONO);
    const float pageTitleFs = dp(geist::type::PAGE_TITLE);
    const float rMd = dp(geist::radius::MD);
    const float rLg = dp(geist::radius::LG);
    const float spSm = dp(geist::space::SM);
    const float spMd = dp(geist::space::MD);
    const float spLg = dp(geist::space::LG);

    const float paneX = 0.0f;
    const float paneY = dp(kTopbarH);
    const float paneW = std::max(0.0f, winSize.x);
    const float paneH = std::max(0.0f, winSize.y - paneY);

    const bool narrow = (paneW <= dp(860.0f));
    const float padX = narrow ? dp(16.0f) : dp(24.0f);
    const float topPad = dp(kPagePad);
    const float bottomPad = narrow ? dp(48.0f) : dp(64.0f);
    const float secGap = narrow ? dp(20.0f) : dp(geist::space::XXL);
    const float colW = std::min(dp(kColMax), std::max(dp(280.0f), paneW - padX * 2.0f));
    const float rowOutset = std::min(dp(12.0f), padX * 0.5f);
    const float pageW = colW + rowOutset * 2.0f;
    const float pageX = snapPx(paneX + (paneW - pageW) * 0.5f);

    ImGui::SetCursorScreenPos(ImVec2(paneX, paneY));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::BeginChild("##models_pane", ImVec2(paneW, paneH), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImGui::SetScrollY(0.0f);
    ImDrawList* cdl = ImGui::GetWindowDrawList();
    cdl->AddRectFilled(ImVec2(paneX, paneY), winSize, t.bg);

    const ImGuiIO& io = ImGui::GetIO();
    const bool modal = !snap.host.pending_device.empty();
    const bool overPage = !modal && !gOptionsOpen &&
                          io.MousePos.x >= paneX && io.MousePos.x < winSize.x &&
                          io.MousePos.y >= paneY && io.MousePos.y < winSize.y;
    const float maxScroll = std::max(0.0f, gContentH - paneH);
    if (overPage && io.MouseWheel != 0.0f) {
        gScrollTarget -= io.MouseWheel * dp(48.0f);
    }
    gScrollTarget = std::clamp(gScrollTarget, 0.0f, maxScroll);
    gScroll = std::clamp(motion::smoothScroll(ImGui::GetID("models.scroll"), gScrollTarget), 0.0f, maxScroll);

    // Prepare filter tabs, banner state, and grouped models before unified flex solve.

    using upix::i18n::Key;
    using upix::i18n::tr;
    const ImVec2 titleSz = calcText(sansMed, pageTitleFs, tr(Key::ModelsTitle));
    const float hdrBtnH = std::max(dp(34.0f), std::ceil(calcText(sansMed, bodyFs, tr(Key::ModelsImport)).y) + dp(14.0f));
    const float importW = std::ceil(calcText(sansMed, bodyFs, tr(Key::ModelsImport)).x) + dp(22.0f);

    static constexpr const char* kSourceLabels[3] = {"HF-Mirror", "Hugging Face", "GitHub"};
    static constexpr const char* kSourceValues[3] = {"hf-mirror", "hf", "github"};
    int sourceIdx = 0;
    for (int i = 0; i < 3; ++i) {
        if (snap.model_source == kSourceValues[i]) {
            sourceIdx = i;
            break;
        }
    }
    const char* activeSourceLabel = kSourceLabels[sourceIdx];
    const float optsW = std::ceil(calcText(mono, smallFs, activeSourceLabel).x) + dp(38.0f);
    float maxSrcLblW = 0.0f;
    for (int i = 0; i < 3; ++i) {
        maxSrcLblW = std::max(maxSrcLblW, calcText(sans, labelFs, kSourceLabels[i]).x);
    }
    const float sourceSegW = std::max(dp(48.0f), std::ceil(maxSrcLblW + dp(24.0f))) * 3.0f + dp(ctl::geom::SEG_PAD) * 2.0f;
    const ImVec2 srcLblSz = calcText(sansMed, smallFs, tr(Key::ModelsSourceLabel));

    const char* kTabLabels[6] = {
        tr(Key::SceneAll),
        tr(Key::ModelsFilterPick),
        tr(Key::SceneAnime),
        tr(Key::ScenePhoto),
        tr(Key::SceneGeneral),
        tr(Key::SceneRestore),
    };
    static const char* const kTabValues[6] = {"all", "rec", "anime", "photo", "general", "restore"};
    int tabIdx = 0;
    for (int i = 0; i < 6; ++i) {
        if (ui.modelsSceneFilter == kTabValues[i]) {
            tabIdx = i;
            break;
        }
    }
    const float tabGap = dp(geist::space::XL);
    float tabsNeedW = 0.0f;
    for (int i = 0; i < 6; ++i) {
        tabsNeedW += std::ceil(calcText(sansMed, bodyFs, kTabLabels[i]).x) + dp(4.0f);
    }
    tabsNeedW += tabGap * 5.0f;
    const float toolbarH = std::max(dp(36.0f), std::ceil(calcText(sansMed, bodyFs, kTabLabels[0]).y) + dp(16.0f));
    const float searchW = std::max(dp(220.0f), std::ceil(calcText(sans, bodyFs, tr(Key::ModelsSearchHint)).x) + dp(64.0f));
    const bool singleRow = (colW >= tabsNeedW + searchW + spLg);

    const std::string qLower = toLowerTrimmed(ui.modelsSearch);
    const bool hasFilter = !qLower.empty() || (ui.modelsSceneFilter != "all" && !ui.modelsSceneFilter.empty());
    static std::vector<MergedModelGroup> gCachedGroups;
    static std::uint64_t gCachedModelsSeq = UINT64_MAX;
    static std::string gCachedFilter;
    static std::string gCachedQuery;
    static upix::i18n::Locale gCachedLocale = upix::i18n::Locale::En;
    static bool gHasGroupsCache = false;
    const auto curLocale = upix::i18n::current_locale();
    if (!gHasGroupsCache || gCachedModelsSeq != snap.models_seq ||
        gCachedFilter != ui.modelsSceneFilter || gCachedQuery != qLower ||
        gCachedLocale != curLocale) {
        gCachedGroups = buildUnifiedFilteredGroups(snap, ui.modelsSceneFilter, qLower);
        gCachedModelsSeq = snap.models_seq;
        gCachedFilter = ui.modelsSceneFilter;
        gCachedQuery = qLower;
        gCachedLocale = curLocale;
        gHasGroupsCache = true;
    }
    const auto& groups = gCachedGroups;

    const bool hasDownload = !snap.downloading.empty();
    const bool hasStatus = !snap.models_status.empty() && snap.models_status != gDismissedBannerStatus;
    if (snap.models_status.empty()) gDismissedBannerStatus.clear();
    const bool showBanner = hasDownload || hasStatus;

    if (snap.remote_error.empty()) gDismissedRemoteError.clear();
    const bool showCatalogErrorCard = groups.empty() && !snap.remote_error.empty() &&
                                      (!hasFilter || snap.installed.empty());
    const bool showCatalogErrorBanner = !showCatalogErrorCard && !snap.remote_error.empty() &&
                                        snap.remote_error != gDismissedRemoteError;

    const std::string bannerMsg =
        hasDownload ? (snap.download_cancelling ? upix::i18n::fmt(Key::ModelsDownloadCancellingFmt, snap.downloading)
                                                : upix::i18n::fmt(Key::ModelsDownloadingBanner, snap.downloading))
                    : snap.models_status;
    const ImVec2 msz = showBanner ? calcText(sans, smallFs, bannerMsg.c_str()) : ImVec2(0.0f, 0.0f);
    const std::string pctStr = hasDownload
        ? std::format("{}%", std::clamp(snap.download_pct, 0, 100))
        : std::string();
    const ImVec2 psz = (showBanner && hasDownload) ? calcText(mono, monoFs, pctStr.c_str()) : ImVec2(0.0f, 0.0f);
    const float pctW = (showBanner && hasDownload) ? (std::ceil(calcText(mono, monoFs, "100%").x) + dp(2.0f)) : 0.0f;

    const std::string errBannerText = showCatalogErrorBanner
        ? std::format("{} · {}", tr(Key::ModelsCatalogErrBannerTitle), snap.remote_error)
        : std::string();
    const ImVec2 errBannerMsgSz = showCatalogErrorBanner ? calcText(sans, smallFs, errBannerText.c_str()) : ImVec2(0.0f, 0.0f);
    const float errBannerBtnH = std::max(dp(28.0f), std::ceil(calcText(sansMed, labelFs, tr(Key::ModelsRetry)).y) + dp(10.0f));
    const float errRetryBtnW = std::max(dp(64.0f), std::ceil(calcText(sansMed, labelFs, tr(Key::ModelsRetry)).x) + dp(22.0f));
    const float errSourceBtnW = std::max(dp(96.0f), std::ceil(calcText(sansMed, labelFs, tr(Key::ModelsSwitchSource)).x) + dp(22.0f));
    const float errBannerH = std::max(dp(44.0f), std::ceil(std::max(errBannerMsgSz.y, errBannerBtnH)) + dp(14.0f));

    const char* emptyTitle = tr(hasFilter ? Key::ModelsEmptyFiltered : Key::ModelsEmptyCatalog);
    const char* cancelLabel = tr(snap.download_cancelling ? Key::ModelsCancelling : Key::ModelsCancel);
    const float cancelBtnH = std::max(dp(28.0f), std::ceil(calcText(sansMed, labelFs, cancelLabel).y) + dp(10.0f));
    const float cancelBtnW = std::max(dp(64.0f), std::ceil(calcText(sansMed, labelFs, cancelLabel).x) + dp(22.0f));
    const float closeSz = dp(28.0f);
    const float bannerH = std::max(dp(40.0f), std::ceil(std::max({msz.y, psz.y, hasDownload ? cancelBtnH : closeSz})) + dp(16.0f));

    // Pass 1: Build ONE unified page flex tree.
    static flex::Context pageCtx;
    flex::Layout pageFx(pageCtx);
    auto page = pageFx.col({
        .gap = secGap,
        .align = flex::Align::Center,
        .width = flex::Fixed(pageW),
    });

    // 1. Page Header
    auto hdr = page.row({
        .gap = spLg,
        .rowGap = spMd,
        .justify = flex::Justify::SpaceBetween,
        .align = flex::Align::Center,
        .wrap = flex::Wrap::Wrap,
        .width = flex::Fixed(colW),
    });
    auto titles = hdr.col({
        .gap = dp(4.0f),
        .width = flex::Flex(dp(260.0f), 1.0f, 1.0f).min(dp(200.0f)),
    });
    const auto titleSlot = titles.slot(flex::Grow(1.0f), flex::Fixed(titleSz.y));

    auto actions = hdr.row({.gap = spSm, .align = flex::Align::Center, .wrap = flex::Wrap::Wrap});
    const auto impSlot = actions.slot(flex::Fixed(importW), flex::Fixed(hdrBtnH));
    const auto optsSlot = actions.slot(flex::Fixed(optsW), flex::Fixed(hdrBtnH));

    // 2. Shared-Rule Filter & Search Toolbar
    auto tb = page.row({
        .gap = spLg,
        .rowGap = spSm,
        .justify = flex::Justify::SpaceBetween,
        .align = flex::Align::End,
        .wrap = flex::Wrap::Wrap,
        .width = flex::Fixed(colW),
    });
    const auto tabsSlot = tb.slot(flex::Fixed(singleRow ? tabsNeedW : colW), flex::Fixed(toolbarH));
    const auto searchSlot = tb.slot(flex::Fixed(singleRow ? searchW : colW), flex::Fixed(toolbarH));

    // 3. Conditional Download / Status Banner
    const float progressH = dp(ctl::geom::PROGRESS_H);
    auto banner = page.row({
        .padding = flex::Edges::only(dp(14.0f), dp(6.0f), dp(8.0f), dp(6.0f)),
        .gap = dp(10.0f),
        .align = flex::Align::Center,
        .width = flex::Fixed(colW),
        .height = flex::Fixed(bannerH),
        .visible = showBanner,
    });
    const auto dotSlot = banner.slot(flex::Fixed(dp(6.0f)), flex::Fixed(dp(6.0f)));
    const auto msgSlot = banner.slot(flex::Grow(1.0f, dp(40.0f)).min(dp(40.0f)), flex::Fixed(msz.y));
    const auto barSlot = banner.slot(flex::Shrink(dp(140.0f), 1.0f).min(dp(60.0f)),
                                     flex::Fixed(progressH), flex::AlignSelf::Center, {}, hasDownload);
    auto pctBox = banner.row({
        .justify = flex::Justify::End,
        .align = flex::Align::Center,
        .alignSelf = flex::AlignSelf::Center,
        .width = flex::Fixed(pctW),
        .height = flex::Fixed(psz.y),
        .visible = hasDownload,
    });
    const auto pctTextSlot = pctBox.slot(flex::Fixed(std::ceil(psz.x)), flex::Fixed(psz.y));
    const auto cancelSlot = banner.slot(flex::Fixed(cancelBtnW), flex::Fixed(cancelBtnH),
                                        flex::AlignSelf::Center, {}, hasDownload);
    const auto closeSlot = banner.slot(flex::Fixed(closeSz), flex::Fixed(closeSz),
                                       flex::AlignSelf::Center, {}, !hasDownload);

    // 3b. Conditional Inline Remote Catalog Error Banner (when installed models exist)
    auto errBanner = page.row({
        .padding = flex::Edges::only(dp(12.0f), dp(6.0f), dp(8.0f), dp(6.0f)),
        .gap = dp(10.0f),
        .align = flex::Align::Center,
        .width = flex::Fixed(colW),
        .height = flex::Fixed(errBannerH),
        .visible = showCatalogErrorBanner,
    });
    const auto errIconSlot = errBanner.slot(flex::Fixed(dp(16.0f)), flex::Fixed(dp(16.0f)));
    const auto errMsgSlot = errBanner.slot(flex::Grow(1.0f, dp(60.0f)).min(dp(60.0f)),
                                           flex::Fixed(std::max(smallFs, errBannerMsgSz.y)));
    const auto errRetrySlot = errBanner.slot(flex::Fixed(errRetryBtnW), flex::Fixed(errBannerBtnH));
    const auto errSourceSlot = errBanner.slot(flex::Fixed(errSourceBtnW), flex::Fixed(errBannerBtnH));
    const auto errCloseSlot = errBanner.slot(flex::Fixed(closeSz), flex::Fixed(closeSz));

    // 4. EmptyState, Catalog Error Recovery Card, or Model Family Groups & Rows
    const CatalogErrorCardSlots errCardSlots = addCatalogErrorCard(
        page, sans, sansMed, colW, sourceSegW, snap.remote_error.c_str(), showCatalogErrorCard);
    const EmptyStateSlots emptySlots = addEmptyState(page, sans, sansMed, colW, emptyTitle,
                                                     hasFilter, groups.empty() && !showCatalogErrorCard);
    std::vector<GroupSlots> groupSlots;
    const float kGroupTitleSize = dp(17.0f);
    const float kGroupRulePad = dp(14.0f);
    float groupHeadFirstH = 0.0f;
    if (!groups.empty()) {
        const float groupHeadTextH = std::ceil(std::max(calcText(sansMed, kGroupTitleSize, tr(Key::ModelsProbeText)).y,
                                                        calcText(mono, monoFs, "9").y));
        groupHeadFirstH = groupHeadTextH + dp(8.0f);
        const float groupHeadRestH = groupHeadFirstH + kGroupRulePad;
        const float rowH = modelRowHeight(sansMed);
        auto groupsCol = page.col({
            .gap = spLg,
            .align = flex::Align::Center,
            .width = flex::Fixed(pageW),
        });
        groupSlots.reserve(groups.size());
        for (size_t gi = 0; gi < groups.size(); ++gi) {
            const auto& g = groups[gi];
            auto grpCol = groupsCol.col({
                .gap = dp(2.0f),
                .align = flex::Align::Center,
                .width = flex::Fixed(pageW),
            });
            GroupSlots gs;
            gs.head = grpCol.slot(flex::Fixed(colW), flex::Fixed(gi == 0 ? groupHeadFirstH : groupHeadRestH));
            gs.rows.reserve(g.items.size());
            for (size_t ri = 0; ri < g.items.size(); ++ri) {
                gs.rows.push_back(grpCol.slot(flex::Fixed(pageW), flex::Fixed(rowH)));
            }
            groupSlots.push_back(std::move(gs));
        }
    }

    // Pass 2: Single unified solve.
    const flex::Rect pageRect = pageFx.solveWidth(ImVec2(pageX, paneY + topPad - gScroll), pageW);
    gContentH = pageRect.h + topPad + bottomPad;

    cdl->PushClipRect(ImVec2(paneX, paneY), winSize, true);

    // Draw Page Header
    drawText(cdl, sansMed, pageTitleFs, pageFx.p0(titleSlot), t.ink, tr(Key::ModelsTitle));

    if (ctl::secondaryButton(cdl, ImGui::GetID("models.import"), tr(Key::ModelsImport), sansMed,
                             pageFx.p0(impSlot), pageFx.p1(impSlot), nullptr, true, false)) {
        SDL_ShowOpenFileDialog(onFileDialog, dlgImport, window, nullptr, 0, nullptr, true);
    }

    const ImVec2 optsP0 = pageFx.p0(optsSlot);
    const ImVec2 optsP1 = pageFx.p1(optsSlot);
    {
        const ImGuiID optsId = ImGui::GetID("models.options");
        const ctl::detail::Hit oh = ctl::detail::hit(optsId, optsP0, optsP1, true);
        const float hovT = motion::hoverFactor(ctl::detail::salt(optsId, 5), oh.hovered || gOptionsOpen);
        const float press = motion::pressScale(ctl::detail::salt(optsId, 1), oh.held, motion::PRESS_SCALE);
        ImVec2 q0, q1;
        ctl::detail::scaled(optsP0, optsP1, press, q0, q1);
        const ImU32 bg = oh.held ? t.high : motion::mix(t.panelBg, t.container, hovT);
        const ImU32 border = motion::mix(t.outline, t.outlineStrong, (oh.held || gOptionsOpen) ? 1.0f : hovT);
        cdl->AddRectFilled(q0, q1, bg, rMd);
        cdl->AddRect(q0, q1, border, rMd, 0, hairlinePx());
        ctl::detail::focusRing(cdl, optsP0, optsP1, rMd, oh.focused);

        const float textX = q0.x + dp(12.0f);
        const float chevX = q1.x - dp(16.0f);
        const ImU32 fg = motion::mix(t.body, t.ink, hovT);
        drawTextCenteredY(cdl, mono, smallFs, textX, q0.y, q1.y, fg, activeSourceLabel);
        drawChevronRotated(cdl, ImVec2(chevX, (q0.y + q1.y) * 0.5f), dp(11.0f),
                           gOptionsOpen ? 3.14159265f : 0.0f, t.mute, dp(1.4f));
        ctl::tooltip(cdl, ctl::detail::salt(optsId, 4), optsP0, optsP1,
                     tr(Key::ModelsOptions), sans, oh.hovered && !gOptionsOpen, oh.focused);
        if (oh.clicked) {
            gOptionsOpen = !gOptionsOpen;
        }
    }

    // Draw Filter & Search Toolbar
    if (singleRow) {
        const flex::Rect tbR = tb.rect();
        ctl::hairlineRule(cdl, tbR.x, tbR.right(), tbR.bottom() - hairlinePx(), t.outline);
    }
    const flex::Rect tabsR = pageFx.rect(tabsSlot);
    if (ctl::underlineTabs(cdl, ImGui::GetID("models.scene"), tabsR.p0(), tabsR.size(),
                           kTabLabels, 6, tabIdx, sansMed, bodyFs, tabGap, false, true)) {
        ui.modelsSceneFilter = kTabValues[tabIdx];
    }
    const flex::Rect sr = pageFx.rect(searchSlot);
    ctl::searchBox(cdl, ImGui::GetID("models.search"), sr.p0(), sr.w, sr.h,
                   ui.modelsSearch, sizeof(ui.modelsSearch), tr(Key::ModelsSearchHint), sans, true);

    // Draw Banner
    if (showBanner) {
        const flex::Rect bRect = banner.rect();
        ctl::flatSection(cdl, bRect.p0(), bRect.p1(), rMd, t.surface, t.outline);
        cdl->AddCircleFilled(snapPt(pageFx.rect(dotSlot).center()), dp(3.0f), t.accent);

        const flex::Rect msgR = pageFx.rect(msgSlot);
        ellipsisTextCentered(cdl, sans, smallFs, msgR.x, msgR.y, msgR.bottom(),
                             msgR.w, t.ink, bannerMsg.c_str());

        if (hasDownload && pageFx.isVisible(barSlot)) {
            const flex::Rect barR = pageFx.rect(barSlot);
            const float frac = snap.download_pct < 0
                                   ? 0.0f
                                   : std::clamp(static_cast<float>(snap.download_pct) / 100.0f, 0.0f, 1.0f);
            ctl::progressBar(cdl, ImGui::GetID("models.banner_bar"), barR.p0(), barR.w, frac, progressH);
            if (pageFx.isVisible(pctTextSlot)) {
                const flex::Rect pctR = pageFx.rect(pctTextSlot);
                drawTextCenteredY(cdl, mono, monoFs, pctR.x, pctR.y, pctR.bottom(),
                                  t.accent, pctStr.c_str());
            }
        }

        if (hasDownload) {
            if (ctl::secondaryButton(cdl, ImGui::GetID("models.cancel_download"), cancelLabel, sansMed,
                                     pageFx.p0(cancelSlot), pageFx.p1(cancelSlot), nullptr, !snap.download_cancelling,
                                     false, labelFs)) {
                app.cancelModelDownload();
            }
        } else if (ctl::iconAction(cdl, ImGui::GetID("models.clear_status"), pageFx.p0(closeSlot), closeSz,
                                   "x", tr(Key::ModelsCloseBanner), sans, dp(11.5f), rMd, true, false)) {
            gDismissedBannerStatus = snap.models_status;
            app.clearModelsStatus();
        }
    }

    bool optionsOpenedThisFrame = false;
    // Draw Inline Remote Catalog Error Banner
    if (showCatalogErrorBanner) {
        const flex::Rect ebR = errBanner.rect();
        ctl::flatSection(cdl, ebR.p0(), ebR.p1(), rMd, t.errorSoft, t.errorBorder);
        drawIcon(cdl, "alert-circle", pageFx.rect(errIconSlot).center(), dp(15.0f), t.error, dp(1.6f));

        const flex::Rect emR = pageFx.rect(errMsgSlot);
        ellipsisTextCentered(cdl, sans, smallFs, emR.x, emR.y, emR.bottom(),
                             emR.w, t.ink, errBannerText.c_str());

        if (ctl::secondaryButton(cdl, ImGui::GetID("models.err_banner.retry"), tr(Key::ModelsRetry), sansMed,
                                 pageFx.p0(errRetrySlot), pageFx.p1(errRetrySlot), nullptr, true, false, labelFs)) {
            gDismissedRemoteError.clear();
            app.refreshModels();
        }
        if (ctl::secondaryButton(cdl, ImGui::GetID("models.err_banner.source"), tr(Key::ModelsSwitchSource), sansMed,
                                 pageFx.p0(errSourceSlot), pageFx.p1(errSourceSlot), nullptr, true, false, labelFs)) {
            gOptionsOpen = true;
            optionsOpenedThisFrame = true;
        }
        if (ctl::iconAction(cdl, ImGui::GetID("models.err_banner.dismiss"), pageFx.p0(errCloseSlot), closeSz,
                            "x", tr(Key::ModelsCloseBanner), sans, dp(11.5f), rMd, true, false)) {
            gDismissedRemoteError = snap.remote_error;
        }
    }

    // Draw Catalog Error Card, EmptyState, or Model Family Groups & Rows
    if (showCatalogErrorCard) {
        const flex::Rect cardR = errCardSlots.card.rect();
        ctl::flatSection(cdl, cardR.p0(), cardR.p1(), rLg, t.surface, t.errorBorder);

        const flex::Rect iconR = pageFx.rect(errCardSlots.icon);
        const float iconRad = dp(geist::radius::MD);
        ctl::flatSection(cdl, iconR.p0(), iconR.p1(), iconRad, t.errorSoft, t.errorBorder);
        drawIcon(cdl, "alert-circle", iconR.center(), dp(20.0f), t.error, dp(1.7f));

        drawTextCentered(cdl, sansMed, bodyFs, pageFx.p0(errCardSlots.title), pageFx.p1(errCardSlots.title),
                         t.ink, tr(Key::ModelsCatalogErrTitle));

        if (pageFx.isVisible(errCardSlots.detail) && sans) {
            const flex::Rect detR = pageFx.rect(errCardSlots.detail);
            const float snappedSmallFs = snapFontPx(smallFs);
            const float wrapW = std::max(1.0f, detR.w);
            const ImVec2 sz = sans->CalcTextSizeA(snappedSmallFs, FLT_MAX, wrapW, snap.remote_error.c_str());
            const float tx = detR.x + std::max(0.0f, (detR.w - std::min(detR.w, sz.x)) * 0.5f);
            cdl->AddText(sans, snappedSmallFs,
                         snapTextPt(sans, snappedSmallFs, ImVec2(tx, detR.y)),
                         t.body, snap.remote_error.c_str(), nullptr, wrapW);
        }

        const flex::Rect segR = pageFx.rect(errCardSlots.sourceSeg);
        int cardSourceIdx = sourceIdx;
        if (ctl::segmented(cdl, ImGui::GetID("models.err_card.source"), segR.p0(), segR.size(),
                           kSourceLabels, 3, cardSourceIdx, sans, labelFs, false, true)) {
            gDismissedRemoteError.clear();
            app.setModelSource(kSourceValues[cardSourceIdx]);
        }

        if (ctl::primaryButton(cdl, ImGui::GetID("models.err_card.retry"), tr(Key::ModelsRetry), sansMed,
                               pageFx.p0(errCardSlots.retryBtn), pageFx.p1(errCardSlots.retryBtn), true)) {
            gDismissedRemoteError.clear();
            app.refreshModels();
        }
        if (ctl::secondaryButton(cdl, ImGui::GetID("models.err_card.import"), tr(Key::ModelsImportLocal), sansMed,
                                 pageFx.p0(errCardSlots.importBtn), pageFx.p1(errCardSlots.importBtn),
                                 nullptr, true, false, smallFs)) {
            SDL_ShowOpenFileDialog(onFileDialog, dlgImport, window, nullptr, 0, nullptr, true);
        }
    } else if (groups.empty()) {
        if (drawEmptyState(cdl, pageFx, emptySlots, sans, sansMed, ImGui::GetID("models.clear_empty"),
                           emptyTitle, hasFilter)) {
            ui.modelsSearch[0] = '\0';
            ui.modelsSceneFilter = "all";
        }
    } else {
        const float cullTop = paneY - dp(8.0f);
        const float cullBot = paneY + paneH + dp(8.0f);
        for (size_t gi = 0; gi < groups.size(); ++gi) {
            const auto& g = groups[gi];
            const auto& gs = groupSlots[gi];
            const flex::Rect headR = pageFx.rect(gs.head);
            if (headR.bottom() >= cullTop && headR.y <= cullBot) {
                char cntBuf[16] = {};
                const auto res = std::format_to_n(cntBuf, sizeof(cntBuf) - 1, "{}", g.items.size());
                *res.out = '\0';
                ImVec2 titlePos = headR.p0();
                if (gi > 0) {
                    ctl::hairlineRule(cdl, headR.x, headR.right(), headR.y, t.outline);
                    titlePos.y += kGroupRulePad;
                }
                ctl::familyGroupChip(cdl, sansMed,
                                     titlePos,
                                     g.title.c_str(), cntBuf, groupHeadFirstH,
                                     kGroupTitleSize, mono, monoFs, headR.w);
            }

            if (!gs.rows.empty()) {
                const float grpTop = pageFx.rect(gs.rows.front()).y;
                const float grpBot = pageFx.rect(gs.rows.back()).bottom();
                if (grpBot < cullTop || grpTop > cullBot) continue;
            }
            for (size_t ri = 0; ri < g.items.size(); ++ri) {
                const flex::Rect rowR = pageFx.rect(gs.rows[ri]);
                if (rowR.bottom() < cullTop || rowR.y > cullBot) continue;
                drawModelRow(cdl, sans, sansMed, mono, rowR, rowOutset,
                             g.title, g.items[ri], overPage, snap, app);
            }
        }
    }

    cdl->PopClipRect();

    ctl::scrollThumb(cdl, ImGui::GetID("models.thumb"), ImVec2(paneX, paneY), ImVec2(paneX + paneW, paneY + paneH), gScroll, gScrollTarget, gContentH);

    ImGui::EndChild();
    ImGui::PopStyleVar(1);

    // Tucked-away Library Options Popover (Mirror Source / Refresh / Open Folder)
    if (gOptionsOpen && !modal) {
        if (ctl::modalDismiss(ImGui::GetID("models.options_pop"), {.onEscape = true})) {
            gOptionsOpen = false;
        } else {
            const float popW = std::max(sourceSegW + dp(28.0f), dp(300.0f));
            const float actionBtnH = std::max(dp(32.0f), std::ceil(calcText(sansMed, smallFs, tr(Key::ModelsRefresh)).y) + dp(12.0f));
            static flex::Context popCtx;
            flex::Layout popFx(popCtx);
            auto popCol = popFx.col({
                .padding = flex::Edges::all(dp(14.0f)),
                .gap = dp(10.0f),
                .align = flex::Align::Stretch,
                .width = flex::Fixed(popW),
            });
            const auto srcLblSlot = popCol.slot(flex::Grow(1.0f), flex::Fixed(srcLblSz.y));
            const auto srcSegSlot = popCol.slot(flex::Grow(1.0f), flex::Fixed(dp(ctl::geom::SEG_H_COMPACT)));
            const auto ruleSlot = popCol.slot(flex::Grow(1.0f), flex::Fixed(hairlinePx()));
            auto btnRow = popCol.row({.gap = spSm, .align = flex::Align::Center});
            const auto refBtnSlot = btnRow.slot(flex::Grow(1.0f), flex::Fixed(actionBtnH));
            const auto dirBtnSlot = btnRow.slot(flex::Grow(1.0f), flex::Fixed(actionBtnH));

            const flex::Rect measured = popFx.solveWidth(ImVec2(0.0f, 0.0f), popW);
            const float margin8 = dp(8.0f);
            const float minY = paneY + dp(4.0f);
            const float px0 = std::clamp(optsP1.x - popW, margin8, std::max(margin8, winSize.x - popW - margin8));
            const float py0 = std::clamp(optsP1.y + dp(6.0f), minY, std::max(minY, winSize.y - measured.h - margin8));
            const flex::Rect popRect = popFx.solveWidth(snapPt(px0, py0), popW);
            const ImVec2 m0 = popRect.p0();
            const ImVec2 m1 = popRect.p1();

            if (!optionsOpenedThisFrame &&
                ctl::modalDismiss(ImGui::GetID("models.options_pop"), m0, m1,
                                  {.onClickOutside = true, .exclude0 = optsP0, .exclude1 = optsP1})) {
                gOptionsOpen = false;
            } else {
                ImDrawList* fg = ImGui::GetForegroundDrawList();
                ctl::finish(fg, m0, m1, ctl::Finish::Menu, rLg, false);
                const flex::Rect slR = popFx.rect(srcLblSlot);
                drawTextCenteredY(fg, sansMed, smallFs, slR.x, slR.y, slR.bottom(),
                                  t.body, tr(Key::ModelsSourceLabel));
                const flex::Rect segR = popFx.rect(srcSegSlot);
                if (ctl::segmented(fg, ImGui::GetID("models.source"), segR.p0(), segR.size(),
                                   kSourceLabels, 3, sourceIdx, sans, labelFs, false, true)) {
                    app.setModelSource(kSourceValues[sourceIdx]);
                }
                const flex::Rect rR = popFx.rect(ruleSlot);
                ctl::hairlineRule(fg, rR.x, rR.right(), rR.y, t.outline);

                if (ctl::secondaryButton(fg, ImGui::GetID("models.refresh"), tr(Key::ModelsRefresh), sansMed,
                                         popFx.p0(refBtnSlot), popFx.p1(refBtnSlot), nullptr, true, false, smallFs)) {
                    gOptionsOpen = false;
                    app.refreshModels();
                }
                if (ctl::secondaryButton(fg, ImGui::GetID("models.open_dir"), tr(Key::CommonOpenDir), sansMed,
                                         popFx.p0(dirBtnSlot), popFx.p1(dirBtnSlot), nullptr, true, false, smallFs)) {
                    gOptionsOpen = false;
                    std::error_code ec;
                    if (!snap.models_dir.empty()) {
                        std::filesystem::create_directories(snap.models_dir, ec);
                        openLocalPathInSystem(snap.models_dir);
                    }
                }
            }
        }
    }
}

} // namespace upix::views
