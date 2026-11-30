#include <catch2/catch_test_macros.hpp>

#include "slideio/viewer/ui/StainSeparationPolicy.h"

using namespace slideio::viewer;
using namespace slideio::viewer::ui;
using core::StainPreset;
using core::StainRendition;

TEST_CASE("the stain menu explains why it is disabled", "[ui][StainSeparationPolicy]")
{
    auto s = stainMenuState(false, false, true, StainPreset::HE);
    CHECK_FALSE(s.enabled);
    CHECK(s.disabledReason == "No slide is open.");

    s = stainMenuState(true, true, true, StainPreset::HE);
    CHECK_FALSE(s.enabled);
    CHECK(s.disabledReason == "Stain separation is not available for associated images.");

    s = stainMenuState(true, false, false, StainPreset::HE);
    CHECK_FALSE(s.enabled);
    CHECK(s.disabledReason == "Stain separation needs an 8- or 16-bit RGB brightfield slide.");

    s = stainMenuState(true, false, true, StainPreset::HE);
    CHECK(s.enabled);
    CHECK(s.disabledReason.empty());
}

TEST_CASE("residual is enabled only for two-stain presets on an enabled menu", "[ui][StainSeparationPolicy]")
{
    CHECK(stainMenuState(true, false, true, StainPreset::HE).residualEnabled);
    CHECK(stainMenuState(true, false, true, StainPreset::HDAB).residualEnabled);
    CHECK_FALSE(stainMenuState(true, false, true, StainPreset::HED).residualEnabled);
    CHECK_FALSE(stainMenuState(true, false, true, StainPreset::None).residualEnabled);
    CHECK_FALSE(stainMenuState(false, false, true, StainPreset::HE).residualEnabled);
}

TEST_CASE("the toggle restores the last preset or switches off", "[ui][StainSeparationPolicy]")
{
    CHECK(toggledStain({StainPreset::None, false}, StainPreset::HED, true) == StainRendition{StainPreset::HED, false});
    CHECK(toggledStain({StainPreset::None, false}, StainPreset::None, false)
          == StainRendition{StainPreset::HE, false});
    CHECK(toggledStain({StainPreset::HDAB, true}, StainPreset::HE, false) == StainRendition{});
    CHECK(toggledStain({StainPreset::None, false}, StainPreset::HE, true) == StainRendition{StainPreset::HE, true});
}

TEST_CASE("status text and channel caption", "[ui][StainSeparationPolicy]")
{
    CHECK(stainStatusText({StainPreset::None, false}).empty());
    CHECK(stainStatusText({StainPreset::HE, false}) == "Stains: H&E");
    CHECK(stainStatusText({StainPreset::HE, true}) == "Stains: H&E + residual");
    CHECK(stainChannelsCaption({StainPreset::HDAB, false}) == "Stain separation \xE2\x80\x94 H-DAB");
    CHECK(stainChannelsCaption({StainPreset::None, false}).empty());
}

TEST_CASE("a stain view clears its slide rect to black at any channel count", "[ui][StainSeparationPolicy]")
{
    // H&E and H-DAB without residual: two channels, which alone would stay grey.
    CHECK(slideRectBackground(2, false, StainPreset::HE) == SlideRectBackground::Black);
    CHECK(slideRectBackground(2, false, StainPreset::HDAB) == SlideRectBackground::Black);
    CHECK(slideRectBackground(3, false, StainPreset::HED) == SlideRectBackground::Black);
    CHECK(slideRectBackground(3, false, StainPreset::HE) == SlideRectBackground::Black);
}

TEST_CASE("without a stain view the slide rect background is unchanged", "[ui][StainSeparationPolicy]")
{
    CHECK(slideRectBackground(3, true, StainPreset::None) == SlideRectBackground::White);
    CHECK(slideRectBackground(4, false, StainPreset::None) == SlideRectBackground::Black);
    CHECK(slideRectBackground(1, true, StainPreset::None) == SlideRectBackground::Chrome);
    CHECK(slideRectBackground(1, false, StainPreset::None) == SlideRectBackground::Chrome);
    CHECK(slideRectBackground(2, false, StainPreset::None) == SlideRectBackground::Chrome);
}
