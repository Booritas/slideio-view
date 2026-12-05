#pragma once

#include "slideio/viewer/app/ResultsOverlayService.h"
#include "slideio/viewer/core/ResultsSource.h"

#include <cstdint>
#include <optional>
#include <string>

namespace slideio::viewer::ui
{

/// The Results tab's words, kept out of the widget so a suite can read them.
/// Every function returns UTF-8 and reads no locale.

/// `n` with its thousands separated by a space: "12 345", "-1 000".
[[nodiscard]] std::string groupedCount(int64_t n);

/// A layer over the draw budget whose overview map is drawn:
/// "12 345 in view — overview; zoom in for outlines".
[[nodiscard]] std::string inViewText(int64_t n);

/// A layer over the draw budget whose overview map is still being built:
/// "building overview… 43 %". The percentage is floor(fraction × 100), clamped
/// to [0, 100], so it reads 100 % only once the scan is done.
[[nodiscard]] std::string buildingText(double fraction);

/// A layer over the draw budget in view with no overview scan queued -- it was
/// within budget when attached or last reloaded: "too many to outline — Reload
/// to build the overview".
[[nodiscard]] std::string tooManyToOutlineText();

/// One line of the selected result's details: "area  41.0 px²", with
/// " (<stage>)" appended for a measurement another stage asserted. Values of
/// magnitude 1 or more (and 0) show one decimal; smaller ones three
/// significant digits.
[[nodiscard]] std::string measurementLine(const core::ResultMeasurement& measurement);

/// The layer's stage-state badge: "stale" or "failed", else "".
[[nodiscard]] std::string stageStateBadge(const std::string& stageState);

/// A layer whose stage is running: "updating… 12 800 objects written" when the
/// journal said how many, else "updating…".
[[nodiscard]] std::string updatingText(std::optional<int64_t> written);

/// The live-refresh state in words: "" when off, the badge "live" while
/// watching, "Live updates off: <reason>. Use Reload." once the watch is gone.
[[nodiscard]] std::string liveStatusText(app::ResultsOverlayService::LiveState state, const std::string& reason);

} // namespace slideio::viewer::ui
