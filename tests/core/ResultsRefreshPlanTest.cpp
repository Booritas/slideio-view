#include <catch2/catch_test_macros.hpp>

#include "slideio/viewer/core/ResultsRefreshPlan.h"

#include <string>
#include <vector>

using namespace slideio::viewer::core;

namespace
{

ResultLayerInfo layer(const std::string& name, int64_t count, std::vector<ResultClassInfo> classes = {},
                      int64_t unclassified = 0, const std::string& state = {})
{
    ResultLayerInfo l;
    l.name = name;
    l.objectCount = count;
    l.classes = std::move(classes);
    l.unclassifiedCount = unclassified;
    l.stageState = state;
    return l;
}

using Layers = std::vector<ResultLayerInfo>;
using Strings = std::vector<std::string>;

} // namespace

TEST_CASE("UnchangedLayerCarriesWithOldIndex")
{
    const Layers oldL{layer("tissue", 3), layer("nuclei", 10)};
    const Layers newL{layer("nuclei", 10), layer("tissue", 3)};
    const auto steps = planResultsRefresh(oldL, newL, {}, {false, false});
    REQUIRE(steps.size() == 2);
    CHECK(steps[0].carry);
    CHECK(steps[0].carryFrom == 1);
    CHECK(steps[1].carry);
    CHECK(steps[1].carryFrom == 0);
}

TEST_CASE("ForcedLayerRefreshes")
{
    const Layers l{layer("nuclei", 10)};
    const auto steps = planResultsRefresh(l, l, Strings{"nuclei"}, {false});
    REQUIRE(steps.size() == 1);
    CHECK_FALSE(steps[0].carry);
    CHECK(steps[0].carryFrom == -1);
}

TEST_CASE("ChangedCountRefreshes")
{
    const auto steps = planResultsRefresh({layer("a", 1)}, {layer("a", 2)}, {}, {false});
    CHECK_FALSE(steps[0].carry);
    const auto unclassified = planResultsRefresh({layer("a", 1, {}, 0)}, {layer("a", 1, {}, 1)}, {}, {false});
    CHECK_FALSE(unclassified[0].carry);
}

TEST_CASE("ChangedClassCountRefreshes")
{
    const auto steps = planResultsRefresh({layer("a", 5, {{"x", 5}})}, {layer("a", 5, {{"x", 4}})}, {}, {false});
    CHECK_FALSE(steps[0].carry);
    const auto names = planResultsRefresh({layer("a", 5, {{"x", 5}})}, {layer("a", 5, {{"y", 5}})}, {}, {false});
    CHECK_FALSE(names[0].carry);
    const auto order = planResultsRefresh({layer("a", 5, {{"x", 3}, {"y", 2}})},
                                          {layer("a", 5, {{"y", 2}, {"x", 3}})}, {}, {false});
    CHECK_FALSE(order[0].carry);
}

TEST_CASE("UnfinishedScanRefreshes")
{
    const Layers l{layer("a", 1)};
    const auto steps = planResultsRefresh(l, l, {}, {true});
    CHECK_FALSE(steps[0].carry);
}

TEST_CASE("NewNameRefreshes")
{
    const auto steps = planResultsRefresh({layer("a", 1)}, {layer("b", 1)}, {}, {false});
    REQUIRE(steps.size() == 1);
    CHECK_FALSE(steps[0].carry);
    CHECK(steps[0].carryFrom == -1);
}

TEST_CASE("VanishedNameIsAbsent")
{
    const auto steps = planResultsRefresh({layer("a", 1), layer("b", 1)}, {layer("b", 1)}, {}, {false, false});
    REQUIRE(steps.size() == 1);
    CHECK(steps[0].carry);
    CHECK(steps[0].carryFrom == 1);
}

TEST_CASE("StageStateAloneStillCarries")
{
    const auto steps = planResultsRefresh({layer("a", 1, {}, 0, "")}, {layer("a", 1, {}, 0, "stale")}, {}, {false});
    CHECK(steps[0].carry);
    CHECK(steps[0].carryFrom == 0);
}

TEST_CASE("ListChangedOnNewName")
{
    CHECK(resultLayerListChanged({layer("a", 1)}, {layer("a", 1), layer("b", 1)}));
    CHECK(resultLayerListChanged({layer("a", 1)}, {layer("b", 1)}));
}

TEST_CASE("ListChangedOnClassChange")
{
    CHECK(resultLayerListChanged({layer("a", 5, {{"x", 5}})}, {layer("a", 5, {{"x", 4}})}));
    CHECK(resultLayerListChanged({layer("a", 5, {{"x", 5}})}, {layer("a", 5, {{"y", 5}})}));
}

TEST_CASE("ListUnchangedOnCountOnly")
{
    CHECK_FALSE(resultLayerListChanged({layer("a", 5, {{"x", 5}})}, {layer("a", 5, {{"x", 5}})}));
    CHECK_FALSE(resultLayerListChanged({layer("a", 5)}, {layer("a", 9, {}, 2, "stale")}));
}

TEST_CASE("RowsChangedOnCountUnclassifiedOrStageState")
{
    CHECK(resultLayerRowsChanged({layer("a", 5)}, {layer("a", 9)}));
    CHECK(resultLayerRowsChanged({layer("a", 5, {}, 1)}, {layer("a", 5, {}, 2)}));
    CHECK(resultLayerRowsChanged({layer("a", 5)}, {layer("a", 5, {}, 0, "stale")}));
    CHECK(resultLayerRowsChanged({layer("a", 5, {}, 0, "running")}, {layer("a", 5, {}, 0, "failed")}));
}

TEST_CASE("RowsChangedWhenListChanged")
{
    CHECK(resultLayerRowsChanged({layer("a", 1)}, {layer("b", 1)}));
    CHECK(resultLayerRowsChanged({layer("a", 5, {{"x", 5}})}, {layer("a", 5, {{"x", 4}})}));
}

TEST_CASE("RowsUnchangedWhenEveryShownFieldIsEqual")
{
    CHECK_FALSE(resultLayerRowsChanged({layer("a", 5, {{"x", 5}}, 1, "stale")},
                                       {layer("a", 5, {{"x", 5}}, 1, "stale")}));
}
