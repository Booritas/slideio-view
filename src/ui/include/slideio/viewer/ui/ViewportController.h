#pragma once

#include "slideio/viewer/core/CoordinateSystem.h"
#include "slideio/viewer/core/ITileCache.h"
#include "slideio/viewer/core/TileKey.h"
#include "slideio/viewer/core/TilePyramid.h"
#include "slideio/viewer/core/Types.h"
#include "slideio/viewer/core/Viewport.h"
#include "slideio/viewer/infra/Prefetcher.h"
#include "slideio/viewer/infra/TileLoadScheduler.h"

#include <functional>
#include <memory>
#include <vector>

namespace slideio::viewer::ui
{

class ViewportController
{
public:
    ViewportController(std::shared_ptr<core::TilePyramid> pyramid,
                       std::shared_ptr<core::ITileCache> cache,
                       std::shared_ptr<infra::TileLoadScheduler> scheduler);
    ~ViewportController();

    ViewportController(const ViewportController&) = delete;
    ViewportController& operator=(const ViewportController&) = delete;

    void setSlide(const core::SlideInfo& info, const core::TilePyramid& pyramid);
    void setScheduler(std::shared_ptr<infra::TileLoadScheduler> scheduler);

    void resize(int w, int h);

    void pan(double dx, double dy);

    void zoomToPoint(double sx, double sy, double factor);

    void fitToSlide();

    /// Centres the view on (centerX, centerY) in level-0 slide coordinates at
    /// `scale`, clamped to the limits zoomToPoint enforces. Puts a reopened
    /// scene back where the user was looking.
    void setView(double centerX, double centerY, double scale);

    /// Centres the view on `target` and zooms so it fits with `marginFraction`
    /// of the screen free on each side.
    void showRect(const core::RectF& target, double marginFraction);

    void setActualPixels();

    const core::Viewport& viewport() const;

    std::vector<core::TileKey> visibleTileKeys() const;

    /// Keys for which `isReady` is false are not requested by
    /// requestVisibleTiles(); their ready finer stand-ins
    /// (core::readyStandIns) are requested in their place. Unset means every
    /// key is requested.
    void setTileReadyPredicate(std::function<bool(const core::TileKey&)> isReady);

    void requestVisibleTiles();

    void screenToSlide(double sx, double sy, double& slideX, double& slideY) const;

    int slideWidth() const;
    int slideHeight() const;
    double baseMagnification() const;

    void setZT(int zIndex, int tFrame);
    int currentZIndex() const;
    int currentTFrame() const;

    void setColorMode(core::ColorMode mode);
    core::ColorMode colorMode() const;

private:
    std::shared_ptr<core::TilePyramid> m_pyramid;
    std::shared_ptr<core::ITileCache> m_cache;
    std::shared_ptr<infra::TileLoadScheduler> m_scheduler;
    core::Viewport m_viewport;
    std::unique_ptr<core::CoordinateSystem> m_coordSystem;
    int m_slideWidth;
    int m_slideHeight;
    double m_baseMagnification;
    int m_zIndex = 0;
    int m_tFrame = 0;
    core::ColorMode m_colorMode = core::ColorMode::Raw;
    std::function<bool(const core::TileKey&)> m_isTileReady;
};

} // namespace slideio::viewer::ui
