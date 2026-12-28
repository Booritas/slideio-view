#include <catch2/catch_test_macros.hpp>

#include "slideio/viewer/app/AnnotationModel.h"
#include "slideio/viewer/app/AnnotationRetagCommand.h"
#include "slideio/viewer/app/UndoRedoStack.h"
#include "slideio/viewer/core/AnnotationLayer.h"

#include <QObject>

#include <chrono>
#include <string>
#include <vector>

using namespace slideio::viewer;

namespace
{

core::AnnotationGeometry rect(double x0, double y0, double x1, double y1)
{
    return core::RectangleGeometry{core::PointF{x0, y0}, core::PointF{x1, y1}};
}

std::string addRect(app::AnnotationModel& model, double x0, double y0, double x1, double y1)
{
    return model.add(rect(x0, y0, x1, y1));
}

/// A 10x10 annotation at `x0` carrying `stamp` as both of its timestamps, built
/// through the restoring constructor so the metadata is exactly as given.
core::Annotation annotationStamped(std::string id, double x0,
                                   std::chrono::system_clock::time_point stamp)
{
    core::AnnotationMetadata metadata;
    metadata.author = "tester";
    metadata.createdAt = stamp;
    metadata.modifiedAt = stamp;
    return core::Annotation{std::move(id), rect(x0, 0.0, x0 + 10.0, 10.0),
                            core::AnnotationProperties{}, metadata};
}

} // namespace

TEST_CASE("add stores an annotation and returns a non-empty id", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    const std::string id = addRect(model, 0.0, 0.0, 10.0, 10.0);

    REQUIRE_FALSE(id.empty());
    REQUIRE(model.annotations().size() == 1);
    REQUIRE(model.annotations().front().id() == id);
}

TEST_CASE("every added annotation gets a distinct id", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    const std::string a = addRect(model, 0.0, 0.0, 10.0, 10.0);
    const std::string b = addRect(model, 0.0, 0.0, 10.0, 10.0);
    const std::string c = addRect(model, 0.0, 0.0, 10.0, 10.0);

    REQUIRE(a != b);
    REQUIRE(b != c);
    REQUIRE(a != c);
}

TEST_CASE("add emits annotationAdded with the new id", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    std::vector<std::string> seen;
    QObject::connect(&model, &app::AnnotationModel::annotationAdded,
                     [&seen](const std::string& id) { seen.push_back(id); });

    const std::string id = addRect(model, 0.0, 0.0, 10.0, 10.0);

    REQUIRE(seen.size() == 1);
    REQUIRE(seen.front() == id);
}

TEST_CASE("add with a label emits once, already carrying the label", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    std::vector<std::string> labelsSeen;
    int changes = 0;
    QObject::connect(&model, &app::AnnotationModel::annotationAdded, [&](const std::string& id) {
        labelsSeen.push_back(model.find(id)->properties().label);
    });
    QObject::connect(&model, &app::AnnotationModel::annotationChanged,
                     [&changes](const std::string&) { ++changes; });

    const std::string id = model.add(core::TextGeometry{core::PointF{5.0, 7.0}}, "Margin involved");

    REQUIRE(labelsSeen == std::vector<std::string>{"Margin involved"});
    CHECK(changes == 0);
    CHECK(model.find(id)->properties().label == "Margin involved");
}

TEST_CASE("remove deletes the annotation and emits annotationRemoved",
          "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    const std::string id = addRect(model, 0.0, 0.0, 10.0, 10.0);

    std::vector<std::string> seen;
    QObject::connect(&model, &app::AnnotationModel::annotationRemoved,
                     [&seen](const std::string& removed) { seen.push_back(removed); });

    REQUIRE(model.remove(id));
    REQUIRE(model.annotations().empty());
    REQUIRE(seen.size() == 1);
    REQUIRE(seen.front() == id);
}

TEST_CASE("remove reports false for an unknown id", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    REQUIRE_FALSE(model.remove("not-a-real-id"));
}

TEST_CASE("setGeometry updates the shape and emits annotationGeometryChanged",
          "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    const std::string id = addRect(model, 0.0, 0.0, 10.0, 10.0);

    int geometryChanges = 0;
    int generalChanges = 0;
    QObject::connect(&model, &app::AnnotationModel::annotationGeometryChanged,
                     [&geometryChanges](const std::string&) { ++geometryChanges; });
    QObject::connect(&model, &app::AnnotationModel::annotationChanged,
                     [&generalChanges](const std::string&) { ++generalChanges; });

    REQUIRE(model.setGeometry(id, rect(5.0, 5.0, 25.0, 25.0)));
    REQUIRE(geometryChanges == 1);
    // The point of the split: a move-drag emits one of these per mouse move,
    // and AnnotationListPanel rebuilds its whole tree on annotationChanged. A
    // geometry change cannot alter a label, a type or a classification, so the
    // list has nothing to rebuild and must not be told to.
    REQUIRE(generalChanges == 0);

    const core::Annotation* found = model.find(id);
    REQUIRE(found != nullptr);
    REQUIRE(found->boundingBox().x == 5.0);
    REQUIRE(found->boundingBox().width == 20.0);
}

TEST_CASE("only noteEditCompleted says a gesture is over", "[app][AnnotationModel]")
{
    // The properties panel repeats an O(n^2) test on this signal, so a drag's
    // per-move setGeometry() must not emit it.
    app::AnnotationModel model;
    const std::string id = addRect(model, 0.0, 0.0, 10.0, 10.0);
    std::vector<std::string> completed;
    QObject::connect(&model, &app::AnnotationModel::annotationEditCompleted,
                     [&completed](const std::string& seen) { completed.push_back(seen); });

    REQUIRE(model.setGeometry(id, rect(0.0, 0.0, 20.0, 20.0)));
    REQUIRE(model.setGeometry(id, rect(0.0, 0.0, 30.0, 30.0)));
    REQUIRE(completed.empty());

    model.noteEditCompleted(id);
    REQUIRE(completed == std::vector<std::string>{id});

    model.noteEditCompleted("not-a-real-id");
    REQUIRE(completed.size() == 1);
}

TEST_CASE("restore emits annotationChanged, not the geometry-only signal",
          "[app][AnnotationModel]")
{
    // restore() puts back a WHOLE annotation, so a label or a classification
    // may differ from what is held. The list panel has to hear about it.
    app::AnnotationModel model;
    const std::string id = addRect(model, 0.0, 0.0, 10.0, 10.0);

    int geometryChanges = 0;
    int generalChanges = 0;
    QObject::connect(&model, &app::AnnotationModel::annotationGeometryChanged,
                     [&geometryChanges](const std::string&) { ++geometryChanges; });
    QObject::connect(&model, &app::AnnotationModel::annotationChanged,
                     [&generalChanges](const std::string&) { ++generalChanges; });

    const core::Annotation* held = model.find(id);
    REQUIRE(held != nullptr);
    core::AnnotationProperties properties = held->properties();
    properties.label = "renamed";
    const core::Annotation edited{held->id(), held->geometry(), properties, held->metadata()};

    REQUIRE(model.restore(edited));
    REQUIRE(generalChanges == 1);
    REQUIRE(geometryChanges == 0);
}

TEST_CASE("hitTest returns the topmost annotation under the point",
          "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    addRect(model, 0.0, 0.0, 100.0, 100.0);
    const std::string top = addRect(model, 10.0, 10.0, 50.0, 50.0);

    // Both contain (20,20); the most recently added wins.
    REQUIRE(model.hitTest(core::PointF{20.0, 20.0}, 0.0) == top);
}

TEST_CASE("hitTest returns an empty id when nothing is under the point",
          "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    addRect(model, 0.0, 0.0, 10.0, 10.0);
    REQUIRE(model.hitTest(core::PointF{500.0, 500.0}, 0.0).empty());
}

TEST_CASE("setSelected records the selection and emits selectionChanged",
          "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    const std::string id = addRect(model, 0.0, 0.0, 10.0, 10.0);

    std::vector<std::string> seen;
    QObject::connect(&model, &app::AnnotationModel::selectionChanged,
                     [&seen](const std::string& selected) { seen.push_back(selected); });

    model.setSelected(id);
    REQUIRE(model.selectedId() == id);
    REQUIRE(seen.size() == 1);
    REQUIRE(seen.front() == id);
}

TEST_CASE("selecting the already-selected annotation emits nothing",
          "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    const std::string id = addRect(model, 0.0, 0.0, 10.0, 10.0);
    model.setSelected(id);

    int emissions = 0;
    QObject::connect(&model, &app::AnnotationModel::selectionChanged,
                     [&emissions](const std::string&) { ++emissions; });

    model.setSelected(id);
    REQUIRE(emissions == 0);
}

TEST_CASE("removing the selected annotation clears the selection",
          "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    const std::string id = addRect(model, 0.0, 0.0, 10.0, 10.0);
    model.setSelected(id);

    REQUIRE(model.remove(id));
    REQUIRE(model.selectedId().empty());
}

// Review Focus 3: annotations surviving a slide change would draw one slide's
// marks over another's tissue. Nothing is persisted in this slice, so a stale
// model is the only way that can happen -- and the only outcome is a clinical
// misassociation.
TEST_CASE("clear drops every annotation and the selection", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    const std::string id = addRect(model, 0.0, 0.0, 10.0, 10.0);
    addRect(model, 20.0, 20.0, 30.0, 30.0);
    model.setSelected(id);

    int clearedCount = 0;
    QObject::connect(&model, &app::AnnotationModel::cleared,
                     [&clearedCount]() { ++clearedCount; });

    model.clear();

    REQUIRE(model.annotations().empty());
    REQUIRE(model.selectedId().empty());
    REQUIRE(clearedCount == 1);
}

TEST_CASE("clear on an empty model still reports cleared", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    int clearedCount = 0;
    QObject::connect(&model, &app::AnnotationModel::cleared,
                     [&clearedCount]() { ++clearedCount; });

    model.clear();
    REQUIRE(clearedCount == 1);
}

TEST_CASE("remove emits the real id when passed the selection by reference",
          "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    const std::string id = addRect(model, 0.0, 0.0, 10.0, 10.0);
    model.setSelected(id);

    std::vector<std::string> seen;
    QObject::connect(&model, &app::AnnotationModel::annotationRemoved,
                     [&seen](const std::string& removed) { seen.push_back(removed); });

    // Aliases m_selectedId -- exactly what the Delete-key handler does.
    REQUIRE(model.remove(model.selectedId()));

    REQUIRE(seen.size() == 1);
    REQUIRE(seen.front() == id);
}

TEST_CASE("remove emits the real id when passed an element's own id by reference",
          "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    const std::string first = addRect(model, 0.0, 0.0, 10.0, 10.0);
    addRect(model, 20.0, 20.0, 30.0, 30.0);

    std::vector<std::string> seen;
    QObject::connect(&model, &app::AnnotationModel::annotationRemoved,
                     [&seen](const std::string& removed) { seen.push_back(removed); });

    // Aliases the first element's own m_id; erase() shifts the second down over it.
    REQUIRE(model.remove(model.annotations().front().id()));

    REQUIRE(seen.size() == 1);
    REQUIRE(seen.front() == first);
    REQUIRE(model.annotations().size() == 1);
}

TEST_CASE("find returns null for an unknown id", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    addRect(model, 0.0, 0.0, 10.0, 10.0);
    REQUIRE(model.find("not-a-real-id") == nullptr);
}

TEST_CASE("setGeometry on an unknown id reports false and emits nothing", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    addRect(model, 0.0, 0.0, 10.0, 10.0);

    int changes = 0;
    QObject::connect(&model, &app::AnnotationModel::annotationChanged,
                     [&changes](const std::string&) { ++changes; });

    REQUIRE_FALSE(model.setGeometry("not-a-real-id", rect(1.0, 1.0, 2.0, 2.0)));
    REQUIRE(changes == 0);
}

TEST_CASE("clearSelection empties the selection and emits selectionChanged with an empty id",
          "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    const std::string id = addRect(model, 0.0, 0.0, 10.0, 10.0);
    model.setSelected(id);

    std::vector<std::string> seen;
    QObject::connect(&model, &app::AnnotationModel::selectionChanged,
                     [&seen](const std::string& selected) { seen.push_back(selected); });

    model.clearSelection();

    REQUIRE(model.selectedId().empty());
    REQUIRE(seen.size() == 1);
    REQUIRE(seen.front().empty());
}

TEST_CASE("removing the selected annotation emits selectionChanged with an empty id",
          "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    const std::string id = addRect(model, 0.0, 0.0, 10.0, 10.0);
    model.setSelected(id);

    std::vector<std::string> seen;
    QObject::connect(&model, &app::AnnotationModel::selectionChanged,
                     [&seen](const std::string& selected) { seen.push_back(selected); });

    REQUIRE(model.remove(id));

    REQUIRE(seen.size() == 1);
    REQUIRE(seen.front().empty());
}

TEST_CASE("clear emits selectionChanged when a selection existed", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    const std::string id = addRect(model, 0.0, 0.0, 10.0, 10.0);
    model.setSelected(id);

    std::vector<std::string> seen;
    QObject::connect(&model, &app::AnnotationModel::selectionChanged,
                     [&seen](const std::string& selected) { seen.push_back(selected); });

    model.clear();

    REQUIRE(seen.size() == 1);
    REQUIRE(seen.front().empty());
}

TEST_CASE("insert keeps the id the annotation already carries", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    model.insert(core::Annotation("stored-id-42",
                                  core::RectangleGeometry{core::PointF{0.0, 0.0}, core::PointF{10.0, 10.0}}));

    REQUIRE(model.annotations().size() == 1);
    REQUIRE(model.annotations().front().id() == "stored-id-42");
    REQUIRE(model.find("stored-id-42") != nullptr);
}

TEST_CASE("insert preserves stored metadata rather than restamping it",
          "[app][AnnotationModel]")
{
    core::AnnotationMetadata metadata;
    metadata.author = "a.colleague";
    metadata.createdAt = std::chrono::system_clock::from_time_t(1000000);
    metadata.modifiedAt = std::chrono::system_clock::from_time_t(2000000);

    app::AnnotationModel model;
    model.setDefaultAuthor("me");
    model.insert(core::Annotation("a1", core::RectangleGeometry{core::PointF{0.0, 0.0}, core::PointF{1.0, 1.0}},
                                  core::AnnotationProperties{}, metadata));

    const core::Annotation* loaded = model.find("a1");
    REQUIRE(loaded != nullptr);
    // An annotation made by a colleague keeps their name when opened here.
    REQUIRE(loaded->metadata().author == "a.colleague");
    REQUIRE(loaded->metadata().createdAt == metadata.createdAt);
}

TEST_CASE("insert emits annotationAdded", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    int added = 0;
    QObject::connect(&model, &app::AnnotationModel::annotationAdded,
                     &model, [&added](const std::string&) { ++added; });

    model.insert(core::Annotation("a1", core::RectangleGeometry{core::PointF{0.0, 0.0}, core::PointF{1.0, 1.0}}));
    REQUIRE(added == 1);
}

TEST_CASE("replaceAll swaps the contents and emits one modelReset",
          "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    model.add(core::RectangleGeometry{core::PointF{0.0, 0.0}, core::PointF{1.0, 1.0}});

    int resets = 0;
    int adds = 0;
    QObject::connect(&model, &app::AnnotationModel::modelReset, &model, [&resets]() { ++resets; });
    QObject::connect(&model, &app::AnnotationModel::annotationAdded,
                     &model, [&adds](const std::string&) { ++adds; });

    std::vector<core::Annotation> loaded;
    loaded.emplace_back("x1", core::RectangleGeometry{core::PointF{0.0, 0.0}, core::PointF{2.0, 2.0}});
    loaded.emplace_back("x2", core::RectangleGeometry{core::PointF{3.0, 3.0}, core::PointF{4.0, 4.0}});
    model.replaceAll(std::move(loaded));

    REQUIRE(model.annotations().size() == 2);
    REQUIRE(model.annotations().front().id() == "x1");
    // One signal for the whole load, not one per annotation.
    REQUIRE(resets == 1);
    REQUIRE(adds == 0);
}

TEST_CASE("replaceAll clears the selection", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    const std::string id = model.add(core::RectangleGeometry{core::PointF{0.0, 0.0}, core::PointF{1.0, 1.0}});
    model.setSelected(id);
    REQUIRE_FALSE(model.selectedId().empty());

    model.replaceAll({});
    REQUIRE(model.selectedId().empty());
    REQUIRE(model.annotations().empty());
}

TEST_CASE("replaceAll with an empty vector still emits modelReset",
          "[app][AnnotationModel]")
{
    // Loading a slide with no annotation file must still tell listeners to
    // repaint, or the previous slide's rectangles stay on screen.
    app::AnnotationModel model;
    int resets = 0;
    QObject::connect(&model, &app::AnnotationModel::modelReset, &model, [&resets]() { ++resets; });

    model.replaceAll({});
    REQUIRE(resets == 1);
}

TEST_CASE("add stamps the configured default author", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    model.setDefaultAuthor("jdoe");
    const std::string id = model.add(core::RectangleGeometry{core::PointF{0.0, 0.0}, core::PointF{1.0, 1.0}});

    const core::Annotation* created = model.find(id);
    REQUIRE(created != nullptr);
    REQUIRE(created->metadata().author == "jdoe");
    // The timestamps are still stamped at creation.
    REQUIRE(created->metadata().createdAt.time_since_epoch().count() != 0);
}

TEST_CASE("add with no configured author leaves it empty", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    const std::string id = model.add(core::RectangleGeometry{core::PointF{0.0, 0.0}, core::PointF{1.0, 1.0}});
    REQUIRE(model.find(id)->metadata().author.empty());
}

TEST_CASE("insert rejects an annotation with an empty id", "[app][AnnotationModel]")
{
    // The parser refuses an empty id, so storing one would write a file that cannot be read back.
    app::AnnotationModel model;
    int added = 0;
    QObject::connect(&model, &app::AnnotationModel::annotationAdded,
                     &model, [&added](const std::string&) { ++added; });

    model.insert(core::Annotation("", core::RectangleGeometry{core::PointF{0.0, 0.0}, core::PointF{1.0, 1.0}}));
    REQUIRE(model.annotations().empty());
    REQUIRE(added == 0);
}

TEST_CASE("replaceAll emits modelReset before selectionChanged", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    const std::string id = addRect(model, 0.0, 0.0, 1.0, 1.0);
    model.setSelected(id);

    std::vector<std::string> order;
    QObject::connect(&model, &app::AnnotationModel::modelReset, &model, [&order]() { order.push_back("reset"); });
    QObject::connect(&model, &app::AnnotationModel::selectionChanged,
                     &model, [&order](const std::string&) { order.push_back("selection"); });

    model.replaceAll({});
    REQUIRE(order == std::vector<std::string>{"reset", "selection"});
}

TEST_CASE("replaceAll skips annotations with an empty id", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    std::vector<core::Annotation> loaded;
    loaded.emplace_back("", rect(0.0, 0.0, 1.0, 1.0));
    loaded.emplace_back("ok", rect(2.0, 2.0, 3.0, 3.0));
    model.replaceAll(std::move(loaded));

    REQUIRE(model.annotations().size() == 1);
    REQUIRE(model.annotations().front().id() == "ok");
}

TEST_CASE("insert refuses an id already in the model", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    model.insert(core::Annotation("same", core::RectangleGeometry{core::PointF{0.0, 0.0}, core::PointF{1.0, 1.0}}));

    int added = 0;
    QObject::connect(&model, &app::AnnotationModel::annotationAdded,
                     &model, [&added](const std::string&) { ++added; });

    model.insert(core::Annotation("same", core::RectangleGeometry{core::PointF{5.0, 5.0}, core::PointF{6.0, 6.0}}));

    REQUIRE(model.annotations().size() == 1);
    REQUIRE(added == 0);
    // The original is the one that survived, not the newcomer.
    const auto& box = std::get<core::RectangleGeometry>(model.annotations().front().geometry());
    REQUIRE(box.topLeft.x == 0.0);
}

TEST_CASE("replaceAll drops duplicate ids", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    std::vector<core::Annotation> loaded;
    loaded.emplace_back("one", core::RectangleGeometry{core::PointF{0.0, 0.0}, core::PointF{1.0, 1.0}});
    loaded.emplace_back("one", core::RectangleGeometry{core::PointF{5.0, 5.0}, core::PointF{6.0, 6.0}});
    loaded.emplace_back("two", core::RectangleGeometry{core::PointF{9.0, 9.0}, core::PointF{10.0, 10.0}});
    model.replaceAll(std::move(loaded));

    REQUIRE(model.annotations().size() == 2);
    REQUIRE(model.annotations()[0].id() == "one");
    REQUIRE(model.annotations()[1].id() == "two");
}

TEST_CASE("selecting an annotation the model does not hold is refused",
          "[app][AnnotationModel]")
{
    // A selection naming nothing is a state the rest of the application cannot
    // render or act on: the viewport would paint no handles, a delete would
    // find nothing, and the id would survive until something else replaced it.
    // The model is the only place that knows whether an id is real.
    app::AnnotationModel model;
    const std::string id = addRect(model, 0.0, 0.0, 10.0, 10.0);
    model.setSelected(id);

    int emissions = 0;
    QObject::connect(&model, &app::AnnotationModel::selectionChanged,
                     [&emissions](const std::string&) { ++emissions; });

    model.setSelected("no-such-annotation");

    REQUIRE(model.selectedId() == id);
    REQUIRE(emissions == 0);
}

TEST_CASE("the empty id still clears the selection", "[app][AnnotationModel]")
{
    // The guard above must not shut out the one id that is deliberately not an
    // annotation: clearSelection() goes through setSelected("").
    app::AnnotationModel model;
    const std::string id = addRect(model, 0.0, 0.0, 10.0, 10.0);
    model.setSelected(id);

    model.setSelected(std::string{});

    REQUIRE(model.selectedId().empty());
}

TEST_CASE("restore puts an annotation's metadata back, not only its geometry",
          "[app][AnnotationModel]")
{
    // The defect this pins: a cancelled move used to be undone with
    // setGeometry(), which restamps modifiedAt. The shape came back but the
    // record then said the mark was last touched at the moment of a gesture
    // that deliberately changed nothing, and autosave wrote that to disk.
    const auto pickedUpAt = std::chrono::system_clock::time_point{} + std::chrono::seconds(500);
    app::AnnotationModel model;
    const core::Annotation original = annotationStamped("a", 0.0, pickedUpAt);
    model.insert(original);

    // The drag's live preview, which is what moves the timestamp.
    REQUIRE(model.setGeometry("a", rect(40.0, 0.0, 50.0, 10.0)));
    REQUIRE(model.find("a")->metadata().modifiedAt != pickedUpAt);

    REQUIRE(model.restore(original));

    const core::Annotation* restored = model.find("a");
    REQUIRE(restored != nullptr);
    REQUIRE(restored->metadata().modifiedAt == pickedUpAt);
    REQUIRE(restored->metadata().createdAt == pickedUpAt);
    REQUIRE(core::boundingBox(restored->geometry()).x == 0.0);
}

TEST_CASE("restore leaves the annotation's position in the model unchanged",
          "[app][AnnotationModel]")
{
    // Paint order and hit-test order both follow this vector, so a restore that
    // re-appended would put the shape on top of everything drawn after it.
    const auto stamp = std::chrono::system_clock::time_point{} + std::chrono::seconds(500);
    app::AnnotationModel model;
    model.insert(annotationStamped("a", 0.0, stamp));
    model.insert(annotationStamped("b", 20.0, stamp));
    model.insert(annotationStamped("c", 40.0, stamp));

    REQUIRE(model.restore(annotationStamped("a", 5.0, stamp)));

    REQUIRE(model.indexOf("a") == 0);
    REQUIRE(model.annotations().size() == 3);
}

TEST_CASE("restore refuses an id the model does not hold", "[app][AnnotationModel]")
{
    const auto stamp = std::chrono::system_clock::time_point{} + std::chrono::seconds(500);
    app::AnnotationModel model;
    model.insert(annotationStamped("a", 0.0, stamp));
    std::vector<std::string> changed;
    QObject::connect(&model, &app::AnnotationModel::annotationChanged,
                     [&changed](const std::string& id) { changed.push_back(id); });

    REQUIRE_FALSE(model.restore(annotationStamped("ghost", 0.0, stamp)));

    REQUIRE(model.annotations().size() == 1);
    REQUIRE(changed.empty());
}

TEST_CASE("restore emits annotationChanged so the viewport repaints",
          "[app][AnnotationModel]")
{
    const auto stamp = std::chrono::system_clock::time_point{} + std::chrono::seconds(500);
    app::AnnotationModel model;
    model.insert(annotationStamped("a", 0.0, stamp));
    std::vector<std::string> changed;
    QObject::connect(&model, &app::AnnotationModel::annotationChanged,
                     [&changed](const std::string& id) { changed.push_back(id); });

    REQUIRE(model.restore(annotationStamped("a", 5.0, stamp)));

    REQUIRE(changed.size() == 1);
    REQUIRE(changed.front() == "a");
}

TEST_CASE("The current category is stamped onto a new point marker", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    model.setCurrentCategory("Mitosis");

    const std::string id = model.add(core::PointGeometry{core::PointF{1.0, 2.0}});

    REQUIRE(model.find(id) != nullptr);
    REQUIRE(model.find(id)->properties().classification == "Mitosis");
}

TEST_CASE("The current category is not stamped onto other geometry types",
          "[app][AnnotationModel]")
{
    // Deliberate: a rectangle drawn for an unrelated reason must not acquire a
    // clinical classification because the user was counting ten minutes ago.
    app::AnnotationModel model;
    model.setCurrentCategory("Mitosis");

    const std::string box = model.add(core::RectangleGeometry{core::PointF{0.0, 0.0}, core::PointF{4.0, 4.0}});
    const std::string arrow =
        model.add(core::ArrowGeometry{core::PointF{0.0, 0.0}, core::PointF{3.0, 4.0}});

    REQUIRE(model.find(box)->properties().classification.empty());
    REQUIRE(model.find(arrow)->properties().classification.empty());
}

TEST_CASE("An empty current category leaves a marker unclassified", "[app][AnnotationModel]")
{
    app::AnnotationModel model;

    const std::string id = model.add(core::PointGeometry{core::PointF{1.0, 2.0}});

    REQUIRE(model.find(id)->properties().classification.empty());
}

TEST_CASE("Changing the current category does not touch existing annotations",
          "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    model.setCurrentCategory("Mitosis");
    const std::string first = model.add(core::PointGeometry{core::PointF{1.0, 2.0}});

    model.setCurrentCategory("Lymphocyte");

    REQUIRE(model.find(first)->properties().classification == "Mitosis");
}

TEST_CASE("Clearing the model for a new slide keeps the current category",
          "[app][AnnotationModel]")
{
    // Review Focus 4: spec 4.4 says the current category survives a slide
    // switch, and clear() is called on every slide change.
    app::AnnotationModel model;
    model.setCurrentCategory("Mitosis");

    model.clear();
    const std::string id = model.add(core::PointGeometry{core::PointF{1.0, 2.0}});

    REQUIRE(model.currentCategory() == "Mitosis");
    REQUIRE(model.find(id)->properties().classification == "Mitosis");
}

TEST_CASE("Setting the current category to Unclassified means no category", "[app][AnnotationModel]")
{
    // "Unclassified" is the absence of a value; stamping it would write a literal that Rename refuses.
    app::AnnotationModel model;

    for (const char* typed : {"Unclassified", "unclassified", "  UNCLASSIFIED  "}) {
        model.setCurrentCategory("Mitosis");
        model.setCurrentCategory(typed);

        const std::string id = model.add(core::PointGeometry{core::PointF{1.0, 2.0}});

        REQUIRE(model.currentCategory().empty());
        REQUIRE(model.find(id)->properties().classification.empty());
    }
}

TEST_CASE("An ordinary current category still stamps after the Unclassified rule", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    model.setCurrentCategory("Unclassified cells");

    const std::string id = model.add(core::PointGeometry{core::PointF{1.0, 2.0}});

    REQUIRE(model.find(id)->properties().classification == "Unclassified cells");
}

namespace
{

core::Annotation plain(std::string id)
{
    return core::Annotation{std::move(id), rect(0.0, 0.0, 10.0, 10.0)};
}

std::vector<std::string> idsOf(const app::AnnotationModel& model)
{
    std::vector<std::string> ids;
    for (const core::Annotation& annotation : model.annotations()) {
        ids.push_back(annotation.id());
    }
    return ids;
}

} // namespace

TEST_CASE("insertMany appends in order and signals once", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    model.insert(plain("x"));
    int bulk = 0;
    int added = 0;
    QObject::connect(&model, &app::AnnotationModel::annotationsBulkChanged, [&bulk]() { ++bulk; });
    QObject::connect(&model, &app::AnnotationModel::annotationAdded, [&added](const std::string&) { ++added; });

    REQUIRE(model.insertMany({plain("a"), plain("b"), plain("c")}) == 3);

    REQUIRE(idsOf(model) == std::vector<std::string>{"x", "a", "b", "c"});
    REQUIRE(bulk == 1);
    REQUIRE(added == 0);
}

TEST_CASE("insertMany drops empty and repeated ids", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    model.insert(plain("x"));

    REQUIRE(model.insertMany({plain(""), plain("x"), plain("a"), plain("a")}) == 1);

    REQUIRE(idsOf(model) == std::vector<std::string>{"x", "a"});
}

TEST_CASE("insertMany of nothing storable emits nothing", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    int bulk = 0;
    QObject::connect(&model, &app::AnnotationModel::annotationsBulkChanged, [&bulk]() { ++bulk; });

    REQUIRE(model.insertMany({plain("")}) == 0);
    REQUIRE(bulk == 0);
}

TEST_CASE("removeMany removes the named ids and signals once", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    model.insertMany({plain("x"), plain("a"), plain("b")});
    model.setSelected("a");
    int bulk = 0;
    int removed = 0;
    std::vector<std::string> selections;
    QObject::connect(&model, &app::AnnotationModel::annotationsBulkChanged, [&bulk]() { ++bulk; });
    QObject::connect(&model, &app::AnnotationModel::annotationRemoved,
                     [&removed](const std::string&) { ++removed; });
    QObject::connect(&model, &app::AnnotationModel::selectionChanged,
                     [&selections](const std::string& id) { selections.push_back(id); });

    REQUIRE(model.removeMany({"a", "b", "zz"}) == 2);

    REQUIRE(idsOf(model) == std::vector<std::string>{"x"});
    REQUIRE(model.selectedId().empty());
    REQUIRE(selections == std::vector<std::string>{""});
    REQUIRE(bulk == 1);
    REQUIRE(removed == 0);
}

TEST_CASE("removeMany of nothing known emits nothing", "[app][AnnotationModel]")
{
    app::AnnotationModel model;
    model.insert(plain("x"));
    int bulk = 0;
    QObject::connect(&model, &app::AnnotationModel::annotationsBulkChanged, [&bulk]() { ++bulk; });

    REQUIRE(model.removeMany({"zz"}) == 0);
    REQUIRE(bulk == 0);
}

TEST_CASE("a new annotation goes to the active layer", "[app][AnnotationModel][Layers]")
{
    app::AnnotationModel model;
    REQUIRE(model.layers() == core::defaultLayers());
    CHECK(model.activeLayerId() == "diagnostic");
    CHECK(model.find(addRect(model, 0, 0, 1, 1))->layerId() == "diagnostic");
    model.setActiveLayer("teaching");
    CHECK(model.activeLayerId() == "teaching");
    CHECK(model.find(addRect(model, 2, 2, 3, 3))->layerId() == "teaching");
    model.setActiveLayer("gone");
    CHECK(model.activeLayerId() == "teaching");
}

TEST_CASE("setLayers refuses an invalid list and keeps a valid active layer", "[app][AnnotationModel][Layers]")
{
    app::AnnotationModel model;
    int changes = 0;
    QObject::connect(&model, &app::AnnotationModel::layersChanged, [&changes]() { ++changes; });

    CHECK_FALSE(model.setLayers({core::AnnotationLayer{"a", "A"}, core::AnnotationLayer{"a", "B"}}));
    CHECK(changes == 0);
    CHECK(model.layers() == core::defaultLayers());

    model.setActiveLayer("research");
    std::vector<core::AnnotationLayer> layers = core::defaultLayers();
    layers.pop_back();
    REQUIRE(model.setLayers(layers));
    CHECK(changes == 1);
    // The active layer is gone: the bottom one takes over.
    CHECK(model.activeLayerId() == "diagnostic");
}

TEST_CASE("moving to a layer is one bulk change and one undo step", "[app][AnnotationModel][Layers]")
{
    app::AnnotationModel model;
    const std::string a = addRect(model, 0, 0, 1, 1);
    const std::string b = addRect(model, 2, 2, 3, 3);
    int bulk = 0;
    QObject::connect(&model, &app::AnnotationModel::annotationsBulkChanged, [&bulk]() { ++bulk; });

    const std::vector<core::RetagChange> changes = model.moveToLayer({a, b, "missing"}, "teaching");
    REQUIRE(changes.size() == 2);
    CHECK(bulk == 1);
    CHECK(model.find(a)->layerId() == "teaching");
    CHECK(model.find(b)->layerId() == "teaching");

    app::UndoRedoStack stack;
    stack.push(app::AnnotationRetagCommand::create(model, changes, "Move to Teaching"));
    stack.undo();
    CHECK(model.find(a)->layerId() == "diagnostic");
    stack.redo();
    CHECK(model.find(a)->layerId() == "teaching");

    // Moving to where it already is, or to a layer the scene lacks, changes nothing.
    CHECK(model.moveToLayer({a}, "teaching").empty());
    CHECK(model.moveToLayer({a}, "gone").empty());
}

TEST_CASE("an annotation whose layer was deleted resolves to the bottom layer", "[app][AnnotationModel][Layers]")
{
    app::AnnotationModel model;
    const std::string a = addRect(model, 0, 0, 1, 1);
    const std::vector<core::RetagChange> moved = model.moveToLayer({a}, "research");
    app::UndoRedoStack stack;
    stack.push(app::AnnotationRetagCommand::create(model, moved, "Move to Research"));
    // Move it back by hand, delete Research, then undo the move back.
    stack.push(app::AnnotationRetagCommand::create(model, model.moveToLayer({a}, "diagnostic"), "Move back"));
    std::vector<core::AnnotationLayer> layers = core::defaultLayers();
    layers.pop_back();
    REQUIRE(model.setLayers(layers));
    stack.undo();
    CHECK(model.find(a)->layerId() == "research");
    CHECK(core::effectiveLayerId(*model.find(a), model.layers()) == "diagnostic");
}

TEST_CASE("the hit test skips hidden layers and respects layer order", "[app][AnnotationModel][Layers]")
{
    app::AnnotationModel model;
    model.setActiveLayer("research");
    const std::string top = addRect(model, 0, 0, 10, 10);
    model.setActiveLayer("diagnostic");
    const std::string bottom = addRect(model, 0, 0, 10, 10);
    // Drawn later, but on a lower layer: the Research one is on top.
    CHECK(model.hitTest(core::PointF{5, 5}, 0.5) == top);

    std::vector<core::AnnotationLayer> layers = model.layers();
    layers[2].visible = false;
    REQUIRE(model.setLayers(layers));
    CHECK(model.hitTest(core::PointF{5, 5}, 0.5) == bottom);
}

TEST_CASE("clear and replaceAll restore the default layers", "[app][AnnotationModel][Layers]")
{
    app::AnnotationModel model;
    std::vector<core::AnnotationLayer> layers = core::defaultLayers();
    layers[1].name = "Students";
    REQUIRE(model.setLayers(layers));
    model.setActiveLayer("teaching");
    model.clear();
    CHECK(model.layers() == core::defaultLayers());
    CHECK(model.activeLayerId() == "diagnostic");

    REQUIRE(model.setLayers(layers));
    model.replaceAll({}, layers);
    CHECK(model.layers() == layers);
    model.replaceAll({}, {});
    CHECK(model.layers() == core::defaultLayers());
}

TEST_CASE("a selection never names an annotation on a hidden layer", "[app][AnnotationModel][Layers]")
{
    // Otherwise Delete and the properties panel act on something not shown.
    app::AnnotationModel model;
    std::vector<core::AnnotationLayer> layers = core::defaultLayers();
    layers[1].visible = false;  // Teaching hidden
    REQUIRE(model.setLayers(layers));

    SECTION("moved onto a hidden layer")
    {
        const std::string a = addRect(model, 0, 0, 1, 1);
        model.setSelected(a);
        REQUIRE(model.moveToLayer({a}, "teaching").size() == 1);
        CHECK(model.selectedId().empty());
    }
    SECTION("moved onto a shown layer keeps it")
    {
        const std::string a = addRect(model, 0, 0, 1, 1);
        model.setSelected(a);
        REQUIRE(model.moveToLayer({a}, "research").size() == 1);
        CHECK(model.selectedId() == a);
    }
    SECTION("its layer hidden")
    {
        const std::string a = addRect(model, 0, 0, 1, 1);
        REQUIRE(model.moveToLayer({a}, "research").size() == 1);
        model.setSelected(a);
        layers[2].visible = false;
        REQUIRE(model.setLayers(layers));
        CHECK(model.selectedId().empty());
    }
}
