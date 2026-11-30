#include "slideio/viewer/core/StainSeparation.h"

namespace slideio::viewer::core
{

bool stainSeparationApplies(int numChannels, DataType dt, bool fluorescenceHint, bool isAuxImage)
{
    return numChannels == 3 && (dt == DataType::Byte || dt == DataType::UInt16) && !fluorescenceHint && !isAuxImage;
}

bool residualAllowed(StainPreset preset)
{
    return preset == StainPreset::HE || preset == StainPreset::HDAB;
}

StainRendition effectiveRendition(StainRendition r)
{
    if (!residualAllowed(r.preset)) {
        r.residual = false;
    }
    return r;
}

std::string stainRenditionTag(StainRendition r)
{
    r = effectiveRendition(r);
    std::string tag;
    switch (r.preset) {
    case StainPreset::None: return std::string();
    case StainPreset::HE: tag = "HE"; break;
    case StainPreset::HDAB: tag = "HDAB"; break;
    case StainPreset::HED: tag = "HED"; break;
    }
    if (r.residual) {
        tag += "+R";
    }
    return tag;
}

std::string stainPresetDisplayName(StainPreset preset)
{
    switch (preset) {
    case StainPreset::HE: return "H&E";
    case StainPreset::HDAB: return "H-DAB";
    case StainPreset::HED: return "H&E-DAB";
    case StainPreset::None: break;
    }
    return "RGB";
}

void assignStainChannelColor(ChannelInfo& channel, int index)
{
    if (channel.name == "Hematoxylin") {
        channel.colorR = 0.2f; channel.colorG = 0.3f; channel.colorB = 1.0f;
    } else if (channel.name == "Eosin") {
        channel.colorR = 1.0f; channel.colorG = 0.3f; channel.colorB = 0.4f;
    } else if (channel.name == "DAB") {
        channel.colorR = 1.0f; channel.colorG = 0.7f; channel.colorB = 0.1f;
    } else if (channel.name == "Residual") {
        channel.colorR = 0.8f; channel.colorG = 0.8f; channel.colorB = 0.8f;
    } else {
        assignDefaultFluorescenceColor(channel, index);
    }
}

} // namespace slideio::viewer::core
