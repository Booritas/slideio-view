#include <catch2/catch_test_macros.hpp>

#include "slideio/viewer/core/StainSeparation.h"

using namespace slideio::viewer::core;

TEST_CASE("stain separation applies only to 8/16-bit three-channel non-fluorescence scenes", "[StainRendition]")
{
    CHECK(stainSeparationApplies(3, DataType::Byte, false, false));
    CHECK(stainSeparationApplies(3, DataType::UInt16, false, false));
    CHECK_FALSE(stainSeparationApplies(3, DataType::Byte, true, false));
    CHECK_FALSE(stainSeparationApplies(1, DataType::Byte, false, false));
    CHECK_FALSE(stainSeparationApplies(4, DataType::Byte, false, false));
    CHECK_FALSE(stainSeparationApplies(3, DataType::Float32, false, false));
    CHECK_FALSE(stainSeparationApplies(3, DataType::Byte, false, true));
}

TEST_CASE("residual is allowed for two-stain presets only", "[StainRendition]")
{
    CHECK(residualAllowed(StainPreset::HE));
    CHECK(residualAllowed(StainPreset::HDAB));
    CHECK_FALSE(residualAllowed(StainPreset::HED));
    CHECK_FALSE(residualAllowed(StainPreset::None));
}

TEST_CASE("effectiveRendition drops a residual SlideIO would refuse", "[StainRendition]")
{
    CHECK(effectiveRendition({StainPreset::HED, true}) == StainRendition{StainPreset::HED, false});
    CHECK(effectiveRendition({StainPreset::None, true}) == StainRendition{StainPreset::None, false});
    CHECK(effectiveRendition({StainPreset::HE, true}) == StainRendition{StainPreset::HE, true});
    CHECK(StainRendition{StainPreset::HE, true} != StainRendition{StainPreset::HE, false});
}

TEST_CASE("rendition tags are fixed and distinct", "[StainRendition]")
{
    CHECK(stainRenditionTag({StainPreset::None, false}).empty());
    CHECK(stainRenditionTag({StainPreset::HE, false}) == "HE");
    CHECK(stainRenditionTag({StainPreset::HE, true}) == "HE+R");
    CHECK(stainRenditionTag({StainPreset::HDAB, false}) == "HDAB");
    CHECK(stainRenditionTag({StainPreset::HDAB, true}) == "HDAB+R");
    CHECK(stainRenditionTag({StainPreset::HED, true}) == "HED");   // effective rendition
}

TEST_CASE("preset display names", "[StainRendition]")
{
    CHECK(stainPresetDisplayName(StainPreset::HE) == "H&E");
    CHECK(stainPresetDisplayName(StainPreset::HDAB) == "H-DAB");
    CHECK(stainPresetDisplayName(StainPreset::HED) == "H&E-DAB");
    CHECK(stainPresetDisplayName(StainPreset::None) == "RGB");
}

TEST_CASE("stain channels are tinted by name, unknown names fall back", "[StainRendition]")
{
    ChannelInfo h;
    h.name = "Hematoxylin";
    assignStainChannelColor(h, 0);
    CHECK(h.colorB > h.colorR);
    CHECK(h.colorB > h.colorG);

    ChannelInfo e;
    e.name = "Eosin";
    assignStainChannelColor(e, 1);
    CHECK(e.colorR > e.colorG);
    CHECK(e.colorR > e.colorB);

    ChannelInfo d;
    d.name = "DAB";
    assignStainChannelColor(d, 1);
    CHECK(d.colorR > d.colorB);

    ChannelInfo r;
    r.name = "Residual";
    assignStainChannelColor(r, 2);
    CHECK(r.colorR == r.colorG);
    CHECK(r.colorG == r.colorB);

    ChannelInfo m;
    m.name = "Mystery";
    assignStainChannelColor(m, 0);
    ChannelInfo ref;
    ref.name = "Mystery";
    assignDefaultFluorescenceColor(ref, 0);
    CHECK(m.colorR == ref.colorR);
    CHECK(m.colorG == ref.colorG);
    CHECK(m.colorB == ref.colorB);
}
