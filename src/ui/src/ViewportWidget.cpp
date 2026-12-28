#include "slideio/viewer/ui/ViewportWidget.h"
#include "slideio/viewer/ui/AnnotationRegionInteraction.h"
#include "slideio/viewer/ui/PathDisplay.h"
#include "slideio/viewer/ui/ViewportController.h"
#include "slideio/viewer/ui/AnnotationShapeName.h"
#include "slideio/viewer/ui/LayersPanelPolicy.h"
#include "slideio/viewer/ui/MeasurementLabel.h"
#include "slideio/viewer/ui/OverviewRendering.h"
#include "slideio/viewer/ui/ResultsPaintPolicy.h"
#include "slideio/viewer/ui/StainSeparationPolicy.h"
#include "slideio/viewer/ui/TextAnnotationLayout.h"

#include "slideio/viewer/app/AnnotationEditing.h"
#include "slideio/viewer/app/AnnotationModel.h"
#include "slideio/viewer/app/AnnotationEditCommand.h"
#include "slideio/viewer/app/AnnotationPersistenceService.h"
#include "slideio/viewer/app/ResultsOverlayService.h"
#include "slideio/viewer/app/UndoRedoStack.h"
#include "slideio/viewer/core/Annotation.h"
#include "slideio/viewer/core/AnnotationDecoration.h"
#include "slideio/viewer/core/AnnotationGeometry.h"
#include "slideio/viewer/core/AnnotationRegion.h"
#include "slideio/viewer/core/AnnotationWand.h"
#include "slideio/viewer/core/BoxResize.h"
#include "slideio/viewer/core/BuiltLevels.h"
#include "slideio/viewer/core/BuiltLevelCache.h"
#include "slideio/viewer/core/IBuiltLevelStore.h"
#include "slideio/viewer/core/VertexEditing.h"
#include "slideio/viewer/core/CoordinateSystem.h"
#include "slideio/viewer/core/DisplayRangePolicy.h"
#include "slideio/viewer/core/Histogram.h"
#include "slideio/viewer/core/ISlideSource.h"
#include "slideio/viewer/core/ITileCache.h"
#include "slideio/viewer/core/StainSeparation.h"
#include "slideio/viewer/core/LevelRaster.h"
#include "slideio/viewer/core/ResultGeometry.h"
#include "slideio/viewer/core/TileData.h"
#include "slideio/viewer/core/TileKey.h"
#include "slideio/viewer/core/TilePyramid.h"
#include "slideio/viewer/core/TileSampling.h"
#include "slideio/viewer/core/Types.h"
#include "slideio/viewer/infra/BuiltPyramidSource.h"
#include "slideio/viewer/infra/LruTileCache.h"
#include "slideio/viewer/infra/SlideIOAdapter.h"
#include "slideio/viewer/infra/TileLoadScheduler.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QEnterEvent>
#include <QFileInfo>
#include <QFocusEvent>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QImage>
#include <QKeyEvent>
#include <QLineEdit>
#include <QStyle>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QPolygonF>
#include <QTimer>
#include <QOpenGLFunctions_3_3_Core>
#include <QOpenGLShaderProgram>
#include <QOpenGLVersionFunctionsFactory>
#include <QWheelEvent>

#include <mutex>

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <optional>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace slideio::viewer::ui
{
// Result of a background slide-open operation. Holds everything the UI thread
// needs to install a freshly-opened slide. Movable but not copyable for safety.
struct SceneOpenResult
{
    bool success = false;
    std::string filePath;
    std::string errorMsg;
    bool isAuxImage = false;          // true when opened via openAuxImage path

    // Scene/aux enumeration (only filled by openSlide path)
    std::vector<core::SceneInfo> scenes;
    std::vector<core::SceneInfo> auxImages;

    // Core data structures built off the UI thread
    std::shared_ptr<core::ISlideSource> slideSource;
    core::SlideInfo slideInfo;
    std::shared_ptr<core::TilePyramid> pyramid;
    std::shared_ptr<infra::LruTileCache> tileCache;
    QImage thumbnail;

    // Why a configured override could not be used, if it could not. Empty
    // otherwise. Surfaced like defaultProfileProblem, so the user is never
    // told their slide is at fault for a problem in their own setting.
    std::string colorProfileProblem;

    // The slide's content-derived identity, computed on this background thread
    // from the same scene list and file size the colour-profile resolve used.
    // Empty when the slide could not be identified. Carried so the UI thread
    // never has to compute it itself: MainWindow::currentSlideId() used to
    // redo the work of slideContentSize() synchronously on every open, which
    // for a DICOM study is a full recursive directory walk.
    std::string slideId;
};
} // namespace slideio::viewer::ui

namespace
{

const char* kTileVertexShaderSource = R"glsl(
#version 330 core

layout(location = 0) in vec2 aPos;

uniform vec4 uScreenRect;
uniform vec2 uViewportSize;
uniform vec2 uTexCoordOffset;  // (0,0) for normal tiles, sub-region offset for fallback
uniform vec2 uTexCoordScale;   // (1,1) for normal tiles, sub-region scale for fallback

out vec2 vTexCoord;

void main()
{
    float screenX = uScreenRect.x + aPos.x * uScreenRect.z;
    float screenY = uScreenRect.y + aPos.y * uScreenRect.w;

    float ndcX = (screenX / uViewportSize.x) * 2.0 - 1.0;
    float ndcY = 1.0 - (screenY / uViewportSize.y) * 2.0;

    gl_Position = vec4(ndcX, ndcY, 0.0, 1.0);

    vTexCoord = uTexCoordOffset + vec2(aPos.x, aPos.y) * uTexCoordScale;
}
)glsl";

const char* kTileFragmentShaderSource = R"glsl(
#version 330 core

in vec2 vTexCoord;

uniform sampler2D uTileTexture;
uniform float uAlpha;
uniform float uDisplayMin;
uniform float uDisplayMax;
uniform vec3 uChannelColor;

out vec4 fragColor;

void main()
{
    vec4 texel = texture(uTileTexture, vTexCoord);
    float range = uDisplayMax - uDisplayMin;
    float invRange = (range > 0.0) ? (1.0 / range) : 1.0;
    vec3 mapped = clamp((texel.rgb - uDisplayMin) * invRange, 0.0, 1.0);
    fragColor = vec4(mapped * uChannelColor, texel.a * uAlpha);
}
)glsl";

const char* kChannelFragmentShaderSource = R"glsl(
#version 330 core

in vec2 vTexCoord;

uniform sampler2D uTileTexture;
uniform float uDisplayMin;
uniform float uDisplayMax;
uniform vec3 uChannelColor;

out vec4 fragColor;

void main()
{
    float value = texture(uTileTexture, vTexCoord).r;
    float range = uDisplayMax - uDisplayMin;
    float invRange = (range > 0.0) ? (1.0 / range) : 1.0;
    float mapped = clamp((value - uDisplayMin) * invRange, 0.0, 1.0);
    fragColor = vec4(uChannelColor * mapped, 1.0);
}
)glsl";

const char* kSnapshotFragmentShaderSource = R"glsl(
#version 330 core

in vec2 vTexCoord;

uniform sampler2D uSnapshotTexture;

out vec4 fragColor;

void main()
{
    fragColor = texture(uSnapshotTexture, vTexCoord);
}
)glsl";

// Composite shader: passthrough with per-pixel alpha preserved so that
// transparent regions of the source FBO let the underlying snapshot show through.
const char* kCompositeFragmentShaderSource = R"glsl(
#version 330 core

in vec2 vTexCoord;

uniform sampler2D uSourceTexture;

out vec4 fragColor;

void main()
{
    fragColor = texture(uSourceTexture, vTexCoord);
}
)glsl";

using DataType = slideio::viewer::core::DataType;
using slideio::viewer::ui::OverviewRenderer;
using slideio::viewer::ui::mapPixelNormalized;
using slideio::viewer::ui::mapPixelToUint8;
using slideio::viewer::ui::renderOverviewImage;

constexpr int kMaxTextureUploadsPerFrame = 8;
constexpr double kZoomInFactor = 1.25;
constexpr double kZoomOutFactor = 1.0 / 1.25;
constexpr double kPanPixels = 20.0;
constexpr double kWheelZoomFactor = 1.1;

/// Everything still being drawn, and the brush circle.
constexpr QColor kPreviewColor(0xE6, 0x7E, 0x22);

QString readOnlyEditMessage()
{
    return QCoreApplication::translate("ViewportWidget",
                                       "These annotations are open read-only and cannot be changed.");
}

// --- Data type support helpers ---

struct GlTextureFormat
{
    GLenum internalFormat;
    GLenum format;
    GLenum type;
    bool requiresCpuConversion;
};

GlTextureFormat glTextureFormatForDataType(DataType dataType, int numChannels)
{
    // Select base internal format and type per data type
    GLenum baseInternal1 = GL_R8;
    GLenum baseInternal3 = GL_RGB8;
    GLenum glType = GL_UNSIGNED_BYTE;
    bool cpuConvert = false;

    switch (dataType) {
    case DataType::Byte:
        baseInternal1 = GL_R8;       baseInternal3 = GL_RGB8;       glType = GL_UNSIGNED_BYTE;    break;
    case DataType::Int8:
        baseInternal1 = GL_R8_SNORM; baseInternal3 = GL_RGB8_SNORM; glType = GL_BYTE;             break;
    case DataType::UInt16:
        baseInternal1 = GL_R16;      baseInternal3 = GL_RGB16;      glType = GL_UNSIGNED_SHORT;   break;
    case DataType::Int16:
        baseInternal1 = GL_R16_SNORM;baseInternal3 = GL_RGB16_SNORM;glType = GL_SHORT;            break;
    case DataType::Float32:
        baseInternal1 = GL_R32F;     baseInternal3 = GL_RGB32F;     glType = GL_FLOAT;            break;
    case DataType::Float16:
        baseInternal1 = GL_R16F;     baseInternal3 = GL_RGB16F;     glType = GL_HALF_FLOAT;       break;
    case DataType::UInt32:
    case DataType::Int32:
    case DataType::Int64:
    case DataType::UInt64:
    case DataType::Float64:
        baseInternal1 = GL_R32F;     baseInternal3 = GL_RGB32F;     glType = GL_FLOAT;
        cpuConvert = true;
        break;
    default:
        break;
    }

    // Select format and internal format based on channel count
    GLenum format = GL_RGB;
    GLenum internalFormat = baseInternal3;
    if (numChannels == 1) {
        format = GL_RED;
        internalFormat = baseInternal1;
    } else if (numChannels == 2) {
        format = GL_RG;
        // Derive 2-channel internal format from 1-channel by pattern
        // GL_R8 -> GL_RG8, GL_R16 -> GL_RG16, GL_R32F -> GL_RG32F, etc.
        if (baseInternal1 == GL_R8)        internalFormat = GL_RG8;
        else if (baseInternal1 == GL_R8_SNORM)  internalFormat = GL_RG8_SNORM;
        else if (baseInternal1 == GL_R16)       internalFormat = GL_RG16;
        else if (baseInternal1 == GL_R16_SNORM) internalFormat = GL_RG16_SNORM;
        else if (baseInternal1 == GL_R16F)      internalFormat = GL_RG16F;
        else if (baseInternal1 == GL_R32F)      internalFormat = GL_RG32F;
        else internalFormat = GL_RG8;
    } else if (numChannels == 4) {
        format = GL_RGBA;
        if (baseInternal3 == GL_RGB8)        internalFormat = GL_RGBA8;
        else if (baseInternal3 == GL_RGB8_SNORM)  internalFormat = GL_RGBA8_SNORM;
        else if (baseInternal3 == GL_RGB16)       internalFormat = GL_RGBA16;
        else if (baseInternal3 == GL_RGB16_SNORM) internalFormat = GL_RGBA16_SNORM;
        else if (baseInternal3 == GL_RGB16F)      internalFormat = GL_RGBA16F;
        else if (baseInternal3 == GL_RGB32F)      internalFormat = GL_RGBA32F;
        else internalFormat = GL_RGBA8;
    }

    return {internalFormat, format, glType, cpuConvert};
}

std::vector<uint8_t> convertBufferToFloat32(const uint8_t* src, size_t pixelCount,
                                             DataType srcType)
{
    std::vector<uint8_t> result(pixelCount * sizeof(float));
    float* dst = reinterpret_cast<float*>(result.data());

    switch (srcType) {
    case DataType::UInt32: {
        const uint32_t* s = reinterpret_cast<const uint32_t*>(src);
        for (size_t i = 0; i < pixelCount; ++i) dst[i] = static_cast<float>(s[i]);
        break;
    }
    case DataType::Int32: {
        const int32_t* s = reinterpret_cast<const int32_t*>(src);
        for (size_t i = 0; i < pixelCount; ++i) dst[i] = static_cast<float>(s[i]);
        break;
    }
    case DataType::Int64: {
        const int64_t* s = reinterpret_cast<const int64_t*>(src);
        for (size_t i = 0; i < pixelCount; ++i) dst[i] = static_cast<float>(s[i]);
        break;
    }
    case DataType::UInt64: {
        const uint64_t* s = reinterpret_cast<const uint64_t*>(src);
        for (size_t i = 0; i < pixelCount; ++i) dst[i] = static_cast<float>(s[i]);
        break;
    }
    case DataType::Float64: {
        const double* s = reinterpret_cast<const double*>(src);
        for (size_t i = 0; i < pixelCount; ++i) dst[i] = static_cast<float>(s[i]);
        break;
    }
    default:
        break;
    }
    return result;
}

// Convert raw pixel-space min/max to the range that the GL sampler outputs
// after normalized texture format upload.
std::pair<float, float> toSamplerRange(double rawMin, double rawMax, DataType dataType)
{
    switch (dataType) {
    case DataType::Byte:
        return {static_cast<float>(rawMin / 255.0), static_cast<float>(rawMax / 255.0)};
    case DataType::Int8:
        return {static_cast<float>(rawMin / 127.0), static_cast<float>(rawMax / 127.0)};
    case DataType::UInt16:
        return {static_cast<float>(rawMin / 65535.0), static_cast<float>(rawMax / 65535.0)};
    case DataType::Int16:
        return {static_cast<float>(rawMin / 32767.0), static_cast<float>(rawMax / 32767.0)};
    default:
        // Float32, CPU-converted types: values pass through as-is
        return {static_cast<float>(rawMin), static_cast<float>(rawMax)};
    }
}

// Min/max scanning helpers for auto-detection
template<typename T>
std::pair<double, double> scanMinMax(const uint8_t* data, size_t pixelCount)
{
    const T* typed = reinterpret_cast<const T*>(data);
    T minVal = typed[0];
    T maxVal = typed[0];
    for (size_t i = 1; i < pixelCount; ++i) {
        if (typed[i] < minVal) minVal = typed[i];
        if (typed[i] > maxVal) maxVal = typed[i];
    }
    return {static_cast<double>(minVal), static_cast<double>(maxVal)};
}

template<typename T>
void scanMinMaxStrided(const uint8_t* data, size_t pixelCount, int numChannels, int channelIndex,
                       double& outMin, double& outMax)
{
    const T* typed = reinterpret_cast<const T*>(data);
    T minVal = typed[channelIndex];
    T maxVal = typed[channelIndex];
    const size_t numChannels_z = static_cast<size_t>(numChannels);
    const size_t channelIndex_z = static_cast<size_t>(channelIndex);
    for (size_t p = 1; p < pixelCount; ++p) {
        T v = typed[p * numChannels_z + channelIndex_z];
        if (v < minVal) minVal = v;
        if (v > maxVal) maxVal = v;
    }
    outMin = std::min(outMin, static_cast<double>(minVal));
    outMax = std::max(outMax, static_cast<double>(maxVal));
}

void computeMinMaxStrided(const uint8_t* data, size_t pixelCount, int numChannels,
                          int channelIndex, DataType dataType, double& outMin, double& outMax)
{
    if (pixelCount == 0) return;
    switch (dataType) {
    case DataType::Byte:    scanMinMaxStrided<uint8_t>(data, pixelCount, numChannels, channelIndex, outMin, outMax); break;
    case DataType::Int8:    scanMinMaxStrided<int8_t>(data, pixelCount, numChannels, channelIndex, outMin, outMax); break;
    case DataType::UInt16:  scanMinMaxStrided<uint16_t>(data, pixelCount, numChannels, channelIndex, outMin, outMax); break;
    case DataType::Int16:   scanMinMaxStrided<int16_t>(data, pixelCount, numChannels, channelIndex, outMin, outMax); break;
    case DataType::UInt32:  scanMinMaxStrided<uint32_t>(data, pixelCount, numChannels, channelIndex, outMin, outMax); break;
    case DataType::Int32:   scanMinMaxStrided<int32_t>(data, pixelCount, numChannels, channelIndex, outMin, outMax); break;
    case DataType::Float32: scanMinMaxStrided<float>(data, pixelCount, numChannels, channelIndex, outMin, outMax); break;
    case DataType::Float64: scanMinMaxStrided<double>(data, pixelCount, numChannels, channelIndex, outMin, outMax); break;
    default: break;
    }
}

std::pair<double, double> computeMinMax(const uint8_t* data, size_t totalElements,
                                         DataType dataType)
{
    if (totalElements == 0) return {0.0, 1.0};
    switch (dataType) {
    case DataType::Byte:    return scanMinMax<uint8_t>(data, totalElements);
    case DataType::Int8:    return scanMinMax<int8_t>(data, totalElements);
    case DataType::UInt16:  return scanMinMax<uint16_t>(data, totalElements);
    case DataType::Int16:   return scanMinMax<int16_t>(data, totalElements);
    case DataType::UInt32:  return scanMinMax<uint32_t>(data, totalElements);
    case DataType::Int32:   return scanMinMax<int32_t>(data, totalElements);
    case DataType::Float32: return scanMinMax<float>(data, totalElements);
    case DataType::Float64: return scanMinMax<double>(data, totalElements);
    default: return {0.0, 1.0};
    }
}

// Full data-type range used for per-channel histogram binning. Matches the
// fallback ranges in setSlideOpenResult around line 1022 so handle math in
// the UI lines up with renderer's toSamplerRange normalization.
std::pair<double, double> dataTypeHistogramRange(DataType dt)
{
    switch (dt) {
        case DataType::Byte:    return {0.0, 255.0};
        case DataType::Int8:    return {-128.0, 127.0};
        case DataType::UInt16:  return {0.0, 65535.0};
        case DataType::Int16:   return {0.0, 32767.0};
        case DataType::UInt32:  return {0.0, 4294967295.0};
        case DataType::Int32:   return {0.0, 2147483647.0};
        case DataType::Float32: return {0.0, 1.0};
        case DataType::Float64: return {0.0, 1.0};
        default:                return {0.0, 255.0};
    }
}

// Render a resampled block to an 8-bit QImage (RGB888 or Grayscale8),
// auto-stretching each channel through the block's native data type. Without
// this rescale, non-Byte data types (e.g., UInt16) produce distorted thumbnails
// because the buffer carries multiple bytes per sample, but a straight byte
// copy assumes one byte per channel.
//
// Channel-mix mode (mirrors the minimap / viewport channelShader path): when
// the slide is not single-channel brightfield, each channel's normalized value
// is multiplied by its assigned colorR/G/B * intensity and summed into RGB.
// This matters for Bgr24 CZIs, where SlideIO labels channels 0/1/2 with
// colors blue/green/red — a naive src[0]→R / src[1]→G / src[2]→B copy would
// swap R and B.
QImage tileDataToQImage(const slideio::viewer::core::TileData& block,
                        int slideNumChannels,
                        const std::vector<slideio::viewer::core::ChannelInfo>& channels,
                        bool isBrightfield)
{
    if (block.isEmpty() || block.isError()) return {};
    const int width = block.width();
    const int height = block.height();
    const int srcCh = block.numChannels();
    if (width <= 0 || height <= 0 || srcCh <= 0) return {};

    const DataType dt = block.dataType();
    const uint8_t* src = block.buffer().data();
    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);

    const bool useChannelMix = !(isBrightfield && slideNumChannels <= 1)
                               && slideNumChannels >= 1
                               && !channels.empty();
    const int mixCh = useChannelMix
        ? std::min({slideNumChannels, srcCh, static_cast<int>(channels.size())})
        : 0;

    QImage::Format imgFmt = useChannelMix
        ? QImage::Format_RGB888 : QImage::Format_Grayscale8;
    QImage out(width, height, imgFmt);
    out.fill(isBrightfield ? Qt::white : Qt::black);

    if (useChannelMix) {
        struct ChannelMix
        {
            double minVal = 0.0;
            double maxVal = 1.0;
            float r = 0.0f, g = 0.0f, b = 0.0f;
            bool active = false;
        };
        std::vector<ChannelMix> mix(static_cast<size_t>(mixCh));
        for (int ch = 0; ch < mixCh; ++ch) {
            ChannelMix& m = mix[static_cast<size_t>(ch)];
            double mn = std::numeric_limits<double>::max();
            double mx = std::numeric_limits<double>::lowest();
            computeMinMaxStrided(src, pixelCount, srcCh, ch, dt, mn, mx);
            m.minVal = mn; m.maxVal = mx;
            // Native colours, as in the viewport: no per-channel stretch.
            if (slideio::viewer::core::rendersNativeRange(isBrightfield, slideNumChannels, dt)) {
                const auto [fullMin, fullMax] = slideio::viewer::core::dataTypeFullRange(dt);
                m.minVal = fullMin;
                m.maxVal = fullMax;
            }
            const auto& chInfo = channels[static_cast<size_t>(ch)];
            if (!chInfo.visible) continue;
            float intensity = std::clamp(chInfo.intensity, 0.0f, 4.0f);
            m.r = chInfo.colorR * intensity;
            m.g = chInfo.colorG * intensity;
            m.b = chInfo.colorB * intensity;
            m.active = true;
        }
        for (int y = 0; y < height; ++y) {
            uint8_t* dst = out.scanLine(y);
            for (int x = 0; x < width; ++x) {
                size_t srcElem = static_cast<size_t>((y * width + x) * srcCh);
                float accR = 0.0f, accG = 0.0f, accB = 0.0f;
                for (int ch = 0; ch < mixCh; ++ch) {
                    const ChannelMix& m = mix[static_cast<size_t>(ch)];
                    if (!m.active) continue;
                    float v = static_cast<float>(mapPixelNormalized(
                        src, srcElem + static_cast<size_t>(ch), dt, m.minVal, m.maxVal));
                    accR += v * m.r;
                    accG += v * m.g;
                    accB += v * m.b;
                }
                int dstIdx = x * 3;
                dst[dstIdx + 0] = static_cast<uint8_t>(std::clamp(accR * 255.0f, 0.0f, 255.0f));
                dst[dstIdx + 1] = static_cast<uint8_t>(std::clamp(accG * 255.0f, 0.0f, 255.0f));
                dst[dstIdx + 2] = static_cast<uint8_t>(std::clamp(accB * 255.0f, 0.0f, 255.0f));
            }
        }
    } else {
        double mn = std::numeric_limits<double>::max();
        double mx = std::numeric_limits<double>::lowest();
        computeMinMaxStrided(src, pixelCount, srcCh, 0, dt, mn, mx);
        for (int y = 0; y < height; ++y) {
            uint8_t* dst = out.scanLine(y);
            for (int x = 0; x < width; ++x) {
                size_t srcElem = static_cast<size_t>((y * width + x) * srcCh);
                dst[x] = mapPixelToUint8(src, srcElem, dt, mn, mx);
            }
        }
    }

    return out;
}

// Fallback used when readBlock fails (e.g., a single corrupted tile at the
// pyramid level SlideIO picked taints the whole resampled read). Walks the
// coarsest level tile-by-tile through the source, skipping individual tile
// failures, assembles the survivors at coarse-level dimensions, and scales
// down to (targetW, targetH). Returns null if the level is unusable or no
// tile could be read.
// True when the source's coarsest level is small enough to read in full. This
// is what separates a real pyramid — whose coarsest level is a handful of
// tiles — from a slide with no downsampled level, where the only level is full
// resolution and any whole-slide read decodes the entire image. Every
// whole-slide pass (overview thumbnail, scene thumbnails, the coarse-tile
// assembly fallback) is gated on it.
bool hasAffordableOverview(slideio::viewer::core::ISlideSource& source)
{
    namespace core = slideio::viewer::core;
    // The coarsest level the FILE stores: a level the viewer builds itself is
    // not readable until its build fills it, so it says nothing about what a
    // whole-slide read here would cost.
    auto levels = source.levels();
    const int coarsest = core::coarsestStoredLevelIndex(levels);
    if (coarsest < 0) return false;
    const auto& lvl = levels[static_cast<size_t>(coarsest)];
    if (lvl.width <= 0 || lvl.height <= 0) return false;

    const int tilesX = lvl.tilesX > 0
        ? lvl.tilesX
        : (lvl.tileWidth > 0 ? (lvl.width + lvl.tileWidth - 1) / lvl.tileWidth : 1);
    const int tilesY = lvl.tilesY > 0
        ? lvl.tilesY
        : (lvl.tileHeight > 0 ? (lvl.height + lvl.tileHeight - 1) / lvl.tileHeight : 1);

    return core::planTileSampling(tilesX, tilesY, core::kMaxOverviewTiles).complete;
}

QImage buildCoarseLevelThumbnailFallback(slideio::viewer::core::ISlideSource& source,
                                          int slideNumChannels,
                                          const std::vector<slideio::viewer::core::ChannelInfo>& channels,
                                          bool isBrightfield,
                                          int targetW, int targetH,
                                          int zIndex = 0)
{
    namespace core = slideio::viewer::core;
    // Assembling this image means reading every tile of the coarsest level and
    // allocating a buffer its full size — fine for a real pyramid's top level,
    // ruinous for a slide whose only level is full resolution.
    if (!hasAffordableOverview(source)) return {};
    auto levels = source.levels();
    // Stored, not built: see hasAffordableOverview.
    const int coarsestLevel = core::coarsestStoredLevelIndex(levels);
    if (coarsestLevel < 0) return {};
    const auto& lvl = levels[static_cast<size_t>(coarsestLevel)];
    if (lvl.width <= 0 || lvl.height <= 0
        || lvl.tileWidth <= 0 || lvl.tileHeight <= 0) return {};

    const int tilesX = lvl.tilesX > 0 ? lvl.tilesX
                                      : (lvl.width + lvl.tileWidth - 1) / lvl.tileWidth;
    const int tilesY = lvl.tilesY > 0 ? lvl.tilesY
                                      : (lvl.height + lvl.tileHeight - 1) / lvl.tileHeight;

    std::vector<core::TileData> tiles;
    tiles.reserve(static_cast<size_t>(tilesX) * static_cast<size_t>(tilesY));
    DataType dt = DataType::None;
    int srcCh = 0;
    int validTiles = 0;
    for (int r = 0; r < tilesY; ++r) {
        for (int c = 0; c < tilesX; ++c) {
            core::TileKey key(coarsestLevel, c, r, zIndex);
            auto td = source.readTile(key);
            if (!td.isEmpty() && !td.isError()) {
                if (dt == DataType::None) dt = td.dataType();
                if (srcCh == 0) srcCh = td.numChannels();
                ++validTiles;
            }
            tiles.push_back(std::move(td));
        }
    }
    if (validTiles == 0 || srcCh <= 0) return {};

    // Channel-mix mode mirrors tileDataToQImage / the viewport channelShader:
    // apply each channel's color * intensity. See the comment on
    // tileDataToQImage for the BGR-ordering rationale.
    const bool useChannelMix = !(isBrightfield && slideNumChannels <= 1)
                               && slideNumChannels >= 1
                               && !channels.empty();
    const int mixCh = useChannelMix
        ? std::min({slideNumChannels, srcCh, static_cast<int>(channels.size())})
        : 0;

    struct ChannelMix
    {
        double minVal = std::numeric_limits<double>::max();
        double maxVal = std::numeric_limits<double>::lowest();
        float r = 0.0f, g = 0.0f, b = 0.0f;
        bool active = false;
    };
    std::vector<ChannelMix> mix;
    double mn = std::numeric_limits<double>::max();
    double mx = std::numeric_limits<double>::lowest();

    if (useChannelMix) {
        mix.resize(static_cast<size_t>(mixCh));
        for (int ch = 0; ch < mixCh; ++ch) {
            const auto& chInfo = channels[static_cast<size_t>(ch)];
            ChannelMix& m = mix[static_cast<size_t>(ch)];
            if (!chInfo.visible) continue;
            float intensity = std::clamp(chInfo.intensity, 0.0f, 4.0f);
            m.r = chInfo.colorR * intensity;
            m.g = chInfo.colorG * intensity;
            m.b = chInfo.colorB * intensity;
            m.active = true;
        }
        for (const auto& td : tiles) {
            if (td.isEmpty() || td.isError()) continue;
            size_t pixelCount = static_cast<size_t>(td.width()) * static_cast<size_t>(td.height());
            for (int ch = 0; ch < mixCh; ++ch) {
                computeMinMaxStrided(td.buffer().data(), pixelCount, srcCh, ch, dt,
                                     mix[static_cast<size_t>(ch)].minVal,
                                     mix[static_cast<size_t>(ch)].maxVal);
            }
        }
        // Native colours, as in the viewport: no per-channel stretch.
        if (core::rendersNativeRange(isBrightfield, slideNumChannels, dt)) {
            const auto [fullMin, fullMax] = core::dataTypeFullRange(dt);
            for (auto& m : mix) {
                m.minVal = fullMin;
                m.maxVal = fullMax;
            }
        }
    } else {
        for (const auto& td : tiles) {
            if (td.isEmpty() || td.isError()) continue;
            size_t pixelCount = static_cast<size_t>(td.width()) * static_cast<size_t>(td.height());
            computeMinMaxStrided(td.buffer().data(), pixelCount, srcCh, 0, dt, mn, mx);
        }
    }

    QImage::Format imgFmt = useChannelMix
        ? QImage::Format_RGB888 : QImage::Format_Grayscale8;
    QImage levelImg(lvl.width, lvl.height, imgFmt);
    levelImg.fill(isBrightfield ? Qt::white : Qt::black);

    int tileIdx = 0;
    for (int r = 0; r < tilesY; ++r) {
        for (int c = 0; c < tilesX; ++c) {
            const auto& td = tiles[static_cast<size_t>(tileIdx++)];
            if (td.isEmpty() || td.isError()) continue;
            const int tw = td.width();
            const int th = td.height();
            const int tileX0 = c * lvl.tileWidth;
            const int tileY0 = r * lvl.tileHeight;
            const uint8_t* src = td.buffer().data();
            for (int y = 0; y < th && (tileY0 + y) < lvl.height; ++y) {
                uint8_t* dst = levelImg.scanLine(tileY0 + y);
                for (int x = 0; x < tw && (tileX0 + x) < lvl.width; ++x) {
                    size_t srcElem = static_cast<size_t>((y * tw + x) * srcCh);
                    if (useChannelMix) {
                        float accR = 0.0f, accG = 0.0f, accB = 0.0f;
                        for (int ch = 0; ch < mixCh; ++ch) {
                            const ChannelMix& m = mix[static_cast<size_t>(ch)];
                            if (!m.active) continue;
                            float v = static_cast<float>(mapPixelNormalized(
                                src, srcElem + static_cast<size_t>(ch), dt, m.minVal, m.maxVal));
                            accR += v * m.r;
                            accG += v * m.g;
                            accB += v * m.b;
                        }
                        int dstIdx = (tileX0 + x) * 3;
                        dst[dstIdx + 0] = static_cast<uint8_t>(std::clamp(accR * 255.0f, 0.0f, 255.0f));
                        dst[dstIdx + 1] = static_cast<uint8_t>(std::clamp(accG * 255.0f, 0.0f, 255.0f));
                        dst[dstIdx + 2] = static_cast<uint8_t>(std::clamp(accB * 255.0f, 0.0f, 255.0f));
                    } else {
                        dst[tileX0 + x] = mapPixelToUint8(src, srcElem, dt, mn, mx);
                    }
                }
            }
        }
    }

    if (targetW > 0 && targetH > 0 && (targetW != lvl.width || targetH != lvl.height)) {
        return levelImg.scaled(targetW, targetH, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
    return levelImg;
}

// Read the coarsest pyramid level synchronously: detect global and per-channel
// display ranges, build a thumbnail QImage, and insert the tiles into the
// cache so the very first paint has a base layer to show. Throws on errors;
// caller wraps in try/catch.
void readCoarseLevelAndBuildThumbnail(slideio::viewer::core::ISlideSource& slideSource,
                                      slideio::viewer::core::SlideInfo& slideInfo,
                                      const slideio::viewer::core::TilePyramid& pyramid,
                                      slideio::viewer::core::ITileCache& tileCache,
                                      QImage& thumbnailOut)
{
    namespace core = slideio::viewer::core;
    // The coarsest level the FILE stores. Levels the viewer builds are appended
    // after it and stay not-ready until their background build fills them, so
    // reading one here would yield nothing; the display range is sampled from
    // the file exactly as it was before built levels existed (spec 2026-11-27
    // section 5.1). The tiles cached below are keyed by this level too.
    std::vector<core::LevelInfo> pyramidLevels;
    pyramidLevels.reserve(static_cast<size_t>(std::max(0, pyramid.numLevels())));
    for (int i = 0; i < pyramid.numLevels(); ++i) {
        pyramidLevels.push_back(pyramid.levelInfo(i));
    }
    const int coarsestLevel = core::coarsestStoredLevelIndex(pyramidLevels);
    if (coarsestLevel < 0) return;
    const auto& coarseLvl = pyramid.levelInfo(coarsestLevel);
    // The tiles read and cached here are keyed in the mode the source serves,
    // which is what the controller is set to when the result is installed. That
    // is Raw for every open but a stain view over managed input; keyed Raw
    // there, the cached preview would sit under keys the controller never asks for.
    const core::ColorMode sourceMode = slideSource.colorMode();
    // A pyramid's coarsest level is a handful of tiles, so it gets read whole.
    // A slide with no downsampled level has only its full-resolution level:
    // a 82432x103936 WSI is a 322x406 grid of 256px tiles, and reading all
    // 130732 of them costs ~27 minutes at the ~12ms a full-res tile takes to
    // decode. Sample such a level instead -- a few hundred tiles spread across
    // the slide give a display range in a few seconds.
    const auto samplingPlan = core::planTileSampling(coarseLvl.tilesX, coarseLvl.tilesY,
                                                     core::kMaxCoarseScanTiles);
    // Separate, far more generous budget: thinning the scan only costs
    // precision, but refusing to read the level in full costs the overview
    // image entirely, so that decision gets its own threshold. Decided the same
    // whether or not the slide gets built levels: a coarsest stored level that
    // is affordable here still gives an instant overview and a block-based
    // display range, and the built overview then does not replace it (spec
    // 2026-11-27 section 5.5; ui::shouldPublishBuiltOverview).
    const bool overviewAffordable = core::planTileSampling(coarseLvl.tilesX, coarseLvl.tilesY,
                                                           core::kMaxOverviewTiles).complete;
    if (!samplingPlan.complete) {
        spdlog::info("autodetect: coarsest level is {}x{} tiles -- scanning every {}x{} "
                     "({} of {} tiles), overviewAffordable={}",
                     coarseLvl.tilesX, coarseLvl.tilesY,
                     samplingPlan.strideX, samplingPlan.strideY,
                     core::sampledTileCount(coarseLvl.tilesX, coarseLvl.tilesY, samplingPlan),
                     static_cast<long long>(coarseLvl.tilesX) * coarseLvl.tilesY,
                     overviewAffordable);
    }
    slideInfo.overviewAvailable = overviewAffordable;

    // Target thumbnail dimensions are derived from the FULL SLIDE dims (not the
    // coarsest pyramid level), so even when the coarsest level is small (e.g.,
    // ~200x160 in a 9-level pyramid) we still ask SlideIO for a sharp 800x800-
    // ish thumbnail. SlideIO picks the appropriate pyramid level internally.
    constexpr int kMaxThumbDim = 1000;
    int thumbW = slideInfo.width;
    int thumbH = slideInfo.height;
    if (thumbW > kMaxThumbDim || thumbH > kMaxThumbDim) {
        double ratio = std::min(static_cast<double>(kMaxThumbDim) / thumbW,
                                static_cast<double>(kMaxThumbDim) / thumbH);
        thumbW = std::max(1, static_cast<int>(thumbW * ratio));
        thumbH = std::max(1, static_cast<int>(thumbH * ratio));
    }

    int numCh = slideInfo.numChannels;
    DataType dt = slideInfo.channelDataType;

    // Pass 1: read all coarsest-level tiles and compute global min/max
    // Iterate over all Z slices when scanning for display ranges. A Z=0
    // default would miss the signal in fluorescence Z-stacks whose top slice
    // is out of focus and reads as all zeros (the case that prompted this:
    // a VSI 2-channel UInt16 Z-stack rendered as black because Z=0 was empty
    // and QuPath's reported peaks lived in middle slices). Tiles are cached
    // only for Z=0 / T=0 — the active slice on slide open — to match the
    // viewport's initial render state without bloating the cache for stacks.
    std::vector<core::TileData> coarseTiles;
    double globalMin = std::numeric_limits<double>::max();
    double globalMax = std::numeric_limits<double>::lowest();
    std::vector<double> channelMin;
    std::vector<double> channelMax;
    if (numCh > 1) {
        channelMin.assign(static_cast<size_t>(numCh), std::numeric_limits<double>::max());
        channelMax.assign(static_cast<size_t>(numCh), std::numeric_limits<double>::lowest());
    }

    const int numZ = std::max(1, slideInfo.numZSlices);
    // Preferred Z for cache + thumbnail rendering. Middle slice for stacks,
    // which is the usual in-focus slice for fluorescence Z-stacks and far
    // more useful as a startup view than Z=0 (which is often blank).
    const int preferredZ = numZ > 1 ? numZ / 2 : 0;
    const int numT = std::max(1, slideInfo.numTFrames);
    const int preferredT = numT > 1 ? numT / 2 : 0;
    // TODO: the coarse-tile loop below iterates only over Z; T is only sampled
    // in the readBlock thumbnail call. If a future T-series slide has an empty
    // T=0, autodetect min/max may be wrong unless the block fallback succeeds.

    // Announced before the first read, at info so it survives a kill. The
    // existing report below only fires once the whole pass is done, and the
    // geometry line above only when the plan had to thin the scan -- so the
    // complete-scan path, the one that reads every tile, was the only path
    // with no trace at all. A slide whose open stalls here used to leave
    // "LruTileCache: created" as the last thing in the log.
    spdlog::info("autodetect: coarse-tile pass starting: level {}, {}x{} tiles of {}x{}, "
                 "stride {}x{}, {} tiles planned, numZ={}",
                 coarsestLevel, coarseLvl.tilesX, coarseLvl.tilesY,
                 coarseLvl.tileWidth, coarseLvl.tileHeight,
                 samplingPlan.strideX, samplingPlan.strideY,
                 core::sampledTileCount(coarseLvl.tilesX, coarseLvl.tilesY, samplingPlan), numZ);

    // A level the slide does not store in tiles is one image: a driver asked for
    // one tile of it decodes the level entire and returns the requested corner,
    // so walking the grid costs one whole-level decode per tile. Read it once and
    // cut it up instead. On this project's worst case -- an NDPI whose 17x8
    // coarsest level is a single JPEG -- that was 136 decodes of the same 8 Mpx
    // image, over two minutes of them.
    //
    // Restricted to single-Z scenes: one raster is one Z slice, and a stack would
    // need a read per slice, which is the loop below with extra steps. The byte
    // cap is what keeps an untiled *fine* level from being pulled into memory
    // whole -- a 16576x8064 one would be 400MB.
    constexpr size_t kMaxWholeLevelReadBytes = 256ull * 1024ull * 1024ull;
    const size_t coarseLevelBytes = static_cast<size_t>(coarseLvl.width)
                                  * static_cast<size_t>(coarseLvl.height)
                                  * static_cast<size_t>(std::max(1, numCh))
                                  * core::dataTypeSize(dt);
    std::vector<core::LevelRasterTile> wholeLevelTiles;
    if (!coarseLvl.nativelyTiled && numZ == 1 && coarseLevelBytes <= kMaxWholeLevelReadBytes) {
        const auto wholeStart = std::chrono::steady_clock::now();
        core::TileData levelBlock = slideSource.readBlock(0, 0, slideInfo.width, slideInfo.height,
                                                          coarseLvl.width, coarseLvl.height,
                                                          preferredZ, preferredT);
        if (!levelBlock.isEmpty() && !levelBlock.isError()) {
            wholeLevelTiles = core::sliceLevelRaster(levelBlock.buffer().data(),
                                                     coarseLvl.width, coarseLvl.height,
                                                     levelBlock.numChannels(), levelBlock.dataType(),
                                                     coarseLvl.tileWidth, coarseLvl.tileHeight);
        }
        spdlog::info("autodetect: level {} is not natively tiled; read it whole "
                     "({} bytes) in {} ms -> {} tiles",
                     coarsestLevel, coarseLevelBytes,
                     std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - wholeStart).count(),
                     wholeLevelTiles.size());
        // An empty result is not an error: the per-tile loop below runs exactly as
        // before, which is slow on such a level but correct.
    }

    const auto passStart = std::chrono::steady_clock::now();
    for (int r = 0; r < coarseLvl.tilesY; r += samplingPlan.strideY) {
        for (int c = 0; c < coarseLvl.tilesX; c += samplingPlan.strideX) {
            for (int z = 0; z < numZ; ++z) {
                core::TileKey tileKey(coarsestLevel, c, r, z, 0, sourceMode);
                const auto tileStart = std::chrono::steady_clock::now();
                // sliceLevelRaster returns the complete grid in row-major order,
                // so the tile for (c, r) is at a computed index -- no search. The
                // tiles the stride skips are simply not taken, which keeps
                // coarseTiles in exactly the order every pass below expects.
                const size_t wholeIndex = static_cast<size_t>(r) * coarseLvl.tilesX + c;
                auto tileData = wholeIndex < wholeLevelTiles.size()
                    ? std::move(wholeLevelTiles[wholeIndex].data)
                    : slideSource.readTile(tileKey);
                const auto tileMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - tileStart).count();
                // Only the slow ones, so a healthy open stays quiet: a coarse
                // tile is tens of milliseconds, and anything past a second is
                // the thing worth seeing. One blocked read logs nothing until
                // it returns, so silence after the line above localises the
                // stall to a single readTile; a stream of these localises it
                // to the pass as a whole -- which is exactly what it did for
                // the SingleStripe decode this once diagnosed.
                //
                // debug, not info: the pass total and the whole-level line above
                // are what a normal open should say, and those are enough to show
                // a pass has gone slow. This names which tile, which is only
                // wanted once it has. Note that the logger flushes on info, so a
                // kill mid-stall can lose these -- raise it to info while chasing
                // one rather than leaving it raised.
                if (tileMs >= 1000) {
                    spdlog::debug("autodetect: slow tile {} took {} ms", tileKey.toString(), tileMs);
                }
                const bool valid = !tileData.isEmpty() && !tileData.isError();
                if (valid) {
                    size_t pixelCount = static_cast<size_t>(tileData.width())
                                      * static_cast<size_t>(tileData.height());
                    size_t totalElements = pixelCount
                                         * static_cast<size_t>(tileData.numChannels());
                    auto [tMin, tMax] = computeMinMax(tileData.buffer().data(), totalElements, dt);
                    globalMin = std::min(globalMin, tMin);
                    globalMax = std::max(globalMax, tMax);
                    if (numCh > 1) {
                        for (int ch = 0; ch < numCh; ++ch) {
                            const size_t ch_z = static_cast<size_t>(ch);
                            computeMinMaxStrided(tileData.buffer().data(), pixelCount,
                                                 numCh, ch, dt, channelMin[ch_z], channelMax[ch_z]);
                        }
                    }
                }
                if (z == preferredZ) {
                    coarseTiles.push_back(std::move(tileData));
                }
            }
        }
    }

    spdlog::info("autodetect: coarse-tile pass finished in {} ms",
                 std::chrono::duration_cast<std::chrono::milliseconds>(
                     std::chrono::steady_clock::now() - passStart).count());
    spdlog::info("autodetect: coarse-tile pass: numZ={} numTiles={} valid={} dt={} globalMin={} globalMax={}",
                 numZ, coarseTiles.size(),
                 std::count_if(coarseTiles.begin(), coarseTiles.end(),
                               [](const core::TileData& t){ return !t.isEmpty() && !t.isError(); }),
                 static_cast<int>(dt), globalMin, globalMax);

    if (globalMin < globalMax) {
        slideInfo.displayRange.displayMin = globalMin;
        slideInfo.displayRange.displayMax = globalMax;
        slideInfo.displayRange.autoDetected = true;
    }

    if (numCh > 1) {
        for (int ch = 0; ch < numCh; ++ch) {
            const size_t ch_z = static_cast<size_t>(ch);
            spdlog::info("autodetect: coarse-tile pass: channel {} min={} max={}",
                         ch, channelMin[ch_z], channelMax[ch_z]);
            if (ch < static_cast<int>(slideInfo.channels.size())) {
                if (channelMin[ch_z] < channelMax[ch_z]) {
                    slideInfo.channels[ch_z].displayRange.displayMin = channelMin[ch_z];
                    slideInfo.channels[ch_z].displayRange.displayMax = channelMax[ch_z];
                    slideInfo.channels[ch_z].displayRange.autoDetected = true;
                }
            }
        }
    }

    // Read the full-slide thumbnail block up front. SlideIO picks its own
    // pyramid level here, so this usually succeeds even when the coarsest
    // level above failed to yield any readable tiles (VSI files in particular
    // can have an unreliable coarsest level). The block data is consumed
    // below for thumbnail rendering, and — when the per-tile pass above did
    // not set autoDetected — used as a fallback source for display-range
    // autodetection. Without this fallback, 16-bit slides whose data only
    // populates a small fraction of the type range (e.g., UInt16 with peak
    // ~2k) inherit the {0, 65535} fallback from openSceneSync and render
    // as nearly black.
    //
    // Skipped when the level is too large to read in full: SlideIO resamples
    // this block from the only level it has, so asking for the whole slide
    // would decode every tile of a full-resolution level.
    core::TileData blockData;
    if (overviewAffordable) {
        blockData = slideSource.readBlock(0, 0, slideInfo.width, slideInfo.height,
                                          thumbW, thumbH, preferredZ, preferredT);
    }
    const bool blockUsable = !blockData.isEmpty() && !blockData.isError();
    spdlog::info("autodetect: readBlock usable={} blockSize={}x{} blockCh={} blockDt={}",
                 blockUsable, blockData.width(), blockData.height(),
                 blockData.numChannels(), static_cast<int>(blockData.dataType()));

    if (!slideInfo.displayRange.autoDetected && blockUsable) {
        const int blockCh = blockData.numChannels();
        const size_t blockPixels = static_cast<size_t>(blockData.width())
                                 * static_cast<size_t>(blockData.height());
        const size_t totalElements = blockPixels * static_cast<size_t>(blockCh);
        auto [bMin, bMax] = computeMinMax(blockData.buffer().data(), totalElements, dt);
        spdlog::info("autodetect: block fallback global: min={} max={}", bMin, bMax);
        if (bMin < bMax) {
            slideInfo.displayRange.displayMin = bMin;
            slideInfo.displayRange.displayMax = bMax;
            slideInfo.displayRange.autoDetected = true;
            globalMin = bMin;
            globalMax = bMax;
        }
        if (numCh > 1 && blockCh >= numCh) {
            for (int ch = 0; ch < numCh; ++ch) {
                const size_t ch_z = static_cast<size_t>(ch);
                if (ch >= static_cast<int>(slideInfo.channels.size())) break;
                if (slideInfo.channels[ch_z].displayRange.autoDetected) continue;
                double cMin = std::numeric_limits<double>::max();
                double cMax = std::numeric_limits<double>::lowest();
                computeMinMaxStrided(blockData.buffer().data(), blockPixels,
                                     blockCh, ch, dt, cMin, cMax);
                spdlog::info("autodetect: block fallback channel {} min={} max={}",
                             ch, cMin, cMax);
                if (cMin < cMax) {
                    slideInfo.channels[ch_z].displayRange.displayMin = cMin;
                    slideInfo.channels[ch_z].displayRange.displayMax = cMax;
                    slideInfo.channels[ch_z].displayRange.autoDetected = true;
                }
            }
        }
    }

    // Per-channel histograms. Computed from the readBlock buffer when there is
    // one, and otherwise accumulated across the sampled coarse tiles so that a
    // slide with no downsampled level still gets histograms. Uses the data
    // type's full range so draggable-handle math in the UI lines up with the
    // renderer's toSamplerRange normalization.
    if (numCh >= 1) {
        for (int ch = 0; ch < numCh; ++ch) {
            const size_t ch_z = static_cast<size_t>(ch);
            if (ch_z >= slideInfo.channels.size()) break;

            auto& chInfo = slideInfo.channels[ch_z];
            auto [rMin, rMax] = dataTypeHistogramRange(chInfo.dataType);

            chInfo.histogram.bins.assign(core::kNumBins, 0);
            chInfo.histogram.rangeMin = rMin;
            chInfo.histogram.rangeMax = rMax;

            // computeHistogramStrided increments in place, so several sources
            // accumulate into the same bins.
            if (blockUsable) {
                const int blockCh = blockData.numChannels();
                if (ch < blockCh) {
                    const size_t blockPixels = static_cast<size_t>(blockData.width())
                                             * static_cast<size_t>(blockData.height());
                    core::computeHistogramStrided(blockData.buffer().data(), blockPixels,
                                                  blockCh, ch,
                                                  chInfo.dataType, rMin, rMax,
                                                  chInfo.histogram.bins.data(),
                                                  core::kNumBins);
                }
            } else {
                for (const auto& tileData : coarseTiles) {
                    if (tileData.isEmpty() || tileData.isError()) continue;
                    const int tileCh = tileData.numChannels();
                    if (ch >= tileCh) continue;
                    const size_t tilePixels = static_cast<size_t>(tileData.width())
                                            * static_cast<size_t>(tileData.height());
                    core::computeHistogramStrided(tileData.buffer().data(), tilePixels,
                                                  tileCh, ch,
                                                  chInfo.dataType, rMin, rMax,
                                                  chInfo.histogram.bins.data(),
                                                  core::kNumBins);
                }
            }

            uint64_t total = 0;
            for (uint32_t v : chInfo.histogram.bins) total += v;
            chInfo.histogram.totalSamples = total;
            chInfo.histogram.valid = (total > 0);
        }
    }

    // The passes above find per-channel ranges only for several channels; one
    // channel's range is the slide-wide one. Ahead of the snapshot, so Auto
    // has it to restore.
    core::adoptSlideRangeForSingleChannel(slideInfo);

    // Freeze the autodetect result for the "Auto" button. Done after both the
    // coarse-tile and block-fallback passes so it captures the final values.
    for (auto& chInfo : slideInfo.channels) {
        chInfo.autoDisplayRange = chInfo.displayRange;
    }

    // An RGB brightfield slide opens at its native colours; the detected
    // stretch stays in autoDisplayRange for the Auto button. globalMin/Max
    // follow, because the thumbnail below falls back to them.
    if (core::rendersNativeRange(slideInfo.isBrightfield, numCh, dt)) {
        core::applyNativeDisplayRange(slideInfo);
        globalMin = slideInfo.displayRange.displayMin;
        globalMax = slideInfo.displayRange.displayMax;
    }

    // A negative detected minimum on a stain channel is off-plane noise and is
    // raised to 0 (spec 2026-11-30 section 6.6). It is applied here, ahead of
    // the thumbnail, so the minimap is mapped through the range the view draws
    // with (section 6.8) -- rendered before the clamp, its background was lit
    // in every stain colour while the view's was black. After the Auto
    // snapshot, which the clamp covers too. globalMin/Max follow a detected
    // range because the renderer falls back to them. Nothing outside a stain view.
    if (slideInfo.stainRendition.preset != core::StainPreset::None) {
        core::applyStainDisplayRanges(slideInfo);
        if (slideInfo.displayRange.autoDetected) {
            globalMin = slideInfo.displayRange.displayMin;
            globalMax = slideInfo.displayRange.displayMax;
        }
    }

    // Final ranges, after both passes
    spdlog::info("autodetect: final slide-wide: min={} max={} autoDetected={}",
                 slideInfo.displayRange.displayMin,
                 slideInfo.displayRange.displayMax,
                 slideInfo.displayRange.autoDetected);
    for (size_t ch = 0; ch < slideInfo.channels.size(); ++ch) {
        const auto& dr = slideInfo.channels[ch].displayRange;
        spdlog::info("autodetect: final channel {} min={} max={} autoDetected={} color=({:.2f},{:.2f},{:.2f}) intensity={:.2f} visible={}",
                     ch, dr.displayMin, dr.displayMax, dr.autoDetected,
                     slideInfo.channels[ch].colorR,
                     slideInfo.channels[ch].colorG,
                     slideInfo.channels[ch].colorB,
                     slideInfo.channels[ch].intensity,
                     slideInfo.channels[ch].visible);
    }

    // Insert the tiles we read into the cache for an instant base-layer preview
    // at the preferred Z (middle slice for Z-stacks; otherwise Z=0). Walks the
    // same strides as the read loop, so it stays in step with coarseTiles.
    // Consumes coarseTiles, so it must run after every pass that reads them.
    auto insertCoarseTilesIntoCache = [&]() {
        size_t idx = 0;
        for (int r = 0; r < coarseLvl.tilesY; r += samplingPlan.strideY) {
            for (int c = 0; c < coarseLvl.tilesX; c += samplingPlan.strideX) {
                if (idx >= coarseTiles.size()) return;
                auto& td = coarseTiles[idx++];
                if (td.isEmpty() || td.isError()) continue;
                core::TileKey tileKey(coarsestLevel, c, r, preferredZ, 0, sourceMode);
                tileCache.insert(tileKey, std::make_shared<core::TileData>(std::move(td)));
            }
        }
    };

    // The tile-assembly fallback below walks the full tile grid and allocates
    // an image the size of the whole level, so it is only valid when the scan
    // read every tile. When neither thumbnail path can run, say so rather than
    // producing a partial image: slideInfo.overviewAvailable tells the minimap
    // to explain the empty panel.
    if (!overviewAffordable || (!blockUsable && !samplingPlan.complete)) {
        spdlog::info("autodetect: no whole-slide overview "
                     "(overviewAffordable={}, blockUsable={}, fullScan={})",
                     overviewAffordable, blockUsable, samplingPlan.complete);
        slideInfo.overviewAvailable = false;
        thumbnailOut = QImage();
        insertCoarseTilesIntoCache();
        return;
    }

    // The thumbnail is converted by the same OverviewRenderer the built-level
    // overview uses, so the two cannot drift. globalMin/globalMax are locals of
    // this function (not always equal to slideInfo.displayRange), hence passed.
    const OverviewRenderer renderer(slideInfo, globalMin, globalMax);

    // blockData was read above (before display-range autodetection so its
    // contents can serve as a fallback source for the min/max scan). Read as
    // the whole slide resampled to the target thumbnail resolution via SlideIO
    // (it picks the best pyramid level internally), which is sharper than
    // upscaling from very small coarsest tiles.
    if (blockUsable) {
        thumbnailOut = renderer.render(blockData);
    } else {
        // Fallback: assemble from the coarsest tiles we already have
        QImage levelImg(coarseLvl.width, coarseLvl.height, renderer.format());
        levelImg.fill(slideInfo.isBrightfield ? Qt::white : Qt::black);
        int tileIdx = 0;
        for (int r = 0; r < coarseLvl.tilesY; ++r) {
            for (int c = 0; c < coarseLvl.tilesX; ++c) {
                const auto& tileData = coarseTiles[static_cast<size_t>(tileIdx++)];
                if (tileData.isEmpty() || tileData.isError()) continue;
                int tw = tileData.width();
                int th = tileData.height();
                int tCh = tileData.numChannels();
                int tileX0 = c * coarseLvl.tileWidth;
                int tileY0 = r * coarseLvl.tileHeight;
                const uint8_t* src = tileData.buffer().data();
                for (int y = 0; y < th && (tileY0 + y) < coarseLvl.height; ++y) {
                    uint8_t* dst = levelImg.scanLine(tileY0 + y);
                    for (int x = 0; x < tw && (tileX0 + x) < coarseLvl.width; ++x) {
                        size_t srcElem = static_cast<size_t>((y * tw + x) * tCh);
                        renderer.writePixel(dst, tileX0 + x, src, srcElem, tCh);
                    }
                }
            }
        }
        thumbnailOut = levelImg.scaled(thumbW, thumbH,
            Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    }

    insertCoarseTilesIntoCache();
}

using slideio::viewer::ui::SceneOpenResult;

// The name of the scene with this index, or empty when the list has none.
std::string sceneNameAt(const std::vector<slideio::viewer::core::SceneInfo>& scenes, int sceneIndex)
{
    for (const auto& scene : scenes) {
        if (!scene.isAuxiliary && scene.index == sceneIndex) {
            return scene.name;
        }
    }
    return {};
}

// Hands the built-level disk cache to a freshly wrapped scene when caching
// applies to it (spec 2026-11-27 built-level disk cache §4): enabled, a regular
// file, a single-file driver, an identified slide, and no open-time overview.
// Runs on the open's worker thread, before the build is started on the UI thread.
// hadOpenTimeOverview is whether the open-time pass produced a thumbnail -- the
// same signal installSceneOpenResult uses to decide whether a built overview
// is published -- not SlideInfo::overviewAvailable, which can disagree with it.
void attachBuiltLevelStore(slideio::viewer::infra::BuiltPyramidSource& built,
                           const slideio::viewer::infra::SlideIOAdapter& adapter,
                           std::shared_ptr<slideio::viewer::core::IBuiltLevelStore> store,
                           const std::string& filePath, int sceneIndex, const std::string& slideId,
                           const std::string& sceneName, const slideio::viewer::core::SlideInfo& info,
                           bool hadOpenTimeOverview)
{
    namespace core = slideio::viewer::core;
    namespace infra = slideio::viewer::infra;
    if (!store) {
        return;
    }
    const QFileInfo file(QString::fromStdString(filePath));
    core::BuiltLevelCacheEligibility facts;
    facts.enabled = true;
    facts.regularFile = file.isFile();
    facts.driverId = info.driverId;
    facts.slideId = slideId;
    facts.hadOpenTimeOverview = hadOpenTimeOverview;
    if (!core::builtLevelCacheApplies(facts) || !built.hasBuiltLevels()) {
        return;
    }

    const auto fileSize = static_cast<uint64_t>(file.size());
    const int64_t fileModifiedMs = file.lastModified().toMSecsSinceEpoch();

    core::BuiltLevelCacheIdentity identity;
    identity.slideId = slideId;
    identity.driverId = info.driverId;
    identity.sceneIndex = sceneIndex;
    identity.fileSize = fileSize;
    identity.fileModifiedMs = fileModifiedMs;
    identity.managedRenditionTag = infra::SlideIOAdapter::managedRenditionTag();
    // No readable rendition tag: no Managed entry may be cached (Raw still is).
    if (!identity.managedRenditionTag.empty()) {
        identity.managedProfileFingerprint = adapter.boundColorProfileFingerprint();
    }
    identity.slideioVersion = infra::slideioLibraryVersion();
    // The EFFECTIVE rendition: a refused request built RGB levels and keys them as RGB.
    identity.stainTag = core::stainRenditionTag(info.stainRendition);

    core::BuiltLevelCacheDescription description;
    description.path = filePath;
    description.fileName = file.fileName().toStdString();
    description.driverId = info.driverId;
    description.sceneName = sceneName;
    description.sceneIndex = sceneIndex;
    description.width = info.width;
    description.height = info.height;
    description.magnification = info.magnification;
    // SlideInfo carries the pixel size in metres.
    description.pixelSizeXUm = info.resolutionX * 1e6;
    description.pixelSizeYUm = info.resolutionY * 1e6;
    description.fileSize = fileSize;
    description.fileModifiedMs = fileModifiedMs;

    built.setLevelStore(std::move(store), std::move(identity), std::move(description));
}

// Open a scene synchronously (intended to run on a background thread). Captures
// any exception into result.errorMsg. statusCallback (if non-null) is invoked
// when the adapter first decides a pyramid level is unreliable, so the loading
// overlay can change its label to indicate the slow-but-correct fallback path.
// slideId and sceneName describe the slide for the built-level disk cache;
// store is the viewport's cache as it was when the open started (null: off).
SceneOpenResult openSceneSync(const std::string& filePath, int sceneIndex,
                              const std::string& driverId,
                              const std::string& slideId,
                              const std::string& sceneName,
                              std::shared_ptr<slideio::viewer::core::IBuiltLevelStore> store,
                              std::function<void(QString)> statusCallback = {},
                              slideio::viewer::core::SuppliedColorProfile supplied = {},
                              slideio::viewer::core::StainRequest stain = {})
{
    namespace core = slideio::viewer::core;
    namespace infra = slideio::viewer::infra;
    SceneOpenResult r;
    r.filePath = filePath;
    try {
        // A scene's source appends viewer-built coarser levels when the file's
        // coarsest level is too large to show a zoomed-out frame in tens of
        // tiles (spec 2026-11-27). The build is started on the UI thread when
        // the result is installed, after the progress listener is registered;
        // a result discarded as stale is destroyed with no thread to join.
        // Associated images (openAuxImageSync) are never wrapped.
        // Kept in a local so the cache identity can ask it for its bound profile.
        // Constructed already in the stain request's input mode: a stain
        // scene's ranges, histograms and overview must be measured on the
        // rendition the view will draw (spec 2026-11-30 section 6.2).
        auto adapter = std::make_shared<infra::SlideIOAdapter>(filePath, sceneIndex, driverId,
                                                               std::move(supplied), stain);
        auto built = std::make_shared<infra::BuiltPyramidSource>(adapter);
        r.slideSource = built;
        {
            r.slideInfo = r.slideSource->slideInfo();
            auto levels = r.slideSource->levels();
            r.pyramid = std::make_shared<core::TilePyramid>(
                r.slideInfo.width, r.slideInfo.height, levels);
        }
        if (statusCallback) {
            r.slideSource->addOnLevelMarkedUnreliable([statusCallback](int level) {
                statusCallback(QStringLiteral("Working around corrupted tiles (level %1)…").arg(level));
            });
        }
        r.tileCache = std::make_shared<infra::LruTileCache>();
        try {
            readCoarseLevelAndBuildThumbnail(*r.slideSource, r.slideInfo, *r.pyramid,
                                             *r.tileCache, r.thumbnail);
        } catch (const std::exception& ex) {
            spdlog::warn("openSceneSync: thumbnail/coarse-cache pass failed: {}", ex.what());
        }
        // A detected negative minimum on a stain channel is off-plane noise
        // (spec 2026-11-30 section 6.6). The pass above already applied it
        // ahead of its thumbnail; this repeat is idempotent and covers a pass
        // that threw after detecting a range. Does nothing outside a stain view.
        core::applyStainDisplayRanges(r.slideInfo);

        attachBuiltLevelStore(*built, *adapter, std::move(store), filePath, sceneIndex, slideId, sceneName,
                              r.slideInfo, !r.thumbnail.isNull());

        // Apply fallback display range if auto-detection didn't yield one. A
        // slide shown at its native range is not marked detected on purpose.
        if (!r.slideInfo.displayRange.autoDetected
            && !core::rendersNativeRange(r.slideInfo.isBrightfield, r.slideInfo.numChannels,
                                         r.slideInfo.channelDataType)) {
            spdlog::warn("openSceneSync: autodetection FAILED, applying fallback for dt={}",
                         static_cast<int>(r.slideInfo.channelDataType));
            switch (r.slideInfo.channelDataType) {
            case DataType::Byte:    r.slideInfo.displayRange = {0.0, 255.0, false}; break;
            case DataType::UInt16:  r.slideInfo.displayRange = {0.0, 65535.0, false}; break;
            case DataType::Int16:   r.slideInfo.displayRange = {0.0, 32767.0, false}; break;
            case DataType::Float32: r.slideInfo.displayRange = {0.0, 1.0, false}; break;
            default:                r.slideInfo.displayRange = {0.0, 255.0, false}; break;
            }
            core::adoptSlideRangeForSingleChannel(r.slideInfo);
        }
        r.success = true;
    } catch (const std::exception& ex) {
        r.errorMsg = ex.what();
    } catch (...) {
        r.errorMsg = "unknown error";
    }
    return r;
}

// Open an auxiliary image synchronously (background thread).
SceneOpenResult openAuxImageSync(const std::string& filePath, const std::string& auxImageName,
                                 const std::string& driverId,
                                 std::function<void(QString)> statusCallback = {},
                                 slideio::viewer::core::SuppliedColorProfile supplied = {})
{
    namespace core = slideio::viewer::core;
    namespace infra = slideio::viewer::infra;
    SceneOpenResult r;
    r.filePath = filePath;
    r.isAuxImage = true;
    try {
        r.slideSource = std::make_shared<infra::SlideIOAdapter>(
            filePath, auxImageName, driverId, std::move(supplied));
        {
            r.slideInfo = r.slideSource->slideInfo();
            auto levels = r.slideSource->levels();
            r.pyramid = std::make_shared<core::TilePyramid>(
                r.slideInfo.width, r.slideInfo.height, levels);
        }
        if (statusCallback) {
            r.slideSource->addOnLevelMarkedUnreliable([statusCallback](int level) {
                statusCallback(QStringLiteral("Working around corrupted tiles (level %1)…").arg(level));
            });
        }
        r.tileCache = std::make_shared<infra::LruTileCache>();
        try {
            readCoarseLevelAndBuildThumbnail(*r.slideSource, r.slideInfo, *r.pyramid,
                                             *r.tileCache, r.thumbnail);
        } catch (const std::exception& ex) {
            spdlog::warn("openAuxImageSync: thumbnail/coarse-cache pass failed: {}", ex.what());
        }

        if (!r.slideInfo.displayRange.autoDetected) {
            switch (r.slideInfo.channelDataType) {
            case DataType::Byte:    r.slideInfo.displayRange = {0.0, 255.0, false}; break;
            case DataType::UInt16:  r.slideInfo.displayRange = {0.0, 65535.0, false}; break;
            default:                r.slideInfo.displayRange = {0.0, 255.0, false}; break;
            }
            core::adoptSlideRangeForSingleChannel(r.slideInfo);
        }
        r.success = true;
    } catch (const std::exception& ex) {
        r.errorMsg = ex.what();
    } catch (...) {
        r.errorMsg = "unknown error";
    }
    return r;
}

} // anonymous namespace

namespace slideio::viewer::ui
{

struct ViewportWidget::Impl
{
    // OpenGL resources
    QOpenGLFunctions_3_3_Core* gl = nullptr;

    // Captured in initializeGL(). glGetString can only be called on the thread
    // holding the context, so the About dialog reads this copy rather than
    // reaching into GL from wherever it happens to be opened.
    GpuInfo gpuInfo;
    std::unique_ptr<QOpenGLShaderProgram> tileShader;
    GLuint quadVAO = 0;
    GLuint quadVBO = 0;

    // Texture management
    std::unordered_map<core::TileKey, GLuint> textures;
    std::vector<core::TileKey> pendingUploads;
    std::mutex pendingUploadsMutex;

    // Fluorescence rendering
    std::unique_ptr<QOpenGLShaderProgram> channelShader;
    std::unique_ptr<QOpenGLShaderProgram> snapshotShader;
    std::unique_ptr<QOpenGLShaderProgram> compositeShader;

    // Offscreen FBO for additive tile compositing — keeps the additive blend
    // confined to the tile pass so the snapshot underneath is not added to.
    GLuint tileFbo = 0;
    GLuint tileFboTexture = 0;
    int tileFboWidth = 0;
    int tileFboHeight = 0;

    struct TileTextures
    {
        std::vector<GLuint> channelTexIds;
    };
    std::unordered_map<core::TileKey, TileTextures> fluorescenceTextures;

    // Slide management
    std::shared_ptr<core::ISlideSource> slideSource;
    std::shared_ptr<core::ITileCache> tileCache;
    std::shared_ptr<infra::TileLoadScheduler> scheduler;
    std::shared_ptr<core::TilePyramid> pyramid;
    std::unique_ptr<ViewportController> controller;
    core::SlideInfo slideInfo;
    bool slideOpen = false;
    // Whether the open produced a thumbnail of its own. A built overview never
    // replaces one (spec 2026-11-27 section 5.5).
    bool openTimeOverview = false;
    std::string currentFilePath;
    std::string currentDriverId;  // empty for auto-detect
    // The driver the *file* was opened with, recorded by openSlide, which is the
    // only entry point that opens a file for the first time. currentDriverId
    // cannot serve: openScene and openAuxImage overwrite it with whatever their
    // caller passed, which is auto-detect when it passed nothing. Auto-detection
    // is unreliable for directory slides (DICOM studies are opened with an
    // explicit "DCM"), so a scene switch and reopenCurrentScene read this
    // instead, through currentFileDriver().
    //
    // fileDriverId is only meaningful for the file it was captured against,
    // recorded alongside it in fileDriverIdPath. openScene/openAuxImage can
    // retarget currentFilePath to a different file without updating either, so
    // a reader must check the path still matches before trusting the driver.
    std::string fileDriverId;     // empty for auto-detect
    std::string fileDriverIdPath; // file fileDriverId was captured against
    int currentZSlice = 0;
    int currentTFrame = 0;

    // Snapshotted by MainWindow on the UI thread, captured by value into the
    // background open threads below.
    ColorProfilePolicy colorProfilePolicy;

    // The built-level disk cache for slides opened from now on; null when off.
    // Read only on the UI thread; each open copies it into its worker.
    std::shared_ptr<core::IBuiltLevelStore> builtLevelStore;

    // Why a configured override could not be used on the slide now showing.
    // Installed from the winning open result, so a problem belonging to an
    // open that lost is discarded with the rest of that result.
    std::string colorProfileProblem;

    // The open slide's content-derived identity, cached from the winning open
    // result so MainWindow::currentSlideId() never has to recompute it (which
    // means re-walking a DICOM study's directory) on the UI thread. Empty when
    // no slide is open or the open slide could not be identified.
    std::string currentSlideId;

    // What is currently displayed, so reopenCurrentScene can rebuild it.
    int currentSceneIndex = 0;

    // The stain rendition scene opens ask for (spec 2026-11-30 section 6.4).
    // Captured by value into each scene open's worker. Only a reopen of the
    // same scene keeps it: reopenCurrentScene and setStainRendition set
    // keepStainForNextOpen, openScene consumes the flag and resets the request
    // when it was not set, and openSlide and openAuxImage always reset it --
    // the one place the "every other open returns to RGB" rule lives.
    core::StainRequest stainRequest;
    bool keepStainForNextOpen = false;

    // Where the view was before a reopen of the same scene, so the reopened
    // scene comes back where the user was looking instead of re-fitted (spec
    // 2026-11-30 section 6.5). Set only alongside keepStainForNextOpen, reset
    // by every open that does not keep it, and consumed by every install --
    // success or failure -- so it can never reach an unrelated open.
    struct ViewRestore
    {
        double centerX = 0.0;
        double centerY = 0.0;
        double scale = 1.0;
        int zSlice = 0;
        int tFrame = 0;
    };
    std::optional<ViewRestore> viewRestore;

    /// Every open that is not a reopen of the same scene: RGB, re-fitted.
    void resetStainAndView()
    {
        stainRequest = {};
        keepStainForNextOpen = false;
        viewRestore.reset();
    }

    // Non-owning; null until MainWindow injects it.
    app::AnnotationPersistenceService* persistence = nullptr;
    /// Non-owning: MainWindow owns the stack. Null until setUndoStack().
    app::UndoRedoStack* undoStack = nullptr;
    /// True from the start of an open that keeps the undo history until that
    /// open has put the annotations back. Only reopenCurrentScene sets it, and
    /// every other open clears it on the way in, so a path added later cannot
    /// inherit it by accident.
    bool preserveUndoContext = false;

    /// False only when a persistence service is attached and has gone inactive
    /// -- a load failure, or a mismatch the user resolved as read-only. With no
    /// service attached at all, annotations are in-memory and freely editable,
    /// which is the behaviour that predates persistence.
    [[nodiscard]] bool annotationsEditable() const
    {
        return persistence == nullptr || persistence->isActive();
    }

    // The inline editor of a text annotation (FR-ANN-10: click to place, no
    // dialog). Created on first use. Like a pending trace it is not an
    // annotation until committed: nothing is in the model while it is open
    // for a new text.
    QLineEdit* textEditor = nullptr;
    /// Whether the editor is showing. Cleared FIRST when it closes: hiding a
    /// focused widget moves focus, and the focus loss fires editingFinished,
    /// which must not commit a second time.
    bool textEditorOpen = false;

    /// An angle whose first ray is drawn and whose second is not: like a
    /// pending trace, not an annotation, never saved, discarded by every exit
    /// that discards a trace (discardPendingShape is the one place).
    bool anglePending = false;
    core::PointF angleVertex{};
    core::PointF angleFirst{};
    core::PointF angleCursor{};
    /// The open scene's calibration, for the ruler and angle labels.
    core::Calibration calibration;
    /// The text being edited; empty while placing a new one.
    std::string textEditingId;
    core::PointF textAnchorSlide{};

    /// Every text is drawn in this, at a fixed screen size.
    /// Built once, on first use (an application exists by then): every paint
    /// and every hit test measures every text, and both depend only on this.
    [[nodiscard]] static const QFont& textFont(bool italic = false)
    {
        static const QFont plain = [] {
            QFont font = QGuiApplication::font();
            font.setPointSizeF(kTextPointSize);
            return font;
        }();
        static const QFont slanted = [] {
            QFont font = plain;
            font.setItalic(true);
            return font;
        }();
        return italic ? slanted : plain;
    }

    [[nodiscard]] static const QFontMetricsF& textMetrics(bool italic = false)
    {
        static const QFontMetricsF plain(textFont(false));
        static const QFontMetricsF slanted(textFont(true));
        return italic ? slanted : plain;
    }

    /// What a text's plate shows: its words, or a placeholder that keeps a
    /// text whose words were cleared visible and selectable.
    [[nodiscard]] static QString textWords(const core::Annotation& annotation)
    {
        const QString words = QString::fromStdString(annotation.properties().label);
        return words.isEmpty() ? QCoreApplication::translate("ViewportWidget", "(empty)") : words;
    }
    std::string currentAuxImageName; // empty unless an aux image is shown

    // Async open: every slide-open call increments openOpId. Background workers
    // capture the id at start and finalize-on-UI checks it; mismatch means the
    // user issued another open (or close) and the result should be discarded.
    std::atomic<uint64_t> openOpId{0};

    // Zoom snapshot for smooth visual transitions
    GLuint snapshotTexture = 0;
    int snapshotFbWidth = 0;
    int snapshotFbHeight = 0;
    double snapshotCenterX = 0.0;
    double snapshotCenterY = 0.0;
    double snapshotScale = 0.0;
    bool snapshotReady = false;  // texture contains valid content from a completed frame
    bool snapshotActive = false; // actively showing snapshot during zoom transition

    // Pictures asked for through requestSnapshot() and not answered yet. Not
    // the zoom snapshot above, which is a texture and never leaves the widget.
    struct SnapshotRequest
    {
        bool overlays = true;
        QDeadlineTimer deadline;
        std::function<void(const QImage&, bool)> done;
    };
    std::vector<SnapshotRequest> snapshotRequests;
    // Armed for the earliest deadline above; single-shot, child of the widget.
    QTimer* snapshotTimer = nullptr;

    /// Call after every change to snapshotRequests.
    void armSnapshotTimer()
    {
        if (snapshotRequests.empty()) {
            snapshotTimer->stop();
            return;
        }
        const auto earliest = std::min_element(
            snapshotRequests.begin(), snapshotRequests.end(),
            [](const SnapshotRequest& a, const SnapshotRequest& b) { return a.deadline < b.deadline; });
        snapshotTimer->start(static_cast<int>(earliest->deadline.remainingTime()));
    }

    bool overlaysSuppressed = false;
    bool lastFrameComplete = false;  // what the last frameRendered() said

    // Mouse interaction
    AnnotationTool activeTool = AnnotationTool::Pan;
    bool spaceHeld = false;
    // Set on press and held until release: a tool change mid-drag must not
    // re-route a drag that has already begun.
    DragOwner dragOwner = DragOwner::None;
    // The button that began the drag; only its release may end the drag.
    Qt::MouseButton dragButton = Qt::NoButton;
    QPoint lastMousePos;
    // Where the drag began, for telling a click from a drag at release.
    QPoint pressPos;

    /// Non-owning. MainWindow owns the model and guarantees it outlives this
    /// widget by deleting the widget first.
    app::AnnotationModel* annotations = nullptr;
    bool drawing = false;

    /// Non-owning processing-results overlay; null when none is set.
    app::ResultsOverlayService* results = nullptr;

    /// One layer's overview rasterised: one pixel per grid square, drawn with
    /// a single scaled drawImage per paint. OverviewGrid::cells walks every
    /// non-empty square and sorts the result, so it runs -- over the whole
    /// scene -- only when the grid or what the legend makes of it changes:
    /// visibility, class colours, layer colour, colour-by-class. Pans and
    /// zooms reuse the image (and the paint engine's texture for it).
    struct ResultOverview
    {
        std::shared_ptr<const core::OverviewGrid> grid;
        ClassVisibility visibility;
        std::vector<core::Color> classColours;
        core::Color layerColour;
        bool colourByClass = true;
        QImage image;
    };
    std::vector<ResultOverview> resultOverviews;   ///< indexed by results layer

    /// A shape being built across several press/release pairs.
    ///
    /// Every other piece of in-flight drawing state is bounded by one press
    /// and its release -- mousePressEvent early-returns while dragOwner is set,
    /// and `drawing` cannot outlive a release. A polygon lives across many of
    /// them, with dragOwner back at None in between, so it needs state of its
    /// own rather than a flag on the drag.
    struct PendingShape
    {
        std::vector<core::PointF> vertices;
        core::PointF cursorSlide;
        bool closed = true;
        bool active = false;
    };
    PendingShape pending;

    // Vertex editing: the annotation whose handles are shown and whose
    // vertices presses address. Empty when not editing. Design spec 2.
    std::string vertexEditId;

    // The vertex being dragged, and the whole annotation as it was when the
    // drag began. The original is what Escape restores and what the undo step
    // records as "before" -- the same press-captures, release-records shape
    // the move drag uses.
    std::optional<std::size_t> draggingVertex;
    std::optional<core::Annotation> vertexDragOriginal;
    // Where the dragged vertex sat when it was picked up. The drag applies the
    // press-to-cursor delta to THIS, so the grab offset is preserved and the
    // vertex does not jump to the cursor on the first mouse-move. Held
    // separately rather than read back out of vertexDragOriginal because an
    // insert-and-drag addresses a vertex that original does not yet contain.
    core::PointF vertexDragAnchor;
    // The position this drag last wrote. Checked on the next mouse-move: if
    // the vertex is not where we left it, something else rewrote the geometry
    // mid-drag -- a Ctrl+Z is the reachable case -- and draggingVertex may now
    // address a different point entirely. The drag stops rather than moving a
    // vertex the user never grabbed.
    core::PointF vertexDragLastApplied;

    // Resizing a box-shaped annotation.
    std::optional<core::BoxHandle> resizingHandle;
    std::optional<core::Annotation> boxResizeOriginal;
    // The box as it was when the handle was picked up. Every frame resizes
    // THIS rather than the previous frame's output, so the drag cannot drift.
    // Keeping the grab offset is a separate matter and a separate function:
    // the drag applies the press delta through core::withBoxHandleDragged,
    // and this member alone never did that -- the claim that it did stood
    // here, untrue, from the box-resize round until 2026-10-18.
    core::RectF boxResizeAnchorBox;
    // The box this drag last wrote. If the shape is not where we left it,
    // something else rewrote the geometry mid-drag -- an undo is the reachable
    // case -- and the drag stops rather than resizing from a stale box.
    core::RectF boxResizeLastApplied;

    /// True when the annotation being resized is still exactly where this drag
    /// last left it.
    ///
    /// False means something else rewrote the geometry mid-drag. Ctrl+Z is the
    /// reachable case: it is a window-scoped QAction shortcut, so it fires
    /// with the mouse button held. The state in the model is then not this
    /// gesture's work, and recording it would fabricate a step whose undo
    /// re-applies whatever the user just cancelled.
    bool boxResizeUntouched() const
    {
        if (!boxResizeOriginal.has_value() || annotations == nullptr) {
            return false;
        }
        const core::Annotation* now = annotations->find(boxResizeOriginal->id());
        if (now == nullptr) {
            return false;
        }
        const core::RectF box = core::boundingBox(now->geometry());
        return box.x == boxResizeLastApplied.x && box.y == boxResizeLastApplied.y
               && box.width == boxResizeLastApplied.width
               && box.height == boxResizeLastApplied.height;
    }

    /// The polygon being vertex-edited, or null when the mode is off, the
    /// annotation is gone, or it is not a traced shape.
    ///
    /// Returns the STORED geometry. Callers must not substitute core::outline():
    /// it drops consecutive duplicate vertices, so its indices do not address
    /// stored ones, and every polygon saved before 2026-10-17 has such a
    /// duplicate. Design spec 3.2.
    const core::PolygonGeometry* vertexEditPolygon() const
    {
        if (vertexEditId.empty() || annotations == nullptr) {
            return nullptr;
        }
        const core::Annotation* annotation = annotations->find(vertexEditId);
        if (annotation == nullptr) {
            return nullptr;
        }
        return std::get_if<core::PolygonGeometry>(&annotation->geometry());
    }

    /// The normalised bounding box of the selected annotation when the user
    /// can resize it right now; absent otherwise.
    ///
    /// Named for what it answers, because it is more than a geometry query: it
    /// also gates on the active tool. Resize is reachable only under the Pan
    /// tool, exactly as the whole-shape move and vertex editing are. Without
    /// that gate the press router -- which runs before resolveDragOwner --
    /// would intercept a drawing tool's presses: a newly drawn shape is
    /// auto-selected and the tool does not revert, so drawing a second
    /// rectangle beside the first, starting near any of its eight handles,
    /// would silently resize the first and autosave it. Vertex editing gates
    /// on Pan for this reason; having no mode makes the conflict permanent
    /// rather than transient, so it matters more here.
    ///
    /// Normalised deliberately: a stored box may be inverted -- from a file or
    /// from a mid-drag flip -- and handles computed from an inverted box would
    /// each sit on the wrong side. core::boundingBox is the one place that
    /// normalisation lives.
    std::optional<core::RectF> resizableBoxGeometry() const
    {
        if (annotations == nullptr || activeTool != AnnotationTool::Pan) {
            return std::nullopt;
        }
        const std::string& id = annotations->selectedId();
        if (id.empty()) {
            return std::nullopt;
        }
        const core::Annotation* annotation = annotations->find(id);
        if (annotation == nullptr) {
            return std::nullopt;
        }
        const core::RectF box = core::boundingBox(annotation->geometry());
        // withBoxReplaced is the authority on which shapes are box-defined;
        // asking it keeps that judgement in one place rather than repeating a
        // type test here, which a future box-shaped type would then miss.
        if (!core::withBoxReplaced(annotation->geometry(), box).has_value()) {
            return std::nullopt;
        }
        return box;
    }

    // Brush and wand settings, in screen pixels and colour levels.
    int brushDiameterPx = kDefaultBrushDiameterPx;
    int wandTolerance = kDefaultWandTolerance;

    /// A brush or wand stroke, from its press to whatever ends it. A new shape
    /// lives only in `working` until the commit; an edited one is written to
    /// the model stamp by stamp, so `original` is what Escape restores and
    /// what the undo step records as "before".
    struct RegionStroke
    {
        bool active = false;
        bool subtract = false;
        StrokeTarget target = StrokeTarget::NewShape;
        std::string editedId;
        std::optional<core::Annotation> original;
        core::RingSet working;
        core::PointF lastSample;
        /// Fixed at the press, so zooming mid-stroke does not change the brush
        /// under the hand.
        double radiusSlide = 0.0;
        /// Whether a stamp has reached the model. A stroke whose every stamp
        /// was refused must not touch it even to restore: that alone marks the
        /// scene dirty and rewrites the file for nothing.
        bool applied = false;
        bool refusalReported = false;
        bool edgeReported = false;
        /// The button is up, but the wand's last request is not yet served:
        /// serveWandRequest() commits.
        bool releasePending = false;
        /// The window last requested, painted so the reach limit is visible.
        QRect wandWindow;
    };
    RegionStroke regionStroke;

    /// A wand sample waiting for the next frame, in screen pixels. The pixels
    /// can only be read inside paintGL, where the composed frame is bound. At
    /// most one waits; a newer one replaces it.
    struct WandRequest
    {
        QRect window;
        QPoint seed;
    };
    std::optional<WandRequest> wandRequest;
    QPoint lastWandSample;

    /// Where the pointer last was, kept under every tool so that choosing the
    /// Brush by its key shows the circle before the mouse moves.
    QPointF brushCursorPos;
    bool brushCursorVisible = false;
    /// The modifiers held, as the last key or pointer event left them. Not
    /// QGuiApplication::keyboardModifiers(): during a modifier's own key event
    /// that still holds the state from before it, so the circle drew one event
    /// late in both directions.
    Qt::KeyboardModifiers brushModifiers = Qt::NoModifier;

    core::PointF drawAnchorSlide;
    core::PointF drawCurrentSlide;
    // Read from the mouse events rather than queried globally, so the preview
    // and the committed shape are constrained by the same value.
    Qt::KeyboardModifiers drawModifiers = Qt::NoModifier;

    /// The SHAPE box the pending drag describes, with its modifiers applied.
    /// One source for the preview and the commit: computing it twice is how a
    /// preview comes to lie about what the release will produce. For that to
    /// hold, drawModifiers must not be refreshed at release -- see
    /// mouseReleaseEvent.
    ///
    /// Not the box the misclick threshold reads. That one asks how far the
    /// user actually dragged, which Alt's doubling would otherwise flatter.
    core::RectF pendingDragBox() const
    {
        const core::RectF raw =
            core::boundingBox(core::RectangleGeometry{drawAnchorSlide, drawCurrentSlide});
        return applyDragConstraints(raw, drawAnchorSlide, drawModifiers);
    }

    // Moving a selected annotation.
    /// Cursor position in slide space at the moment the move drag began.
    /// Written once, at press: the drag applies a total delta to
    /// moveOriginal rather than accumulating per-event increments, so
    /// every frame translates a pristine shape instead of the previous frame's
    /// output. It is also the state an undo stack will want.
    core::PointF movePressSlide;
    std::string movingId;
    // The annotation exactly as it was picked up, so Escape can put it back and
    // the undo step can record what it replaced -- timestamps included. Absent
    // when the press found nothing to move, which keeps a previous drag's
    // capture from being restored onto this annotation.
    std::optional<core::Annotation> moveOriginal;
    // Whether this drag has yet travelled far enough to count as a move. Once
    // true it stays true for the drag, so the shape follows the cursor back to
    // the press point as well as away from it.
    bool moveThresholdCrossed = false;

    // GL state
    bool glInitialized = false;

    void createQuadGeometry()
    {
        float vertices[] = {
            // Position (unit quad, two triangles)
            0.0f, 0.0f,
            1.0f, 0.0f,
            1.0f, 1.0f,

            0.0f, 0.0f,
            1.0f, 1.0f,
            0.0f, 1.0f,
        };

        gl->glGenVertexArrays(1, &quadVAO);
        gl->glGenBuffers(1, &quadVBO);

        gl->glBindVertexArray(quadVAO);
        gl->glBindBuffer(GL_ARRAY_BUFFER, quadVBO);
        gl->glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);

        gl->glEnableVertexAttribArray(0);
        gl->glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), nullptr);

        gl->glBindVertexArray(0);
        gl->glBindBuffer(GL_ARRAY_BUFFER, 0);
    }

    GLuint uploadTileTexture(const core::TileData& tile)
    {
        GLuint texId = 0;
        gl->glGenTextures(1, &texId);
        gl->glBindTexture(GL_TEXTURE_2D, texId);

        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        int channels = tile.numChannels();

        // Swizzle R -> RGB for single-channel textures so shader's texel.rgb reads grayscale
        if (channels == 1) {
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, GL_RED);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_RED);
        }

        auto glFmt = glTextureFormatForDataType(tile.dataType(), channels);

        gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

        if (glFmt.requiresCpuConversion) {
            size_t pixelCount = static_cast<size_t>(tile.width())
                              * static_cast<size_t>(tile.height())
                              * static_cast<size_t>(channels);
            auto converted = convertBufferToFloat32(tile.buffer().data(), pixelCount, tile.dataType());
            gl->glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(glFmt.internalFormat),
                             tile.width(), tile.height(), 0, glFmt.format, glFmt.type,
                             converted.data());
        } else {
            gl->glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(glFmt.internalFormat),
                             tile.width(), tile.height(), 0, glFmt.format, glFmt.type,
                             tile.buffer().data());
        }

        gl->glBindTexture(GL_TEXTURE_2D, 0);
        return texId;
    }

    void deleteTexture(const core::TileKey& key)
    {
        auto it = textures.find(key);
        if (it != textures.end()) {
            gl->glDeleteTextures(1, &it->second);
            textures.erase(it);
        }
    }

    void clearAllTextures()
    {
        for (auto& pair : textures) {
            gl->glDeleteTextures(1, &pair.second);
        }
        textures.clear();
        pendingUploads.clear();
    }

    TileTextures uploadTileChannelTextures(const core::TileData& tile)
    {
        TileTextures result;
        int numChannels = tile.numChannels();
        size_t pixelCount = static_cast<size_t>(tile.width())
                          * static_cast<size_t>(tile.height());
        size_t bytesPerElement = core::dataTypeSize(tile.dataType());
        auto glFmt = glTextureFormatForDataType(tile.dataType(), 1);

        for (int ch = 0; ch < numChannels; ++ch) {
            GLuint texId = 0;
            gl->glGenTextures(1, &texId);
            gl->glBindTexture(GL_TEXTURE_2D, texId);

            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

            gl->glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

            // Extract single-channel data from interleaved buffer
            std::vector<uint8_t> channelData(pixelCount * bytesPerElement);
            const uint8_t* src = tile.buffer().data();
            const size_t numChannels_z = static_cast<size_t>(numChannels);
            const size_t ch_z = static_cast<size_t>(ch);
            for (size_t p = 0; p < pixelCount; ++p) {
                const uint8_t* srcElem = src + (p * numChannels_z + ch_z) * bytesPerElement;
                uint8_t* dstElem = channelData.data() + p * bytesPerElement;
                std::memcpy(dstElem, srcElem, bytesPerElement);
            }

            if (glFmt.requiresCpuConversion) {
                auto converted = convertBufferToFloat32(channelData.data(), pixelCount, tile.dataType());
                gl->glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(glFmt.internalFormat),
                                 tile.width(), tile.height(), 0, glFmt.format, glFmt.type,
                                 converted.data());
            } else {
                gl->glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(glFmt.internalFormat),
                                 tile.width(), tile.height(), 0, glFmt.format, glFmt.type,
                                 channelData.data());
            }

            gl->glBindTexture(GL_TEXTURE_2D, 0);
            result.channelTexIds.push_back(texId);
        }
        return result;
    }

    void clearFluorescenceTextures()
    {
        for (auto& pair : fluorescenceTextures) {
            for (GLuint texId : pair.second.channelTexIds) {
                gl->glDeleteTextures(1, &texId);
            }
        }
        fluorescenceTextures.clear();
    }

    // Capture the current framebuffer at the end of a fully-rendered paintGL.
    // At this point the FBO is guaranteed to contain valid content.
    void captureSnapshotTexture(QOpenGLWidget* widget, const core::Viewport& viewport)
    {
        if (!gl || !glInitialized) return;

        int fbWidth = static_cast<int>(widget->width() * widget->devicePixelRatioF());
        int fbHeight = static_cast<int>(widget->height() * widget->devicePixelRatioF());
        if (fbWidth <= 0 || fbHeight <= 0) return;

        if (snapshotTexture == 0) {
            gl->glGenTextures(1, &snapshotTexture);
        }
        gl->glBindTexture(GL_TEXTURE_2D, snapshotTexture);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        // Use glCopyTexSubImage2D if size matches to avoid re-allocation
        if (fbWidth == snapshotFbWidth && fbHeight == snapshotFbHeight) {
            gl->glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, fbWidth, fbHeight);
        } else {
            gl->glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 0, 0, fbWidth, fbHeight, 0);
            snapshotFbWidth = fbWidth;
            snapshotFbHeight = fbHeight;
        }
        gl->glBindTexture(GL_TEXTURE_2D, 0);

        snapshotCenterX = viewport.centerX();
        snapshotCenterY = viewport.centerY();
        snapshotScale = viewport.scale();
        snapshotReady = true;
    }

    // Activate the warm snapshot for zoom transition.
    // Called from event handlers before zoom is applied.
    void activateSnapshot()
    {
        if (snapshotReady && !snapshotActive) {
            snapshotActive = true;
        }
    }

    void renderSnapshot(const core::Viewport& viewport)
    {
        if (!snapshotActive || snapshotTexture == 0 || !snapshotShader) return;

        double sr = snapshotScale / viewport.scale();
        int w = viewport.screenWidth();
        int h = viewport.screenHeight();

        // Map the snapshot's captured slide region to a screen rectangle in the
        // current viewport. Drawing the snapshot only at this rect (with full
        // [0,1] tex coords) lets the cleared background show through outside it,
        // instead of streaking the snapshot's edge pixels via GL_CLAMP_TO_EDGE.
        double rectW = w / sr;
        double rectH = h / sr;
        double rectCenterX = (snapshotCenterX - viewport.centerX()) * viewport.scale() + w * 0.5;
        double rectCenterY = (snapshotCenterY - viewport.centerY()) * viewport.scale() + h * 0.5;
        double rectX = rectCenterX - rectW * 0.5;
        double rectY = rectCenterY - rectH * 0.5;

        snapshotShader->bind();
        snapshotShader->setUniformValue("uViewportSize",
            static_cast<float>(w), static_cast<float>(h));
        snapshotShader->setUniformValue("uScreenRect",
            static_cast<float>(rectX), static_cast<float>(rectY),
            static_cast<float>(rectW), static_cast<float>(rectH));
        // Full texture coverage with Y-flip (FBO is sampled origin-bottom-left).
        snapshotShader->setUniformValue("uTexCoordOffset", 0.0f, 1.0f);
        snapshotShader->setUniformValue("uTexCoordScale", 1.0f, -1.0f);
        snapshotShader->setUniformValue("uSnapshotTexture", 0);

        // The copied framebuffer texture may contain non-opaque alpha.
        // Draw snapshot as opaque to avoid washed-out/overexposed blending artifacts.
        gl->glDisable(GL_BLEND);
        gl->glBindVertexArray(quadVAO);
        gl->glActiveTexture(GL_TEXTURE0);
        gl->glBindTexture(GL_TEXTURE_2D, snapshotTexture);
        gl->glDrawArrays(GL_TRIANGLES, 0, 6);
        gl->glBindTexture(GL_TEXTURE_2D, 0);
        gl->glBindVertexArray(0);
        gl->glEnable(GL_BLEND);
        gl->glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        snapshotShader->release();
    }

    void clearSnapshot()
    {
        snapshotActive = false;
        snapshotReady = false;
    }

    void deleteSnapshotTexture()
    {
        if (snapshotTexture != 0 && gl) {
            gl->glDeleteTextures(1, &snapshotTexture);
            snapshotTexture = 0;
        }
        snapshotActive = false;
        snapshotReady = false;
        snapshotFbWidth = 0;
        snapshotFbHeight = 0;
    }

    void ensureTileFbo(int w, int h)
    {
        if (!gl || w <= 0 || h <= 0) return;
        if (tileFbo == 0) {
            gl->glGenFramebuffers(1, &tileFbo);
            gl->glGenTextures(1, &tileFboTexture);
        }
        if (w != tileFboWidth || h != tileFboHeight) {
            gl->glBindTexture(GL_TEXTURE_2D, tileFboTexture);
            gl->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0,
                             GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            gl->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            gl->glBindTexture(GL_TEXTURE_2D, 0);

            gl->glBindFramebuffer(GL_FRAMEBUFFER, tileFbo);
            gl->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                       GL_TEXTURE_2D, tileFboTexture, 0);
            GLenum status = gl->glCheckFramebufferStatus(GL_FRAMEBUFFER);
            if (status != GL_FRAMEBUFFER_COMPLETE) {
                spdlog::error("ViewportWidget: tile FBO incomplete, status=0x{:x}", status);
            }
            tileFboWidth = w;
            tileFboHeight = h;
        }
    }

    void destroyTileFbo()
    {
        if (gl) {
            if (tileFbo != 0) {
                gl->glDeleteFramebuffers(1, &tileFbo);
                tileFbo = 0;
            }
            if (tileFboTexture != 0) {
                gl->glDeleteTextures(1, &tileFboTexture);
                tileFboTexture = 0;
            }
        }
        tileFboWidth = 0;
        tileFboHeight = 0;
    }

    // Find a fallback tile at a coarser level that covers the given tile's area.
    // Returns the fallback TileKey and computes the texture sub-region (offset + scale)
    // that maps to the missing tile's area within the coarser tile.
    // Returns false if no fallback is available.
    struct FallbackInfo
    {
        core::TileKey key;
        float texOffsetX = 0.0f, texOffsetY = 0.0f;
        float texScaleX = 1.0f, texScaleY = 1.0f;
    };

    bool findFallbackTile(const core::TileKey& missingKey, FallbackInfo& out) const
    {
        if (!pyramid) return false;

        int missingLevel = missingKey.level();
        int missingCol = missingKey.column();
        int missingRow = missingKey.row();
        int slideW = pyramid->slideWidth();
        int slideH = pyramid->slideHeight();
        if (slideW <= 0 || slideH <= 0) return false;

        const auto& missingLvl = pyramid->levelInfo(missingLevel);
        if (missingLvl.tileWidth <= 0 || missingLvl.tileHeight <= 0 ||
            missingLvl.width <= 0 || missingLvl.height <= 0) {
            return false;
        }

        // Compute the missing tile's position as a normalized fraction [0,1] of the full slide.
        // This avoids relying on the 'scale' field for cross-level mapping.
        double missingLevelX = static_cast<double>(missingCol * missingLvl.tileWidth);
        double missingLevelY = static_cast<double>(missingRow * missingLvl.tileHeight);
        double missingLevelW = std::min(static_cast<double>(missingLvl.tileWidth),
                                        static_cast<double>(missingLvl.width) - missingLevelX);
        double missingLevelH = std::min(static_cast<double>(missingLvl.tileHeight),
                                        static_cast<double>(missingLvl.height) - missingLevelY);

        // Normalized position within the full image [0,1]
        double normX = missingLevelX / missingLvl.width;
        double normY = missingLevelY / missingLvl.height;
        double normW = missingLevelW / missingLvl.width;
        double normH = missingLevelH / missingLvl.height;

        // Walk up to coarser levels
        for (int fallbackLevel = missingLevel + 1; fallbackLevel < pyramid->numLevels(); ++fallbackLevel) {
            const auto& fbLvl = pyramid->levelInfo(fallbackLevel);
            if (fbLvl.tileWidth <= 0 || fbLvl.tileHeight <= 0 ||
                fbLvl.width <= 0 || fbLvl.height <= 0) {
                continue;
            }

            // Convert normalized position to fallback level pixel coords
            double fbX = normX * fbLvl.width;
            double fbY = normY * fbLvl.height;

            // Which fallback tile contains this point?
            int fbCol = static_cast<int>(fbX / fbLvl.tileWidth);
            int fbRow = static_cast<int>(fbY / fbLvl.tileHeight);
            fbCol = std::clamp(fbCol, 0, fbLvl.tilesX - 1);
            fbRow = std::clamp(fbRow, 0, fbLvl.tilesY - 1);

            core::TileKey fbKey(fallbackLevel, fbCol, fbRow);

            // Check if this fallback tile is in the texture cache
            if (textures.find(fbKey) != textures.end()) {
                // Actual texture dimensions (clamped for edge tiles)
                double fbTileOriginX = static_cast<double>(fbCol * fbLvl.tileWidth);
                double fbTileOriginY = static_cast<double>(fbRow * fbLvl.tileHeight);
                double fbTexW = std::min(static_cast<double>(fbLvl.tileWidth),
                                         static_cast<double>(fbLvl.width) - fbTileOriginX);
                double fbTexH = std::min(static_cast<double>(fbLvl.tileHeight),
                                         static_cast<double>(fbLvl.height) - fbTileOriginY);
                if (fbTexW <= 0 || fbTexH <= 0) continue;

                // The missing tile's area within the fallback texture, in pixel coords
                double localX = fbX - fbTileOriginX;
                double localY = fbY - fbTileOriginY;
                double localW = normW * fbLvl.width;
                double localH = normH * fbLvl.height;

                // Convert to UV coordinates [0,1] within the actual texture
                out.key = fbKey;
                out.texOffsetX = static_cast<float>(localX / fbTexW);
                out.texOffsetY = static_cast<float>(localY / fbTexH);
                out.texScaleX = static_cast<float>(localW / fbTexW);
                out.texScaleY = static_cast<float>(localH / fbTexH);
                return true;
            }
        }
        return false;
    }

    // Returns true if there are still pending uploads remaining
    bool uploadPendingTextures()
    {
        if (!tileCache) {
            return false;
        }

        // Swap pending list under lock to minimize lock hold time
        std::vector<core::TileKey> toUpload;
        {
            std::lock_guard<std::mutex> lock(pendingUploadsMutex);
            toUpload.swap(pendingUploads);
        }

        if (toUpload.empty()) {
            return false;
        }

        int actualUploads = 0;
        size_t processed = 0;
        for (processed = 0; processed < toUpload.size(); ++processed) {
            if (actualUploads >= kMaxTextureUploadsPerFrame) {
                break;
            }
            const auto& key = toUpload[processed];
            if (textures.find(key) != textures.end()) {
                continue; // Already uploaded
            }
            auto tileData = tileCache->lookup(key);
            if (tileData && !tileData->isEmpty() && !tileData->isError()) {
                GLuint texId = uploadTileTexture(*tileData);
                textures[key] = texId;
                ++actualUploads;
            }
        }

        // Put unprocessed tiles back
        if (processed < toUpload.size()) {
            std::lock_guard<std::mutex> lock(pendingUploadsMutex);
            pendingUploads.insert(pendingUploads.end(),
                toUpload.begin() + static_cast<ptrdiff_t>(processed), toUpload.end());
            return true; // Still have pending
        }
        return false;
    }

    core::TileKey findFallbackTile(const core::TileKey& key) const
    {
        if (!pyramid || !tileCache) {
            return core::TileKey();
        }

        int level = key.level();
        int col = key.column();
        int row = key.row();

        for (int fallbackLevel = level + 1; fallbackLevel < pyramid->numLevels(); ++fallbackLevel) {
            const auto& currentLevelInfo = pyramid->levelInfo(level);
            const auto& fallbackLevelInfo = pyramid->levelInfo(fallbackLevel);

            if (currentLevelInfo.tileWidth <= 0 || currentLevelInfo.tileHeight <= 0 ||
                fallbackLevelInfo.tileWidth <= 0 || fallbackLevelInfo.tileHeight <= 0) {
                continue;
            }

            double scaleRatio = fallbackLevelInfo.scale / currentLevelInfo.scale;
            int fallbackCol = static_cast<int>(std::floor(col * scaleRatio));
            int fallbackRow = static_cast<int>(std::floor(row * scaleRatio));

            fallbackCol = std::max(0, std::min(fallbackCol, fallbackLevelInfo.tilesX - 1));
            fallbackRow = std::max(0, std::min(fallbackRow, fallbackLevelInfo.tilesY - 1));

            core::TileKey fallbackKey(fallbackLevel, fallbackCol, fallbackRow,
                                      key.zIndex(), key.tFrame(), key.colorMode());

            if (textures.find(fallbackKey) != textures.end()) {
                return fallbackKey;
            }
        }

        return core::TileKey();
    }
};

ViewportWidget::ViewportWidget(app::AnnotationModel& model, QWidget* parent)
    : QOpenGLWidget(parent)
    , m_impl(std::make_unique<Impl>())
{
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);

    // Prevent Qt from painting a background over the OpenGL content.
    // Without these, the parent's stylesheet background can cover the FBO.
    setAttribute(Qt::WA_OpaquePaintEvent, true);
    setAttribute(Qt::WA_NoSystemBackground, true);
    setAutoFillBackground(false);

    m_impl->annotations = &model;

    m_impl->snapshotTimer = new QTimer(this);
    m_impl->snapshotTimer->setSingleShot(true);
    connect(m_impl->snapshotTimer, &QTimer::timeout, this, [this]() { completeSnapshots(); });
    // Queued, because frameRendered is emitted inside paintGL and there
    // grabFramebuffer() does not render: it would read back the frame just
    // painted, with the overlays a request may have asked to leave out.
    connect(this, &ViewportWidget::frameRendered, this, [this](bool complete) {
        if (complete && !m_impl->snapshotRequests.empty()) {
            QMetaObject::invokeMethod(this, [this]() { completeSnapshots(); }, Qt::QueuedConnection);
        }
    });

    // Until undo/redo, this widget was the only thing that mutated the model, so
    // repainting from its own mutation sites was sufficient. It no longer is: an
    // undone create must vanish from the screen without this widget having done
    // anything. The existing direct update() calls stay -- Qt coalesces repaints
    // within an event-loop turn, so the duplicate costs nothing, and auditing
    // each one to prove it was only ever about the model is not worth the risk.
    //
    // Closes item 7 of the annotation persistence follow-ups.
    const auto repaintOnModelChange = [this]() { update(); };
    connect(m_impl->annotations, &app::AnnotationModel::annotationAdded, this,
            repaintOnModelChange);
    connect(m_impl->annotations, &app::AnnotationModel::annotationRemoved, this,
            repaintOnModelChange);
    connect(m_impl->annotations, &app::AnnotationModel::annotationChanged, this,
            repaintOnModelChange);
    // The whole reason the geometry signal exists is the list panel, which
    // ignores it. The viewport is the opposite case: a move-drag is exactly
    // what it has to repaint for.
    connect(m_impl->annotations, &app::AnnotationModel::annotationGeometryChanged, this,
            repaintOnModelChange);
    connect(m_impl->annotations, &app::AnnotationModel::selectionChanged, this,
            repaintOnModelChange);
    // Spec §2 lists "selecting a different annotation" as an exit, and this is
    // the only place that catches every route to it. The press router's Exit
    // action covers a click on empty tissue, but not the annotation list panel
    // -- which changes the selection with no viewport press at all -- and not
    // a space-held click, which skips the router entirely. Left unhandled, one
    // shape would keep its handles and keep taking handle presses while a
    // different one carried the selection and answered Delete.
    connect(m_impl->annotations, &app::AnnotationModel::selectionChanged, this,
            [this](const std::string& id) {
                if (!m_impl->vertexEditId.empty() && id != m_impl->vertexEditId) {
                    endVertexEditing();
                }
            });
    // One selection at a time: an annotation selected by any route -- a click,
    // the list panel, a create -- drops the selected processing result.
    connect(m_impl->annotations, &app::AnnotationModel::selectionChanged, this,
            [this](const std::string& id) {
                if (!id.empty() && m_impl->results != nullptr && m_impl->results->selectedId()) {
                    m_impl->results->clearSelection();
                    update();
                    emit resultsSelectionChanged();
                }
            });
    // The results overlay follows the view: every pan, zoom and resize goes
    // through viewportChanged, and the service ignores a view that lies inside
    // the rectangle it last queried.
    connect(this, &ViewportWidget::viewportChanged, this, [this]() { requestResultsView(); });
    // An editor whose annotation has gone -- deleted from the list panel, or
    // the model emptied -- has nothing left to commit to, and left open it
    // would show words over a spot where nothing is stored any more.
    const auto dropTextEditor = [this]() { finishTextEditor(false); };
    connect(m_impl->annotations, &app::AnnotationModel::annotationRemoved, this,
            [this, dropTextEditor](const std::string& id) {
                if (!m_impl->textEditingId.empty() && id == m_impl->textEditingId) {
                    dropTextEditor();
                }
            });
    // A layer hidden or locked under an annotation being worked on ends the
    // work: a hidden one cannot stay selected (a selection names something
    // shown), and a locked one cannot stay mid-edit.
    connect(m_impl->annotations, &app::AnnotationModel::layersChanged, this, [this]() {
        const auto layerOf = [this](const std::string& id) -> const core::AnnotationLayer* {
            const core::Annotation* annotation = m_impl->annotations->find(id);
            const auto& layers = m_impl->annotations->layers();
            return annotation == nullptr ? nullptr
                                         : core::findLayer(layers, core::effectiveLayerId(*annotation, layers));
        };
        const auto closed = [](const core::AnnotationLayer* layer) {
            return layer != nullptr && (!layer->visible || layer->locked);
        };
        if (m_impl->textEditorOpen && !m_impl->textEditingId.empty() && closed(layerOf(m_impl->textEditingId))) {
            finishTextEditor(true);
        }
        if (!m_impl->vertexEditId.empty() && closed(layerOf(m_impl->vertexEditId))) {
            endVertexEditing();
        }
        // The preview has written the moved shape into the model already, so the
        // step is recorded here, as at a focus loss; going on would edit a shape
        // that is no longer shown or no longer allowed to change.
        if (m_impl->dragOwner == DragOwner::MoveAnnotation && closed(layerOf(m_impl->movingId))) {
            pushMoveCommand(m_impl->movingId, m_impl->moveOriginal);
            m_impl->movingId.clear();
            m_impl->dragOwner = DragOwner::None;
            m_impl->dragButton = Qt::NoButton;
        }
        if (m_impl->dragOwner == DragOwner::ResizeBox && closed(layerOf(m_impl->annotations->selectedId()))) {
            recordBoxResize();
            m_impl->dragOwner = DragOwner::None;
            m_impl->dragButton = Qt::NoButton;
        }
        if (m_impl->regionStroke.active && closed(layerOf(m_impl->regionStroke.editedId))) {
            commitRegionStroke();
        }
        if (const core::AnnotationLayer* layer = layerOf(m_impl->annotations->selectedId());
            layer != nullptr && !layer->visible) {
            m_impl->annotations->clearSelection();
        }
        updateCursor();
        update();
    });
    connect(m_impl->annotations, &app::AnnotationModel::cleared, this, dropTextEditor);
    connect(m_impl->annotations, &app::AnnotationModel::modelReset, this, dropTextEditor);
    connect(m_impl->annotations, &app::AnnotationModel::cleared, this,
            repaintOnModelChange);
    connect(m_impl->annotations, &app::AnnotationModel::modelReset, this,
            repaintOnModelChange);
    // Harmless today only because nothing the painter draws reads classification; a
    // later round that paints a classification-derived label would otherwise go stale.
    connect(m_impl->annotations, &app::AnnotationModel::annotationsBulkChanged, this,
            repaintOnModelChange);
}

ViewportWidget::~ViewportWidget()
{
    makeCurrent();
    if (m_impl->glInitialized) {
        m_impl->clearAllTextures();
        m_impl->clearFluorescenceTextures();
        m_impl->deleteSnapshotTexture();
        m_impl->destroyTileFbo();
        if (m_impl->quadVAO) {
            m_impl->gl->glDeleteVertexArrays(1, &m_impl->quadVAO);
        }
        if (m_impl->quadVBO) {
            m_impl->gl->glDeleteBuffers(1, &m_impl->quadVBO);
        }
    }
    doneCurrent();
}

void ViewportWidget::openSlide(const std::string& filePath, const std::string& driverId)
{
    // A different slide: its annotations are not the ones the stack refers to.
    m_impl->preserveUndoContext = false;
    // ...and it opens in RGB, framed whole (spec 2026-11-30 section 6.4).
    m_impl->resetStainAndView();
    releaseSlide();
    m_impl->currentFilePath = filePath;
    m_impl->currentDriverId = driverId;
    // This is where the file itself is opened, so this is where the driver the
    // user (or the CLI, or a drop) chose for it is recorded. Nothing downstream
    // overwrites it; see the field's declaration.
    m_impl->fileDriverId = driverId;
    m_impl->fileDriverIdPath = filePath;
    m_impl->currentSceneIndex = 0;
    m_impl->currentAuxImageName.clear();
    const uint64_t opId = ++m_impl->openOpId;

    emit loadingStarted(slideDisplayName(QString::fromStdString(filePath)));

    auto statusCallback = [this](QString msg) {
        QMetaObject::invokeMethod(this, [this, msg]() {
            emit loadingStatusChanged(msg);
        }, Qt::QueuedConnection);
    };

    ColorProfilePolicy policy = m_impl->colorProfilePolicy;
    std::thread([this, opId, filePath, driverId, statusCallback, policy,
                 store = m_impl->builtLevelStore]() {
        // Enumerated before the scene is opened, not after: the slide's
        // identity is derived from this list, and the adapter needs the
        // profile that identity selects at construction time. The scene panel
        // still gets the same list it always did.
        std::vector<core::SceneInfo> scenes;
        std::vector<core::SceneInfo> auxImages;
        try {
            auto enumResult = infra::SlideIOAdapter::enumerateScenes(filePath, driverId);
            scenes = std::move(enumResult.first);
            auxImages = std::move(enumResult.second);
        } catch (const std::exception& ex) {
            spdlog::warn("openSlide: failed to enumerate scenes: {}", ex.what());
        }

        const std::optional<uint64_t> contentSize = slideContentSize(filePath);
        if (!contentSize) {
            spdlog::debug("openSlide: could not size '{}'; slide will not be identified", filePath);
        }

        // Deliberately a separate reference from `scenes`, which the scene
        // panel still needs in full: an undeterminable size means this slide
        // cannot be identified, and an empty list is how that is said -- the
        // same single rule the filePath guard uses, not a second one.
        const std::vector<core::SceneInfo> unidentifiable;
        const std::vector<core::SceneInfo>& scenesForIdentity = contentSize ? scenes : unidentifiable;

        std::string problem;
        const core::SuppliedColorProfile supplied =
            resolveColorProfileForOpen(policy, scenesForIdentity, contentSize.value_or(0), problem);

        // Computed before anything is moved into `result`: scenesForIdentity is
        // a reference to `scenes`, which is about to be moved out for the scene
        // panel. Reading it afterwards yields a moved-from vector and an empty
        // identity -- which silently disables the per-slide override UI for
        // every slide opened through this path.
        std::string slideId = scenesForIdentity.empty()
            ? std::string{}
            : core::computeSlideId(scenesForIdentity, contentSize.value_or(0));

        const std::string sceneName = sceneNameAt(scenes, 0);
        SceneOpenResult result =
            openSceneSync(filePath, 0, driverId, slideId, sceneName, store, statusCallback, supplied,
                          core::StainRequest{});
        result.scenes = std::move(scenes);
        result.auxImages = std::move(auxImages);
        result.colorProfileProblem = std::move(problem);
        result.slideId = std::move(slideId);

        QMetaObject::invokeMethod(this,
            [this, opId, r = std::move(result)]() mutable {
                installSceneOpenResult(opId, std::move(r));
            }, Qt::QueuedConnection);
    }).detach();
}

void ViewportWidget::generateSceneThumbnails()
{
    if (!m_impl->slideOpen || m_impl->currentFilePath.empty()) {
        spdlog::info("generateSceneThumbnails: skipped (slideOpen={}, filePath='{}')",
                     m_impl->slideOpen, m_impl->currentFilePath);
        return;
    }

    // Snapshot inputs and run on a background thread. With the per-tile
    // finer-level fallback active for slides that have a corrupt pyramid
    // level, the coarse-tile assembly inside this loop can take tens of
    // seconds; doing it on the UI thread froze the loading spinner. Each
    // scene gets its own SlideIOAdapter (no shared pool), so this work is
    // isolated from the open viewport's adapter pool.
    const std::string filePath = m_impl->currentFilePath;
    const std::string driverId = m_impl->currentDriverId;
    const auto scenes = m_impl->slideInfo.scenes;
    const uint64_t opId = m_impl->openOpId.load();

    spdlog::info("generateSceneThumbnails: {} scenes, {} aux images",
                 scenes.size(), m_impl->slideInfo.auxImages.size());

    std::thread([this, opId, filePath, driverId, scenes]() {
        for (const auto& sceneInfo : scenes) {
            // Bail if the user opened a different slide in the meantime.
            if (m_impl->openOpId.load() != opId) return;
            try {
                infra::SlideIOAdapter tempAdapter(filePath, sceneInfo.index, driverId);
                auto tempInfo = tempAdapter.slideInfo();

                if (tempInfo.width <= 0 || tempInfo.height <= 0) continue;
                int numCh = tempInfo.numChannels;
                if (numCh <= 0) continue;

                // Both thumbnail paths below read the whole scene, so a scene
                // with no downsampled level would decode every full-resolution
                // tile — tens of minutes per scene on a background thread,
                // with nothing to show for it. Skip it instead.
                if (!hasAffordableOverview(tempAdapter)) {
                    spdlog::info("generateSceneThumbnails: scene {} has no downsampled level; "
                                 "skipping thumbnail", sceneInfo.index);
                    continue;
                }

                // Target thumbnail dimensions are derived from the FULL SCENE dims so
                // SlideIO can pick a finer pyramid level and resample down. Without
                // this, scenes whose coarsest pyramid level is small (e.g., ~200x160)
                // would only produce a tiny coarse thumbnail.
                constexpr int kThumbSize = 512;
                int thumbW = tempInfo.width;
                int thumbH = tempInfo.height;
                if (thumbW > kThumbSize || thumbH > kThumbSize) {
                    double ratio = std::min(static_cast<double>(kThumbSize) / thumbW,
                                            static_cast<double>(kThumbSize) / thumbH);
                    thumbW = std::max(1, static_cast<int>(thumbW * ratio));
                    thumbH = std::max(1, static_cast<int>(thumbH * ratio));
                }

                // For Z-stacks, sample the middle slice — Z=0 is often blank
                // in fluorescence stacks, which would produce an all-black thumbnail.
                const int sceneZ = tempInfo.numZSlices > 1 ? tempInfo.numZSlices / 2 : 0;
                auto blockData = tempAdapter.readBlock(0, 0, tempInfo.width, tempInfo.height,
                                                        thumbW, thumbH, sceneZ);
                QImage thumb;
                if (!blockData.isEmpty() && !blockData.isError()) {
                    thumb = tileDataToQImage(blockData, numCh, tempInfo.channels, tempInfo.isBrightfield);
                }
                if (thumb.isNull()) {
                    spdlog::info("generateSceneThumbnails: scene {} readBlock failed; "
                                 "falling back to coarse-tile assembly", sceneInfo.index);
                    thumb = buildCoarseLevelThumbnailFallback(tempAdapter, numCh, tempInfo.channels,
                                                              tempInfo.isBrightfield, thumbW, thumbH,
                                                              sceneZ);
                }
                if (thumb.isNull()) continue;
                if (m_impl->openOpId.load() != opId) return;

                QImage copy = thumb.copy();
                int idx = sceneInfo.index;
                std::string name = sceneInfo.name;
                QMetaObject::invokeMethod(this, [this, idx, name, copy]() {
                    emit sceneThumbnailReady(idx, false, name, copy);
                }, Qt::QueuedConnection);
            } catch (const std::exception& ex) {
                spdlog::warn("generateSceneThumbnails: failed for scene {}: {}", sceneInfo.index, ex.what());
            }
        }
    }).detach();
}

void ViewportWidget::generateAuxImageThumbnails()
{
    if (!m_impl->slideOpen || m_impl->currentFilePath.empty()) {
        spdlog::info("generateAuxImageThumbnails: skipped (slideOpen={}, filePath='{}')",
                     m_impl->slideOpen, m_impl->currentFilePath);
        return;
    }

    const std::string filePath = m_impl->currentFilePath;
    const std::string driverId = m_impl->currentDriverId;
    const auto auxImages = m_impl->slideInfo.auxImages;
    const uint64_t opId = m_impl->openOpId.load();

    spdlog::info("generateAuxImageThumbnails: {} aux images", auxImages.size());

    std::thread([this, opId, filePath, driverId, auxImages]() {
        for (const auto& auxInfo : auxImages) {
            if (m_impl->openOpId.load() != opId) return;
            try {
                const std::string& auxName = auxInfo.auxiliaryName.empty()
                    ? auxInfo.name : auxInfo.auxiliaryName;
                infra::SlideIOAdapter tempAdapter(filePath, auxName, driverId);
                auto tempInfo = tempAdapter.slideInfo();

                if (tempInfo.width <= 0 || tempInfo.height <= 0) continue;
                int numCh = tempInfo.numChannels;
                if (numCh <= 0) continue;

                // Same guard as the scene thumbnails: never read a whole image
                // that has no downsampled level to read it from.
                if (!hasAffordableOverview(tempAdapter)) {
                    spdlog::info("generateAuxImageThumbnails: aux '{}' has no downsampled level; "
                                 "skipping thumbnail", auxName);
                    continue;
                }

                constexpr int kThumbSize = 512;
                int thumbW = tempInfo.width;
                int thumbH = tempInfo.height;
                if (thumbW > kThumbSize || thumbH > kThumbSize) {
                    double ratio = std::min(static_cast<double>(kThumbSize) / thumbW,
                                            static_cast<double>(kThumbSize) / thumbH);
                    thumbW = std::max(1, static_cast<int>(thumbW * ratio));
                    thumbH = std::max(1, static_cast<int>(thumbH * ratio));
                }

                auto blockData = tempAdapter.readBlock(0, 0, tempInfo.width, tempInfo.height,
                                                        thumbW, thumbH);
                QImage thumb;
                if (!blockData.isEmpty() && !blockData.isError()) {
                    thumb = tileDataToQImage(blockData, numCh, tempInfo.channels, tempInfo.isBrightfield);
                }
                if (thumb.isNull()) {
                    spdlog::info("generateAuxImageThumbnails: aux '{}' readBlock failed; "
                                 "falling back to coarse-tile assembly", auxName);
                    thumb = buildCoarseLevelThumbnailFallback(tempAdapter, numCh, tempInfo.channels,
                                                              tempInfo.isBrightfield, thumbW, thumbH);
                }
                if (thumb.isNull()) continue;
                if (m_impl->openOpId.load() != opId) return;

                // Aux images don't have a scene index; use -1 and identify by name.
                QImage copy = thumb.copy();
                std::string nameCopy = auxName;
                QMetaObject::invokeMethod(this, [this, nameCopy, copy]() {
                    emit sceneThumbnailReady(-1, true, nameCopy, copy);
                }, Qt::QueuedConnection);
            } catch (const std::exception& ex) {
                spdlog::warn("generateAuxImageThumbnails: failed for '{}': {}",
                             auxInfo.name, ex.what());
            }
        }
    }).detach();
}

QImage ViewportWidget::loadAuxImage(const std::string& auxImageName)
{
    if (!m_impl->slideOpen || m_impl->currentFilePath.empty()) {
        return {};
    }
    try {
        infra::SlideIOAdapter adapter(m_impl->currentFilePath, auxImageName,
                                       m_impl->currentDriverId);
        auto info = adapter.slideInfo();
        if (info.width <= 0 || info.height <= 0) return {};
        int numCh = info.numChannels;
        if (numCh <= 0) return {};

        auto block = adapter.readBlock(0, 0, info.width, info.height,
                                        info.width, info.height);
        if (block.isEmpty() || block.isError()) return {};

        QImage out = tileDataToQImage(block, numCh, info.channels, info.isBrightfield);
        if (out.isNull()) return {};
        return out.copy();
    } catch (const std::exception& ex) {
        spdlog::warn("ViewportWidget::loadAuxImage('{}'): {}", auxImageName, ex.what());
        return {};
    }
}

void ViewportWidget::openScene(const std::string& filePath, int sceneIndex,
                               const std::string& driverId, UndoContext undoContext)
{
    // The scene list on slideInfo describes whichever file was open last. If
    // this open targets a different one, that list is not this slide's and must
    // not be used to identify it -- an identity computed from another slide's
    // geometry could match that slide's stored override. An empty list is the
    // honest input here, and resolveColorProfile already declines to look up an
    // override for one.
    //
    // Computed here because it reads m_impl->slideInfo, which is UI-thread
    // state; captured by value into the worker below. The resolve itself must
    // NOT happen here: it opens the override's profile file, and an override
    // pointing at an unreachable share would block the UI thread for the
    // filesystem timeout.
    //
    // Read before closeSlide() for clarity about which open it describes;
    // closeSlide leaves slideInfo intact, so the point is the file match, not
    // the ordering.
    const std::vector<core::SceneInfo> scenesForIdentity =
        (filePath == m_impl->slideInfo.filePath) ? m_impl->slideInfo.scenes
                                                 : std::vector<core::SceneInfo>{};

    // Set before closeSlide(), which is what empties the model and so what the
    // undo stack's listener reacts to.
    m_impl->preserveUndoContext = (undoContext == UndoContext::Preserve);
    // Consumed here, so the flag describes this open only. Anything other than
    // a reopen of the same scene -- another scene, another file -- returns to
    // RGB and re-fits (spec 2026-11-30 section 6.4).
    if (m_impl->keepStainForNextOpen) {
        m_impl->keepStainForNextOpen = false;
    } else {
        m_impl->resetStainAndView();
    }
    const core::StainRequest stain = m_impl->stainRequest;
    releaseSlide();
    m_impl->currentFilePath = filePath;
    m_impl->currentDriverId = driverId;
    m_impl->currentSceneIndex = sceneIndex;
    m_impl->currentAuxImageName.clear();
    const uint64_t opId = ++m_impl->openOpId;

    QString displayName = QString::fromStdString(filePath);
    const auto slash = std::max(displayName.lastIndexOf('/'), displayName.lastIndexOf('\\'));
    if (slash >= 0) displayName = displayName.mid(slash + 1);
    if (sceneIndex > 0) displayName += QStringLiteral(" (scene %1)").arg(sceneIndex);
    emit loadingStarted(displayName);

    auto statusCallback = [this](QString msg) {
        QMetaObject::invokeMethod(this, [this, msg]() {
            emit loadingStatusChanged(msg);
        }, Qt::QueuedConnection);
    };

    ColorProfilePolicy policy = m_impl->colorProfilePolicy;
    std::thread([this, opId, filePath, sceneIndex, driverId, statusCallback,
                 policy, scenesForIdentity, stain, store = m_impl->builtLevelStore]() {
        const std::optional<uint64_t> contentSize = slideContentSize(filePath);
        if (!contentSize) {
            spdlog::debug("openScene: could not size '{}'; slide will not be identified", filePath);
        }

        // An undeterminable size means this slide cannot be identified, said
        // the one way the resolver understands.
        const std::vector<core::SceneInfo> unidentifiable;
        const std::vector<core::SceneInfo>& scenesForResolve =
            contentSize ? scenesForIdentity : unidentifiable;

        std::string problem;
        const core::SuppliedColorProfile supplied =
            resolveColorProfileForOpen(policy, scenesForResolve, contentSize.value_or(0), problem);

        // Computed before the open: the built-level cache is keyed by it.
        std::string slideId = scenesForResolve.empty() ? std::string{}
            : core::computeSlideId(scenesForResolve, contentSize.value_or(0));
        const std::string sceneName = sceneNameAt(scenesForIdentity, sceneIndex);
        SceneOpenResult result = openSceneSync(filePath, sceneIndex, driverId, slideId, sceneName,
                                               store, statusCallback, supplied, stain);
        result.colorProfileProblem = std::move(problem);
        result.slideId = std::move(slideId);
        QMetaObject::invokeMethod(this,
            [this, opId, r = std::move(result)]() mutable {
                installSceneOpenResult(opId, std::move(r));
            }, Qt::QueuedConnection);
    }).detach();
}

void ViewportWidget::closeSlide()
{
    // An explicit close: nothing is drawn afterwards, so no stain request or
    // view may survive it. The opens call releaseSlide() directly, because a
    // reopen has already decided what to keep by then.
    m_impl->resetStainAndView();
    releaseSlide();
}

void ViewportWidget::releaseSlide()
{
    // Before the flush below, because a listener's whole job here is to get an
    // edit into the model while there is still something to flush it with.
    // The viewport's own open editor is such an edit.
    commitTextEditing();
    // A stroke still under the button is another: it is kept, as typed words
    // are, and only the flush below can save it. Nothing of the slide is torn
    // down yet, so a wand click still waiting for its frame can have it.
    finishRegionStroke();
    emit aboutToCloseSlide();

    // Before everything else, and specifically before resetAnnotationState() below:
    // openScene() calls closeSlide() internally, so this is also the flush that
    // runs on a slide switch and on reopenCurrentScene() -- which is what keeps
    // an ICC profile change from destroying the slide's annotations.
    if (m_impl->persistence != nullptr) {
        m_impl->persistence->endSlide();
    }

    // Bump opId so any in-flight async open result will be discarded when it
    // arrives back on the UI thread, and tell the overlay to come down.
    ++m_impl->openOpId;
    emit loadingFinished();

    if (m_impl->scheduler) {
        m_impl->scheduler->stop();
    }

    resetAnnotationState();
    m_impl->controller.reset();
    m_impl->scheduler.reset();
    m_impl->pyramid.reset();
    m_impl->tileCache.reset();
    m_impl->slideSource.reset();

    if (m_impl->glInitialized) {
        makeCurrent();
        m_impl->clearAllTextures();
        m_impl->clearFluorescenceTextures();
        m_impl->deleteSnapshotTexture();
        doneCurrent();
    }

    m_impl->slideOpen = false;
    m_impl->overlaysSuppressed = false;
    m_impl->lastFrameComplete = false;
    // Nothing paints the brush circle without a slide, so the Brush must stop
    // hiding the system cursor.
    updateCursor();
    m_impl->openTimeOverview = false;
    // Belongs to the slide that was showing; there is no slide now. A stale
    // identity would be worse than none: it would let a later caller believe
    // the slide now open is the one this id was computed for.
    m_impl->colorProfileProblem.clear();
    m_impl->currentSlideId.clear();
    emit slideClosed();

    // The availability signal reports on what is displayed, so it has to say
    // "nothing" here too. MainWindow's slideClosed handler already disables the
    // tool, but a consumer should not have to listen to two signals to learn
    // whether it can annotate.
    emit annotationsAvailableChanged(false, tr("No slide is open."));
    update();

    // The slide these waited for is gone. Last, so that a callback finds the
    // widget fully closed, and one that asks again is refused at once.
    m_impl->snapshotTimer->stop();
    for (const auto& request : std::exchange(m_impl->snapshotRequests, {})) {
        request.done(QImage(), false);
    }
}

void ViewportWidget::openAuxImage(const std::string& filePath, const std::string& auxImageName,
                                  const std::string& driverId)
{
    // The scene list on slideInfo describes whichever file was open last. If
    // this open targets a different one, that list is not this slide's and must
    // not be used to identify it -- an identity computed from another slide's
    // geometry could match that slide's stored override. An empty list is the
    // honest input here, and resolveColorProfile already declines to look up an
    // override for one.
    //
    // Computed here because it reads m_impl->slideInfo, which is UI-thread
    // state; captured by value into the worker below. The resolve itself must
    // NOT happen here: it opens the override's profile file, and an override
    // pointing at an unreachable share would block the UI thread for the
    // filesystem timeout.
    const std::vector<core::SceneInfo> scenesForIdentity =
        (filePath == m_impl->slideInfo.filePath) ? m_impl->slideInfo.scenes
                                                 : std::vector<core::SceneInfo>{};

    // An associated image has no annotations of its own, so a stack kept across
    // this open would restore scene annotations into a model that is not
    // showing them.
    m_impl->preserveUndoContext = false;
    // Nor a stain rendition, and it is framed whole: it is a different image.
    m_impl->resetStainAndView();
    releaseSlide();
    m_impl->currentFilePath = filePath;
    m_impl->currentDriverId = driverId;
    m_impl->currentAuxImageName = auxImageName;
    // Unused while an aux name is set, but kept in step so the pair always
    // describes one open rather than two.
    m_impl->currentSceneIndex = 0;
    const uint64_t opId = ++m_impl->openOpId;

    QString displayName = QString::fromStdString(filePath);
    const auto slash = std::max(displayName.lastIndexOf('/'), displayName.lastIndexOf('\\'));
    if (slash >= 0) displayName = displayName.mid(slash + 1);
    displayName += QStringLiteral(" (%1)").arg(QString::fromStdString(auxImageName));
    emit loadingStarted(displayName);

    auto statusCallback = [this](QString msg) {
        QMetaObject::invokeMethod(this, [this, msg]() {
            emit loadingStatusChanged(msg);
        }, Qt::QueuedConnection);
    };

    ColorProfilePolicy policy = m_impl->colorProfilePolicy;
    std::thread([this, opId, filePath, auxImageName, driverId, statusCallback,
                 policy, scenesForIdentity]() {
        const std::optional<uint64_t> contentSize = slideContentSize(filePath);
        if (!contentSize) {
            spdlog::debug("openAuxImage: could not size '{}'; slide will not be identified", filePath);
        }

        // An undeterminable size means this slide cannot be identified, said
        // the one way the resolver understands.
        const std::vector<core::SceneInfo> unidentifiable;
        const std::vector<core::SceneInfo>& scenesForResolve =
            contentSize ? scenesForIdentity : unidentifiable;

        std::string problem;
        const core::SuppliedColorProfile supplied =
            resolveColorProfileForOpen(policy, scenesForResolve, contentSize.value_or(0), problem);

        SceneOpenResult result = openAuxImageSync(filePath, auxImageName, driverId,
                                                  statusCallback, supplied);
        result.colorProfileProblem = std::move(problem);
        result.slideId = scenesForResolve.empty() ? std::string{}
            : core::computeSlideId(scenesForResolve, contentSize.value_or(0));
        QMetaObject::invokeMethod(this,
            [this, opId, r = std::move(result)]() mutable {
                installSceneOpenResult(opId, std::move(r));
            }, Qt::QueuedConnection);
    }).detach();
}

void ViewportWidget::installSceneOpenResult(uint64_t opId, SceneOpenResult result)
{
    if (opId != m_impl->openOpId.load()) {
        spdlog::info("ViewportWidget::installSceneOpenResult: discarding stale result (opId={}, current={})",
                     opId, m_impl->openOpId.load());
        return;
    }

    // Redundant while every open path calls closeSlide() first; it guards a
    // future path that does not. After the stale check so a discarded result
    // cannot wipe the current slide's annotations.
    resetAnnotationState();

    if (!result.success) {
        // Nothing is on screen for the problem to be about. Left standing it
        // would name a slide the user is no longer looking at.
        m_impl->colorProfileProblem.clear();
        m_impl->currentSlideId.clear();
        spdlog::error("ViewportWidget::installSceneOpenResult: open failed: {}", result.errorMsg);
        emit errorOccurred(std::string("Failed to open slide: ") + result.errorMsg);
        emit loadingFinished();
        // Nothing was reloaded, so there is no context left to preserve.
        m_impl->preserveUndoContext = false;
        // Nor a view to restore or a stain request: nothing is drawn, so the
        // stored request must not claim a stain view, and the next open must
        // not inherit either.
        m_impl->resetStainAndView();
        return;
    }

    // Preserve the prior scenes/auxImages list when the new open targets the
    // same file (a scene switch or aux-image open within the same slide).
    // openSlide populates result.scenes/auxImages via enumerateScenes; the
    // openScene/openAuxImage paths leave them empty, so without this carry-
    // over the scene and associated-images panels would be cleared on every
    // intra-slide click.
    const bool sameFile = (result.filePath == m_impl->slideInfo.filePath);
    std::vector<core::SceneInfo> carriedScenes;
    std::vector<core::SceneInfo> carriedAuxImages;
    if (sameFile && result.scenes.empty()) {
        carriedScenes = m_impl->slideInfo.scenes;
    }
    if (sameFile && result.auxImages.empty()) {
        carriedAuxImages = m_impl->slideInfo.auxImages;
    }

    m_impl->colorProfileProblem = std::move(result.colorProfileProblem);
    m_impl->currentSlideId = std::move(result.slideId);
    m_impl->slideSource = std::move(result.slideSource);
    m_impl->tileCache = std::move(result.tileCache);
    m_impl->pyramid = std::move(result.pyramid);
    m_impl->slideInfo = std::move(result.slideInfo);
    // The stored request becomes what was actually installed: a rendition
    // SlideIO refused comes back as None, and a request left asking for it
    // would make the next identical request a no-op over an RGB view.
    m_impl->stainRequest = core::StainRequest{m_impl->slideInfo.stainRendition, m_impl->slideInfo.stainInputMode};
    m_impl->openTimeOverview = !result.thumbnail.isNull();
    if (!result.scenes.empty()) {
        m_impl->slideInfo.scenes = std::move(result.scenes);
    } else if (!carriedScenes.empty()) {
        m_impl->slideInfo.scenes = std::move(carriedScenes);
    }
    if (!result.auxImages.empty()) {
        m_impl->slideInfo.auxImages = std::move(result.auxImages);
    } else if (!carriedAuxImages.empty()) {
        m_impl->slideInfo.auxImages = std::move(carriedAuxImages);
    }

    m_impl->scheduler = std::make_shared<infra::TileLoadScheduler>(
        m_impl->slideSource, m_impl->tileCache);
    m_impl->scheduler->setOnTileLoaded([this](const core::TileKey& key) {
        {
            std::lock_guard<std::mutex> lock(m_impl->pendingUploadsMutex);
            m_impl->pendingUploads.push_back(key);
        }
        QMetaObject::invokeMethod(this, "update", Qt::QueuedConnection);
    });

    m_impl->controller = std::make_unique<ViewportController>(
        m_impl->pyramid, m_impl->tileCache, nullptr);
    m_impl->controller->setSlide(m_impl->slideInfo, *m_impl->pyramid);
    // A stain open is constructed in its request's input mode (spec 2026-11-30
    // section 6.2), so the controller's tile keys start in the mode the source
    // serves. Raw for every other open, which is what it was before.
    m_impl->controller->setColorMode(m_impl->slideSource->colorMode());
    // Consumed by this install whatever it holds, so a restore can never
    // outlive the open it was taken for.
    const std::optional<Impl::ViewRestore> restore = std::exchange(m_impl->viewRestore, std::nullopt);
    if (width() > 0 && height() > 0) {
        m_impl->controller->resize(width(), height());
    }
    if (restore) {
        // A reopen of the same scene: back where the user was looking (spec
        // 2026-11-30 section 6.5), whatever the widget's size.
        m_impl->controller->setView(restore->centerX, restore->centerY, restore->scale);
    } else if (width() > 0 && height() > 0) {
        m_impl->controller->fitToSlide();
    }
    if (restore) {
        // The same scene, so the same Z and T counts; clamped all the same,
        // since an out-of-range slice reads nothing.
        m_impl->currentZSlice = std::clamp(restore->zSlice, 0, std::max(0, m_impl->slideInfo.numZSlices - 1));
        m_impl->currentTFrame = std::clamp(restore->tFrame, 0, std::max(0, m_impl->slideInfo.numTFrames - 1));
    } else {
        // Default to the middle slice for Z-stacks. Z=0 is often blank in
        // fluorescence stacks (out-of-focus top slice), so opening there would
        // show a black viewport even when the data is correct.
        m_impl->currentZSlice = m_impl->slideInfo.numZSlices > 1
            ? m_impl->slideInfo.numZSlices / 2 : 0;
        m_impl->currentTFrame = 0;
    }
    m_impl->controller->setZT(m_impl->currentZSlice, m_impl->currentTFrame);
    m_impl->controller->setScheduler(m_impl->scheduler);
    {
        // A built tile is not requested until its rows are accumulated
        // (spec 2026-11-27 section 5.4). Weak, so the controller never keeps a
        // closed slide's source alive.
        std::weak_ptr<core::ISlideSource> weakSource = m_impl->slideSource;
        m_impl->controller->setTileReadyPredicate([weakSource](const core::TileKey& key) {
            const auto source = weakSource.lock();
            return source && source->isTileReady(key);
        });
    }
    m_impl->controller->requestVisibleTiles();

    // Built levels fill in the background. The listener runs on the build's
    // worker thread after every band, so it only queues a call to the UI
    // thread; there the call is dropped if the widget is gone or the source it
    // was registered on is no longer the one on screen -- a band from a slide
    // that has since been closed, or replaced by a scene switch or a colour
    // profile reopen. Registered here, before start() -- which waits until
    // slideOpened below -- so the first band is not missed.
    if (auto built = std::dynamic_pointer_cast<infra::BuiltPyramidSource>(m_impl->slideSource)) {
        QPointer<ViewportWidget> self(this);
        std::weak_ptr<core::ISlideSource> registeredOn = m_impl->slideSource;
        built->addOnBuiltRowsReady([self, registeredOn](bool complete) {
            // The application object, not the widget, is the context: it lives
            // on the UI thread for the whole run, so this never dereferences
            // the widget from the worker thread, and a widget destroyed in the
            // meantime is caught by the QPointer check on the UI thread.
            QMetaObject::invokeMethod(
                QCoreApplication::instance(),
                [self, registeredOn, complete]() {
                    if (self.isNull()) {
                        return;
                    }
                    const auto source = registeredOn.lock();
                    if (!source || source != self->m_impl->slideSource) {
                        return;
                    }
                    if (self->m_impl->controller) {
                        self->m_impl->controller->requestVisibleTiles();
                    }
                    self->update();
                    if (complete) {
                        self->onBuiltLevelsComplete();
                    }
                },
                Qt::QueuedConnection);
        });
    }

    m_impl->slideOpen = true;
    // Again, after releaseSlide(): the empty frame painted since then reported
    // itself complete, and says nothing about this slide.
    m_impl->lastFrameComplete = false;
    updateCursor();

    // Reported after slideOpened below: its handlers enable the annotation tool
    // unconditionally, and the last emission has to be the one that wins.
    bool reportAvailability = false;
    bool annotationsAvailable = false;
    QString annotationsReason;

    if (m_impl->persistence != nullptr) {
        reportAvailability = true;
        // Associated images compute the file's slide id with sceneIndex 0, so a
        // rectangle drawn on a label would be written into scene 0's file and
        // later painted over the tissue. An empty id means the slide could not
        // be identified, and computeSlideId yields the same value for every
        // such file.
        const bool auxiliary = result.isAuxImage;
        const bool identified = !m_impl->currentSlideId.empty();

        if (auxiliary || !identified) {
            m_impl->persistence->endSlide();
            annotationsReason = auxiliary
                ? tr("Annotations are not available on associated images.")
                : tr("This slide could not be identified, so annotations cannot be saved.");
        } else {
            core::SlideProvenance provenance;
            provenance.path = m_impl->currentFilePath;
            provenance.fileName = QFileInfo(QString::fromStdString(m_impl->currentFilePath))
                                      .fileName().toStdString();
            provenance.width = m_impl->slideInfo.width;
            provenance.height = m_impl->slideInfo.height;

            // Reads the file on the UI thread, unlike ICC resolution in openScene; a slow
            // or dead share will stall the open until the filesystem times out. The
            // autosave flush() has the same exposure every two seconds on a dead
            // network share.
            m_impl->persistence->beginSlide({m_impl->currentSlideId, m_impl->currentSceneIndex}, provenance);

            // beginSlide can come back inactive: an unreadable or malformed
            // file, or a slide-id mismatch the user resolved as read-only. The
            // reason matters as much here as it does above -- the dialog that
            // explained it has already been dismissed by the time the user
            // notices the tool is grey.
            annotationsAvailable = m_impl->persistence->isActive();
            if (!annotationsAvailable) {
                // Two different states, and the user can act on only one of
                // them. "Another window has it" is answerable -- close the
                // other window, or carry on reading -- while "the stored file
                // could not be used" is not, and reporting the second for the
                // first would send somebody looking for a corrupt file that is
                // perfectly fine.
                if (m_impl->persistence->isLockedByAnother()) {
                    const QString holder = m_impl->persistence->lockHolder();
                    annotationsReason =
                        holder.isEmpty()
                            ? tr("Another window has this slide's annotations open, "
                                 "so they are read-only here.")
                            : tr("Another window has this slide's annotations open (%1), "
                                 "so they are read-only here.").arg(holder);
                } else {
                    annotationsReason = tr("Annotations are read-only for this slide: "
                                           "the stored file could not be used.");
                }
            }
        }
    }

    spdlog::info("ViewportWidget::installSceneOpenResult: slide {}x{}, {} levels, {} channels",
                 m_impl->slideInfo.width, m_impl->slideInfo.height,
                 m_impl->slideInfo.numZoomLevels, m_impl->slideInfo.numChannels);
    spdlog::info("installSceneOpenResult: slide-wide displayRange min={} max={} autoDetected={}",
                 m_impl->slideInfo.displayRange.displayMin,
                 m_impl->slideInfo.displayRange.displayMax,
                 m_impl->slideInfo.displayRange.autoDetected);
    for (size_t ch = 0; ch < m_impl->slideInfo.channels.size(); ++ch) {
        const auto& dr = m_impl->slideInfo.channels[ch].displayRange;
        spdlog::info("installSceneOpenResult: channel {} displayRange min={} max={} autoDetected={}",
                     ch, dr.displayMin, dr.displayMax, dr.autoDetected);
    }

    if (!result.thumbnail.isNull()) {
        emit thumbnailReady(result.thumbnail);
    }
    emit slideOpened(result.filePath);
    // The build starts only now: MainWindow's slideOpened handler applies the
    // remembered colour mode, and a build started before it would be a Raw one
    // that the switch to Managed cancels -- joining its worker on this thread --
    // and throws away. Before start(), a mode change only moves the build's mode.
    if (auto built = std::dynamic_pointer_cast<infra::BuiltPyramidSource>(m_impl->slideSource)) {
        built->start();
    }
    if (reportAvailability) {
        emit annotationsAvailableChanged(annotationsAvailable, annotationsReason);
    }
    emit loadingFinished();
    emit viewportChanged();
    update();

    // The open is over and the annotations are back in the model, so the next
    // thing to empty it is a real change of slide or scene.
    m_impl->preserveUndoContext = false;
}

const std::string& ViewportWidget::currentFilePath() const
{
    return m_impl->currentFilePath;
}

const std::string& ViewportWidget::currentSlideId() const
{
    return m_impl->currentSlideId;
}

bool ViewportWidget::isAuxImageShown() const
{
    return !m_impl->currentAuxImageName.empty();
}

int ViewportWidget::currentSceneIndex() const
{
    return m_impl->currentSceneIndex;
}

bool ViewportWidget::isSlideOpen() const
{
    return m_impl->slideOpen;
}

ViewportController* ViewportWidget::controller() const
{
    return m_impl->controller.get();
}

GpuInfo ViewportWidget::glInfo() const
{
    return m_impl->gpuInfo;
}

void ViewportWidget::fitToSlide()
{
    if (m_impl->controller) {
        if (m_impl->glInitialized && m_impl->slideOpen) {
            m_impl->activateSnapshot();
        }
        m_impl->controller->fitToSlide();
        emit viewportChanged();
        update();
    }
}

void ViewportWidget::showAnnotation(const std::string& id)
{
    if (m_impl->controller == nullptr) {
        return;
    }
    const core::Annotation* annotation = m_impl->annotations->find(id);
    if (annotation == nullptr) {
        return;
    }

    if (m_impl->glInitialized && m_impl->slideOpen) {
        m_impl->activateSnapshot();
    }
    // 0.15 leaves enough slide around the shape to see what it sits in. A
    // pathologist navigating to a mark is looking at its surroundings, not
    // only at the outline.
    m_impl->controller->showRect(annotation->boundingBox(), 0.15);
    emit viewportChanged();
    update();
}

void ViewportWidget::showRect(const core::RectF& target, double marginFraction)
{
    if (m_impl->controller == nullptr) {
        return;
    }
    if (m_impl->glInitialized && m_impl->slideOpen) {
        m_impl->activateSnapshot();
    }
    m_impl->controller->showRect(target, marginFraction);
    emit viewportChanged();
    update();
}

void ViewportWidget::setView(double centerX, double centerY, double scale)
{
    if (m_impl->controller == nullptr) {
        return;
    }
    if (m_impl->glInitialized && m_impl->slideOpen) {
        m_impl->activateSnapshot();
    }
    m_impl->controller->setView(centerX, centerY, scale);
    emit viewportChanged();
    update();
}

bool ViewportWidget::lastFrameComplete() const
{
    return m_impl->lastFrameComplete;
}

void ViewportWidget::setOverlaysSuppressed(bool suppressed)
{
    m_impl->overlaysSuppressed = suppressed;
}

void ViewportWidget::requestSnapshot(int waitMs, bool overlays,
                                     std::function<void(const QImage& image, bool complete)> done)
{
    if (!m_impl->slideOpen || m_impl->controller == nullptr) {
        done(QImage(), false);
        return;
    }
    // Clamped, because a negative time means "never" to QDeadlineTimer.
    m_impl->snapshotRequests.push_back({overlays, QDeadlineTimer(std::max(0, waitMs)), std::move(done)});
    m_impl->armSnapshotTimer();
    // A view that is already complete paints nothing by itself.
    update();
}

void ViewportWidget::reportFrame(bool complete)
{
    m_impl->lastFrameComplete = complete;
    emit frameRendered(complete);
}

void ViewportWidget::completeSnapshots()
{
    // Taken before grabbing: the grab paints, and that frame reports itself
    // too. It must not find these requests and answer them a second time.
    std::vector<Impl::SnapshotRequest> requests = std::exchange(m_impl->snapshotRequests, {});
    if (requests.empty()) {
        return;
    }

    struct Picture
    {
        QImage image;
        bool complete = false;
    };
    const auto grab = [this](bool overlays) {
        const bool suppressedBefore = std::exchange(m_impl->overlaysSuppressed, !overlays);
        Picture picture;
        picture.image = grabFramebuffer();
        doneCurrent();
        picture.complete = !picture.image.isNull() && m_impl->lastFrameComplete;
        m_impl->overlaysSuppressed = suppressedBefore;
        if (!overlays) {
            // The grab painted into the widget's own framebuffer, so the
            // overlays are missing from the screen until the next frame.
            update();
        }
        return picture;
    };

    // At most one grab with the overlays and one without, however many wait.
    std::optional<Picture> withOverlays;
    std::optional<Picture> withoutOverlays;
    std::vector<Impl::SnapshotRequest> ready;
    for (Impl::SnapshotRequest& request : requests) {
        std::optional<Picture>& picture = request.overlays ? withOverlays : withoutOverlays;
        if (!picture.has_value()) {
            picture = grab(request.overlays);
        }
        // The view may have moved since the frame that brought us here. The
        // grab's own frame has then asked for the next one, so just wait on.
        if (picture->complete || request.deadline.hasExpired()) {
            ready.push_back(std::move(request));
        } else {
            m_impl->snapshotRequests.push_back(std::move(request));
        }
    }

    // Before the callbacks, which may ask for another picture or close the
    // slide and so change the list again.
    m_impl->armSnapshotTimer();
    for (const Impl::SnapshotRequest& request : ready) {
        const Picture& picture = request.overlays ? *withOverlays : *withoutOverlays;
        request.done(picture.image, picture.complete);
    }
}

void ViewportWidget::setActualPixels()
{
    if (m_impl->controller) {
        if (m_impl->glInitialized && m_impl->slideOpen) {
            m_impl->activateSnapshot();
        }
        m_impl->controller->setActualPixels();
        emit viewportChanged();
        update();
    }
}

void ViewportWidget::zoomIn()
{
    if (m_impl->controller) {
        if (m_impl->glInitialized && m_impl->slideOpen) {
            m_impl->activateSnapshot();
        }
        double cx = width() / 2.0;
        double cy = height() / 2.0;
        m_impl->controller->zoomToPoint(cx, cy, kZoomInFactor);
        emit viewportChanged();
        update();
    }
}

void ViewportWidget::zoomOut()
{
    if (m_impl->controller) {
        if (m_impl->glInitialized && m_impl->slideOpen) {
            m_impl->activateSnapshot();
        }
        double cx = width() / 2.0;
        double cy = height() / 2.0;
        m_impl->controller->zoomToPoint(cx, cy, kZoomOutFactor);
        emit viewportChanged();
        update();
    }
}

void ViewportWidget::panByPixels(double dx, double dy)
{
    if (m_impl->controller) {
        m_impl->controller->pan(dx, dy);
        emit viewportChanged();
        update();
    }
}

void ViewportWidget::setChannelSettings(const std::vector<core::ChannelInfo>& channels)
{
    for (size_t ch = 0; ch < channels.size(); ++ch) {
        const auto& dr = channels[ch].displayRange;
        spdlog::info("setChannelSettings: incoming ch {} displayRange min={} max={} autoDetected={} color=({:.2f},{:.2f},{:.2f}) intensity={:.2f} visible={}",
                     ch, dr.displayMin, dr.displayMax, dr.autoDetected,
                     channels[ch].colorR, channels[ch].colorG, channels[ch].colorB,
                     channels[ch].intensity, channels[ch].visible);
    }
    if (channels.size() == m_impl->slideInfo.channels.size()) {
        m_impl->slideInfo.channels = channels;
        update();
        emit channelSettingsChanged();
    }
}

void ViewportWidget::setColorProfilePolicy(ColorProfilePolicy policy)
{
    m_impl->colorProfilePolicy = std::move(policy);
}

void ViewportWidget::setBuiltLevelStore(std::shared_ptr<core::IBuiltLevelStore> store)
{
    m_impl->builtLevelStore = std::move(store);
}

// Why a configured override could not be used on the slide now showing, if it
// could not. Empty when none was configured or it was fine.
const std::string& ViewportWidget::lastColorProfileProblem() const
{
    return m_impl->colorProfileProblem;
}

std::string ViewportWidget::currentFileDriver() const
{
    // fileDriverId is only trustworthy while it was captured against the
    // current file. openScene/openAuxImage can retarget currentFilePath to a
    // different file without updating fileDriverId, so a stale fileDriverId
    // from a previously-opened file must not be applied to this one;
    // currentDriverId -- the pre-fileDriverId behaviour -- is the safe fallback.
    return m_impl->fileDriverIdPath == m_impl->currentFilePath ? m_impl->fileDriverId : m_impl->currentDriverId;
}

void ViewportWidget::reopenCurrentScene()
{
    if (!m_impl->slideOpen || m_impl->currentFilePath.empty()) {
        return;
    }

    const std::string filePath = m_impl->currentFilePath;
    // The file's own driver: reopening a DICOM study on auto-detect would change
    // the driver underneath a user who only asked to change a colour profile.
    const std::string driverId = currentFileDriver();
    const std::string auxName = m_impl->currentAuxImageName;
    const int sceneIndex = m_impl->currentSceneIndex;

    if (!auxName.empty()) {
        // An associated image never has a stain request, and openAuxImage
        // resets it; it is re-framed whole like any other associated-image open.
        openAuxImage(filePath, auxName, driverId);
    } else {
        // The same scene, so the same stain rendition and the same view (spec
        // 2026-11-30 sections 6.4 and 6.5). Taken before openScene, whose
        // closeSlide() destroys the controller they are read from.
        m_impl->keepStainForNextOpen = true;
        if (m_impl->controller) {
            const core::Viewport& view = m_impl->controller->viewport();
            m_impl->viewRestore = Impl::ViewRestore{view.centerX(), view.centerY(), view.scale(),
                                                    m_impl->currentZSlice, m_impl->currentTFrame};
        } else {
            m_impl->viewRestore.reset();
        }
        // The same scene, reloaded: the annotations come back under the same
        // ids in the same order, so every step on the undo stack still refers
        // to something real. Throwing that away would mean a colour-profile
        // change silently costs the user their history.
        openScene(filePath, sceneIndex, driverId, UndoContext::Preserve);
    }
}

void ViewportWidget::setStainRendition(core::StainRendition rendition, core::ColorMode inputMode)
{
    // A stain view is of a scene: nothing to separate with no slide open (or
    // one still loading), and an associated image is never separated.
    if (!m_impl->slideOpen || m_impl->currentFilePath.empty() || !m_impl->currentAuxImageName.empty()) {
        return;
    }
    // Compared as the adapter will build them: a residual flag the preset
    // cannot carry changes nothing, nor does the input mode of an RGB request
    // (an RGB open always starts in Raw), and a reopen for nothing costs the
    // user a reload.
    const core::StainRequest& current = m_impl->stainRequest;
    const core::StainRendition wanted = core::effectiveRendition(rendition);
    if (wanted == core::effectiveRendition(current.rendition)
        && (wanted.preset == core::StainPreset::None || inputMode == current.inputMode)) {
        return;
    }
    spdlog::info("ViewportWidget::setStainRendition: '{}' from {} input (was '{}')",
                 core::stainRenditionTag(rendition),
                 inputMode == core::ColorMode::Managed ? "managed" : "raw",
                 core::stainRenditionTag(current.rendition));
    m_impl->stainRequest = core::StainRequest{rendition, inputMode};
    // Keeps the new request, captures the view and goes through closeSlide(),
    // which flushes the annotations before anything is reset.
    reopenCurrentScene();
}

core::StainRequest ViewportWidget::stainRequest() const
{
    return m_impl->stainRequest;
}

void ViewportWidget::setPersistenceService(app::AnnotationPersistenceService* service)
{
    m_impl->persistence = service;
}

void ViewportWidget::setUndoStack(app::UndoRedoStack* stack)
{
    m_impl->undoStack = stack;
}

void ViewportWidget::setResultsService(app::ResultsOverlayService* service)
{
    m_impl->results = service;
    m_impl->resultOverviews.clear();
    requestResultsView();
    update();
}

app::ResultsOverlayService* ViewportWidget::resultsService() const
{
    return m_impl->results;
}

void ViewportWidget::requestResultsView()
{
    if (m_impl->results == nullptr || !m_impl->results->attached() || !m_impl->controller) {
        return;
    }
    m_impl->results->requestView(m_impl->controller->viewport().visibleSlideRect());
}

bool ViewportWidget::commitDrawDrag()
{
    // With no controller the scale is 0, which is what stops a focus loss
    // before the first frame from inventing a shape: every minimum below
    // refuses at a non-positive scale.
    const double toolScale = m_impl->controller ? m_impl->controller->viewport().scale() : 0.0;

    // A text is created by its editor, never by a gesture: a focus loss mid-
    // press must not fall through to the box tools below and leave a rectangle.
    if (m_impl->activeTool == AnnotationTool::Text) {
        return false;
    }

    // The Point tool is the exact inverse of every other: a click with no
    // movement is the whole gesture, and there is no size that could be
    // insufficient, so dragExceedsMinimumSize is never consulted.
    //
    // Created on the RELEASE, at the PRESS position. Both halves matter and
    // they are not the same choice. On the release, because every other tool
    // commits there and because a press that turns into something else --
    // held space taking over to pan -- must not have already left a marker
    // behind. At the press, because a hand twitching during a click must not
    // shift the mark, and because the press is the point the user aimed at.
    if (m_impl->activeTool == AnnotationTool::Point) {
        if (!m_impl->annotationsEditable()) {
            emit annotationEditBlocked(readOnlyEditMessage());
            return false;
        }
        const std::string id =
            m_impl->annotations->add(core::PointGeometry{m_impl->drawAnchorSlide});
        pushCreateCommand(id);
        m_impl->annotations->setSelected(id);
        return true;
    }

    // A ruler is drawn exactly as an arrow is -- press to release, the same
    // minimum length -- and so is an angle's first ray, which does not commit:
    // it waits, pending, for the click that places the second ray.
    if (m_impl->activeTool == AnnotationTool::Ruler || m_impl->activeTool == AnnotationTool::Angle) {
        if (!arrowExceedsMinimumLength(m_impl->drawAnchorSlide, m_impl->drawCurrentSlide, toolScale,
                                       kHitToleranceScreenPixels)) {
            return false;
        }
        if (!m_impl->annotationsEditable()) {
            emit annotationEditBlocked(readOnlyEditMessage());
            return false;
        }
        if (m_impl->activeTool == AnnotationTool::Angle) {
            m_impl->anglePending = true;
            m_impl->angleVertex = m_impl->drawAnchorSlide;
            m_impl->angleFirst = m_impl->drawCurrentSlide;
            m_impl->angleCursor = m_impl->drawCurrentSlide;
            // Ctrl+Z reaches a pending angle only while Undo is enabled, which
            // follows hasLiveTrace() through this signal.
            emit liveTraceChanged(true);
            return false;
        }
        const std::string id = m_impl->annotations->add(
            core::RulerGeometry{m_impl->drawAnchorSlide, m_impl->drawCurrentSlide});
        pushCreateCommand(id);
        m_impl->annotations->setSelected(id);
        return true;
    }

    if (m_impl->activeTool == AnnotationTool::Arrow) {
        // The hypotenuse, not a box dimension: a deliberate 10-pixel diagonal
        // drag presents a 7x7 box and dragExceedsMinimumSize would refuse it.
        // Below the minimum this is a misclick and is discarded in silence,
        // exactly as an undersized rectangle drag is, and the release handler
        // then treats the press as a selection click.
        if (!arrowExceedsMinimumLength(m_impl->drawAnchorSlide, m_impl->drawCurrentSlide,
                                       toolScale, kHitToleranceScreenPixels)) {
            return false;
        }
        if (!m_impl->annotationsEditable()) {
            emit annotationEditBlocked(readOnlyEditMessage());
            return false;
        }
        // Press to release, in that order, and never normalised: the order is
        // the direction, and swapping it would reverse every arrow drawn
        // right-to-left.
        const std::string id = m_impl->annotations->add(
            core::ArrowGeometry{m_impl->drawAnchorSlide, m_impl->drawCurrentSlide});
        pushCreateCommand(id);
        m_impl->annotations->setSelected(id);
        return true;
    }

    // Two boxes, deliberately. The misclick test asks whether the user's
    // GESTURE was big enough to mean something, so it reads the raw drag --
    // Alt doubles the constrained box, which would otherwise halve the
    // threshold and turn a 4-pixel twitch into an annotation.
    const core::RectF gestureBox = core::boundingBox(
        core::RectangleGeometry{m_impl->drawAnchorSlide, m_impl->drawCurrentSlide});
    const core::RectF shapeBox = m_impl->pendingDragBox();

    // A drag smaller than the click target is a misclick, not a shape. The
    // test is screen-space on purpose: at high zoom a couple of pixels of
    // jitter is many slide pixels. A rejected drag falls through to the
    // selection block in mouseReleaseEvent.
    if (!dragExceedsMinimumSize(gestureBox, toolScale, kHitToleranceScreenPixels)) {
        return false;
    }

    // A valid shape refused for editability is "you cannot do this here",
    // unlike the silent misclick above, so the user is told. commitPendingShape
    // has had this gate since persistence landed; this path never did. It is
    // normally unreachable because a read-only slide disables the drawing tool
    // ACTIONS -- but the active tool is deliberately not reset when a slide
    // opens, so picking a tool on an editable slide and then opening a
    // read-only one leaves it live, and the shape was being created.
    if (!m_impl->annotationsEditable()) {
        emit annotationEditBlocked(readOnlyEditMessage());
        return false;
    }

    // A short sideways or upright drag has zero extent on one axis, because
    // mouse deltas are integers. That axis is widened to one screen pixel
    // rather than the gesture being discarded -- the user dragged deliberately
    // and must get something back.
    const core::RectF box = withMinimumExtent(shapeBox, screenToleranceToSlide(1.0, toolScale));
    const core::AnnotationGeometry geometry = boxToolGeometry(m_impl->activeTool, box);
    const std::string id = m_impl->annotations->add(geometry);
    pushCreateCommand(id);
    m_impl->annotations->setSelected(id);
    return true;
}

void ViewportWidget::pushGeometryCommand(const std::string& id, const core::Annotation& before,
                                         const QString& description)
{
    // Ahead of the guard: the gesture is over whether or not it can be undone.
    m_impl->annotations->noteEditCompleted(id);
    if (m_impl->undoStack == nullptr || id.empty()) {
        return;
    }
    const core::Annotation* after = m_impl->annotations->find(id);
    if (after == nullptr) {
        return;
    }
    m_impl->undoStack->push(app::AnnotationEditCommand::create(
        *m_impl->annotations, id, before, *after, description.toStdString()));
}

void ViewportWidget::recordBoxResize()
{
    // The guard belongs HERE, not only in mouseMoveEvent: Ctrl+Z is a
    // window-scoped shortcut and fires with the button held, so if the next
    // event is the release -- or a focus loss, or a tool change -- rather than
    // a move, the move handler's check is never consulted. Recording then
    // compares a stale original against a state the undo produced and pushes a
    // "Resize" step whose undo re-applies what the user just cancelled.
    if (m_impl->boxResizeOriginal.has_value() && m_impl->boxResizeUntouched()) {
        const std::string id = m_impl->boxResizeOriginal->id();
        const core::Annotation* now = m_impl->annotations->find(id);
        // moveEdit, not core::sameVertices: it compares bounding boxes, which
        // is EXACT for this gesture because a resize is precisely a change of
        // box. That is the opposite of a vertex drag, where an interior vertex
        // can move inside an unchanged box and moveEdit was the wrong test.
        if (now != nullptr && moveEdit(*m_impl->boxResizeOriginal, *now).has_value()) {
            pushGeometryCommand(id, *m_impl->boxResizeOriginal, tr("Resize"));
        }
    }
    m_impl->resizingHandle.reset();
    m_impl->boxResizeOriginal.reset();
}

void ViewportWidget::beginRegionStroke(QMouseEvent* event, StrokeTarget target)
{
    Impl::RegionStroke stroke;
    stroke.active = true;
    stroke.subtract = isSubtractModifier(event->modifiers());
    stroke.target = target;
    stroke.lastSample = m_impl->movePressSlide;
    stroke.radiusSlide = brushRadiusSlide(m_impl->brushDiameterPx, m_impl->controller->viewport().scale());
    if (target == StrokeTarget::EditSelected) {
        stroke.editedId = m_impl->annotations->selectedId();
        stroke.original = *m_impl->annotations->find(stroke.editedId);
        // regionStrokeTarget() chose this shape, so it has a ring set.
        stroke.working = *core::ringSetOf(stroke.original->geometry());
    }
    m_impl->regionStroke = std::move(stroke);

    m_impl->dragOwner = DragOwner::RegionStroke;
    m_impl->dragButton = event->button();
    m_impl->pressPos = event->pos();
    m_impl->movingId.clear();
    updateCursor();

    if (m_impl->activeTool == AnnotationTool::Brush) {
        const core::PointF press = m_impl->regionStroke.lastSample;
        addRegionStamp(core::capsule(press, press, m_impl->regionStroke.radiusSlide));
    } else {
        requestWandSample(event->pos());
    }
    update();
}

void ViewportWidget::requestWandSample(QPoint cursor)
{
    const QRect window = wandWindow(cursor, size());
    m_impl->wandRequest = Impl::WandRequest{window, cursor};
    m_impl->lastWandSample = cursor;
    m_impl->regionStroke.wandWindow = window;
    update();
}

void ViewportWidget::serveWandRequest()
{
    const Impl::WandRequest request = *std::exchange(m_impl->wandRequest, std::nullopt);

    // The framebuffer size as paintGL computes it for glViewport, because that
    // is what decides where the top row of the picture is.
    const double dpr = devicePixelRatioF();
    const QSize framebuffer(static_cast<int>(width() * dpr), static_cast<int>(height() * dpr));
    const QRect device = wandDeviceRect(request.window.intersected(rect()), dpr, framebuffer);

    // Empty when the widget shrank between the request and this frame.
    if (!device.isEmpty()) {
        std::vector<std::uint8_t> rgba(static_cast<std::size_t>(device.width()) * device.height() * 4);
        m_impl->gl->glPixelStorei(GL_PACK_ALIGNMENT, 1);
        // Errors left by the tile passes are not this read's. Bounded, because
        // a lost context can report one for ever.
        for (int i = 0; i < 16 && m_impl->gl->glGetError() != GL_NO_ERROR; ++i) {
        }
        // OpenGL counts rows from the bottom.
        m_impl->gl->glReadPixels(device.x(), framebuffer.height() - device.y() - device.height(), device.width(),
                                 device.height(), GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
        const GLenum readError = m_impl->gl->glGetError();
        m_impl->gl->glPixelStorei(GL_PACK_ALIGNMENT, 4);
        if (readError != GL_NO_ERROR) {
            // The buffer is still all zeros, one colour, which the wand would
            // select whole.
            spdlog::warn("wand: reading the frame back failed with OpenGL error 0x{:04x}; sample skipped", readError);
            if (m_impl->regionStroke.releasePending) {
                commitRegionStroke();
            }
            return;
        }

        const std::vector<std::uint8_t> rgb = wandPixels(rgba, device.size());
        const QPoint seed = wandSeedInWindow(request.seed, device, dpr);
        const core::WandResult found = core::wandRegion({device.width(), device.height(), rgb.data()}, seed.x(),
                                                        seed.y(), m_impl->wandTolerance);
        // Ahead of the stamp: if the stamp is refused, that is the message that
        // has to stay in the status bar.
        if (found.touchedEdge && !m_impl->regionStroke.edgeReported) {
            m_impl->regionStroke.edgeReported = true;
            emit annotationEditBlocked(
                tr("The selection reached the edge of the wand's reach; zoom out to select a larger area."));
        }
        if (found.ring.has_value()) {
            core::PolygonGeometry stamp = *found.ring;
            for (core::PointF& vertex : stamp.vertices) {
                const QPointF screen = wandPixelToScreen(vertex, device, dpr);
                double slideX = 0.0;
                double slideY = 0.0;
                m_impl->controller->screenToSlide(screen.x(), screen.y(), slideX, slideY);
                vertex = core::PointF{slideX, slideY};
            }
            // The fill's outline is a staircase along pixel edges; united as
            // it is, every stamp would add hundreds of one-pixel steps.
            const double scale = m_impl->controller->viewport().scale();
            addRegionStamp(core::simplifiedRing(stamp, screenToleranceToSlide(kWandStampSimplifyPx, scale)));
        }
    }

    if (m_impl->regionStroke.releasePending) {
        commitRegionStroke();
    }
}

void ViewportWidget::addRegionStamp(const core::PolygonGeometry& stamp)
{
    Impl::RegionStroke& stroke = m_impl->regionStroke;
    if (!stroke.active) {
        return;
    }
    core::RegionEdit edit = stroke.subtract ? core::regionDifference(stroke.working, stamp)
                                            : core::regionUnion(stroke.working, stamp);
    if (edit.rings.has_value()) {
        stroke.working = std::move(*edit.rings);
        if (stroke.target == StrokeTarget::EditSelected) {
            stroke.applied = true;
            m_impl->annotations->setGeometry(
                stroke.editedId, core::normalizedRegion(stroke.working.outer, stroke.working.holes));
        }
    } else if (const QString reason = regionRefusalMessage(edit.refusal, stroke.subtract, stroke.target);
               !reason.isEmpty() && !stroke.refusalReported) {
        stroke.refusalReported = true;
        emit annotationEditBlocked(reason);
    }
    update();
}

void ViewportWidget::commitRegionStroke()
{
    // Whatever ends the stroke ends its unserved sample too, or it would stamp
    // into the next stroke, or the next slide.
    m_impl->wandRequest.reset();
    if (!m_impl->regionStroke.active) {
        return;
    }
    // Taken out and the drag ended before anything below can emit: a listener
    // that moved the focus would come back in through focusOutEvent and commit
    // the same stroke twice.
    Impl::RegionStroke stroke = std::exchange(m_impl->regionStroke, {});
    m_impl->dragOwner = DragOwner::None;
    m_impl->dragButton = Qt::NoButton;
    updateCursor();
    update();

    if (stroke.target == StrokeTarget::EditSelected) {
        if (!stroke.applied || m_impl->annotations->find(stroke.editedId) == nullptr) {
            return;
        }
        // The edit is stored as the arithmetic returned it. Simplifying the
        // whole shape would move vertices the stroke never touched, by an
        // amount that depends on the zoom (design spec 5.3).
        if (core::sameRingSet(*core::ringSetOf(stroke.original->geometry()), stroke.working)) {
            // Back to the shape it started from: the original goes back whole,
            // so modifiedAt does not claim an edit.
            m_impl->annotations->restore(*stroke.original);
            m_impl->annotations->noteEditCompleted(stroke.editedId);
            return;
        }
        pushGeometryCommand(stroke.editedId, *stroke.original,
                            m_impl->activeTool == AnnotationTool::Brush ? tr("Brush") : tr("Wand"));
        return;
    }

    // Once, here, and only for a new shape: half a screen pixel at the zoom it
    // was painted at.
    const double scale = m_impl->controller ? m_impl->controller->viewport().scale() : 0.0;
    core::RingSet rings =
        core::simplifiedRings(stroke.working, screenToleranceToSlide(kSimplifyScreenPx, scale));
    if (rings.outer.size() < core::kMinPolygonVertices) {
        return;
    }
    if (!m_impl->annotationsEditable()) {
        emit annotationEditBlocked(readOnlyEditMessage());
        return;
    }
    if (const QString refusal = activeLayerRefusal(); !refusal.isEmpty()) {
        emit annotationEditBlocked(refusal);
        return;
    }
    const std::string id = m_impl->annotations->add(
        core::normalizedRegion(std::move(rings.outer), std::move(rings.holes)));
    pushCreateCommand(id);
    m_impl->annotations->setSelected(id);
}

void ViewportWidget::finishRegionStroke()
{
    // Not while the button is down: that stroke commits what it has, and its
    // waiting sample is one of many.
    if (m_impl->regionStroke.releasePending && m_impl->wandRequest.has_value()) {
        // For its side effect: it always runs paintGL, which serves the request
        // and commits, where repaint() may be put off to the next refresh.
        // Reading the last frame instead would not do: the annotations are
        // already painted on it.
        (void)grabFramebuffer();
        doneCurrent();
    }
    // Everything else, and a widget that cannot render at all.
    commitRegionStroke();
}

void ViewportWidget::cancelRegionStroke()
{
    m_impl->wandRequest.reset();
    if (!m_impl->regionStroke.active) {
        return;
    }
    const Impl::RegionStroke stroke = std::exchange(m_impl->regionStroke, {});
    m_impl->dragOwner = DragOwner::None;
    m_impl->dragButton = Qt::NoButton;
    // restore(), not setGeometry(), which would restamp modifiedAt for a
    // gesture that changed nothing.
    if (stroke.applied) {
        m_impl->annotations->restore(*stroke.original);
        m_impl->annotations->noteEditCompleted(stroke.editedId);
    }
    updateCursor();
    update();
}

void ViewportWidget::recordVertexDrag()
{
    if (m_impl->vertexDragOriginal.has_value()) {
        const auto* was =
            std::get_if<core::PolygonGeometry>(&m_impl->vertexDragOriginal->geometry());
        const core::PolygonGeometry* now = m_impl->vertexEditPolygon();
        // sameVertices, not ui::moveEdit: that compares bounding boxes, which
        // an interior vertex can move without changing. A gesture that changed
        // nothing records nothing, so an accidental press leaves no step for
        // the user to press Ctrl+Z through.
        if (was != nullptr && now != nullptr && !core::sameVertices(*was, *now)) {
            pushGeometryCommand(m_impl->vertexEditId, *m_impl->vertexDragOriginal,
                                tr("Edit Points"));
        }
    }
    m_impl->draggingVertex.reset();
    m_impl->vertexDragOriginal.reset();
}

void ViewportWidget::endVertexEditing()
{
    if (m_impl->vertexEditId.empty()) {
        return;
    }
    // A drag can still be live here: setActiveTool leaves the mode, and
    // endToolDrag() ahead of it returns early for MoveVertex, so without this
    // a tool shortcut pressed mid-drag would clear the mode and leave the
    // moved geometry in the model with no undo step. Recorded before
    // vertexEditId is cleared, because recordVertexDrag reads the polygon
    // through it.
    if (m_impl->dragOwner == DragOwner::MoveVertex) {
        recordVertexDrag();
        m_impl->dragOwner = DragOwner::None;
        m_impl->dragButton = Qt::NoButton;
    }
    m_impl->vertexEditId.clear();
    update();
}

void ViewportWidget::pushCreateCommand(const std::string& id)
{
    if (m_impl->undoStack == nullptr || id.empty()) {
        return;
    }
    const core::Annotation* stored = m_impl->annotations->find(id);
    if (stored == nullptr) {
        return;
    }
    // Copied immediately: find() returns a pointer invalidated by any mutation.
    // The copy is also what redo re-inserts, which is why it must be taken after
    // the add -- add() mints the id, and redoing through add() again would mint a
    // different one and dangle every other command referring to this annotation.
    core::Annotation after = *stored;
    const QString what = tr("Draw %1").arg(shapeName(after));
    m_impl->undoStack->push(app::AnnotationEditCommand::create(
        *m_impl->annotations, id, std::nullopt, std::move(after), what.toStdString()));
}

QRectF ViewportWidget::textPlateFor(const core::Annotation& annotation) const
{
    const auto* text = std::get_if<core::TextGeometry>(&annotation.geometry());
    if (text == nullptr || !m_impl->controller) {
        return {};
    }
    double sx = 0.0;
    double sy = 0.0;
    m_impl->controller->viewport().slideToScreen(text->anchor.x, text->anchor.y, sx, sy);
    // The same metrics the words are painted with, so the plate fits them.
    const QFontMetricsF& metrics = Impl::textMetrics(annotation.properties().label.empty());
    return textPlateRect(QPointF(sx, sy), metrics.horizontalAdvance(Impl::textWords(annotation)),
                         metrics.height());
}

std::string ViewportWidget::annotationAt(QPointF screenPos) const
{
    if (!m_impl->controller) {
        return {};
    }
    double slideX = 0.0;
    double slideY = 0.0;
    m_impl->controller->screenToSlide(screenPos.x(), screenPos.y(), slideX, slideY);
    const double tolerance =
        screenToleranceToSlide(kHitToleranceScreenPixels, m_impl->controller->viewport().scale());
    const std::string geometric = m_impl->annotations->hitTest(core::PointF{slideX, slideY}, tolerance);

    // Topmost first, as the geometric hit test searches: reverse PAINT order
    // (layers, then model order) and nothing on a hidden layer. topmostOf
    // compares the two hits by position, so it is given the annotations in
    // that same paint order.
    const std::vector<core::Annotation>& model = m_impl->annotations->annotations();
    const auto& layers = m_impl->annotations->layers();
    std::vector<core::Annotation> painted;
    for (const std::size_t index : core::paintOrder(model, layers)) {
        const core::AnnotationLayer* layer = core::findLayer(layers, core::effectiveLayerId(model[index], layers));
        if (layer == nullptr || layer->visible) {
            painted.push_back(model[index]);
        }
    }
    std::string textHit;
    for (auto it = painted.rbegin(); it != painted.rend(); ++it) {
        if (textPlateFor(*it).contains(screenPos)) {
            textHit = it->id();
            break;
        }
    }
    return topmostOf(geometric, textHit, painted);
}

void ViewportWidget::openTextEditor(core::PointF anchor, const std::string& id, const QString& words)
{
    finishTextEditor(true);
    if (!m_impl->annotationsEditable()) {
        emit annotationEditBlocked(readOnlyEditMessage());
        return;
    }
    if (m_impl->textEditor == nullptr) {
        m_impl->textEditor = new QLineEdit(this);
        m_impl->textEditor->setFont(Impl::textFont());
        // Styled as the plate it becomes, so committing does not visibly jump.
        m_impl->textEditor->setStyleSheet(QStringLiteral(
            "QLineEdit { background: rgba(255, 255, 255, 220); border: 1px solid #E67E22; "
            "border-radius: 3px; padding: 1px 2px; }"));
        m_impl->textEditor->installEventFilter(this);
        // Enter AND every focus loss: a click elsewhere, a window switch, a
        // tool shortcut. Typed words are the thing most worth not losing;
        // Escape, caught in eventFilter, is the deliberate way out.
        connect(m_impl->textEditor, &QLineEdit::editingFinished, this, [this]() { finishTextEditor(true); });
    }
    m_impl->textAnchorSlide = anchor;
    m_impl->textEditingId = id;
    m_impl->textEditorOpen = true;
    m_impl->textEditor->setText(words);
    m_impl->textEditor->selectAll();
    positionTextEditor();
    m_impl->textEditor->show();
    m_impl->textEditor->setFocus();
    update();
}

void ViewportWidget::positionTextEditor()
{
    if (!m_impl->textEditorOpen || m_impl->textEditor == nullptr || !m_impl->controller) {
        return;
    }
    double sx = 0.0;
    double sy = 0.0;
    m_impl->controller->viewport().slideToScreen(m_impl->textAnchorSlide.x, m_impl->textAnchorSlide.y, sx, sy);
    const QFontMetricsF& metrics = Impl::textMetrics();
    const double width = std::max(160.0, metrics.horizontalAdvance(m_impl->textEditor->text()) + 40.0);
    const QRectF plate = textPlateRect(QPointF(sx, sy), width, metrics.height());
    const QRect geometry = plate.toAlignedRect();
    if (m_impl->textEditor->geometry() != geometry) {
        m_impl->textEditor->setGeometry(geometry);
    }
}

void ViewportWidget::finishTextEditor(bool commit)
{
    if (!m_impl->textEditorOpen) {
        return;
    }
    m_impl->textEditorOpen = false;
    const std::string words = m_impl->textEditor->text().trimmed().toStdString();
    const std::string id = std::exchange(m_impl->textEditingId, std::string());
    // Focus comes back to the viewport only when the editor still holds it --
    // Enter, Escape, a tool shortcut. On a focus loss within the window Qt has
    // already handed it to the widget the user clicked, and taking it back
    // would send what they type there to the viewport's bare-letter tool
    // shortcuts and Delete. A switch to another window is the exception: no
    // widget here has focus then, and without this the hidden editor would
    // stay the window's focus child, so on return Qt would pick some other
    // widget and the tool shortcuts would stay dead until the slide was clicked.
    const bool editorHadFocus = m_impl->textEditor->hasFocus();
    m_impl->textEditor->hide();
    if (editorHadFocus || !isActiveWindow()) {
        setFocus();
    }
    update();

    // Empty words commit nothing: a new text is not created, and an existing
    // one keeps the words it had -- removing it is Delete.
    if (!commit || words.empty()) {
        return;
    }
    if (!m_impl->annotationsEditable()) {
        emit annotationEditBlocked(readOnlyEditMessage());
        return;
    }
    if (id.empty()) {
        // Created with its words, so pushCreateCommand copies them and creating
        // a text is one undo step -- and every listener sees it once, whole.
        const std::string created =
            m_impl->annotations->add(core::TextGeometry{m_impl->textAnchorSlide}, words);
        pushCreateCommand(created);
        m_impl->annotations->setSelected(created);
        return;
    }
    const core::Annotation* existing = m_impl->annotations->find(id);
    if (existing == nullptr || existing->properties().label == words || m_impl->undoStack == nullptr) {
        return;
    }
    core::AnnotationProperties properties = existing->properties();
    properties.label = words;
    app::setPropertiesWithUndo(*m_impl->annotations, *m_impl->undoStack, id, std::move(properties),
                               tr("Edit text").toStdString());
}

QString ViewportWidget::lockRefusal(const std::string& id) const
{
    const core::Annotation* annotation = m_impl->annotations->find(id);
    if (annotation == nullptr) {
        return {};
    }
    const auto& layers = m_impl->annotations->layers();
    const core::AnnotationLayer* layer = core::findLayer(layers, core::effectiveLayerId(*annotation, layers));
    return layer != nullptr && layer->locked ? QString::fromStdString(layerRefusal(*layer)) : QString();
}

QString ViewportWidget::activeLayerRefusal() const
{
    const core::AnnotationLayer* layer =
        core::findLayer(m_impl->annotations->layers(), m_impl->annotations->activeLayerId());
    return layer == nullptr ? QString() : QString::fromStdString(layerRefusal(*layer));
}

void ViewportWidget::setCalibration(const core::Calibration& calibration)
{
    m_impl->calibration = calibration;
    update();
}

void ViewportWidget::setBrushDiameterPx(int diameterPx)
{
    m_impl->brushDiameterPx = std::clamp(diameterPx, kBrushDiameterMinPx, kBrushDiameterMaxPx);
    update();
}

int ViewportWidget::brushDiameterPx() const
{
    return m_impl->brushDiameterPx;
}

void ViewportWidget::setWandTolerance(int tolerance)
{
    m_impl->wandTolerance = std::clamp(tolerance, kWandToleranceMin, kWandToleranceMax);
    update();
}

int ViewportWidget::wandTolerance() const
{
    return m_impl->wandTolerance;
}

void ViewportWidget::commitTextEditing()
{
    finishTextEditor(true);
}

bool ViewportWidget::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == m_impl->textEditor && event->type() == QEvent::KeyPress
        && static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
        finishTextEditor(false);
        return true;
    }
    // Not left to editingFinished alone: Qt 6 emits it on focus loss only
    // when the text was edited. Not consumed, so QLineEdit still sees it.
    if (watched == m_impl->textEditor && event->type() == QEvent::FocusOut
        && textEditorCommitsOnFocusOut(static_cast<QFocusEvent*>(event)->reason())) {
        finishTextEditor(true);
    }
    return QOpenGLWidget::eventFilter(watched, event);
}

void ViewportWidget::deleteAnnotation(const std::string& id)
{
    if (id.empty()) {
        return;
    }
    const core::Annotation* stored = m_impl->annotations->find(id);
    if (stored == nullptr) {
        return;
    }
    // Every delete comes through here -- the Delete key and the list's menu.
    if (const QString locked = lockRefusal(id); !locked.isEmpty()) {
        emit annotationEditBlocked(locked);
        return;
    }
    if (m_impl->undoStack == nullptr) {
        // The removal is what the user asked for; recording it is this
        // application's bookkeeping. Deciding not to remove because there is
        // nowhere to record it would make Delete do nothing, with no message
        // saying why. Copied first: remove() can destroy what `id` names.
        const std::string targetId = id;
        m_impl->annotations->remove(targetId);
        return;
    }
    const QString what = tr("Delete %1").arg(shapeName(*stored));
    app::deleteWithUndo(*m_impl->annotations, *m_impl->undoStack, id, what.toStdString());
}

bool ViewportWidget::canFillHoles(const std::string& id) const
{
    const core::Annotation* stored = m_impl->annotations->find(id);
    return stored != nullptr && stored->type() == core::AnnotationType::Region && isSlideOpen()
           && m_impl->annotationsEditable() && lockRefusal(id).isEmpty();
}

void ViewportWidget::fillHoles(const std::string& id)
{
    const core::Annotation* stored = m_impl->annotations->find(id);
    const auto* region = stored != nullptr ? std::get_if<core::RegionGeometry>(&stored->geometry()) : nullptr;
    // A drag holds its own copy of the shape and would write the holes back,
    // so this waits for it as Undo does.
    if (region == nullptr || isDragInFlight()) {
        return;
    }
    if (!m_impl->annotationsEditable()) {
        emit annotationEditBlocked(readOnlyEditMessage());
        return;
    }
    if (const QString locked = lockRefusal(id); !locked.isEmpty()) {
        emit annotationEditBlocked(locked);
        return;
    }
    // Copied: setGeometry() replaces what `region` points into, and the undo
    // step needs the shape as it was.
    const core::Annotation before = *stored;
    m_impl->annotations->setGeometry(before.id(), core::PolygonGeometry{region->outer, true});
    pushGeometryCommand(before.id(), before, tr("Fill Holes"));
}

void ViewportWidget::removeLastPendingVertex()
{
    if (!m_impl->pending.vertices.empty()) {
        m_impl->pending.vertices.pop_back();
    }
    if (m_impl->pending.vertices.empty()) {
        // Pair discard with endToolDrag the way Escape does: a drag still
        // owned by the tool with nothing pending would let its release fall
        // into the selection-click path below.
        discardPendingShape();
        endToolDrag();
        updateCursor();
    }
    update();
}

bool ViewportWidget::undoLastPendingVertex()
{
    // A pending angle has one thing to take back -- its first ray -- and
    // taking it back leaves nothing, as Ctrl+Z on a one-vertex trace does.
    if (m_impl->anglePending) {
        discardPendingShape();
        update();
        return true;
    }
    if (!m_impl->pending.active || m_impl->pending.vertices.empty()) {
        return false;
    }
    // Deliberately the same effect as Backspace, which this shares an
    // implementation with: two keys with different names must not drift apart.
    removeLastPendingVertex();
    return true;
}

bool ViewportWidget::isDragInFlight() const
{
    // Pan is deliberately not included. Spec section 5.1 scopes the refusal to
    // drags that cache state an undo could invalidate -- movingId and the
    // pending shape. A pan caches neither, so swallowing Ctrl+Z during one
    // would be a silent no-op for no benefit.
    //
    // The stroke itself rather than its drag owner: a wand stroke outlives its
    // release until the frame that serves the last sample.
    return m_impl->dragOwner == DragOwner::Tool || m_impl->dragOwner == DragOwner::MoveAnnotation
           || m_impl->regionStroke.active;
}

bool ViewportWidget::hasLiveTrace() const
{
    return m_impl->pending.active || m_impl->anglePending;
}

bool ViewportWidget::isPreservingUndoContext() const
{
    return m_impl->preserveUndoContext;
}

void ViewportWidget::pushMoveCommand(const std::string& id,
                                     const std::optional<core::Annotation>& original)
{
    if (m_impl->undoStack == nullptr || id.empty() || !original.has_value()) {
        return;
    }
    const core::Annotation* stored = m_impl->annotations->find(id);
    if (stored == nullptr) {
        return;
    }

    // `original` is the annotation as it was picked up, carried here from the
    // press rather than reconstructed: putting the old geometry back onto a
    // copy of the moved one would restamp modifiedAt, and undoing the move
    // would write the moment of the drag's release into the slide's file.
    const std::optional<MoveEdit> edit = moveEdit(*original, *stored);
    if (!edit.has_value()) {
        return;
    }

    const QString what = tr("Move %1").arg(shapeName(edit->after));
    m_impl->undoStack->push(app::AnnotationEditCommand::create(
        *m_impl->annotations, id, edit->before, edit->after, what.toStdString()));
}

void ViewportWidget::paintResults(QPainter& painter)
{
    app::ResultsOverlayService* service = m_impl->results;
    if (service == nullptr || !service->attached() || !m_impl->controller) {
        return;
    }

    const core::Viewport& vp = m_impl->controller->viewport();
    const auto toScreen = [&vp](core::PointF slidePos) {
        double sx = 0.0;
        double sy = 0.0;
        vp.slideToScreen(slidePos.x, slidePos.y, sx, sy);
        return QPointF(sx, sy);
    };
    const auto toQColor = [](core::Color c) { return QColor(c.r, c.g, c.b, c.a); };

    // Half a screen pixel: anything closer is invisible, and a dense
    // segmentation outline has far more points than the screen can show.
    const double thinning = screenToleranceToSlide(kResultThinningScreenPixels, vp.scale());
    // Every ring a sub-path of one path with OddEvenFill, matching
    // core::resultContains, so a hole ring paints as a hole and clicks as one.
    const auto objectPath = [&toScreen, thinning](const core::ResultObject& object) {
        QPainterPath path;
        path.setFillRule(Qt::OddEvenFill);
        for (const core::ResultRing& ring : object.rings) {
            const std::vector<core::PointF> points = core::thinForDrawing(ring.points, thinning);
            if (points.empty()) {
                continue;
            }
            path.moveTo(toScreen(points.front()));
            for (std::size_t i = 1; i < points.size(); ++i) {
                path.lineTo(toScreen(points[i]));
            }
            path.closeSubpath();
        }
        return path;
    };

    const core::Rect<double> visible = vp.visibleSlideRect();
    const auto intersects = [&visible](const core::Rect<double>& r) {
        return r.x <= visible.x + visible.width && r.x + r.width >= visible.x && r.y <= visible.y + visible.height
            && r.y + r.height >= visible.y;
    };

    const std::vector<core::ResultLayerInfo>& layers = service->layers();
    if (m_impl->resultOverviews.size() != layers.size()) {
        m_impl->resultOverviews.assign(layers.size(), Impl::ResultOverview{});
    }
    const auto sameColour = [](core::Color a, core::Color b) {
        return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a;
    };
    const auto sameColours = [&sameColour](const std::vector<core::Color>& a, const std::vector<core::Color>& b) {
        return std::equal(a.begin(), a.end(), b.begin(), b.end(), sameColour);
    };

    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setOpacity(1.0);

    const std::optional<std::string>& selectedId = service->selectedId();
    std::optional<QPainterPath> selectedPath;

    // Layer index order: a higher index paints on top, the order selectAt
    // searches in reverse.
    for (std::size_t index = 0; index < layers.size(); ++index) {
        const int layer = static_cast<int>(index);
        const core::ResultsLayerView& view = service->layerView(layer);
        const app::ResultsOverlayService::LayerState& state = service->layerState(layer);
        if (!view.visible) {
            continue;
        }
        const std::vector<core::Color> classColours = service->classColours(layer);
        const core::Color layerColour = service->layerColour(layer);
        // A layer whose stage is running is drawn dimmed: still there, not final.
        painter.setOpacity(layerPaintOpacity(state.updating));

        if (state.mode == app::ResultsOverlayService::LayerMode::Outlines) {
            for (const core::ResultObject& object : state.objects) {
                if (!service->objectVisible(object) || !intersects(object.bounds)) {
                    continue;
                }
                const QPainterPath path = objectPath(object);
                const QColor colour = toQColor(objectColour(object, view, classColours, layerColour));
                if (view.fill) {
                    QColor fill = colour;
                    fill.setAlphaF(static_cast<float>(colour.alphaF() * std::clamp(view.fillOpacity, 0.0, 1.0)));
                    painter.fillPath(path, fill);
                }
                QPen pen(colour, kResultOutlineScreenPixels);
                pen.setJoinStyle(Qt::RoundJoin);
                pen.setCapStyle(Qt::RoundCap);
                painter.strokePath(path, pen);
                if (selectedId && object.id == *selectedId) {
                    selectedPath = path;
                }
            }
        } else if (state.mode == app::ResultsOverlayService::LayerMode::Overview && state.grid) {
            const core::OverviewGrid& grid = *state.grid;
            Impl::ResultOverview& cache = m_impl->resultOverviews[index];
            ClassVisibility visibility = classVisibility(layers[index], view);
            if (cache.image.isNull() || cache.grid != state.grid || cache.visibility != visibility
                || !sameColours(cache.classColours, classColours) || !sameColour(cache.layerColour, layerColour)
                || cache.colourByClass != view.colourByClass) {
                const core::Rect<double> scene{grid.sceneRect().x, grid.sceneRect().y,
                                               grid.columns() * grid.squareSize(), grid.rows() * grid.squareSize()};
                const std::vector<core::OverviewGrid::Cell> cells =
                    grid.cells(scene, visibility.classVisible, visibility.unclassifiedVisible);
                const std::vector<uint32_t> pixels =
                    overviewPixels(grid, cells, view.colourByClass, classColours, layerColour);
                QImage image(grid.columns(), grid.rows(), QImage::Format_ARGB32_Premultiplied);
                const auto columns = static_cast<std::size_t>(grid.columns());
                if (pixels.size() == columns * static_cast<std::size_t>(grid.rows())) {
                    for (int row = 0; row < grid.rows(); ++row) {
                        std::memcpy(image.scanLine(row), pixels.data() + static_cast<std::size_t>(row) * columns,
                                    columns * sizeof(uint32_t));
                    }
                } else {
                    image.fill(Qt::transparent);
                }
                cache.grid = state.grid;
                cache.visibility = std::move(visibility);
                cache.classColours = classColours;
                cache.layerColour = layerColour;
                cache.colourByClass = view.colourByClass;
                cache.image = std::move(image);
            }
            // One scaled image per layer, clipped to the squares in view so the
            // target stays near the screen at any zoom. Nearest-neighbour and
            // no antialiasing: each square is a crisp block, and neighbours
            // never blend a shared edge twice.
            const CellSpan span = overviewSpan(grid, visible);
            if (!span.empty()) {
                const double size = grid.squareSize();
                const double x0 = grid.sceneRect().x + span.column * size;
                const double y0 = grid.sceneRect().y + span.row * size;
                const QPointF topLeft = toScreen(core::PointF{x0, y0});
                const QPointF bottomRight =
                    toScreen(core::PointF{x0 + span.columns * size, y0 + span.rows * size});
                painter.setRenderHint(QPainter::Antialiasing, false);
                painter.setRenderHint(QPainter::SmoothPixmapTransform, false);
                painter.drawImage(QRectF(topLeft, bottomRight), cache.image,
                                  QRectF(span.column, span.row, span.columns, span.rows));
                painter.setRenderHint(QPainter::Antialiasing, true);
            }
        }
        // Hidden and BuildingOverview draw nothing.
    }
    painter.setOpacity(1.0);

    // The selection last, over every result, in the annotation selection's
    // two tones: a black underlay at 2.5 px under a white dash, so it reads on
    // a pale brightfield slide and on a dark fluorescence one. A suspended
    // selection is not drawn: its layer is being rewritten.
    if (selectedPath && !service->selectionSuspended()) {
        QPen underlay(QColor(0x00, 0x00, 0x00), kResultSelectedOutlineScreenPixels, Qt::SolidLine);
        underlay.setJoinStyle(Qt::RoundJoin);
        underlay.setCapStyle(Qt::RoundCap);
        painter.strokePath(*selectedPath, underlay);
        QPen overlay(QColor(0xFF, 0xFF, 0xFF), 1.0, Qt::DashLine);
        overlay.setJoinStyle(Qt::RoundJoin);
        overlay.setCapStyle(Qt::RoundCap);
        painter.strokePath(*selectedPath, overlay);
    }

    painter.restore();
}

void ViewportWidget::paintAnnotations(QPainter& painter)
{
    if (!m_impl->controller) {
        return;
    }

    const core::Viewport& vp = m_impl->controller->viewport();

    // Slide -> screen is done point by point rather than by installing a
    // QTransform on the painter: a world transform scales the pen with the
    // geometry, and FR-ANN-11 fixes line width in SCREEN pixels.
    const auto toScreen = [&vp](core::PointF slidePos) {
        double sx = 0.0;
        double sy = 0.0;
        vp.slideToScreen(slidePos.x, slidePos.y, sx, sy);
        return QPointF(sx, sy);
    };

    // A geometry as a screen-space path. core::outline() makes the per-type
    // decision; this is only the Qt conversion, which is why it has no idea
    // what kind of shape it is drawing.
    const auto screenPath = [&toScreen](const core::Outline& shape) {
        QPainterPath path;
        // One sub-path per ring, which is what makes a region's hole a hole.
        // OddEvenFill must match core::hitTest's even-odd ray casting. If these
        // drift apart, a self-intersecting trace is painted solid in regions
        // that test as outside it, and clicking there selects nothing.
        path.setFillRule(Qt::OddEvenFill);
        for (const core::Ring& ring : shape.rings) {
            if (ring.empty()) {
                continue;
            }
            path.moveTo(toScreen(ring.front()));
            for (std::size_t i = 1; i < ring.size(); ++i) {
                path.lineTo(toScreen(ring[i]));
            }
            if (shape.closed) {
                path.closeSubpath();
            }
        }
        return path;
    };

    // One glyph of the kind core::screenDecoration asked for. The painter stays
    // shape-blind: it is told a kind, an anchor and a size in pixels, and never
    // which geometry type produced them.
    //
    // The arrowhead's direction comes from the two screen points of the shaft,
    // which is correct because the viewport only pans and zooms and so
    // preserves direction -- so core never needs screen coordinates, only
    // screen sizes.
    const auto paintDecoration = [&painter, &toScreen](const core::ScreenDecoration& glyph,
                                                       const core::Outline& shape,
                                                       const QColor& color) {
        const QPointF anchor = toScreen(glyph.anchor);
        if (glyph.kind == core::ScreenDecoration::Kind::Disc) {
            // Black outline under a fill in the annotation's own colour, the
            // same two-tone treatment the vertex and resize handles use:
            // brightfield H&E glass and tissue are near-white and paintGL
            // clears the slide rect to white, so a pale marker alone would
            // vanish on the commonest slide type.
            painter.setPen(QPen(QColor(0x00, 0x00, 0x00), 1.0));
            painter.setBrush(QBrush(color));
            painter.drawEllipse(anchor, glyph.sizePixels, glyph.sizePixels);
            return;
        }
        // A head needs a shaft to point along, and a size to be drawn at. A
        // zero-length arrow from disk has neither and is left as its
        // (invisible) shaft rather than being given an arbitrary direction.
        const core::Ring& shaft = shape.rings[0];
        if (shaft.size() < 2 || glyph.sizePixels <= 0.0) {
            return;
        }
        if (glyph.kind == core::ScreenDecoration::Kind::EndCaps) {
            // A short stroke across each end, perpendicular to the line, so the
            // ends read as measured points. A zero-length ruler has no line to
            // be perpendicular to and gets none.
            const QPointF start = toScreen(shaft.front());
            const QPointF end = toScreen(shaft.back());
            const double length = std::hypot(end.x() - start.x(), end.y() - start.y());
            if (length <= 0.0) {
                return;
            }
            const QPointF across(-(end.y() - start.y()) / length * glyph.sizePixels,
                                 (end.x() - start.x()) / length * glyph.sizePixels);
            painter.setPen(QPen(color, 2.0, Qt::SolidLine, Qt::FlatCap));
            painter.drawLine(start - across, start + across);
            painter.drawLine(end - across, end + across);
            return;
        }
        const QPointF tail = toScreen(shaft.front());
        const double dx = anchor.x() - tail.x();
        const double dy = anchor.y() - tail.y();
        const double length = std::hypot(dx, dy);
        if (length <= 0.0) {
            return;
        }
        const double ux = dx / length;
        const double uy = dy / length;
        // sizePixels is the head's length ALONG the shaft; the barbs are half
        // that to either side, giving a head as wide as it is long.
        const QPointF base(anchor.x() - ux * glyph.sizePixels,
                           anchor.y() - uy * glyph.sizePixels);
        const QPointF barb(-uy * glyph.sizePixels * 0.5, ux * glyph.sizePixels * 0.5);
        QPolygonF head;
        head << anchor << (base + barb) << (base - barb);
        painter.setPen(Qt::NoPen);
        painter.setBrush(QBrush(color));
        painter.drawPolygon(head);
    };

    // A ruler's or angle's value, on the text annotation's plate and drawn the
    // same way -- a filled path, never drawText, whose glyph textures the GL
    // tile passes garble. `place` turns the label's size into its rectangle.
    // On a slide with no calibration a warning icon leads the text.
    const auto paintMeasurementLabel = [this, &painter](const std::string& text, const QColor& stroke,
                                                        const auto& place) {
        if (text.empty()) {
            return;
        }
        const QString words = QString::fromStdString(text);
        const QFontMetricsF& metrics = Impl::textMetrics(false);
        const bool warns = measurementLabelWarns(m_impl->calibration.source);
        const double iconSize = warns ? metrics.height() : 0.0;
        const double gap = warns ? kTextPlatePaddingScreenPixels : 0.0;
        const QSizeF size(metrics.horizontalAdvance(words) + iconSize + gap + 2.0 * kTextPlatePaddingScreenPixels,
                          metrics.height() + 2.0 * kTextPlatePaddingScreenPixels);
        const QRectF plate = place(size);
        painter.setBrush(QBrush(QColor(0xFF, 0xFF, 0xFF, static_cast<int>(255 * textPlateOpacity(0.0)))));
        painter.setPen(QPen(stroke, 1.0));
        painter.drawRoundedRect(plate, 3.0, 3.0);
        double x = plate.left() + kTextPlatePaddingScreenPixels;
        if (warns) {
            style()->standardIcon(QStyle::SP_MessageBoxWarning)
                .paint(&painter, QRect(static_cast<int>(x), static_cast<int>(plate.top() + kTextPlatePaddingScreenPixels),
                                       static_cast<int>(iconSize), static_cast<int>(iconSize)));
            x += iconSize + gap;
        }
        const QPointF baseline(x, plate.center().y() + (metrics.ascent() - metrics.descent()) / 2.0);
        QPainterPath glyphs;
        glyphs.addText(baseline, Impl::textFont(false), words);
        painter.fillPath(glyphs, stroke);
    };
    // The pixel size the labels measure with: the calibration's, in metres as
    // core::measure takes it, or pixel units when there is none.
    const core::PixelSize labelScale =
        m_impl->calibration.source == core::CalibrationSource::None
            ? core::PixelSize{1.0, 1.0}
            : core::PixelSize{m_impl->calibration.micronsPerPixel.x * 1e-6,
                              m_impl->calibration.micronsPerPixel.y * 1e-6};
    const auto paintRulerLabel = [&](const core::RulerGeometry& ruler, const QColor& stroke) {
        const QPointF start = toScreen(ruler.start);
        const QPointF end = toScreen(ruler.end);
        paintMeasurementLabel(rulerLabelText(ruler, m_impl->calibration), stroke,
                              [&](QSizeF size) { return rulerLabelRect(start, end, size); });
    };
    const auto paintAngleLabel = [&](const core::AngleGeometry& angle, const QColor& stroke) {
        const QPointF first = toScreen(angle.first);
        const QPointF vertex = toScreen(angle.vertex);
        const QPointF second = toScreen(angle.second);
        paintMeasurementLabel(angleLabelText(core::angleDegrees(angle, labelScale), m_impl->calibration), stroke,
                              [&](QSizeF size) { return angleLabelRect(first, vertex, second, size); });
    };

    painter.setRenderHint(QPainter::Antialiasing, true);

    const std::string& selectedId = m_impl->annotations->selectedId();

    const QRect widgetRect = rect();

    // Layers bottom to top, model order within a layer -- the order hitTest
    // searches in reverse, so the shape painted on top is the one clicked.
    // A hidden layer paints nothing; a faded one paints through the painter's
    // opacity, which scales stroke, fill, plate and label alike and never
    // touches the stored colour.
    const std::vector<core::Annotation>& model = m_impl->annotations->annotations();
    const std::vector<core::AnnotationLayer>& layers = m_impl->annotations->layers();
    for (const std::size_t paintIndex : core::paintOrder(model, layers)) {
        const core::Annotation& annotation = model[paintIndex];
        const core::AnnotationLayer* paintLayer =
            core::findLayer(layers, core::effectiveLayerId(annotation, layers));
        if (paintLayer != nullptr && !paintLayer->visible) {
            continue;
        }
        painter.setOpacity(paintLayer != nullptr ? paintLayer->opacity : 1.0);
        // A text is its words, not its outline, and the words reach far past
        // the anchor's box -- so it is culled by its plate and painted here.
        if (const auto* text = std::get_if<core::TextGeometry>(&annotation.geometry())) {
            const core::AnnotationProperties& props = annotation.properties();
            const QColor stroke(props.color.r, props.color.g, props.color.b, props.color.a);
            const QPointF anchor = toScreen(text->anchor);
            const QRectF plate = textPlateFor(annotation);
            const double reach = kHitToleranceScreenPixels + props.lineWidth;
            if (!plate.united(QRectF(anchor, anchor))
                     .adjusted(-reach, -reach, reach, reach)
                     .intersects(QRectF(widgetRect))) {
                continue;
            }
            if (const std::optional<core::ScreenDecoration> glyph = core::screenDecoration(
                    annotation.geometry(), vp.scale(), kHitToleranceScreenPixels)) {
                paintDecoration(*glyph, core::outline(annotation.geometry()), stroke);
            }
            // The text being edited is drawn by its editor, in the same place.
            if (m_impl->textEditorOpen && m_impl->textEditingId == annotation.id()) {
                continue;
            }
            // White behind the words, never fainter than the legibility floor,
            // so they read on dark tissue and pale glass alike; the outline is
            // the annotation's own.
            QColor plateFill(0xFF, 0xFF, 0xFF);
            plateFill.setAlphaF(textPlateOpacity(props.fillOpacity));
            painter.setBrush(QBrush(plateFill));
            painter.setPen(props.lineWidth > 0.0 ? QPen(stroke, props.lineWidth) : QPen(Qt::NoPen));
            painter.drawRoundedRect(plate, 3.0, 3.0);
            const bool placeholder = props.label.empty();
            const QFont& font = Impl::textFont(placeholder);
            // The words are filled as outlines, never drawText: drawText goes
            // through Qt's glyph-cache textures, and the GL state the tile
            // passes leave behind uploads those glyphs garbled -- every letter
            // came out upside down. A path is drawn the way every other shape
            // here is, so it cannot be affected.
            const QString words = Impl::textWords(annotation);
            const QFontMetricsF& metrics = Impl::textMetrics(placeholder);
            const QPointF baseline(plate.center().x() - metrics.horizontalAdvance(words) / 2.0,
                                   plate.center().y() + (metrics.ascent() - metrics.descent()) / 2.0);
            QPainterPath glyphs;
            glyphs.addText(baseline, font, words);
            painter.fillPath(glyphs, props.label.empty() ? QColor(0x80, 0x80, 0x80) : stroke);
            continue;
        }

        // Two transforms to decide, against transforming every vertex of a
        // trace that is not on screen. A dense freehand outline can carry
        // thousands of points and the viewport repaints on every pan frame.
        const core::AnnotationProperties& props = annotation.properties();
        const core::RectF box = annotation.boundingBox();
        // Padded by everything the annotation paints beyond its box:
        // QRectF::intersects is false for a rect with zero width or height,
        // which would hide a degenerate annotation that is fully on screen,
        // and a pen -- or a screen-space glyph -- reaching in from just
        // outside the widget must still be drawn. A marker's box is degenerate
        // on both axes and its disc is six pixels across, so the stroke alone
        // is not the answer here.
        // A ruler's or angle's label reaches well past its box; a generous
        // fixed pad keeps a label on screen whose line is just off it.
        const bool labelled = annotation.type() == core::AnnotationType::Ruler
                              || annotation.type() == core::AnnotationType::Angle;
        const double margin = annotationPaintMarginScreenPixels(
            annotation.geometry(), props.lineWidth, vp.scale()) + (labelled ? 200.0 : 0.0);
        const QRectF bounds =
            QRectF(toScreen(core::PointF{box.x, box.y}),
                   toScreen(core::PointF{box.x + box.width, box.y + box.height}))
                .normalized()
                .adjusted(-margin, -margin, margin, margin);
        if (!bounds.intersects(QRectF(widgetRect))) {
            continue;
        }

        const QColor stroke(props.color.r, props.color.g, props.color.b, props.color.a);
        QColor fill = stroke;
        fill.setAlphaF(props.fillOpacity);

        const core::Outline shape = core::outline(annotation.geometry());
        // A hand trace is hundreds of short segments at sharp angles, where the
        // default miter join throws long spikes.
        QPen pen(stroke, props.lineWidth);
        pen.setJoinStyle(Qt::RoundJoin);
        pen.setCapStyle(Qt::RoundCap);
        painter.setPen(pen);
        // An open path is never filled: Qt would close it implicitly to do so,
        // inventing a segment the user never drew.
        painter.setBrush(shape.closed ? QBrush(fill) : QBrush(Qt::NoBrush));
        painter.drawPath(screenPath(shape));

        // The same radius the hit test uses, so the marker you see is the
        // target you click -- by construction, rather than by two numbers that
        // happen to agree. Painted after the outline, the way handles are.
        if (const std::optional<core::ScreenDecoration> glyph = core::screenDecoration(
                annotation.geometry(), vp.scale(), kHitToleranceScreenPixels)) {
            paintDecoration(*glyph, shape, stroke);
        }
        if (const auto* ruler = std::get_if<core::RulerGeometry>(&annotation.geometry())) {
            paintRulerLabel(*ruler, stroke);
        } else if (const auto* angle = std::get_if<core::AngleGeometry>(&annotation.geometry())) {
            paintAngleLabel(*angle, stroke);
        }
    }

    // Everything below -- selection, handles, previews -- is drawn at full
    // strength, whatever layer it belongs to.
    painter.setOpacity(1.0);

    // Only the selection outline is redrawn here, last, so a later annotation
    // cannot hide it. The fill is not redrawn: that would double-darken a
    // translucent shape.
    if (!selectedId.empty()) {
        if (const core::Annotation* selected = m_impl->annotations->find(selectedId)) {
            // The outline follows the shape, not its bounding box: around a
            // traced polygon a box would say "something in this region is
            // selected", and around a thin diagonal line it would be a large
            // box containing a line.
            const QPainterPath path = screenPath(core::outline(selected->geometry()));
            painter.setBrush(Qt::NoBrush);
            // Two-tone, and not white alone: brightfield H&E glass and tissue are
            // near-white, and paintGL clears the slide rect to white, so a 1 px
            // white dash was invisible on the commonest slide type. The user
            // presses Delete on the strength of this outline, so it has to read
            // against both a pale slide and a dark background.
            // Round join and cap like the body pen, so the underlay does not
            // show bevelled corners beneath a rounded stroke on a traced shape.
            QPen underlay(QColor(0x00, 0x00, 0x00), 3.0, Qt::SolidLine);
            underlay.setJoinStyle(Qt::RoundJoin);
            underlay.setCapStyle(Qt::RoundCap);
            painter.setPen(underlay);
            painter.drawPath(path);
            QPen overlay(QColor(0xFF, 0xFF, 0xFF), 1.0, Qt::DashLine);
            overlay.setJoinStyle(Qt::RoundJoin);
            overlay.setCapStyle(Qt::RoundCap);
            painter.setPen(overlay);
            painter.drawPath(path);

            // A point's outline is one vertex, so `path` holds a moveTo and
            // nothing else: the two strokes above paint nothing and the
            // selection would be invisible. Ring the disc instead, in the same
            // two tones and just outside it, so the user can see what Delete
            // would remove. An arrow needs none of this -- its shaft is a real
            // open path and takes the ordinary treatment.
            if (const std::optional<core::ScreenDecoration> glyph = core::screenDecoration(
                    selected->geometry(), vp.scale(), kHitToleranceScreenPixels)) {
                if (glyph->kind == core::ScreenDecoration::Kind::Disc) {
                    const QPointF centre = toScreen(glyph->anchor);
                    // The same two constants the cull margin reads, so the
                    // ring cannot grow past the point where the disc beneath
                    // it is still drawn.
                    const double radius = glyph->sizePixels + kSelectionRingGapScreenPixels;
                    painter.setBrush(Qt::NoBrush);
                    painter.setPen(QPen(QColor(0x00, 0x00, 0x00), kSelectionRingPenScreenPixels));
                    painter.drawEllipse(centre, radius, radius);
                    painter.setPen(QPen(QColor(0xFF, 0xFF, 0xFF), 1.0, Qt::DashLine));
                    painter.drawEllipse(centre, radius, radius);
                }
            }

            // A text's words are what the user clicked, so the selection
            // frames the plate too, in the same two tones.
            const QRectF plate = textPlateFor(*selected);
            if (!plate.isEmpty()) {
                const QRectF frame = plate.adjusted(-kSelectionRingGapScreenPixels, -kSelectionRingGapScreenPixels,
                                                    kSelectionRingGapScreenPixels, kSelectionRingGapScreenPixels);
                painter.setBrush(Qt::NoBrush);
                painter.setPen(QPen(QColor(0x00, 0x00, 0x00), kSelectionRingPenScreenPixels));
                painter.drawRect(frame);
                painter.setPen(QPen(QColor(0xFF, 0xFF, 0xFF), 1.0, Qt::DashLine));
                painter.drawRect(frame);
            }
        }
    }

    // The editor is a child widget and does not follow the slide by itself.
    // Queued: moving a child from inside a paint would ask for another paint.
    if (m_impl->textEditorOpen) {
        QMetaObject::invokeMethod(this, [this]() { positionTextEditor(); }, Qt::QueuedConnection);
    }

    // Vertex handles, painted from the STORED vertices -- not core::outline(),
    // which drops duplicates and would therefore paint a handle whose index
    // does not address the vertex a press will move. Design spec 3.2.
    if (const core::PolygonGeometry* editing = m_impl->vertexEditPolygon()) {
        const double half = kVertexHandleScreenPixels * 0.5;
        // Grown by the grab radius and the handle's own half-width, so every
        // vertex a press could reach is painted. Culling to the bare viewport
        // left a vertex just outside the edge grabbable but invisible, which
        // breaks the rule that the painted and the interactive agree -- and a
        // press at the edge would have dragged something the user could not
        // see.
        const double margin = kHitToleranceScreenPixels + kVertexHandleScreenPixels * 0.5;
        const QRectF viewportRect(-margin, -margin, static_cast<double>(width()) + 2.0 * margin,
                                  static_cast<double>(height()) + 2.0 * margin);
        painter.setPen(QPen(QColor(0x00, 0x00, 0x00), 1.0));
        painter.setBrush(QBrush(QColor(0xFF, 0xFF, 0xFF)));
        for (const core::PointF& vertex : editing->vertices) {
            const QPointF centre = toScreen(vertex);
            // Culled to what is on screen: a trace can run far outside the
            // viewport and those handles cannot be grabbed anyway.
            if (!viewportRect.contains(centre)) {
                continue;
            }
            // Two-tone for the same reason the selection outline is:
            // brightfield H&E glass and tissue are near-white, and paintGL
            // clears the slide rect to white, so a white handle alone would
            // vanish on the commonest slide type.
            painter.drawRect(QRectF(centre.x() - half, centre.y() - half,
                                    kVertexHandleScreenPixels, kVertexHandleScreenPixels));
        }
    }

    // Resize handles for a selected box-shaped annotation. Live on selection,
    // with no mode: eight handles cannot bury a shape the way 400 vertex
    // handles could, which is the whole reason traced shapes need a mode and
    // these do not. Design spec 2.
    if (const std::optional<core::RectF> selectedBox = m_impl->resizableBoxGeometry()) {
        const double half = kVertexHandleScreenPixels * 0.5;
        // Grown by the grab radius and the handle's half-width, so every
        // handle a press could reach is painted -- culling to the bare
        // viewport left one grabbable but invisible, which review graded a
        // real defect on the vertex handles.
        const double margin = kHitToleranceScreenPixels + half;
        const QRectF viewportRect(-margin, -margin, static_cast<double>(width()) + 2.0 * margin,
                                  static_cast<double>(height()) + 2.0 * margin);
        painter.setPen(QPen(QColor(0x00, 0x00, 0x00), 1.0));
        painter.setBrush(QBrush(QColor(0xFF, 0xFF, 0xFF)));
        for (const core::PointF& handle : core::boxHandlePositions(*selectedBox)) {
            const QPointF centre = toScreen(handle);
            if (!viewportRect.contains(centre)) {
                continue;
            }
            // Two-tone, as the vertex handles and the selection outline are:
            // brightfield H&E glass and tissue are near-white and paintGL
            // clears the slide rect to white, so a white handle alone would
            // vanish on the commonest slide type.
            painter.drawRect(QRectF(centre.x() - half, centre.y() - half,
                                    kVertexHandleScreenPixels, kVertexHandleScreenPixels));
        }
    }

    // The rectangle, ellipse or arrow being dragged right now is not in the
    // model yet. The Point tool has no drag and so no preview: the marker
    // appears on the release, and the degenerate box the generic path would
    // compute paints a dashed artefact under the cursor instead.
    if (m_impl->drawing && m_impl->activeTool == AnnotationTool::Arrow) {
        // Tail to cursor, with no head. The head's size is derived from the
        // shaft's length, so a head that grew through the drag would read as a
        // bug; the committed arrow gets one.
        //
        // applyDragConstraints is deliberately not consulted: Shift squares a
        // box about an anchor and Alt doubles it from a centre, and neither
        // means anything for a tail-to-head drag (design spec 4.3).
        painter.setPen(QPen(kPreviewColor, 2.0, Qt::DashLine));
        painter.setBrush(Qt::NoBrush);
        painter.drawLine(toScreen(m_impl->drawAnchorSlide),
                         toScreen(m_impl->drawCurrentSlide));
    } else if (m_impl->drawing
               && (m_impl->activeTool == AnnotationTool::Ruler || m_impl->activeTool == AnnotationTool::Angle)) {
        // The ruler, or the angle's first ray, with -- for the ruler -- its
        // live length, so the number is read while the end is still chosen.
        painter.setPen(QPen(kPreviewColor, 2.0, Qt::DashLine));
        painter.setBrush(Qt::NoBrush);
        painter.drawLine(toScreen(m_impl->drawAnchorSlide), toScreen(m_impl->drawCurrentSlide));
        if (m_impl->activeTool == AnnotationTool::Ruler) {
            paintRulerLabel(core::RulerGeometry{m_impl->drawAnchorSlide, m_impl->drawCurrentSlide}, kPreviewColor);
        }
    } else if (m_impl->drawing && m_impl->activeTool != AnnotationTool::Point
               && m_impl->activeTool != AnnotationTool::Text) {
        // The same function the release will commit through, and the same
        // core::outline the committed shape will be painted from -- so the
        // dashed preview cannot be a different shape from what lands in the
        // model. It used to choose between an ellipse path and drawRect here
        // while commitDrawDrag chose between the two geometries sixty lines
        // away, and the ellipse branch hand-rolled the point-by-point path
        // that screenPath already builds.
        //
        // withMinimumExtent is deliberately NOT applied here: the preview
        // shows the gesture, and the one-screen-pixel widen is what the commit
        // does to a gesture that has collapsed on one axis. A zero-height
        // preview paints as the line the user is in fact drawing.
        const core::AnnotationGeometry geometry =
            boxToolGeometry(m_impl->activeTool, m_impl->pendingDragBox());
        painter.setPen(QPen(kPreviewColor, 2.0, Qt::DashLine));
        painter.setBrush(Qt::NoBrush);
        painter.drawPath(screenPath(core::outline(geometry)));
    }

    // A pending angle: both rays, the second following the cursor, with the
    // angle it would commit.
    if (m_impl->anglePending) {
        const core::AngleGeometry angle{m_impl->angleFirst, m_impl->angleVertex, m_impl->angleCursor};
        painter.setPen(QPen(kPreviewColor, 2.0, Qt::DashLine));
        painter.setBrush(Qt::NoBrush);
        painter.drawLine(toScreen(angle.vertex), toScreen(angle.first));
        painter.drawLine(toScreen(angle.vertex), toScreen(angle.second));
        paintAngleLabel(angle, kPreviewColor);
    }

    // The polygon or freehand line being traced, likewise not in the model yet.
    if (m_impl->pending.active && !m_impl->pending.vertices.empty()) {
        QPen previewPen(kPreviewColor, 2.0, Qt::DashLine);
        previewPen.setJoinStyle(Qt::RoundJoin);
        previewPen.setCapStyle(Qt::RoundCap);
        painter.setPen(previewPen);
        painter.setBrush(Qt::NoBrush);

        QPolygonF placed;
        placed.reserve(static_cast<int>(m_impl->pending.vertices.size()));
        for (const core::PointF& vertex : m_impl->pending.vertices) {
            placed.append(toScreen(vertex));
        }
        if (placed.size() > 1) {
            painter.drawPolyline(placed);
        }

        // The rubber band from the last placed vertex to the cursor. Safe on a
        // single vertex: the enclosing guard makes `placed` non-empty.
        const QPointF cursor = toScreen(m_impl->pending.cursorSlide);
        painter.drawLine(placed.back(), cursor);

        if (m_impl->pending.closed && placed.size() >= 2) {
            // A fainter segment back to the first vertex, so the user can see
            // the shape they will get rather than guess it.
            QColor ghost = kPreviewColor;
            ghost.setAlpha(0x60);
            painter.setPen(QPen(ghost, 2.0, Qt::DotLine));
            painter.drawLine(cursor, placed.front());
            painter.setPen(previewPen);
        }

        // The close target. This marker is the only thing that makes
        // click-to-close discoverable -- without it the gesture exists but
        // nobody finds it. Same condition as the press handler's commit.
        if (m_impl->pending.closed && m_impl->pending.vertices.size() >= core::kMinPolygonVertices
            && closesOnFirstVertex(m_impl->pending.vertices.front(), m_impl->pending.cursorSlide, vp.scale())) {
            painter.setBrush(QBrush(kPreviewColor));
            painter.drawEllipse(placed.front(), kHitToleranceScreenPixels, kHitToleranceScreenPixels);
            painter.setBrush(Qt::NoBrush);
        }
    }

    // A new region being brushed, filled so it reads as painted. An edited
    // shape needs nothing here: it is in the model and changes there.
    if (m_impl->regionStroke.active && m_impl->regionStroke.target == StrokeTarget::NewShape
        && !m_impl->regionStroke.working.outer.empty()) {
        QColor fill = kPreviewColor;
        fill.setAlpha(0x40);
        painter.setPen(QPen(kPreviewColor, 2.0, Qt::DashLine));
        painter.setBrush(QBrush(fill));
        const core::RingSet& working = m_impl->regionStroke.working;
        painter.drawPath(screenPath(core::outline(core::normalizedRegion(working.outer, working.holes))));
        painter.setBrush(Qt::NoBrush);
    }

    // How far the wand can reach from here.
    if (m_impl->regionStroke.active && !m_impl->regionStroke.wandWindow.isEmpty()) {
        painter.setPen(QPen(kPreviewColor, 1.0, Qt::DotLine));
        painter.setBrush(Qt::NoBrush);
        // Inset by half a pixel, so a window clamped to the viewport's border
        // keeps all four sides on screen.
        painter.drawRect(QRectF(m_impl->regionStroke.wandWindow).adjusted(0.5, 0.5, -0.5, -0.5));
    }

    if (m_impl->brushCursorVisible) {
        paintBrushCursor(painter);
    }
}

void ViewportWidget::setBrushModifiers(Qt::KeyboardModifiers modifiers)
{
    const bool changed = isSubtractModifier(modifiers) != isSubtractModifier(m_impl->brushModifiers);
    m_impl->brushModifiers = modifiers;
    // A live stroke draws its own mode, fixed at the press.
    if (changed && m_impl->brushCursorVisible && !m_impl->regionStroke.active) {
        update();
    }
}

void ViewportWidget::paintOverlay()
{
    if (m_impl->overlaysSuppressed) {
        return;
    }
    if (overlayNeedsPainting(!m_impl->annotations->annotations().empty(), m_impl->drawing,
                             m_impl->pending.active, m_impl->anglePending,
                             m_impl->results != nullptr && m_impl->results->attached(),
                             m_impl->regionStroke.active, m_impl->brushCursorVisible)) {
        QPainter painter(this);
        paintResults(painter);
        paintAnnotations(painter);
    }
}

void ViewportWidget::paintBrushCursor(QPainter& painter)
{
    // During a stroke, what the stroke does: its radius and its mode are fixed
    // at the press, whatever the wheel and the keys do since. Idle, what the
    // next one would do.
    const Impl::RegionStroke& stroke = m_impl->regionStroke;
    const bool live = stroke.active && m_impl->controller != nullptr;
    const bool subtract = live ? stroke.subtract : isSubtractModifier(m_impl->brushModifiers);
    const double radius =
        live ? stroke.radiusSlide * m_impl->controller->viewport().scale() : m_impl->brushDiameterPx * 0.5;
    painter.setPen(QPen(kPreviewColor, 1.0, subtract ? Qt::DashLine : Qt::SolidLine));
    painter.setBrush(Qt::NoBrush);
    painter.drawEllipse(m_impl->brushCursorPos, radius, radius);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QBrush(kPreviewColor));
    painter.drawEllipse(m_impl->brushCursorPos, 1.0, 1.0);
    painter.setBrush(Qt::NoBrush);
}

void ViewportWidget::setActiveTool(AnnotationTool tool)
{
    if (m_impl->activeTool == tool) {
        return;
    }
    // Words being typed are kept, not dropped: a tool shortcut is not a
    // decision to throw them away. Escape is.
    commitTextEditing();
    // Nor is it one to drop a stroke. Ahead of the reassignment below, because
    // the undo step is named after the tool that made it.
    finishRegionStroke();
    // Tool changes need not touch `drawing`, which cannot outlive a press. The
    // pending shape can, so it has to be dropped here explicitly.
    discardPendingShape();
    // Likewise a tool drag in flight: left alone, its release would miss the
    // pending-shape guard and fall into the selection-click path, selecting
    // under a drawing tool. A pan is not ours to end.
    endToolDrag();
    // A tool change is a change of intent: the handles belong to the gesture
    // the user has just left behind.
    endVertexEditing();
    // endToolDrag() above returns early unless dragOwner == Tool, so it does
    // NOT clean up a live resize. Without this a tool shortcut pressed
    // mid-resize would leave the resized box in the model with no undo step.
    if (m_impl->dragOwner == DragOwner::ResizeBox) {
        recordBoxResize();
        m_impl->dragOwner = DragOwner::None;
        m_impl->dragButton = Qt::NoButton;
    }
    m_impl->activeTool = tool;
    m_impl->brushCursorVisible = tool == AnnotationTool::Brush && underMouse();
    updateCursor();
    update();
    emit activeToolChanged(tool);
}

AnnotationTool ViewportWidget::activeTool() const
{
    return m_impl->activeTool;
}

void ViewportWidget::resetAnnotationState()
{
    // Annotations must never survive into a different slide. Nothing here is
    // persisted, so a stale model can only produce a clinical misassociation --
    // one slide's marks drawn over another's tissue.
    m_impl->annotations->clear();
    m_impl->drawing = false;
    // Nothing to do for an open text editor: closeSlide() committed it before
    // the flush, and clear() above emits cleared, which drops anything left.
    // A half-traced shape is never committed on slide close. It is not in the
    // model, persistence never sees it, and materialising a partial outline
    // into a saved file would be worse than losing it.
    discardPendingShape();
    m_impl->dragOwner = DragOwner::None;
    m_impl->dragButton = Qt::NoButton;
    m_impl->movingId.clear();
    // The mode names an annotation belonging to the slide being left. Kept, it
    // would paint handles over a different slide's tissue and address indices
    // into a shape that is gone -- the same reason moveOriginal is reset here.
    // Cleared directly rather than through endVertexEditing(), which repaints:
    // this runs mid-teardown where the other resets deliberately do not.
    m_impl->vertexEditId.clear();
    // Same hazard as moveOriginal below, and for the same reason: this holds a
    // whole annotation from the slide being left, which an Escape would
    // restore onto the next one.
    m_impl->draggingVertex.reset();
    m_impl->vertexDragOriginal.reset();
    // Same hazard again: boxResizeOriginal holds a whole annotation from the
    // slide being left, which an Escape would restore onto the next one.
    m_impl->resizingHandle.reset();
    m_impl->boxResizeOriginal.reset();
    // And again: a stroke holds a whole annotation, or a painted region, from
    // the slide being left. releaseSlide() has already committed it.
    m_impl->wandRequest.reset();
    m_impl->regionStroke = {};
    // The annotation this held belongs to the slide being left. Kept, it would
    // be restored onto a different slide by an Escape or an undo step.
    m_impl->moveOriginal.reset();
    m_impl->moveThresholdCrossed = false;

    // The drag that was in flight no longer owns the cursor. Without this, a
    // slide opened mid-drag leaves the closed hand (or the move cursor) on
    // screen: the eventual real release takes the dragOwner == None early exit
    // in mouseReleaseEvent and never refreshes it.
    updateCursor();
}

void ViewportWidget::endToolDrag()
{
    // Only a drag the drawing tool owns. A pan (space or middle button) is
    // deliberately kept alive across a commit, a cancel or a tool change so the
    // user can reposition the slide without abandoning a half-traced outline.
    if (m_impl->dragOwner != DragOwner::Tool) {
        return;
    }
    m_impl->drawing = false;
    m_impl->dragOwner = DragOwner::None;
    m_impl->dragButton = Qt::NoButton;
}

void ViewportWidget::commitPendingShape()
{
    if (!m_impl->pending.active) {
        return;
    }
    // A gesture that cannot produce a valid shape is not a close. Leave the
    // trace alive rather than destroying it: a double-click or Enter one
    // vertex short of the minimum used to take the whole pending shape with
    // it, silently, which on a two-click polygon is every vertex the user had
    // placed. The click-to-close path in mousePressEvent makes the same test
    // before it calls here, and falls through to placing another vertex.
    if (!pendingShapeCommits(m_impl->pending.vertices.size(), m_impl->pending.closed)) {
        return;
    }
    // The press that started the trace was checked, but the active layer can
    // be hidden or locked from the dock while the trace survives the focus
    // loss. Refused, and kept alive: showing or unlocking the layer and
    // closing again is the user's way back to the outline they traced.
    if (const QString refusal = activeLayerRefusal(); !refusal.isEmpty()) {
        emit annotationEditBlocked(refusal);
        update();
        return;
    }
    const bool closed = m_impl->pending.closed;
    std::vector<core::PointF> vertices = std::move(m_impl->pending.vertices);
    discardPendingShape();

    // A commit can happen on a press (click-close), on a double-click or on a
    // key while the button is held -- never on the release that would normally
    // end the drag. Ending it here means the matching release takes the
    // dragOwner == None early exit instead of the selection-click path, which
    // would re-hit-test and could clear the selection set below.
    endToolDrag();

    // Below the minimum this is not a shape, and is discarded in silence --
    // the same way an undersized rectangle drag already is.
    if (!pendingShapeCommits(vertices.size(), closed)) {
        update();
        return;
    }
    // A valid shape refused for editability is "you cannot do this here", unlike
    // the silent misclick above, so the user is told rather than left to lose
    // a full outline without feedback.
    if (!m_impl->annotationsEditable()) {
        emit annotationEditBlocked(readOnlyEditMessage());
        update();
        return;
    }
    const std::string id = m_impl->annotations->add(core::PolygonGeometry{std::move(vertices), closed});
    pushCreateCommand(id);
    m_impl->annotations->setSelected(id);
    update();
}

void ViewportWidget::discardPendingShape()
{
    const bool wasActive = m_impl->pending.active || m_impl->anglePending;
    m_impl->pending.vertices.clear();
    m_impl->pending.active = false;
    m_impl->anglePending = false;
    if (wasActive) {
        // Ctrl+Z reaches the trace only while the Undo action is enabled, and
        // that depends on this state -- see hasLiveTrace().
        emit liveTraceChanged(false);
    }
}

void ViewportWidget::updateCursor()
{
    // One place decides the cursor, in precedence order. Five hand-copied
    // ternaries had already drifted: a tool change mid-pan showed a crosshair
    // while the pan ran, a release while Space was held showed the arrow, and a
    // Space press mid-drag overwrote the closed hand.
    switch (m_impl->dragOwner) {
    case DragOwner::Pan:
        setCursor(Qt::ClosedHandCursor);
        return;
    case DragOwner::MoveAnnotation:
        setCursor(Qt::SizeAllCursor);
        return;
    case DragOwner::ResizeBox:
        // The same cursor as a move and a vertex drag. Per-handle directional
        // cursors are out of scope -- design spec 8.
        setCursor(Qt::SizeAllCursor);
        return;
    case DragOwner::MoveVertex:
        // Same as moving a whole shape: the gesture is a drag, and the only
        // difference is how much of the annotation comes with it. Without a
        // case here the switch falls through to the tool fallback and the one
        // drag in the application with no cursor feedback is the newest one.
        setCursor(Qt::SizeAllCursor);
        return;
    case DragOwner::Tool:
        setCursor(Qt::CrossCursor);
        return;
    case DragOwner::RegionStroke:
        setCursor(m_impl->activeTool == AnnotationTool::Brush ? Qt::BlankCursor : Qt::CrossCursor);
        return;
    case DragOwner::None:
        break;
    }

    if (m_impl->spaceHeld) {
        setCursor(Qt::OpenHandCursor);
        return;
    }

    // The brush circle is the cursor, but only a slide has it painted: hiding
    // the system one over an empty viewport would leave no pointer at all.
    if (m_impl->activeTool == AnnotationTool::Brush && m_impl->slideOpen) {
        setCursor(Qt::BlankCursor);
        return;
    }

    setCursor(m_impl->activeTool == AnnotationTool::Pan ? Qt::ArrowCursor : Qt::CrossCursor);
}

void ViewportWidget::setColorMode(core::ColorMode mode)
{
    if (!m_impl->slideSource || !m_impl->controller) {
        return;
    }
    m_impl->slideSource->setColorMode(mode);
    m_impl->controller->setColorMode(mode);
    releaseTexturesOfOtherMode(mode);
    // No cache clear and no scheduler cancellation: the mode is part of the key,
    // so tiles of the other mode are simply not looked up, and any read already
    // in flight files its result under the key it was issued with.
    m_impl->controller->requestVisibleTiles();
    update();
}

void ViewportWidget::onBuiltLevelsComplete()
{
    // The overview of a slide with built levels and no open-time thumbnail is
    // its smallest built level, rendered here with the channel settings the
    // viewport holds now, so edits made since the open apply (spec 2026-11-27
    // section 5.5). A colour-mode toggle restarts the build and lands here
    // again on its completion; the minimap is deliberately not cleared on the
    // toggle -- the old overview stays until this re-emission replaces it.
    const auto built = std::dynamic_pointer_cast<infra::BuiltPyramidSource>(m_impl->slideSource);
    if (!built) {
        return;
    }
    if (m_impl->openTimeOverview) {
        // The open already produced an overview; it stays, and the minimap
        // was never told one was being built.
        spdlog::debug("onBuiltLevelsComplete: nothing to publish, the open-time overview stays");
        return;
    }
    if (built->builtOverviewPending()) {
        // A stale notice: the build that posted it was replaced -- by a
        // colour-mode toggle -- before this queued call ran. The build now
        // running posts its own; answering this one would end the minimap's
        // "building" notice with nothing to show.
        spdlog::debug("onBuiltLevelsComplete: stale notice, a newer build is still running");
        return;
    }
    const core::TileData raster = built->smallestBuiltLevel();
    QImage img;
    if (shouldPublishBuiltOverview(m_impl->openTimeOverview, raster.isEmpty() || raster.isError())) {
        img = renderOverviewImage(raster, m_impl->slideInfo);
    }
    if (img.isNull()) {
        // Withheld (failed rows), abandoned (unreliable source level) or not
        // renderable: a null image ends the minimap's "building" notice and
        // leaves it unavailable.
        spdlog::debug("onBuiltLevelsComplete: no built overview to publish");
        emit builtOverviewReady(QImage());
        return;
    }
    constexpr int kMaxThumbDim = 1000;
    if (img.width() > kMaxThumbDim || img.height() > kMaxThumbDim) {
        img = img.scaled(kMaxThumbDim, kMaxThumbDim, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    }
    emit builtOverviewReady(img);
}

bool ViewportWidget::builtOverviewPending() const
{
    return m_impl->slideSource && m_impl->slideSource->builtOverviewPending();
}

core::ColorProfileInfo ViewportWidget::activeColorProfileInfo() const
{
    if (!m_impl->slideSource) {
        return {};
    }
    return m_impl->slideSource->activeColorProfileInfo();
}

void ViewportWidget::releaseTexturesOfOtherMode(core::ColorMode keep)
{
    if (!m_impl->gl) {
        return;
    }
    makeCurrent();
    for (auto it = m_impl->textures.begin(); it != m_impl->textures.end(); ) {
        if (it->first.colorMode() != keep) {
            m_impl->gl->glDeleteTextures(1, &it->second);
            it = m_impl->textures.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = m_impl->fluorescenceTextures.begin();
         it != m_impl->fluorescenceTextures.end(); ) {
        if (it->first.colorMode() != keep) {
            for (GLuint id : it->second.channelTexIds) {
                m_impl->gl->glDeleteTextures(1, &id);
            }
            it = m_impl->fluorescenceTextures.erase(it);
        } else {
            ++it;
        }
    }
    doneCurrent();
}

void ViewportWidget::setZSlice(int zIndex)
{
    if (!m_impl->slideOpen || !m_impl->controller) return;
    if (zIndex == m_impl->currentZSlice) return;

    // Activate the warm snapshot of the previous frame so the transition shows
    // the prior Z slice as a backdrop while new-Z tiles stream in, instead of
    // briefly flashing the cleared background.
    if (m_impl->glInitialized) {
        m_impl->activateSnapshot();
    }

    m_impl->currentZSlice = zIndex;
    m_impl->controller->setZT(zIndex, m_impl->currentTFrame);

    // Clear textures and cache — tiles at the old Z are no longer valid
    makeCurrent();
    m_impl->clearAllTextures();
    m_impl->clearFluorescenceTextures();
    doneCurrent();
    m_impl->tileCache->clear();

    m_impl->controller->requestVisibleTiles();
    update();
    emit zTChanged(m_impl->currentZSlice, m_impl->currentTFrame);
}

void ViewportWidget::setTFrame(int tFrame)
{
    if (!m_impl->slideOpen || !m_impl->controller) return;
    if (tFrame == m_impl->currentTFrame) return;

    if (m_impl->glInitialized) {
        m_impl->activateSnapshot();
    }

    m_impl->currentTFrame = tFrame;
    m_impl->controller->setZT(m_impl->currentZSlice, tFrame);

    makeCurrent();
    m_impl->clearAllTextures();
    m_impl->clearFluorescenceTextures();
    doneCurrent();
    m_impl->tileCache->clear();

    m_impl->controller->requestVisibleTiles();
    update();
    emit zTChanged(m_impl->currentZSlice, m_impl->currentTFrame);
}

int ViewportWidget::currentZSlice() const
{
    return m_impl->currentZSlice;
}

int ViewportWidget::currentTFrame() const
{
    return m_impl->currentTFrame;
}

const core::SlideInfo& ViewportWidget::slideInfo() const
{
    return m_impl->slideInfo;
}

void ViewportWidget::initializeGL()
{
    m_impl->gl = QOpenGLVersionFunctionsFactory::get<QOpenGLFunctions_3_3_Core>(QOpenGLContext::currentContext());
    if (!m_impl->gl) {
        return;
    }
    m_impl->gl->initializeOpenGLFunctions();

    // Record what we are actually rendering on, for the About dialog and the
    // log. A driver may return null for any of these, so do not hand null to
    // QString.
    const auto glString = [this](GLenum name) {
        const GLubyte* value = m_impl->gl->glGetString(name);
        return value ? QString::fromLatin1(reinterpret_cast<const char*>(value)) : QString();
    };
    m_impl->gpuInfo.vendor = glString(GL_VENDOR);
    m_impl->gpuInfo.renderer = glString(GL_RENDERER);
    m_impl->gpuInfo.version = glString(GL_VERSION);
    m_impl->gpuInfo.shadingLanguageVersion = glString(GL_SHADING_LANGUAGE_VERSION);
    spdlog::info("ViewportWidget: OpenGL renderer '{}', version '{}'",
                 m_impl->gpuInfo.renderer.toStdString(), m_impl->gpuInfo.version.toStdString());

    m_impl->gl->glClearColor(0.251f, 0.251f, 0.251f, 1.0f); // #404040

    m_impl->gl->glEnable(GL_BLEND);
    m_impl->gl->glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    m_impl->tileShader = std::make_unique<QOpenGLShaderProgram>();
    bool vsOk = m_impl->tileShader->addShaderFromSourceCode(QOpenGLShader::Vertex, kTileVertexShaderSource);
    if (!vsOk) {
        spdlog::error("ViewportWidget: vertex shader compilation failed: {}",
                      m_impl->tileShader->log().toStdString());
    }
    bool fsOk = m_impl->tileShader->addShaderFromSourceCode(QOpenGLShader::Fragment, kTileFragmentShaderSource);
    if (!fsOk) {
        spdlog::error("ViewportWidget: fragment shader compilation failed: {}",
                      m_impl->tileShader->log().toStdString());
    }
    bool linkOk = m_impl->tileShader->link();
    if (!linkOk) {
        spdlog::error("ViewportWidget: shader program link failed: {}",
                      m_impl->tileShader->log().toStdString());
    }
    spdlog::info("ViewportWidget: shader compiled: vs={} fs={} link={}", vsOk, fsOk, linkOk);

    // Compile channel (fluorescence) shader
    m_impl->channelShader = std::make_unique<QOpenGLShaderProgram>();
    m_impl->channelShader->addShaderFromSourceCode(QOpenGLShader::Vertex, kTileVertexShaderSource);
    m_impl->channelShader->addShaderFromSourceCode(QOpenGLShader::Fragment, kChannelFragmentShaderSource);
    if (!m_impl->channelShader->link()) {
        spdlog::error("ViewportWidget: channel shader link failed: {}",
                      m_impl->channelShader->log().toStdString());
    }

    // Compile snapshot shader (raw framebuffer texture passthrough)
    m_impl->snapshotShader = std::make_unique<QOpenGLShaderProgram>();
    m_impl->snapshotShader->addShaderFromSourceCode(QOpenGLShader::Vertex, kTileVertexShaderSource);
    m_impl->snapshotShader->addShaderFromSourceCode(QOpenGLShader::Fragment, kSnapshotFragmentShaderSource);
    if (!m_impl->snapshotShader->link()) {
        spdlog::error("ViewportWidget: snapshot shader link failed: {}",
                      m_impl->snapshotShader->log().toStdString());
    }

    // Compile composite shader (used to draw tile FBO over snapshot)
    m_impl->compositeShader = std::make_unique<QOpenGLShaderProgram>();
    m_impl->compositeShader->addShaderFromSourceCode(QOpenGLShader::Vertex, kTileVertexShaderSource);
    m_impl->compositeShader->addShaderFromSourceCode(QOpenGLShader::Fragment, kCompositeFragmentShaderSource);
    if (!m_impl->compositeShader->link()) {
        spdlog::error("ViewportWidget: composite shader link failed: {}",
                      m_impl->compositeShader->log().toStdString());
    }

    m_impl->createQuadGeometry();
    spdlog::info("ViewportWidget: GL initialized, VAO={} VBO={}", m_impl->quadVAO, m_impl->quadVBO);

    m_impl->glInitialized = true;
}

void ViewportWidget::resizeGL(int /*w*/, int /*h*/)
{
    // Viewport and controller use logical (widget) pixels.
    // The actual glViewport is set in paintGL using devicePixelRatio.
    if (m_impl->controller) {
        m_impl->controller->resize(width(), height());
        emit viewportChanged();
    }
}

void ViewportWidget::paintGL()
{
    if (!m_impl->gl || !m_impl->glInitialized) {
        reportFrame(true);
        return;
    }

    // Use framebuffer dimensions for both viewport and shader
    int fbWidth = static_cast<int>(width() * devicePixelRatioF());
    int fbHeight = static_cast<int>(height() * devicePixelRatioF());
    m_impl->gl->glViewport(0, 0, fbWidth, fbHeight);

    // Periphery (outside the slide rect) stays the neutral chrome gray
    // regardless of slide type — what the user sees before any slide is open.
    m_impl->gl->glClearColor(0.251f, 0.251f, 0.251f, 1.0f);
    m_impl->gl->glClear(GL_COLOR_BUFFER_BIT);

    if (!m_impl->controller || !m_impl->slideOpen) {
        reportFrame(true);
        return;
    }

    // Inside the slide rect, fill the background with a color that matches
    // what an untiled region "should" look like: white for brightfield H&E
    // (slide glass) so a failed tile reads as background, black for
    // fluorescence (FBO composite's additive-neutral). Only applied when the
    // slide kind is unambiguous (>=3 channels) — 1-channel slides could be
    // grayscale brightfield OR grayscale fluorescence and the isBrightfield
    // heuristic in SlideIOAdapter flags both as brightfield, which would
    // paint white under a dark fluorescence image. Falling through to the
    // chrome gray keeps the slide-rect / periphery boundary invisible.
    // A stain view is unambiguous whatever its channel count -- H&E and H-DAB
    // without residual have two -- and is always black (ui::slideRectBackground).
    const SlideRectBackground slideBackground = slideRectBackground(
        m_impl->slideInfo.numChannels, m_impl->slideInfo.isBrightfield, m_impl->slideInfo.stainRendition.preset);
    if (slideBackground != SlideRectBackground::Chrome) {
        const auto& vpInfo = m_impl->controller->viewport();
        double tlx = 0.0, tly = 0.0, brx = 0.0, bry = 0.0;
        vpInfo.slideToScreen(0.0, 0.0, tlx, tly);
        vpInfo.slideToScreen(static_cast<double>(m_impl->slideInfo.width),
                             static_cast<double>(m_impl->slideInfo.height),
                             brx, bry);
        const double dpr = devicePixelRatioF();
        int sx = static_cast<int>(std::floor(tlx * dpr));
        int sy = static_cast<int>(std::floor(tly * dpr));
        int sw = static_cast<int>(std::ceil((brx - tlx) * dpr));
        int sh = static_cast<int>(std::ceil((bry - tly) * dpr));
        int x0 = std::max(0, sx);
        int y0 = std::max(0, sy);
        int x1 = std::min(fbWidth, sx + sw);
        int y1 = std::min(fbHeight, sy + sh);
        if (x1 > x0 && y1 > y0) {
            // glScissor uses bottom-left origin, screen Y is top-down.
            int scissorY = fbHeight - y1;
            int scissorH = y1 - y0;
            int scissorW = x1 - x0;
            if (slideBackground == SlideRectBackground::White) {
                m_impl->gl->glClearColor(1.0f, 1.0f, 1.0f, 1.0f);
            } else {
                m_impl->gl->glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            }
            m_impl->gl->glEnable(GL_SCISSOR_TEST);
            m_impl->gl->glScissor(x0, scissorY, scissorW, scissorH);
            m_impl->gl->glClear(GL_COLOR_BUFFER_BIT);
            m_impl->gl->glDisable(GL_SCISSOR_TEST);
        }
    }

    bool morePending = m_impl->uploadPendingTextures();

    auto visibleKeys = m_impl->controller->visibleTileKeys();
    const auto& viewport = m_impl->controller->viewport();

    static int paintCount = 0;
    if (++paintCount <= 5 || paintCount % 100 == 0) {
        spdlog::info("paintGL[{}]: {} visible tiles, {} textures uploaded, scale={:.4f}, "
                     "viewport={}x{}, fb={}x{}, widget={}x{}, dpr={:.2f}, brightfield={}",
                     paintCount, visibleKeys.size(), m_impl->textures.size(),
                     viewport.scale(), viewport.screenWidth(), viewport.screenHeight(),
                     fbWidth, fbHeight, width(), height(), devicePixelRatioF(),
                     m_impl->slideInfo.isBrightfield);
    }

    if (visibleKeys.empty()) {
        // No picture to sample, and this frame ends here: a wand stroke waiting
        // for it would never end.
        m_impl->wandRequest.reset();
        if (m_impl->regionStroke.releasePending) {
            commitRegionStroke();
        }
        // The slide is out of view, but the tools still work here and the brush
        // has no pointer except the circle the overlay paints.
        paintOverlay();
        reportFrame(true);
        return;
    }

    // Render zoom snapshot as immediate visual feedback before tile rendering
    if (m_impl->snapshotActive) {
        m_impl->renderSnapshot(viewport);
    }

    core::CoordinateSystem coordSystem(*m_impl->pyramid);
    int tilesRendered = 0;
    int tilesSkipped = 0;
    // The finer ready tiles drawn in place of a not-ready built one (spec
    // 2026-11-27 5.8). The controller has requested them; only those already
    // uploaded or cached are drawn, each at its own screen rect.
    const auto standInsFor = [this](const core::TileKey& key) {
        return core::readyStandIns(m_impl->pyramid->levels(), key, [this](const core::TileKey& k) {
            return m_impl->slideSource->isTileReady(k);
        });
    };

    if (m_impl->slideInfo.isBrightfield && m_impl->slideInfo.numChannels <= 1) {
        // --- Single-channel brightfield rendering path ---
        // Direct tile sampling with a single channel-color * intensity tint
        // pulled from slideInfo.channels[0]. The default brightfield color
        // for a single-channel slide is white, so an unmoved slider at 1.0×
        // reproduces native grayscale. (1-channel fluorescence falls through
        // to the channel-mix path below.)
        m_impl->tileShader->bind();
        m_impl->tileShader->setUniformValue("uViewportSize",
            static_cast<float>(viewport.screenWidth()), static_cast<float>(viewport.screenHeight()));

        m_impl->gl->glBindVertexArray(m_impl->quadVAO);
        m_impl->gl->glActiveTexture(GL_TEXTURE0);
        m_impl->tileShader->setUniformValue("uTileTexture", 0);

        // The channel's own range once set or detected, as in the channel-mix
        // path: reading the slide-wide range alone ignored the Channels pane.
        const auto [dispMin, dispMax] = m_impl->slideInfo.channels.empty()
            ? std::pair{m_impl->slideInfo.displayRange.displayMin, m_impl->slideInfo.displayRange.displayMax}
            : core::channelDisplayRange(m_impl->slideInfo.channels.front(), m_impl->slideInfo.displayRange);
        auto [samplerMin, samplerMax] = toSamplerRange(dispMin, dispMax, m_impl->slideInfo.channelDataType);
        m_impl->tileShader->setUniformValue("uDisplayMin", samplerMin);
        m_impl->tileShader->setUniformValue("uDisplayMax", samplerMax);

        // Channel color × intensity from the channel mixer panel. When the
        // channel is hidden or the channels vector is unexpectedly empty,
        // pass black so the slide is suppressed instead of rendering with
        // stale uniform values from a previous frame.
        float tintR = 1.0f, tintG = 1.0f, tintB = 1.0f;
        if (!m_impl->slideInfo.channels.empty()) {
            const auto& ch0 = m_impl->slideInfo.channels.front();
            if (ch0.visible) {
                float intensity = std::clamp(ch0.intensity, 0.0f, 4.0f);
                tintR = ch0.colorR * intensity;
                tintG = ch0.colorG * intensity;
                tintB = ch0.colorB * intensity;
            } else {
                tintR = tintG = tintB = 0.0f;
            }
        }
        m_impl->tileShader->setUniformValue("uChannelColor", tintR, tintG, tintB);

        // Default tex coord uniforms (full texture, no sub-region)
        m_impl->tileShader->setUniformValue("uTexCoordOffset", 0.0f, 0.0f);
        m_impl->tileShader->setUniformValue("uTexCoordScale", 1.0f, 1.0f);
        m_impl->tileShader->setUniformValue("uAlpha", 1.0f);

        // Pass 1: Render cached coarser-level tiles as a blurry background.
        // Walk from coarsest to the level just above the current visible level.
        int currentLevel = coordSystem.bestLevel(viewport.scale());
        for (int lvl = m_impl->pyramid->numLevels() - 1; lvl > currentLevel; --lvl) {
            // Fully stamped with the active colour mode and plane -- see
            // CoordinateSystem::coarseTiles for why that matters.
            auto coarseTiles = coordSystem.coarseTiles(viewport, lvl,
                                                       m_impl->controller->colorMode(),
                                                       m_impl->currentZSlice,
                                                       m_impl->currentTFrame);

            for (const auto& fbKey : coarseTiles) {
                auto fbTexIt = m_impl->textures.find(fbKey);
                if (fbTexIt == m_impl->textures.end()) {
                    // Also check the tile cache for un-uploaded tiles
                    auto tileData = m_impl->tileCache->lookup(fbKey);
                    if (tileData && !tileData->isEmpty() && !tileData->isError()) {
                        GLuint texId = m_impl->uploadTileTexture(*tileData);
                        m_impl->textures[fbKey] = texId;
                        fbTexIt = m_impl->textures.find(fbKey);
                    } else {
                        continue;
                    }
                }

                auto fbScreenRect = coordSystem.tileScreenRect(fbKey, viewport);
                m_impl->tileShader->setUniformValue("uScreenRect",
                    static_cast<float>(fbScreenRect.x),
                    static_cast<float>(fbScreenRect.y),
                    static_cast<float>(fbScreenRect.width),
                    static_cast<float>(fbScreenRect.height));

                m_impl->gl->glBindTexture(GL_TEXTURE_2D, fbTexIt->second);
                m_impl->gl->glDrawArrays(GL_TRIANGLES, 0, 6);
            }
        }

        // Pass 2: Render actual visible tiles on top (overwrites blurry background).
        for (const auto& key : visibleKeys) {
            auto screenRect = coordSystem.tileScreenRect(key, viewport);

            GLuint texId = 0;

            auto texIt = m_impl->textures.find(key);
            if (texIt != m_impl->textures.end()) {
                texId = texIt->second;
            } else {
                // The cache first: a built tile cached earlier in this mode is
                // drawn even while a rebuild for the other mode has its rows
                // pending again (Raw -> Managed -> Raw).
                auto tileData = m_impl->tileCache->lookup(key);
                if (tileData && !tileData->isEmpty() && !tileData->isError()) {
                    texId = m_impl->uploadTileTexture(*tileData);
                    m_impl->textures[key] = texId;
                } else if (tileData && tileData->isError()) {
                    // Permanent read failure: don't retry, don't trigger
                    // the tilesSkipped repaint storm. Region falls through
                    // to the clear color (white for brightfield).
                    continue;
                } else {
                    // A built tile whose rows are not accumulated yet is not a
                    // skipped tile: counting it would re-arm the 16 ms repaint
                    // for the whole build. Its finer ready stand-ins are drawn
                    // instead, and what none covers shows the background until
                    // the build's progress callback requests it (spec
                    // 2026-11-27 5.4, 5.8).
                    if (m_impl->slideSource->isTileReady(key)) {
                        ++tilesSkipped;
                        continue;
                    }
                    for (const auto& standIn : standInsFor(key)) {
                        GLuint standInTex = 0;
                        auto standInIt = m_impl->textures.find(standIn);
                        if (standInIt != m_impl->textures.end()) {
                            standInTex = standInIt->second;
                        } else {
                            auto standInData = m_impl->tileCache->lookup(standIn);
                            if (!standInData || standInData->isEmpty() || standInData->isError()) {
                                continue;
                            }
                            standInTex = m_impl->uploadTileTexture(*standInData);
                            m_impl->textures[standIn] = standInTex;
                        }
                        const auto standInRect = coordSystem.tileScreenRect(standIn, viewport);
                        m_impl->tileShader->setUniformValue("uScreenRect",
                            static_cast<float>(standInRect.x),
                            static_cast<float>(standInRect.y),
                            static_cast<float>(standInRect.width),
                            static_cast<float>(standInRect.height));
                        m_impl->gl->glBindTexture(GL_TEXTURE_2D, standInTex);
                        m_impl->gl->glDrawArrays(GL_TRIANGLES, 0, 6);
                        ++tilesRendered;
                    }
                    continue;
                }
            }

            m_impl->tileShader->setUniformValue("uScreenRect",
                static_cast<float>(screenRect.x),
                static_cast<float>(screenRect.y),
                static_cast<float>(screenRect.width),
                static_cast<float>(screenRect.height));

            m_impl->gl->glBindTexture(GL_TEXTURE_2D, texId);
            m_impl->gl->glDrawArrays(GL_TRIANGLES, 0, 6);
            ++tilesRendered;
        }

        m_impl->gl->glBindVertexArray(0);
        m_impl->gl->glBindTexture(GL_TEXTURE_2D, 0);
        m_impl->tileShader->release();

    } else {
        // --- Fluorescence rendering path ---
        // Tiles use additive blending across channels. To keep additive blending
        // confined to a tile pass (and prevent over-exposure with whatever is
        // already on the main framebuffer), tiles are rendered into an offscreen
        // FBO that is then composited over the main framebuffer with normal alpha
        // blending. Coarse fallback and fine current-level tiles run in TWO
        // SEPARATE passes (each with its own clear+composite), so coarse content
        // shows through under untiled fine areas without additively double-
        // exposing where fine tiles overlap.
        const GLuint defaultFbo = static_cast<GLuint>(defaultFramebufferObject());
        m_impl->ensureTileFbo(fbWidth, fbHeight);

        // Helper: render all visible channels of a fluorescence tile additively
        // at the given screen rect (assumes channelShader bound, additive blend on).
        auto drawFluorescenceTile = [&](const Impl::TileTextures& texs, const auto& screenRect) {
            m_impl->channelShader->setUniformValue("uScreenRect",
                static_cast<float>(screenRect.x),
                static_cast<float>(screenRect.y),
                static_cast<float>(screenRect.width),
                static_cast<float>(screenRect.height));

            for (size_t ch = 0; ch < texs.channelTexIds.size(); ++ch) {
                if (ch >= m_impl->slideInfo.channels.size()) break;
                const auto& chInfo = m_impl->slideInfo.channels[ch];
                if (!chInfo.visible) continue;

                // Fall back to the slide's global display range when per-channel
                // autodetection didn't run (e.g. single-channel fluorescence,
                // which historically took the brightfield path). Without this the
                // default {0,255} clamps Gray16 data into saturation and the
                // entire image renders as a flat color.
                const auto [dispMin, dispMax] = core::channelDisplayRange(chInfo, m_impl->slideInfo.displayRange);
                auto [chSamplerMin, chSamplerMax] = toSamplerRange(dispMin, dispMax, chInfo.dataType);
                m_impl->channelShader->setUniformValue("uDisplayMin", chSamplerMin);
                m_impl->channelShader->setUniformValue("uDisplayMax", chSamplerMax);
                float intensity = std::clamp(chInfo.intensity, 0.0f, 4.0f);
                m_impl->channelShader->setUniformValue("uChannelColor",
                    chInfo.colorR * intensity, chInfo.colorG * intensity, chInfo.colorB * intensity);

                m_impl->gl->glBindTexture(GL_TEXTURE_2D, texs.channelTexIds[ch]);
                m_impl->gl->glDrawArrays(GL_TRIANGLES, 0, 6);
            }
        };

        // Helper: composite the tile FBO onto the default framebuffer using normal
        // alpha blending, with full texture coverage and Y-flip (since the FBO was
        // written with the screen-Y-down vertex shader but textures sample Y-up).
        auto compositeTileFboToMain = [&]() {
            m_impl->gl->glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            m_impl->gl->glBindFramebuffer(GL_FRAMEBUFFER, defaultFbo);
            m_impl->gl->glViewport(0, 0, fbWidth, fbHeight);

            m_impl->compositeShader->bind();
            m_impl->compositeShader->setUniformValue("uViewportSize",
                static_cast<float>(viewport.screenWidth()), static_cast<float>(viewport.screenHeight()));
            m_impl->compositeShader->setUniformValue("uScreenRect",
                0.0f, 0.0f,
                static_cast<float>(viewport.screenWidth()),
                static_cast<float>(viewport.screenHeight()));
            m_impl->compositeShader->setUniformValue("uTexCoordOffset", 0.0f, 1.0f);
            m_impl->compositeShader->setUniformValue("uTexCoordScale", 1.0f, -1.0f);
            m_impl->compositeShader->setUniformValue("uSourceTexture", 0);

            m_impl->gl->glBindVertexArray(m_impl->quadVAO);
            m_impl->gl->glActiveTexture(GL_TEXTURE0);
            m_impl->gl->glBindTexture(GL_TEXTURE_2D, m_impl->tileFboTexture);
            m_impl->gl->glDrawArrays(GL_TRIANGLES, 0, 6);
            m_impl->gl->glBindTexture(GL_TEXTURE_2D, 0);
            m_impl->gl->glBindVertexArray(0);
            m_impl->compositeShader->release();
        };

        // Helper: prepare the tile FBO for a fresh additive tile pass.
        auto beginTileFboPass = [&]() {
            m_impl->gl->glBindFramebuffer(GL_FRAMEBUFFER, m_impl->tileFbo);
            m_impl->gl->glViewport(0, 0, fbWidth, fbHeight);
            m_impl->gl->glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            m_impl->gl->glClear(GL_COLOR_BUFFER_BIT);

            m_impl->channelShader->bind();
            m_impl->channelShader->setUniformValue("uViewportSize",
                static_cast<float>(viewport.screenWidth()), static_cast<float>(viewport.screenHeight()));
            m_impl->channelShader->setUniformValue("uTileTexture", 0);
            m_impl->channelShader->setUniformValue("uTexCoordOffset", 0.0f, 0.0f);
            m_impl->channelShader->setUniformValue("uTexCoordScale", 1.0f, 1.0f);

            m_impl->gl->glBindVertexArray(m_impl->quadVAO);
            m_impl->gl->glActiveTexture(GL_TEXTURE0);
            m_impl->gl->glEnable(GL_BLEND);
            m_impl->gl->glBlendFunc(GL_ONE, GL_ONE);
        };

        auto endTileFboPass = [&]() {
            m_impl->gl->glBindVertexArray(0);
            m_impl->gl->glBindTexture(GL_TEXTURE_2D, 0);
            m_impl->channelShader->release();
        };

        // === PHASE 1: Coarse fallback ===
        // Walk pyramid levels coarsest -> finest. Each level is rendered into
        // the FBO in its own additive pass then composited onto the main
        // framebuffer so finer levels overwrite coarser ones in shared regions.
        // (Doing all levels in one additive pass would sum them and over-expose.)
        int currentLevel = coordSystem.bestLevel(viewport.scale());
        for (int lvl = m_impl->pyramid->numLevels() - 1; lvl > currentLevel; --lvl) {
            // Fully stamped with the active colour mode and plane -- see
            // CoordinateSystem::coarseTiles for why that matters.
            auto coarseTiles = coordSystem.coarseTiles(viewport, lvl,
                                                       m_impl->controller->colorMode(),
                                                       m_impl->currentZSlice,
                                                       m_impl->currentTFrame);

            bool drewAnyAtLevel = false;
            beginTileFboPass();
            for (const auto& fbKey : coarseTiles) {
                auto fbTexIt = m_impl->fluorescenceTextures.find(fbKey);
                if (fbTexIt == m_impl->fluorescenceTextures.end()) {
                    auto tileData = m_impl->tileCache->lookup(fbKey);
                    if (tileData && !tileData->isEmpty() && !tileData->isError()) {
                        m_impl->fluorescenceTextures[fbKey] = m_impl->uploadTileChannelTextures(*tileData);
                        fbTexIt = m_impl->fluorescenceTextures.find(fbKey);
                    } else {
                        continue;
                    }
                }
                auto fbScreenRect = coordSystem.tileScreenRect(fbKey, viewport);
                drawFluorescenceTile(fbTexIt->second, fbScreenRect);
                drewAnyAtLevel = true;
            }
            endTileFboPass();
            if (drewAnyAtLevel) {
                compositeTileFboToMain();
            }
        }

        // === PHASE 2: Fine current-level tiles ===
        // Fresh FBO clear so coarse content from phase 1 doesn't additively
        // double-expose with fine tiles. Composite over the main framebuffer
        // (which now has snapshot + coarse) with normal alpha blending.
        beginTileFboPass();
        for (const auto& key : visibleKeys) {
            auto screenRect = coordSystem.tileScreenRect(key, viewport);

            auto texIt = m_impl->fluorescenceTextures.find(key);
            if (texIt == m_impl->fluorescenceTextures.end()) {
                // Cache first; a not-ready built tile is not skipped and its
                // ready finer stand-ins are drawn instead, see the brightfield
                // loop.
                auto tileData = m_impl->tileCache->lookup(key);
                if (tileData && tileData->isError()) {
                    // Permanent read failure: don't retry, don't trigger the
                    // tilesSkipped repaint storm. Tested before isEmpty(): an
                    // error tile has no buffer, so the empty branch would take
                    // it, count a ready tile as skipped and repaint at 60 fps.
                    continue;
                }
                if (!tileData || tileData->isEmpty()) {
                    if (m_impl->slideSource->isTileReady(key)) {
                        ++tilesSkipped;
                        continue;
                    }
                    for (const auto& standIn : standInsFor(key)) {
                        auto standInIt = m_impl->fluorescenceTextures.find(standIn);
                        if (standInIt == m_impl->fluorescenceTextures.end()) {
                            auto standInData = m_impl->tileCache->lookup(standIn);
                            if (!standInData || standInData->isEmpty() || standInData->isError()) {
                                continue;
                            }
                            m_impl->fluorescenceTextures[standIn] = m_impl->uploadTileChannelTextures(*standInData);
                            standInIt = m_impl->fluorescenceTextures.find(standIn);
                        }
                        drawFluorescenceTile(standInIt->second, coordSystem.tileScreenRect(standIn, viewport));
                        ++tilesRendered;
                    }
                    continue;
                }
                m_impl->fluorescenceTextures[key] = m_impl->uploadTileChannelTextures(*tileData);
                texIt = m_impl->fluorescenceTextures.find(key);
            }

            drawFluorescenceTile(texIt->second, screenRect);
            ++tilesRendered;
        }
        endTileFboPass();
        compositeTileFboToMain();
    }

    if (paintCount <= 5 || paintCount % 100 == 0) {
        spdlog::info("paintGL[{}]: rendered={} skipped={}", paintCount, tilesRendered, tilesSkipped);
    }

    // If tiles were skipped (not yet loaded), schedule repaints until all are rendered
    if (tilesSkipped > 0 || morePending) {
        // Use a short timer to allow tile workers to make progress
        QTimer::singleShot(16, this, [this]() { update(); });
    } else {
        // All tiles rendered — deactivate the zoom snapshot and capture a fresh
        // snapshot of this complete frame for the next zoom operation
        m_impl->snapshotActive = false;
        m_impl->captureSnapshotTexture(this, viewport);
    }

    // Here, between the tiles and the overlay: the wand has to see the tissue
    // as displayed, and not the annotations drawn over it.
    if (m_impl->wandRequest.has_value() && m_impl->regionStroke.active) {
        serveWandRequest();
    }

    // Painted last, after the snapshot capture, so annotations stay out of the
    // zoom-snapshot texture and do not smear with the blurry backdrop. The
    // processing results go first in the same pass: over the tiles, under the
    // annotations, and out of the snapshot for the same reason.
    paintOverlay();
    reportFrame(tilesSkipped == 0 && !morePending);
}

void ViewportWidget::mousePressEvent(QMouseEvent* event)
{
    // A drag already in flight keeps its owner: changing tools mid-drag must
    // not strand half-built state.
    if (m_impl->dragOwner != DragOwner::None) {
        QOpenGLWidget::mousePressEvent(event);
        return;
    }
    // A wand click whose frame has not come yet. Served now, because starting
    // another stroke would replace it and what this press lands on may depend
    // on it.
    finishRegionStroke();

    std::string pressHitId;
    if (m_impl->controller) {
        double slideX = 0.0;
        double slideY = 0.0;
        m_impl->controller->screenToSlide(event->pos().x(), event->pos().y(), slideX, slideY);
        pressHitId = annotationAt(event->pos());
        m_impl->movePressSlide = core::PointF{slideX, slideY};
    }

    // The click that places a pending angle's second ray, ahead of everything
    // else: held space still pans, as it does mid-trace.
    if (m_impl->anglePending && m_impl->activeTool == AnnotationTool::Angle && event->button() == Qt::LeftButton
        && !m_impl->spaceHeld && m_impl->controller) {
        const core::AngleGeometry angle{m_impl->angleFirst, m_impl->angleVertex, m_impl->movePressSlide};
        discardPendingShape();
        if (!m_impl->annotationsEditable()) {
            emit annotationEditBlocked(readOnlyEditMessage());
        } else if (const QString refusal = activeLayerRefusal(); !refusal.isEmpty()) {
            // The layer was hidden or locked while the angle was pending.
            emit annotationEditBlocked(refusal);
        } else {
            const std::string id = m_impl->annotations->add(angle);
            pushCreateCommand(id);
            m_impl->annotations->setSelected(id);
        }
        event->accept();
        update();
        return;
    }

    // Vertex editing owns the press before the ordinary routing sees it --
    // except under held space, which pans whatever the tool and whatever mode
    // the viewport is in. That is the one gesture the user has for getting
    // around without leaving what they are doing, and resolveDragOwner has
    // promised it since before this mode existed.
    // The controller test is not redundant with the block above: movePressSlide
    // is only refreshed inside that guard, so without it a null controller
    // would mean both a dereference below and a press position left over from
    // an earlier slide. It is unreachable today only because closeSlide()
    // happens to reset the annotation state before the controller, which
    // nothing enforces.
    if (const core::PolygonGeometry* editing =
            (m_impl->spaceHeld || m_impl->controller == nullptr)
                ? nullptr
                : m_impl->vertexEditPolygon()) {
        const core::PointF cursor = m_impl->movePressSlide;
        const double tolerance = screenToleranceToSlide(kHitToleranceScreenPixels,
                                                        m_impl->controller->viewport().scale());

        // Vertex first, edge only if no vertex answered: a press on a handle is
        // in range of the segments meeting there too. Design spec 3.4.
        const std::optional<std::size_t> vertex = core::nearestVertex(*editing, cursor, tolerance);
        const std::optional<core::EdgeHit> edge =
            vertex.has_value() ? std::nullopt : core::nearestEdge(*editing, cursor, tolerance);

        switch (resolveVertexEditPress(event->button(), event->modifiers(), vertex.has_value(),
                                       edge.has_value())) {
        case VertexEditAction::DragVertex:
            m_impl->dragOwner = DragOwner::MoveVertex;
            m_impl->dragButton = event->button();
            m_impl->pressPos = event->pos();
            m_impl->draggingVertex = vertex;
            m_impl->vertexDragAnchor = editing->vertices[*vertex];
            m_impl->vertexDragLastApplied = m_impl->vertexDragAnchor;
            m_impl->vertexDragOriginal = *m_impl->annotations->find(m_impl->vertexEditId);
            updateCursor();
            event->accept();
            return;
        case VertexEditAction::InsertAndDrag:
            m_impl->vertexDragOriginal = *m_impl->annotations->find(m_impl->vertexEditId);
            m_impl->annotations->setGeometry(
                m_impl->vertexEditId,
                core::withVertexInserted(*editing, edge->afterIndex, edge->position));
            m_impl->dragOwner = DragOwner::MoveVertex;
            m_impl->dragButton = event->button();
            m_impl->pressPos = event->pos();
            // The inserted vertex is the one now being dragged, and it sits
            // exactly where the press projected onto the edge -- so the delta
            // from the press is zero until the cursor moves.
            m_impl->draggingVertex = edge->afterIndex + 1;
            m_impl->vertexDragAnchor = edge->position;
            m_impl->vertexDragLastApplied = m_impl->vertexDragAnchor;
            updateCursor();
            event->accept();
            update();
            return;
        case VertexEditAction::RemoveVertex: {
            const std::optional<core::PolygonGeometry> shrunk =
                core::withVertexRemoved(*editing, *vertex);
            if (!shrunk.has_value()) {
                const std::size_t minimum =
                    editing->closed ? core::kMinPolygonVertices : core::kMinPolylineVertices;
                emit annotationEditBlocked(
                    tr("This shape cannot have fewer than %1 points.")
                        .arg(static_cast<int>(minimum)));
                event->accept();
                return;
            }
            const core::Annotation before = *m_impl->annotations->find(m_impl->vertexEditId);
            m_impl->annotations->setGeometry(m_impl->vertexEditId, *shrunk);
            pushGeometryCommand(m_impl->vertexEditId, before, tr("Remove Point"));
            event->accept();
            update();
            return;
        }
        case VertexEditAction::Exit:
            // Falls through to the ordinary press handling below, so the same
            // click that leaves the mode also selects or pans as it normally
            // would.
            endVertexEditing();
            break;
        case VertexEditAction::None:
            break;
        }
    }

    if (const std::optional<core::RectF> selectedBox =
            m_impl->controller == nullptr ? std::nullopt : m_impl->resizableBoxGeometry()) {
        const double tolerance = screenToleranceToSlide(kHitToleranceScreenPixels,
                                                        m_impl->controller->viewport().scale());
        const std::optional<core::BoxHandle> handle =
            core::nearestBoxHandle(*selectedBox, m_impl->movePressSlide, tolerance);

        if (resolveBoxResizePress(event->button(), m_impl->spaceHeld, handle.has_value())
            == BoxResizeAction::Resize) {
            // Refused on a read-only slide by the same gate that refuses a
            // move, and the user is told why. Selecting still works and the
            // handles stay painted -- hiding them would make a read-only slide
            // look like a different application. Design spec 4.1.
            const QString locked = lockRefusal(m_impl->annotations->selectedId());
            if (!m_impl->annotationsEditable() || !locked.isEmpty()) {
                // Tell the user, then let the press fall through to the
                // ordinary routing so it still pans or selects -- exactly what
                // the move refusal below does by converting to DragOwner::Pan.
                // Swallowing it would leave eight dead spots around every
                // selected shape on a read-only slide, and an ellipse's corner
                // handles sit over empty tissue where a pan is the only
                // sensible reading.
                emit annotationEditBlocked(locked.isEmpty() ? readOnlyEditMessage() : locked);
            } else {
                m_impl->dragOwner = DragOwner::ResizeBox;
                m_impl->dragButton = event->button();
                m_impl->pressPos = event->pos();
                m_impl->resizingHandle = handle;
                m_impl->boxResizeAnchorBox = *selectedBox;
                m_impl->boxResizeLastApplied = *selectedBox;
                m_impl->boxResizeOriginal =
                    *m_impl->annotations->find(m_impl->annotations->selectedId());
                updateCursor();
                event->accept();
                return;
            }
        }
    }

    DragOwner owner = resolveDragOwner(event->button(), event->modifiers(),
                                       m_impl->spaceHeld, m_impl->activeTool,
                                       !pressHitId.empty());

    if (owner == DragOwner::MoveAnnotation && !m_impl->annotationsEditable()) {
        // Selecting is not a mutation and keeps working: the press is treated
        // as a pan, and the release block selects the annotation under a click.
        // Only the move is refused, and the user is told why.
        emit annotationEditBlocked(readOnlyEditMessage());
        owner = DragOwner::Pan;
    }
    // A locked layer refuses the move the same way: shown, selectable, still.
    if (owner == DragOwner::MoveAnnotation) {
        if (const QString locked = lockRefusal(pressHitId); !locked.isEmpty()) {
            emit annotationEditBlocked(locked);
            owner = DragOwner::Pan;
        }
    }
    // Nothing is drawn onto a hidden or locked active layer -- it would vanish
    // on arrival, or be the change the lock forbids. Held space still pans.
    if (owner == DragOwner::Tool && !m_impl->pending.active) {
        if (const QString refusal = activeLayerRefusal(); !refusal.isEmpty()) {
            emit annotationEditBlocked(refusal);
            owner = DragOwner::Pan;
        }
    }

    if (owner == DragOwner::RegionStroke) {
        if (!m_impl->controller) {
            QOpenGLWidget::mousePressEvent(event);
            return;
        }
        // An edit is applied live, so a read-only slide has to be refused here
        // and not only at the commit.
        if (!m_impl->annotationsEditable()) {
            emit annotationEditBlocked(readOnlyEditMessage());
            event->accept();
            return;
        }
        // The selected shape's own geometry, not pressHitId, which is the
        // topmost hit: a text or a marker lying on the region would otherwise
        // turn a stroke inside it into a second polygon. The outer ring alone,
        // so that a press in a hole edits the region the hole belongs to.
        const std::string& selectedId = m_impl->annotations->selectedId();
        const core::Annotation* selected = m_impl->annotations->find(selectedId);
        const double tolerance =
            screenToleranceToSlide(kHitToleranceScreenPixels, m_impl->controller->viewport().scale());
        const bool pressInsideSelected =
            selected != nullptr && core::hitTestOuter(selected->geometry(), m_impl->movePressSlide, tolerance);
        const StrokeTargetDecision decision =
            regionStrokeTarget(selected, pressInsideSelected, lockRefusal(selectedId), event->modifiers());
        if (decision.target == StrokeTarget::Refused && !decision.pansWhenRefused) {
            emit annotationEditBlocked(decision.refusal);
            event->accept();
            return;
        }
        // The active layer matters only to a shape that will land on it; the
        // selected shape's own layer was asked above. Refused by either layer,
        // the press pans, as a refused drawing press and a refused move do.
        const QString refusal =
            decision.target == StrokeTarget::NewShape ? activeLayerRefusal() : decision.refusal;
        if (refusal.isEmpty()) {
            beginRegionStroke(event, decision.target);
            event->accept();
            return;
        }
        emit annotationEditBlocked(refusal);
        owner = DragOwner::Pan;
    }

    if (owner == DragOwner::Pan) {
        m_impl->dragOwner = DragOwner::Pan;
        m_impl->dragButton = event->button();
        m_impl->pressPos = event->pos();
        m_impl->lastMousePos = event->pos();
        m_impl->movingId.clear();
        updateCursor();
        event->accept();
        return;
    }

    if (owner == DragOwner::MoveAnnotation) {
        m_impl->dragOwner = DragOwner::MoveAnnotation;
        m_impl->dragButton = event->button();
        m_impl->pressPos = event->pos();
        m_impl->movingId = pressHitId;
        m_impl->moveThresholdCrossed = false;
        if (const core::Annotation* picked = m_impl->annotations->find(pressHitId)) {
            // The whole annotation, not only its geometry: the undo step has to
            // restore the timestamps it was picked up with, and the per-frame
            // preview below restamps modifiedAt the moment it first moves it.
            m_impl->moveOriginal = *picked;
        } else {
            // Cleared rather than left standing. A capture from an earlier drag
            // belongs to a different annotation: Escape would put that one's
            // geometry onto this one, and an undo step would record it.
            m_impl->moveOriginal.reset();
        }
        m_impl->annotations->setSelected(pressHitId);
        updateCursor();
        event->accept();
        update();
        return;
    }

    if (owner == DragOwner::Tool && m_impl->controller) {
        double slideX = 0.0;
        double slideY = 0.0;
        m_impl->controller->screenToSlide(event->pos().x(), event->pos().y(), slideX, slideY);

        if (isNPointTool(m_impl->activeTool)) {
            m_impl->dragOwner = DragOwner::Tool;
            m_impl->dragButton = event->button();
            m_impl->pressPos = event->pos();
            m_impl->movingId.clear();

            const core::PointF cursor{slideX, slideY};
            const double scale = m_impl->controller->viewport().scale();

            if (m_impl->pending.active && m_impl->pending.closed
                && m_impl->pending.vertices.size() >= core::kMinPolygonVertices
                && closesOnFirstVertex(m_impl->pending.vertices.front(), cursor, scale)) {
                commitPendingShape();
                updateCursor();
                event->accept();
                return;
            }

            if (!m_impl->pending.active) {
                m_impl->pending.active = true;
                m_impl->pending.closed = (m_impl->activeTool == AnnotationTool::Polygon);
                m_impl->pending.vertices.clear();
                emit liveTraceChanged(true);
            }
            // A click on top of the previous vertex places nothing: it would
            // describe a zero-length segment, which makes its neighbours share
            // an endpoint and the finished polygon read as self-intersecting,
            // withholding its area. The cursorSlide update below still happens,
            // so the preview is unaffected.
            if (m_impl->pending.vertices.empty()
                || shouldPlaceClickVertex(m_impl->pending.vertices.back(), cursor)) {
                m_impl->pending.vertices.push_back(cursor);
            }
            m_impl->pending.cursorSlide = cursor;
            updateCursor();
            event->accept();
            update();
            return;
        }

        m_impl->dragOwner = DragOwner::Tool;
        m_impl->dragButton = event->button();
        m_impl->pressPos = event->pos();
        m_impl->movingId.clear();
        m_impl->drawing = true;
        m_impl->drawAnchorSlide = core::PointF{slideX, slideY};
        m_impl->drawCurrentSlide = m_impl->drawAnchorSlide;
        m_impl->drawModifiers = event->modifiers();
        updateCursor();
        event->accept();
        update();
        return;
    }

    QOpenGLWidget::mousePressEvent(event);
}

void ViewportWidget::mouseReleaseEvent(QMouseEvent* event)
{
    // Only the button that began the drag may end it. Before tool modes a pan
    // ended on a left release, so a stray middle or right click mid-drag was
    // harmless; without this check, releasing a second button kills a pan whose
    // own button is still held.
    if (m_impl->dragOwner == DragOwner::None || event->button() != m_impl->dragButton) {
        QOpenGLWidget::mouseReleaseEvent(event);
        return;
    }

    if (m_impl->dragOwner == DragOwner::ResizeBox) {
        // A collapsed axis is widened to one screen pixel, exactly as a newly
        // drawn shape's is, so a shape dragged to nothing comes back visible
        // rather than becoming an invisible line. Design spec 6.4.
        //
        // Skipped entirely when something rewrote the geometry mid-drag: the
        // shape on screen is then the undo's, not this gesture's, and widening
        // it would write over what the user just restored.
        if (m_impl->controller && m_impl->boxResizeUntouched()) {
            const std::string id = m_impl->boxResizeOriginal->id();
            if (const core::Annotation* current = m_impl->annotations->find(id)) {
                const double scale = m_impl->controller->viewport().scale();
                const core::RectF currentBox = core::boundingBox(current->geometry());
                const core::RectF widened =
                    withMinimumExtent(currentBox, screenToleranceToSlide(1.0, scale));
                // Only when it actually widens. setGeometry restamps
                // modifiedAt unconditionally, so writing an identical box
                // would rewrite the file for a gesture that changed nothing --
                // the same objection 6.3 raises against setGeometry on Escape.
                // It also matters for a stored INVERTED box, whose rebuilt
                // pair is the normalised one: a silent on-disk change with no
                // undo step behind it.
                if (widened.x != currentBox.x || widened.y != currentBox.y
                    || widened.width != currentBox.width
                    || widened.height != currentBox.height) {
                    if (const auto geometry =
                            core::withBoxReplaced(current->geometry(), widened)) {
                        m_impl->annotations->setGeometry(id, *geometry);
                        // Keep the drag's record of where it left the shape in
                        // step, or recordBoxResize below would see the widening
                        // as an external rewrite and decline to record.
                        m_impl->boxResizeLastApplied = core::boundingBox(*geometry);
                    }
                }
            }
        }
        recordBoxResize();
        m_impl->dragOwner = DragOwner::None;
        m_impl->dragButton = Qt::NoButton;
        updateCursor();
        event->accept();
        update();
        return;
    }

    if (m_impl->dragOwner == DragOwner::MoveVertex) {
        recordVertexDrag();
        m_impl->dragOwner = DragOwner::None;
        m_impl->dragButton = Qt::NoButton;
        updateCursor();
        event->accept();
        update();
        return;
    }

    // Returns before the selection click below: a dab is a click by distance,
    // and would re-select whatever lay under the disc it has just made.
    if (m_impl->dragOwner == DragOwner::RegionStroke) {
        if (m_impl->activeTool == AnnotationTool::Wand && m_impl->wandRequest.has_value()) {
            // A quick click is released before its frame is painted, and
            // committing now would commit nothing. serveWandRequest() does it.
            m_impl->regionStroke.releasePending = true;
            m_impl->dragOwner = DragOwner::None;
            m_impl->dragButton = Qt::NoButton;
            updateCursor();
        } else {
            commitRegionStroke();
        }
        event->accept();
        update();
        return;
    }

    // Scoped to a tool drag: a space-held or middle-button pan released
    // mid-trace must still take the ordinary path below.
    if (m_impl->pending.active && m_impl->dragOwner == DragOwner::Tool) {
        // Releasing does not commit. The shape stays pending so the user can
        // keep tracing or switch to clicking individual vertices.
        m_impl->dragOwner = DragOwner::None;
        m_impl->dragButton = Qt::NoButton;
        updateCursor();
        event->accept();
        update();
        return;
    }

    if (m_impl->dragOwner == DragOwner::Tool && m_impl->drawing) {
        m_impl->drawing = false;

        if (m_impl->controller) {
            double slideX = 0.0;
            double slideY = 0.0;
            m_impl->controller->screenToSlide(event->pos().x(), event->pos().y(), slideX, slideY);
            m_impl->drawCurrentSlide = core::PointF{slideX, slideY};
            // drawModifiers is deliberately NOT refreshed here. Modifiers are
            // read from move events, so the preview was last painted with
            // whatever was held then; taking the release-time state instead
            // would commit a shape the user never saw. Let go of Shift without
            // moving the mouse and this would have painted a circle and stored
            // an ellipse.
        }

        if (m_impl->activeTool == AnnotationTool::Text) {
            // A click on a text edits it; stacking an empty new text on top of
            // it is never what was meant. Tested at the press point, as the
            // new text is placed there: where the user aimed, not where a small
            // slip of the hand let go.
            const std::string target =
                textToolEditTarget(annotationAt(m_impl->pressPos), m_impl->annotations->annotations());
            const core::Annotation* existing = target.empty() ? nullptr : m_impl->annotations->find(target);
            if (existing != nullptr) {
                m_impl->annotations->setSelected(target);
                if (const QString locked = lockRefusal(target); !locked.isEmpty()) {
                    emit annotationEditBlocked(locked);
                } else {
                    openTextEditor(std::get<core::TextGeometry>(existing->geometry()).anchor, target,
                                   QString::fromStdString(existing->properties().label));
                }
            } else {
                openTextEditor(m_impl->drawAnchorSlide, std::string(), QString());
            }
        } else {
            commitDrawDrag();
        }
        update();
    }

    // Spec §6: a press that did not become a shape is a selection click. The
    // decision is releaseSelectsAnnotation, which a test can reach; this does
    // nothing but ask it. Not while words are being typed: that click placed
    // them, and selecting under it would only take the selection elsewhere.
    if (m_impl->controller && !m_impl->textEditorOpen
        && releaseSelectsAnnotation(event->button() == Qt::LeftButton,
                                    m_impl->dragOwner == DragOwner::MoveAnnotation,
                                    m_impl->spaceHeld,
                                    (event->pos() - m_impl->pressPos).manhattanLength(),
                                    kHitToleranceScreenPixels)) {
        const std::string hit = annotationAt(event->pos());
        if (hit.empty()) {
            // Annotations sit on top, so a result is only reached through a
            // miss on every annotation. Either way the annotation selection
            // goes: a result hit takes its place, a miss clears both.
            m_impl->annotations->clearSelection();
            if (m_impl->results != nullptr && m_impl->results->attached()) {
                double slideX = 0.0;
                double slideY = 0.0;
                m_impl->controller->screenToSlide(event->pos().x(), event->pos().y(), slideX, slideY);
                (void)m_impl->results->selectAt(core::PointF{slideX, slideY});
                emit resultsSelectionChanged();
            }
        } else {
            m_impl->annotations->setSelected(hit);
        }
        update();
    }

    // One completed drag, one undo step. The per-frame setGeometry in
    // mouseMoveEvent is live preview, not a sequence of edits -- pushing there
    // would bury the user's real history under hundreds of micro-moves. Escape
    // cancelling a move pushes nothing either: it restores the original itself,
    // so there is no net change to record.
    if (m_impl->dragOwner == DragOwner::MoveAnnotation) {
        pushMoveCommand(m_impl->movingId, m_impl->moveOriginal);
    }
    m_impl->movingId.clear();

    m_impl->dragOwner = DragOwner::None;
    m_impl->dragButton = Qt::NoButton;
    updateCursor();
    event->accept();
}

void ViewportWidget::mouseMoveEvent(QMouseEvent* event)
{
    m_impl->brushCursorPos = event->position();
    setBrushModifiers(event->modifiers());
    m_impl->brushCursorVisible = m_impl->activeTool == AnnotationTool::Brush;
    if (m_impl->brushCursorVisible) {
        update();
    }

    if (m_impl->dragOwner == DragOwner::RegionStroke && m_impl->controller) {
        double slideX = 0.0;
        double slideY = 0.0;
        m_impl->controller->screenToSlide(event->pos().x(), event->pos().y(), slideX, slideY);
        const core::PointF cursor{slideX, slideY};
        if (m_impl->activeTool == AnnotationTool::Brush
            && shouldAppendTrailPoint(m_impl->regionStroke.lastSample, cursor,
                                      m_impl->controller->viewport().scale())) {
            addRegionStamp(core::capsule(m_impl->regionStroke.lastSample, cursor, m_impl->regionStroke.radiusSlide));
            // Moved on even when the stamp was refused, so erasing along an
            // edge resumes where the cursor is.
            m_impl->regionStroke.lastSample = cursor;
        } else if (m_impl->activeTool == AnnotationTool::Wand
                   && (event->pos() - m_impl->lastWandSample).manhattanLength() >= kWandResampleScreenPx) {
            requestWandSample(event->pos());
        }
        event->accept();
    }

    if (m_impl->dragOwner == DragOwner::Pan && m_impl->controller) {
        QPoint delta = event->pos() - m_impl->lastMousePos;
        m_impl->controller->pan(static_cast<double>(delta.x()),
                                static_cast<double>(delta.y()));
        m_impl->lastMousePos = event->pos();
        emit viewportChanged();
        update();
        event->accept();
    }

    if (m_impl->dragOwner == DragOwner::MoveAnnotation && m_impl->controller
        && !m_impl->movingId.empty() && m_impl->moveOriginal.has_value()) {
        double slideX = 0.0;
        double slideY = 0.0;
        m_impl->controller->screenToSlide(event->pos().x(), event->pos().y(), slideX, slideY);

        // Total delta from the press, applied to the geometry captured at the
        // press -- not an increment applied to the previous frame's result.
        // Escape restores that same captured geometry, so the drag and the
        // cancel read one source of truth.
        const double dx = slideX - m_impl->movePressSlide.x;
        const double dy = slideY - m_impl->movePressSlide.y;

        // Nothing moves until the pointer has travelled far enough to mean it:
        // a click meant only to select carries a pixel or two of travel, and
        // acting on that nudges the shape and records a move the user never
        // made. Latched, because once the drag is under way it must track the
        // cursor everywhere -- including back to the press point, which is how
        // a move is abandoned without reaching for Escape.
        if (!m_impl->moveThresholdCrossed) {
            m_impl->moveThresholdCrossed =
                moveExceedsDragThreshold(m_impl->movePressSlide, core::PointF{slideX, slideY},
                                         m_impl->controller->viewport().scale());
        }

        if (m_impl->moveThresholdCrossed
            && m_impl->annotations->find(m_impl->movingId) != nullptr) {
            m_impl->annotations->setGeometry(
                m_impl->movingId, core::translated(m_impl->moveOriginal->geometry(), dx, dy));
        }
        event->accept();
        update();
    }

    // A pending angle's second ray follows the cursor, with its live angle.
    if (m_impl->anglePending && m_impl->controller) {
        double slideX = 0.0;
        double slideY = 0.0;
        m_impl->controller->screenToSlide(event->pos().x(), event->pos().y(), slideX, slideY);
        m_impl->angleCursor = core::PointF{slideX, slideY};
        update();
    }

    if (m_impl->pending.active && m_impl->controller) {
        double slideX = 0.0;
        double slideY = 0.0;
        m_impl->controller->screenToSlide(event->pos().x(), event->pos().y(), slideX, slideY);
        const core::PointF cursor{slideX, slideY};
        m_impl->pending.cursorSlide = cursor;

        // Trailing only while the button is down: with it up, the move only
        // drives the rubber band.
        if (m_impl->dragOwner == DragOwner::Tool && !m_impl->pending.vertices.empty()) {
            const double scale = m_impl->controller->viewport().scale();
            if (shouldAppendTrailPoint(m_impl->pending.vertices.back(), cursor, scale)) {
                m_impl->pending.vertices.push_back(cursor);
            }
        }
        event->accept();
        update();
    }

    if (m_impl->dragOwner == DragOwner::ResizeBox && m_impl->resizingHandle.has_value()
        && m_impl->boxResizeOriginal.has_value() && m_impl->controller) {
        const std::string id = m_impl->boxResizeOriginal->id();
        if (const core::Annotation* current = m_impl->annotations->find(id)) {
            const core::RectF nowBox = core::boundingBox(current->geometry());
            // Something else rewrote the geometry since the last frame -- an
            // undo during a held drag is the reachable case. Carrying on would
            // resize from a box the user is no longer looking at.
            if (nowBox.x != m_impl->boxResizeLastApplied.x
                || nowBox.y != m_impl->boxResizeLastApplied.y
                || nowBox.width != m_impl->boxResizeLastApplied.width
                || nowBox.height != m_impl->boxResizeLastApplied.height) {
                m_impl->dragOwner = DragOwner::None;
                m_impl->dragButton = Qt::NoButton;
                m_impl->resizingHandle.reset();
                m_impl->boxResizeOriginal.reset();
                updateCursor();
                event->accept();
                update();
                return;
            }

            double slideX = 0.0;
            double slideY = 0.0;
            m_impl->controller->screenToSlide(event->pos().x(), event->pos().y(), slideX, slideY);
            // Resize the ANCHOR box, not the current one: every frame
            // transforms a pristine original rather than the previous frame's
            // output, the rule 5.2 of the geometry-widening spec sets.
            //
            // Dragged BY the press delta, not moved TO the cursor. The press
            // may land anywhere within nearestBoxHandle's tolerance of the
            // handle, so withBoxHandleAt with the raw cursor would snap the
            // edge across that offset on the first mouse-move -- see
            // core::withBoxHandleDragged. The vertex drag below has always
            // done this; box resize did not until 2026-10-18.
            const core::RectF resized = core::withBoxHandleDragged(
                m_impl->boxResizeAnchorBox, *m_impl->resizingHandle, m_impl->movePressSlide,
                core::PointF{slideX, slideY});
            if (const auto geometry = core::withBoxReplaced(current->geometry(), resized)) {
                m_impl->annotations->setGeometry(id, *geometry);
                m_impl->boxResizeLastApplied = core::boundingBox(*geometry);
                event->accept();
                update();
            }
        }
    }

    if (m_impl->dragOwner == DragOwner::MoveVertex && m_impl->draggingVertex.has_value()
        && m_impl->controller) {
        if (const core::PolygonGeometry* editing = m_impl->vertexEditPolygon()) {
            double slideX = 0.0;
            double slideY = 0.0;
            m_impl->controller->screenToSlide(event->pos().x(), event->pos().y(), slideX, slideY);
            // A DELTA from the press, applied to the vertex as it was picked
            // up -- not the cursor position outright. The press may land up to
            // kHitToleranceScreenPixels from the vertex it grabbed, so setting
            // the vertex to the cursor would teleport it by that offset on the
            // first mouse-move: invisible on screen at one pixel of travel,
            // but tens of microns of slide at low zoom, recorded and autosaved.
            // Measuring from the press also means every frame transforms a
            // pristine anchor rather than the previous frame's output, which is
            // the rule §5.2 of the geometry-widening spec sets for the move
            // drag.
            // Something else rewrote the geometry since the last frame -- an
            // undo during a held drag is the reachable case, and it shifts
            // every index after the one it changed. Carrying on would drag a
            // vertex the user never grabbed and record that as their edit.
            const std::size_t index = *m_impl->draggingVertex;
            if (index >= editing->vertices.size()
                || editing->vertices[index].x != m_impl->vertexDragLastApplied.x
                || editing->vertices[index].y != m_impl->vertexDragLastApplied.y) {
                m_impl->dragOwner = DragOwner::None;
                m_impl->dragButton = Qt::NoButton;
                m_impl->draggingVertex.reset();
                m_impl->vertexDragOriginal.reset();
                updateCursor();
                event->accept();
                update();
                return;
            }

            const core::PointF anchor = m_impl->vertexDragAnchor;
            const core::PointF moved{anchor.x + (slideX - m_impl->movePressSlide.x),
                                     anchor.y + (slideY - m_impl->movePressSlide.y)};
            m_impl->annotations->setGeometry(
                m_impl->vertexEditId,
                core::withVertexMoved(*editing, index, moved));
            m_impl->vertexDragLastApplied = moved;
            event->accept();
            update();
        }
    }

    if (m_impl->dragOwner == DragOwner::Tool && m_impl->drawing && m_impl->controller) {
        double slideX = 0.0;
        double slideY = 0.0;
        m_impl->controller->screenToSlide(event->pos().x(), event->pos().y(), slideX, slideY);
        m_impl->drawCurrentSlide = core::PointF{slideX, slideY};
        m_impl->drawModifiers = event->modifiers();
        event->accept();
        update();
    }

    if (m_impl->controller) {
        double slideX = 0.0;
        double slideY = 0.0;
        m_impl->controller->screenToSlide(
            static_cast<double>(event->pos().x()),
            static_cast<double>(event->pos().y()),
            slideX, slideY);
        emit cursorMoved(slideX, slideY);
    }

    if (!event->isAccepted()) {
        QOpenGLWidget::mouseMoveEvent(event);
    }
}

void ViewportWidget::wheelEvent(QWheelEvent* event)
{
    if (!m_impl->controller) {
        QOpenGLWidget::wheelEvent(event);
        return;
    }

    // Ahead of the zoom, which it replaces for these two tools.
    if (wheelAdjustsRegionTool(m_impl->activeTool, event->modifiers())) {
        const int notches = static_cast<int>(std::lround(event->angleDelta().y() / 120.0));
        if (notches != 0) {
            if (m_impl->activeTool == AnnotationTool::Brush) {
                m_impl->brushDiameterPx = steppedBrushDiameter(m_impl->brushDiameterPx, notches);
                emit brushDiameterChanged(m_impl->brushDiameterPx);
            } else {
                m_impl->wandTolerance = steppedWandTolerance(m_impl->wandTolerance, notches);
                emit wandToleranceChanged(m_impl->wandTolerance);
            }
        }
        event->accept();
        update();
        return;
    }

    double angleDelta = event->angleDelta().y();
    if (std::abs(angleDelta) < 1.0) {
        event->accept();
        return;
    }

    // Record viewport state before zoom for smooth visual transition
    if (m_impl->glInitialized && m_impl->slideOpen) {
        m_impl->activateSnapshot();
    }

    double steps = angleDelta / 120.0;
    double factor = std::pow(kWheelZoomFactor, steps);

    auto pos = event->position();
    m_impl->controller->zoomToPoint(pos.x(), pos.y(), factor);
    emit viewportChanged();
    update();
    event->accept();
}

void ViewportWidget::mouseDoubleClickEvent(QMouseEvent* event)
{
    if (event->button() != Qt::LeftButton) {
        QOpenGLWidget::mouseDoubleClickEvent(event);
        return;
    }

    // A pending trace takes the gesture: double-click closes it. The two never
    // contend, because entering vertex editing applies only to a COMMITTED
    // annotation and pending.active is true only while a trace is unfinished.
    // Design spec 2.2.
    if (m_impl->pending.active) {
        // Qt sends MouseButtonDblClick in place of the second press, not in
        // addition to it -- QWidget's default implementation forwards it to
        // mousePressEvent for exactly that reason. This override does not
        // forward, so the pair has appended exactly one vertex, placed by its
        // first click, and that vertex is the one the user double-clicked to
        // position. Removing it would drop a real point and, on a triangle,
        // take the shape below kMinPolygonVertices so it was discarded in
        // silence.
        commitPendingShape();
        updateCursor();
        event->accept();
        return;
    }

    // Entering is declined silently for a shape with no vertices to edit, and
    // on a slide whose annotations are not editable -- the same gate that
    // blocks a move drag. Offering an edit that would then be refused is worse
    // than not offering it. Design spec 2.
    // Only under the Pan (select) tool, exactly as the whole-shape move drag
    // is: resolveDragOwner hands a left press to the active drawing tool, so a
    // mode entered under Rectangle would then intercept the very presses meant
    // to draw with it -- a press near the edited outline would insert a vertex
    // into an existing trace instead of starting a rectangle, and autosave it.
    if (m_impl->activeTool != AnnotationTool::Pan || !m_impl->annotationsEditable()
        || m_impl->controller == nullptr) {
        QOpenGLWidget::mouseDoubleClickEvent(event);
        return;
    }

    const std::string hit = annotationAt(event->pos());
    if (hit.empty()) {
        QOpenGLWidget::mouseDoubleClickEvent(event);
        return;
    }
    // On a locked layer neither the words nor the vertices may be edited: the
    // double-click selects, and says why it goes no further.
    if (const QString locked = lockRefusal(hit); !locked.isEmpty()) {
        m_impl->annotations->setSelected(hit);
        emit annotationEditBlocked(locked);
        event->accept();
        return;
    }
    const core::Annotation* annotation = m_impl->annotations->find(hit);
    if (annotation != nullptr) {
        if (const auto* text = std::get_if<core::TextGeometry>(&annotation->geometry())) {
            // A text's words are its whole content, so double-clicking one
            // edits them, as double-clicking a trace edits its vertices.
            m_impl->annotations->setSelected(hit);
            openTextEditor(text->anchor, hit, QString::fromStdString(annotation->properties().label));
            event->accept();
            return;
        }
    }
    if (annotation == nullptr
        || std::get_if<core::PolygonGeometry>(&annotation->geometry()) == nullptr) {
        QOpenGLWidget::mouseDoubleClickEvent(event);
        return;
    }

    m_impl->annotations->setSelected(hit);
    m_impl->vertexEditId = hit;
    updateCursor();
    event->accept();
    update();
}

void ViewportWidget::keyPressEvent(QKeyEvent* event)
{
    // Alt and Ctrl make the brush circle dashed. Not consumed.
    setBrushModifiers(modifiersAfterKey(event->modifiers(), event->key(), /*pressed=*/true));

    // Auto-repeat would otherwise re-enter pan mode on every repeat.
    if (event->key() == Qt::Key_Space && !event->isAutoRepeat()) {
        m_impl->spaceHeld = true;
        updateCursor();
        event->accept();
        return;
    }

    if (m_impl->pending.active
        && (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter)) {
        commitPendingShape();
        event->accept();
        return;
    }

    if (m_impl->pending.active && event->key() == Qt::Key_Backspace) {
        removeLastPendingVertex();
        event->accept();
        return;
    }

    // Ignored during a stroke, as Undo is: the selected shape may be the one
    // being brushed, and its delete would record the half-made edit as the
    // state to come back to.
    if (event->key() == Qt::Key_Delete && m_impl->regionStroke.active) {
        event->accept();
        return;
    }

    if (event->key() == Qt::Key_Delete && !m_impl->annotations->selectedId().empty()) {
        if (!m_impl->annotationsEditable()) {
            emit annotationEditBlocked(readOnlyEditMessage());
            event->accept();
            return;
        }
        // Captured before the remove: afterwards there is nothing left to copy.
        const std::string doomedId = m_impl->annotations->selectedId();
        deleteAnnotation(doomedId);
        event->accept();
        update();
        return;
    }

    if (event->key() == Qt::Key_Escape) {
        bool cancelled = false;

        if (m_impl->regionStroke.active) {
            cancelRegionStroke();
            cancelled = true;
        } else if (m_impl->pending.active || m_impl->anglePending) {
            discardPendingShape();
            endToolDrag();
            cancelled = true;
        } else if (m_impl->drawing) {
            m_impl->drawing = false;
            m_impl->dragOwner = DragOwner::None;
            m_impl->dragButton = Qt::NoButton;
            cancelled = true;
        } else if (m_impl->dragOwner == DragOwner::ResizeBox
                   && m_impl->boxResizeOriginal.has_value()) {
            // restore(), not setGeometry(): the whole annotation goes back,
            // metadata included. setGeometry restamps modifiedAt, which would
            // leave the file saying the mark was last touched by a gesture
            // whose entire purpose was to change nothing.
            m_impl->annotations->restore(*m_impl->boxResizeOriginal);
            m_impl->dragOwner = DragOwner::None;
            m_impl->dragButton = Qt::NoButton;
            m_impl->resizingHandle.reset();
            m_impl->boxResizeOriginal.reset();
            cancelled = true;
        } else if (m_impl->dragOwner == DragOwner::MoveVertex
                   && m_impl->vertexDragOriginal.has_value()) {
            // restore(), not setGeometry(): the whole annotation goes back,
            // metadata included. setGeometry restamps modifiedAt, which would
            // leave the file saying the mark was last touched by a gesture
            // whose entire purpose was to change nothing -- and the autosave
            // that follows would write exactly that.
            m_impl->annotations->restore(*m_impl->vertexDragOriginal);
            m_impl->annotations->noteEditCompleted(m_impl->vertexDragOriginal->id());
            m_impl->dragOwner = DragOwner::None;
            m_impl->dragButton = Qt::NoButton;
            m_impl->draggingVertex.reset();
            m_impl->vertexDragOriginal.reset();
            cancelled = true;
        } else if (!m_impl->vertexEditId.empty()) {
            // No drag live: Escape leaves the mode itself.
            endVertexEditing();
            cancelled = true;
        } else if (m_impl->dragOwner == DragOwner::MoveAnnotation && !m_impl->movingId.empty()) {
            // Put the annotation back where it was picked up. Without this the
            // shape keeps following the cursor with no way to recover its
            // original position; Ctrl+Z cannot serve instead, because a
            // cancelled move is never recorded as a step.
            //
            // Only if it actually moved: a shape that never left its place
            // needs nothing put back, and touching the model would mark the
            // slide dirty for an edit that did not happen.
            //
            // restore(), not setGeometry(): the whole annotation goes back,
            // metadata included. setGeometry restamps modifiedAt, which would
            // leave the slide's file saying the mark was last touched at the
            // moment of a gesture whose entire purpose is to change nothing --
            // and the autosave that follows would write exactly that. The undo
            // path carries whole before/after states for the same reason.
            if (m_impl->moveThresholdCrossed && m_impl->moveOriginal.has_value()) {
                m_impl->annotations->restore(*m_impl->moveOriginal);
            }
            m_impl->movingId.clear();
            m_impl->dragOwner = DragOwner::None;
            m_impl->dragButton = Qt::NoButton;
            cancelled = true;
        } else if (m_impl->activeTool != AnnotationTool::Pan) {
            setActiveTool(AnnotationTool::Pan);
            cancelled = true;
        }

        // A selected processing result is dropped by Escape whatever else it
        // cancelled: it is never part of an edit in flight, so there is no
        // ordering to respect.
        if (m_impl->results != nullptr && m_impl->results->selectedId()) {
            m_impl->results->clearSelection();
            update();
            emit resultsSelectionChanged();
            cancelled = true;
        }

        if (!cancelled) {
            // Nothing to cancel. Escape belongs to whatever else wants it rather
            // than being swallowed by a viewport with nothing in flight.
            QOpenGLWidget::keyPressEvent(event);
            return;
        }

        updateCursor();
        event->accept();
        update();
        return;
    }

    if (!m_impl->controller) {
        QOpenGLWidget::keyPressEvent(event);
        return;
    }

    bool handled = true;

    switch (event->key()) {
    case Qt::Key_Left:
        m_impl->controller->pan(kPanPixels, 0.0);
        break;
    case Qt::Key_Right:
        m_impl->controller->pan(-kPanPixels, 0.0);
        break;
    case Qt::Key_Up:
        m_impl->controller->pan(0.0, kPanPixels);
        break;
    case Qt::Key_Down:
        m_impl->controller->pan(0.0, -kPanPixels);
        break;
    case Qt::Key_Plus:
    case Qt::Key_Equal:
        zoomIn();
        return; // zoomIn already emits and updates
    case Qt::Key_Minus:
        zoomOut();
        return; // zoomOut already emits and updates
    default:
        handled = false;
        break;
    }

    if (handled) {
        emit viewportChanged();
        update();
        event->accept();
    } else {
        QOpenGLWidget::keyPressEvent(event);
    }
}

void ViewportWidget::keyReleaseEvent(QKeyEvent* event)
{
    setBrushModifiers(modifiersAfterKey(event->modifiers(), event->key(), /*pressed=*/false));
    if (event->key() == Qt::Key_Space && !event->isAutoRepeat()) {
        m_impl->spaceHeld = false;
        updateCursor();
        event->accept();
        return;
    }
    QOpenGLWidget::keyReleaseEvent(event);
}

void ViewportWidget::focusOutEvent(QFocusEvent* event)
{
    // keyReleaseEvent never arrives if focus leaves while Space is down, which
    // would leave the widget believing Space is held forever -- left-drag would
    // keep panning even under a drawing tool.
    m_impl->spaceHeld = false;
    // Nor would the release of Alt in an Alt+Tab, which would leave the brush
    // circle dashed. A key still held is read again from the next pointer move.
    setBrushModifiers(Qt::NoModifier);
    // A move drag abandoned by focus loss has already written its moved
    // geometry into the model through the per-frame preview, and the eventual
    // release takes mouseReleaseEvent's dragOwner == None early return -- so
    // this is the last chance to record it. Without this the annotation stays
    // where the drag left it with no undo step, and Ctrl+Z silently undoes an
    // unrelated earlier operation instead. Alt-tabbing mid-drag is enough to
    // reach it, as is the autosave's own save-failure dialog stealing focus.
    if (m_impl->dragOwner == DragOwner::MoveAnnotation) {
        pushMoveCommand(m_impl->movingId, m_impl->moveOriginal);
    }
    // A rectangle or ellipse drag abandoned by focus loss is recorded for the
    // same reason, and this is the only chance to: the teardown below clears
    // dragOwner, and mouseReleaseEvent's first guard then swallows the release
    // whole -- so without this the shape, the selection change and any message
    // all vanish without a word. The user dragged something out and watched it
    // preview; an unwanted shape is one Ctrl+Z away, a lost one is gone.
    //
    // Reachable by Alt-tabbing mid-drag, by the autosave's save-failure dialog
    // stealing focus -- and, since Alt became the draw-from-centre modifier,
    // possibly by releasing Alt before the mouse button, because Qt gives the
    // menu bar focus on a lone Alt. See group Y check Y18 in the ellipse spec.
    //
    // commitDrawDrag applies the same minimum-size guard as an ordinary
    // release, so focus lost during an accidental twitch still creates nothing.
    if (m_impl->dragOwner == DragOwner::Tool && m_impl->drawing) {
        commitDrawDrag();
    }
    // A stroke is kept for the same reason, and here Alt is no rarity: it is
    // the erase modifier, and letting go of it before the button is enough.
    finishRegionStroke();
    // A vertex drag abandoned by focus loss has already written every
    // intermediate position into the model through the per-frame update, so
    // the edit is committed, modifiedAt is restamped and autosave will write
    // it. This is the last chance to record the step: the teardown below
    // clears dragOwner and the eventual release takes mouseReleaseEvent's
    // early return. Without this the vertex stays where the drag left it with
    // no undo step, and Ctrl+Z silently undoes an unrelated earlier operation
    // -- the same harm the MoveAnnotation case above exists to prevent.
    if (m_impl->dragOwner == DragOwner::MoveVertex) {
        recordVertexDrag();
    }
    // A resize abandoned by focus loss has already written the resized box
    // into the model frame by frame, so this is the last chance to record the
    // step: the teardown below clears dragOwner and the eventual release takes
    // mouseReleaseEvent's early return.
    if (m_impl->dragOwner == DragOwner::ResizeBox) {
        recordBoxResize();
    }
    m_impl->draggingVertex.reset();
    m_impl->vertexDragOriginal.reset();
    m_impl->resizingHandle.reset();
    m_impl->boxResizeOriginal.reset();
    // Likewise the release of an in-flight drag: left set, dragOwner makes
    // mousePressEvent's early return swallow every later press.
    m_impl->dragOwner = DragOwner::None;
    m_impl->dragButton = Qt::NoButton;
    m_impl->drawing = false;
    // The pending shape is deliberately NOT discarded here. `drawing` is,
    // because a drag whose release went to another window is unrecoverable; a
    // pending polygon holds no button and is not in that position. Alt-tabbing
    // to check a report mid-trace and coming back to an empty canvas would
    // destroy minutes of careful work for no reason.
    m_impl->movingId.clear();
    updateCursor();
    update();
    QOpenGLWidget::focusOutEvent(event);
}

void ViewportWidget::enterEvent(QEnterEvent* event)
{
    m_impl->brushCursorPos = event->position();
    setBrushModifiers(event->modifiers());
    m_impl->brushCursorVisible = m_impl->activeTool == AnnotationTool::Brush;
    if (m_impl->brushCursorVisible) {
        update();
    }
    QOpenGLWidget::enterEvent(event);
}

void ViewportWidget::leaveEvent(QEvent* event)
{
    if (m_impl->brushCursorVisible) {
        m_impl->brushCursorVisible = false;
        update();
    }
    QOpenGLWidget::leaveEvent(event);
}

} // namespace slideio::viewer::ui
