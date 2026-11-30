#include <catch2/catch_test_macros.hpp>

#include "slideio/viewer/infra/SlideIOAdapter.h"
#include "slideio/viewer/core/ColorManagement.h"
#include "slideio/viewer/core/StainRendition.h"
#include "slideio/viewer/core/Types.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace slideio::viewer;

namespace
{

// The image corpus is not part of the repository; tests that need it are
// skipped when it is absent, as in ColorManagedAdapterTest.cpp.
std::string imagePath(const std::string& relative)
{
    const char* root = std::getenv("SLIDEIO_VIEWER_TEST_IMAGES");
    return root ? std::string(root) + "/" + relative : std::string();
}

bool haveImage(const std::string& path)
{
    if (path.empty()) return false;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    std::fclose(f);
    return true;
}

// Scalar summary, so a failed comparison of two large buffers stays readable.
size_t countDifferingBytes(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b)
{
    const size_t n = std::min(a.size(), b.size());
    size_t count = 0;
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) ++count;
    }
    return count;
}

core::StainRequest request(core::StainPreset preset, bool residual,
                           core::ColorMode inputMode = core::ColorMode::Raw)
{
    core::StainRequest r;
    r.rendition.preset = preset;
    r.rendition.residual = residual;
    r.inputMode = inputMode;
    return r;
}

std::vector<std::string> channelNames(const core::SlideInfo& info)
{
    std::vector<std::string> names;
    for (const auto& ch : info.channels) names.push_back(ch.name);
    return names;
}

const char* const kSvs = "svs/JP2K-33003-1.svs";
const char* const kPng = "gdal/colors.png";
const char* const kCzi = "czi/08_18_2018_enc_1001_633.czi";
const char* const kNoProfilePng = "gdal/img_2448x2448_3x8bit_SRC_RGB_ducks.png";

} // namespace

TEST_CASE("An H&E request on an RGB slide describes two Float32 stain channels",
          "[infra][StainSeparation]")
{
    const std::string path = imagePath(kSvs);
    if (!haveImage(path)) { SKIP("test image corpus not available"); }

    infra::SlideIOAdapter adapter(path, 0, "", {}, request(core::StainPreset::HE, false));
    const core::SlideInfo info = adapter.slideInfo();

    REQUIRE(info.numChannels == 2);
    REQUIRE(channelNames(info) == std::vector<std::string>{"Hematoxylin", "Eosin"});
    REQUIRE(info.channelDataType == core::DataType::Float32);
    for (const auto& ch : info.channels) {
        REQUIRE(ch.dataType == core::DataType::Float32);
    }
    REQUIRE_FALSE(info.isBrightfield);
    REQUIRE(info.fileNumChannels == 3);
    REQUIRE(info.fileChannelDataType == core::DataType::Byte);
    REQUIRE(info.stainRendition == core::StainRendition{core::StainPreset::HE, false});
    REQUIRE(info.stainInputMode == core::ColorMode::Raw);
    REQUIRE(info.stainUnavailableDetail.empty());
    REQUIRE(adapter.colorMode() == core::ColorMode::Raw);

    const auto levels = adapter.levels();
    REQUIRE_FALSE(levels.empty());
    const core::TileData tile = adapter.readTile(core::TileKey(0, 0, 0, 0, 0, core::ColorMode::Raw));
    REQUIRE_FALSE(tile.isError());
    REQUIRE(tile.dataType() == core::DataType::Float32);
    REQUIRE(tile.numChannels() == 2);
    REQUIRE(tile.buffer().size()
            == static_cast<size_t>(tile.width()) * static_cast<size_t>(tile.height()) * 2u * 4u);
}

TEST_CASE("Each preset gives its own channels, residual only where SlideIO allows it",
          "[infra][StainSeparation]")
{
    const std::string path = imagePath(kSvs);
    if (!haveImage(path)) { SKIP("test image corpus not available"); }

    SECTION("H&E with residual")
    {
        infra::SlideIOAdapter adapter(path, 0, "", {}, request(core::StainPreset::HE, true));
        const core::SlideInfo info = adapter.slideInfo();
        REQUIRE(info.numChannels == 3);
        REQUIRE(channelNames(info) == std::vector<std::string>{"Hematoxylin", "Eosin", "Residual"});
        REQUIRE(info.stainRendition == core::StainRendition{core::StainPreset::HE, true});
    }
    SECTION("H-DAB")
    {
        infra::SlideIOAdapter adapter(path, 0, "", {}, request(core::StainPreset::HDAB, false));
        const core::SlideInfo info = adapter.slideInfo();
        REQUIRE(info.numChannels == 2);
        REQUIRE(channelNames(info) == std::vector<std::string>{"Hematoxylin", "DAB"});
    }
    SECTION("HED with residual asked for: the residual is dropped")
    {
        infra::SlideIOAdapter adapter(path, 0, "", {}, request(core::StainPreset::HED, true));
        const core::SlideInfo info = adapter.slideInfo();
        REQUIRE(info.numChannels == 3);
        const auto names = channelNames(info);
        REQUIRE(std::find(names.begin(), names.end(), "Residual") == names.end());
        REQUIRE(info.stainRendition == core::StainRendition{core::StainPreset::HED, false});
        REQUIRE(info.stainUnavailableDetail.empty());
    }
}

TEST_CASE("A stain scene built on the colour-managed input reads managed pixels",
          "[infra][StainSeparation]")
{
    const std::string path = imagePath(kPng);
    if (!haveImage(path)) { SKIP("test image corpus not available"); }

    infra::SlideIOAdapter managed(path, 0, "", {},
                                  request(core::StainPreset::HE, false, core::ColorMode::Managed));
    const core::SlideInfo info = managed.slideInfo();
    REQUIRE(info.colorManagement == core::ColorManagementAvailability::Available);
    REQUIRE(info.stainInputMode == core::ColorMode::Managed);
    REQUIRE(managed.colorMode() == core::ColorMode::Managed);

    const core::TileData managedTile = managed.readTile(core::TileKey(0, 0, 0, 0, 0, core::ColorMode::Managed));
    REQUIRE_FALSE(managedTile.isError());
    REQUIRE(managedTile.dataType() == core::DataType::Float32);

    infra::SlideIOAdapter raw(path, 0, "", {}, request(core::StainPreset::HE, false, core::ColorMode::Raw));
    REQUIRE(raw.slideInfo().stainInputMode == core::ColorMode::Raw);
    REQUIRE(raw.colorMode() == core::ColorMode::Raw);
    const core::TileData rawTile = raw.readTile(core::TileKey(0, 0, 0, 0, 0, core::ColorMode::Raw));
    REQUIRE_FALSE(rawTile.isError());
    REQUIRE(rawTile.buffer().size() == managedTile.buffer().size());
    // No byte comparison here: colors.png embeds "GIMP built-in sRGB", so
    // managing it is an identity transform (see ColorManagedAdapterTest.cpp) and
    // the two stain tiles are equal. The SVS case below is where they differ.
}

TEST_CASE("Managed and raw stain input give different stain amounts on a scanner-profiled slide",
          "[infra][StainSeparation]")
{
    // The Aperio slide's scanner profile disagrees with sRGB, so the managed
    // input really is different RGB, and the stains computed from it must be too.
    const std::string path = imagePath(kSvs);
    if (!haveImage(path)) { SKIP("test image corpus not available"); }

    infra::SlideIOAdapter managed(path, 0, "", {},
                                  request(core::StainPreset::HE, false, core::ColorMode::Managed));
    infra::SlideIOAdapter raw(path, 0, "", {}, request(core::StainPreset::HE, false, core::ColorMode::Raw));
    REQUIRE(managed.slideInfo().colorManagement == core::ColorManagementAvailability::Available);
    REQUIRE(managed.slideInfo().stainInputMode == core::ColorMode::Managed);

    const core::TileData managedTile = managed.readTile(core::TileKey(2, 0, 0, 0, 0, core::ColorMode::Managed));
    const core::TileData rawTile = raw.readTile(core::TileKey(2, 0, 0, 0, 0, core::ColorMode::Raw));
    REQUIRE_FALSE(managedTile.isError());
    REQUIRE_FALSE(rawTile.isError());
    REQUIRE(managedTile.dataType() == core::DataType::Float32);
    REQUIRE(rawTile.buffer().size() == managedTile.buffer().size());
    REQUIRE(countDifferingBytes(rawTile.buffer(), managedTile.buffer()) > 0);
}

TEST_CASE("A managed stain request on a slide without colour management separates the raw input",
          "[infra][StainSeparation]")
{
    // Review Focus 3. The brief's SVS is colour-manageable, so this uses an 8-bit
    // RGB PNG that embeds no profile (NoProfile with no default supplied).
    const std::string path = imagePath(kNoProfilePng);
    if (!haveImage(path)) { SKIP("test image corpus not available"); }
    {
        infra::SlideIOAdapter probe(path, 0, "");
        if (probe.slideInfo().colorManagement == core::ColorManagementAvailability::Available) {
            SKIP("the no-profile fixture is colour-manageable on this build");
        }
    }

    infra::SlideIOAdapter adapter(path, 0, "", {},
                                  request(core::StainPreset::HE, false, core::ColorMode::Managed));
    const core::SlideInfo info = adapter.slideInfo();
    REQUIRE(info.stainInputMode == core::ColorMode::Raw);
    REQUIRE(info.stainRendition.preset == core::StainPreset::HE);
    REQUIRE(info.numChannels == 2);
    REQUIRE(info.stainUnavailableDetail.empty());
    REQUIRE(adapter.colorMode() == core::ColorMode::Raw);

    // A key naming Managed still reads the stain scene: there is no other.
    const core::TileData tile = adapter.readTile(core::TileKey(0, 0, 0, 0, 0, core::ColorMode::Managed));
    REQUIRE_FALSE(tile.isError());
    REQUIRE(tile.dataType() == core::DataType::Float32);
    REQUIRE(tile.numChannels() == 2);
}

TEST_CASE("A stain request on a scene it cannot apply to falls back to the file's channels",
          "[infra][StainSeparation]")
{
    // Review Focus 5: a fluorescence scene is not an error, it is shown as it is.
    const std::string path = imagePath(kCzi);
    if (!haveImage(path)) { SKIP("test image corpus not available"); }

    infra::SlideIOAdapter plain(path, 0, "");
    infra::SlideIOAdapter asked(path, 0, "", {}, request(core::StainPreset::HE, false));
    const core::SlideInfo p = plain.slideInfo();
    const core::SlideInfo a = asked.slideInfo();

    REQUIRE(a.stainRendition.preset == core::StainPreset::None);
    REQUIRE(a.stainUnavailableDetail == "Stain separation needs an 8- or 16-bit RGB brightfield scene");
    REQUIRE(a.numChannels == p.numChannels);
    REQUIRE(a.channelDataType == p.channelDataType);
    REQUIRE(channelNames(a) == channelNames(p));
    REQUIRE(a.isBrightfield == p.isBrightfield);
    REQUIRE(a.fileNumChannels == p.numChannels);
    REQUIRE(a.fileChannelDataType == p.channelDataType);
}

TEST_CASE("Without a stain request the adapter describes the file as before",
          "[infra][StainSeparation]")
{
    const std::string path = imagePath(kSvs);
    if (!haveImage(path)) { SKIP("test image corpus not available"); }

    infra::SlideIOAdapter adapter(path, 0, "");
    const core::SlideInfo info = adapter.slideInfo();
    REQUIRE(info.numChannels == 3);
    REQUIRE(info.channelDataType == core::DataType::Byte);
    REQUIRE(info.isBrightfield);
    REQUIRE(info.stainRendition.preset == core::StainPreset::None);
    REQUIRE(info.stainUnavailableDetail.empty());
    REQUIRE(info.fileNumChannels == info.numChannels);
    REQUIRE(info.fileChannelDataType == info.channelDataType);
    REQUIRE(adapter.colorMode() == core::ColorMode::Raw);

    const core::TileData tile = adapter.readTile(core::TileKey(2, 0, 0, 0, 0, core::ColorMode::Raw));
    REQUIRE_FALSE(tile.isError());
    REQUIRE(tile.dataType() == core::DataType::Byte);
    REQUIRE(tile.numChannels() == 3);
}
