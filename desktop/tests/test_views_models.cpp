#include "views/models/catalog_error_card.hpp"
#include "views/models/grouping.hpp"

#include "imgui.h"

#include <cmath>
#include <cstdlib>
#include <print>
#include <string_view>

#define CHECK(expr)                                                                                                    \
    do {                                                                                                               \
        if (!(expr)) {                                                                                                 \
            std::println(stderr, "CHECK failed ({}:{}): {}", __FILE__, __LINE__, #expr);                               \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (0)

int main() {
    using namespace upix::ui;
    using namespace upix::views::models_detail;

    currentDpiScale() = 1.0f;

    // 1. Source registry parity and index resolution
    static_assert(kSourceCount == 3);
    static_assert(kSourceLabels.size() == kSourceValues.size());
    static_assert(kSourceLabels.size() == static_cast<size_t>(kSourceCount));
    CHECK(std::string_view(kSourceLabels[0]) == "HF-Mirror");
    CHECK(std::string_view(kSourceLabels[1]) == "Hugging Face");
    CHECK(std::string_view(kSourceLabels[2]) == "GitHub");
    CHECK(std::string_view(kSourceValues[0]) == "hf-mirror");
    CHECK(std::string_view(kSourceValues[1]) == "hf");
    CHECK(std::string_view(kSourceValues[2]) == "github");

    static_assert(resolveSourceIndex("hf-mirror") == 0);
    static_assert(resolveSourceIndex("hf") == 1);
    static_assert(resolveSourceIndex("github") == 2);
    static_assert(resolveSourceIndex("") == 0);
    static_assert(resolveSourceIndex("unknown") == 0);
    CHECK(resolveSourceIndex("hf-mirror") == 0);
    CHECK(resolveSourceIndex("hf") == 1);
    CHECK(resolveSourceIndex("github") == 2);
    CHECK(resolveSourceIndex("") == 0);
    CHECK(resolveSourceIndex("mirror-does-not-exist") == 0);
    CHECK(resolveSourceIndex("GitHub") == 0);

    // 2. Source segmented control width helper (headless with null font)
    const float labelFs = dp(geist::type::LABEL);
    const float segW = sourceSegmentedWidth(nullptr, labelFs);
    const float minSegW = dp(48.0f) * static_cast<float>(kSourceCount) + dp(ctl::geom::SEG_PAD) * 2.0f;
    CHECK(segW >= minSegW - 1e-4f);

    // 3. addCatalogErrorCard via flex::Container (models.cpp pattern): with import button and error text
    {
        flex::Context ctx;
        flex::Layout fx(ctx);
        auto parent = fx.col({.width = flex::Fixed(640.0f)});
        const CatalogErrorCardStyle style{
            .wrapPadding = flex::Edges::xy(0.0f, dp(geist::space::XXL)),
            .wrapWidth = 640.0f,
            .cardWidth = 460.0f,
            .cardPadX = dp(28.0f),
            .cardPadY = dp(28.0f),
            .cardBg = geist::tokens().surface,
            .iconBoxSize = dp(40.0f),
            .iconGlyphSize = dp(20.0f),
            .retryFontSize = dp(geist::type::BODY_SMALL),
            .retryMinWidth = dp(84.0f),
            .retryPadX = dp(32.0f),
            .showImportButton = true,
        };
        const CatalogErrorCardSlots slots =
            addCatalogErrorCard(parent, nullptr, nullptr, segW, "connection timed out", style, true);
        const flex::Rect rootR = fx.solveWidth(ImVec2(0.0f, 0.0f), 640.0f);

        CHECK(rootR.h > 0.0f);
        CHECK(fx.isVisible(slots.detail));
        CHECK(fx.isVisible(slots.sourceSeg));
        CHECK(fx.isVisible(slots.retryBtn));
        CHECK(fx.isVisible(slots.importBtn));
        CHECK(std::fabs(fx.rect(slots.icon).w - dp(40.0f)) < 1e-3f);
        CHECK(fx.rect(slots.importBtn).w >= dp(120.0f) - 1e-3f);
    }

    // 4. addCatalogErrorCard via flex::Layout (model_picker_modal.cpp pattern): without import button
    {
        flex::Context ctx;
        flex::Layout fx(ctx);
        const CatalogErrorCardStyle style{
            .wrapPadding = flex::Edges::xy(dp(geist::space::LG), dp(geist::space::LG)),
            .cardWidth = 440.0f,
            .cardPadX = dp(24.0f),
            .cardPadY = dp(22.0f),
            .cardBg = geist::tokens().panelBg,
            .iconBoxSize = dp(38.0f),
            .iconGlyphSize = dp(18.0f),
            .retryFontSize = dp(geist::type::BODY),
            .retryMinWidth = dp(96.0f),
            .retryPadX = dp(36.0f),
            .showImportButton = false,
        };
        const CatalogErrorCardSlots slots =
            addCatalogErrorCard(fx, nullptr, nullptr, segW, "DNS resolution failed", style, true);
        const flex::Rect rootR = fx.solveWidth(ImVec2(0.0f, 0.0f), 560.0f);

        CHECK(rootR.h > 0.0f);
        CHECK(fx.isVisible(slots.detail));
        CHECK(fx.isVisible(slots.sourceSeg));
        CHECK(fx.isVisible(slots.retryBtn));
        CHECK(!fx.isVisible(slots.importBtn));
        CHECK(std::fabs(fx.rect(slots.icon).w - dp(38.0f)) < 1e-3f);
    }

    // 5. Empty and null error text hide detailSlot with zero extra height
    for (const char* emptyErr : {"", static_cast<const char*>(nullptr)}) {
        flex::Context ctx;
        flex::Layout fx(ctx);
        auto parent = fx.col({.width = flex::Fixed(640.0f)});
        const CatalogErrorCardStyle style{
            .wrapPadding = flex::Edges::xy(0.0f, dp(geist::space::XXL)),
            .wrapWidth = 640.0f,
            .cardWidth = 460.0f,
            .cardPadX = dp(28.0f),
            .cardPadY = dp(28.0f),
            .cardBg = geist::tokens().surface,
            .iconBoxSize = dp(40.0f),
            .iconGlyphSize = dp(20.0f),
            .retryFontSize = dp(geist::type::BODY_SMALL),
            .retryMinWidth = dp(84.0f),
            .retryPadX = dp(32.0f),
            .showImportButton = true,
        };
        const CatalogErrorCardSlots slots = addCatalogErrorCard(parent, nullptr, nullptr, segW, emptyErr, style, true);
        fx.solveWidth(ImVec2(0.0f, 0.0f), 640.0f);

        CHECK(!fx.isVisible(slots.detail));
        CHECK(fx.rect(slots.detail).h == 0.0f);
        CHECK(fx.isVisible(slots.importBtn));
    }

    // 6. Card visibility=false collapses wrapper height
    {
        flex::Context ctx;
        flex::Layout fx(ctx);
        auto parent = fx.col({.width = flex::Fixed(640.0f)});
        const CatalogErrorCardStyle style{
            .wrapPadding = flex::Edges::xy(0.0f, dp(geist::space::XXL)),
            .wrapWidth = 640.0f,
            .cardWidth = 460.0f,
            .cardPadX = dp(28.0f),
            .cardPadY = dp(28.0f),
            .cardBg = geist::tokens().surface,
            .iconBoxSize = dp(40.0f),
            .iconGlyphSize = dp(20.0f),
            .retryFontSize = dp(geist::type::BODY_SMALL),
            .retryMinWidth = dp(84.0f),
            .retryPadX = dp(32.0f),
            .showImportButton = true,
        };
        (void)addCatalogErrorCard(parent, nullptr, nullptr, segW, "offline", style, false);
        const flex::Rect rootR = fx.solveWidth(ImVec2(0.0f, 0.0f), 640.0f);
        CHECK(rootR.h == 0.0f);
    }

    std::println("test_views_models: PASS");
    return 0;
}
