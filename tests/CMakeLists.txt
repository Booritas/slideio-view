# Core layer tests
add_executable(slideio-viewer-core-tests
    core/TileKeyTest.cpp
    core/TilePyramidTest.cpp
    core/ViewportTest.cpp
    core/CoordinateSystemTest.cpp
    core/HistogramTest.cpp
    core/LevelUnreliableRegistryTest.cpp
    core/ScaleBarTest.cpp
    core/TileSamplingTest.cpp
    core/ColorProfileInfoTest.cpp
    core/ColorManagementTest.cpp
    core/StainRenditionTest.cpp
    core/SlideIdTest.cpp
    core/ColorProfileOverrideTest.cpp
    core/AnnotationGeometryTest.cpp
    core/ResultGeometryTest.cpp
    core/ResultsPaletteTest.cpp
    core/ResultsAttachmentTest.cpp
    core/OverviewGridTest.cpp
    core/ResultsChangeTrackerTest.cpp
    core/ResultsRefreshPlanTest.cpp
    core/AnnotationMeasurementTest.cpp
    core/AnnotationMergeTest.cpp
    core/VertexEditingTest.cpp
    core/AnnotationRegionTest.cpp
    core/AnnotationWandTest.cpp
    core/BoxResizeTest.cpp
    core/AnnotationDecorationTest.cpp
    core/AnnotationCategoriesTest.cpp
    core/CalibrationTest.cpp
    core/DisplayRangePolicyTest.cpp
    core/ChannelLabelTest.cpp
    core/AnnotationLayerTest.cpp
    core/WorkspaceSwitchPolicyTest.cpp
    core/LevelRasterTest.cpp
    core/BuiltLevelsTest.cpp
    core/BuiltLevelCacheTest.cpp
    core/BuiltLevelAccumulatorTest.cpp
    core/AnnotationTest.cpp
    core/Iso8601Test.cpp
    core/AnnotationSerializationTest.cpp
    core/AnnotationGeoJsonTest.cpp
    core/AnnotationGeoJsonImportTest.cpp
    core/AnnotationImportTest.cpp
    core/AutosavePolicyTest.cpp
)

target_link_libraries(slideio-viewer-core-tests
    # nlohmann for AnnotationGeoJsonTest, which parses the export back to assert
    # on its structure; core itself links it PRIVATE and never exposes it.
    PRIVATE slideio-viewer-core Catch2::Catch2WithMain nlohmann_json::nlohmann_json
)

add_test(NAME core-tests COMMAND slideio-viewer-core-tests)

# Application layer tests
add_executable(slideio-viewer-app-tests
    app/AnnotationModelTest.cpp
    app/AnnotationPersistenceServiceTest.cpp
    app/UndoRedoStackTest.cpp
    app/AnnotationEditCommandTest.cpp
    app/AnnotationRetagCommandTest.cpp
    app/AnnotationImportCommandTest.cpp
    app/AnnotationImportTest.cpp
    app/AsapXmlImportTest.cpp
    app/AnnotationEditingTest.cpp
    app/WorkspaceSwitchTest.cpp
    app/ResultsOverlayServiceTest.cpp
    app/JsonRpcTest.cpp
    app/AutomationInstanceFileTest.cpp
    app/AutomationServerTest.cpp
)

target_link_libraries(slideio-viewer-app-tests
    # Qt6::Network for the QLocalSocket clients in AutomationServerTest.
    PRIVATE slideio-viewer-app Catch2::Catch2WithMain Qt6::Core Qt6::Network
)

add_test(NAME app-tests COMMAND slideio-viewer-app-tests)

# Infrastructure layer tests
add_executable(slideio-viewer-infra-tests
    infra/LruTileCacheTest.cpp
    infra/TileLoadSchedulerTest.cpp
    infra/ColorManagedAdapterTest.cpp
    infra/StainSeparationAdapterTest.cpp
    infra/QSettingsColorProfileOverrideStoreTest.cpp
    infra/QSettingsCalibrationOverrideStoreTest.cpp
    infra/QSettingsResultsSettingsStoreTest.cpp
    infra/QSettingsAnnotationCategoryStoreTest.cpp
    infra/JsonAnnotationRepositoryTest.cpp
    infra/BuiltPyramidSourceTest.cpp
    infra/BuiltLevelDiskCacheTest.cpp
    infra/ProcessorDataLinkTest.cpp
    infra/ProcessorWorkspaceSourceTest.cpp
    infra/support/ProcessorFixture.cpp
)

target_link_libraries(slideio-viewer-infra-tests
    # slideio-processor-data for ProcessorDataLinkTest and the ProcessorFixture
    # support code, which call it directly;
    # infra links it PRIVATE and never exposes it.
    PRIVATE slideio-viewer-infra Catch2::Catch2WithMain Qt6::Core spdlog::spdlog slideio-processor-data
)

add_test(NAME infra-tests COMMAND slideio-viewer-infra-tests)

# UI layer tests
add_executable(slideio-viewer-ui-tests
    ui/AboutInfoTest.cpp
    ui/BuiltLevelCacheSettingsTest.cpp
    ui/AutomationSettingsTest.cpp
    ui/AutomationJsonTest.cpp
    ui/AnnotationCountExportTest.cpp
    ui/CsvFormatTest.cpp
    ui/AnnotationMeasurementExportTest.cpp
    ui/TextAnnotationLayoutTest.cpp
    ui/CalibrationPolicyTest.cpp
    ui/StainSeparationPolicyTest.cpp
    ui/MeasurementLabelTest.cpp
    ui/OverviewRenderingTest.cpp
    ui/LayersPanelPolicyTest.cpp
    ui/ResultsPaintPolicyTest.cpp
    ui/ResultsPanelTextTest.cpp
    ui/AnnotationImportSummaryTest.cpp
    ui/AnnotationInteractionTest.cpp
    ui/AnnotationListPolicyTest.cpp
    ui/AnnotationRegionInteractionTest.cpp
    ui/AnnotationPropertiesEditTest.cpp
    ui/AnnotationShapeNameTest.cpp
    ui/AnnotationSettingsTest.cpp
    ui/ColorProfilePolicyTest.cpp
    ui/DriverFiltersTest.cpp
    ui/PathDisplayTest.cpp
    ui/RecentFilesTest.cpp
    ui/ShortcutPolicyTest.cpp
    ui/SlideDropTest.cpp
    ui/SlidePropertiesPanelTest.cpp
    ui/SlideProfilesDialogTest.cpp
)

target_link_libraries(slideio-viewer-ui-tests
    PRIVATE slideio-viewer-ui Catch2::Catch2WithMain
)

add_test(NAME ui-tests COMMAND slideio-viewer-ui-tests)

# Both this binary and the UI one pull in SlideIO symbols, and nothing deploys
# runtime dependencies into the build tree. Copying the DLLs next to the
# executable is not enough: slideio.dll loads a family of sibling slideio-*.dll
# drivers, so point the tests at the install directories instead.
#
# SLIDEIO_VIEWER_TEST_IMAGES points at the image corpus, which is not part of
# this repository; tests needing it skip when it is unset or the file is absent.
if(WIN32)
    if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.22)
        # _qt_bin_dir comes from slideio_viewer_qt_bin_dir() in the top-level
        # list file. Conan resolves one Qt package per configuration, so this is
        # already the right one for the configuration being built -- unlike the
        # pair of per-config directories this used to select between.
        set(_slideio_bin_dir "$<IF:$<CONFIG:Debug>,${SLIDEIO_ROOT}/debug/bin,${SLIDEIO_ROOT}/release/bin>")
        # slideio-processor-data is built into its own directory, not beside
        # the test executables; infra links it, and ui through infra.
        set(_processor_bin_dir "$<TARGET_FILE_DIR:slideio-processor-data>")
        set_tests_properties(ui-tests PROPERTIES ENVIRONMENT_MODIFICATION
            "PATH=path_list_prepend:${_processor_bin_dir};PATH=path_list_prepend:${_slideio_bin_dir};PATH=path_list_prepend:${_qt_bin_dir}")
        set_tests_properties(infra-tests PROPERTIES ENVIRONMENT_MODIFICATION
            "PATH=path_list_prepend:${_processor_bin_dir};PATH=path_list_prepend:${_slideio_bin_dir};PATH=path_list_prepend:${_qt_bin_dir}")
        # app-tests links no SlideIO, so it needs the Qt bin directory; the
        # processor's is there for when the app layer reaches infra.
        set_tests_properties(app-tests PROPERTIES ENVIRONMENT_MODIFICATION
            "PATH=path_list_prepend:${_processor_bin_dir};PATH=path_list_prepend:${_qt_bin_dir}")
    else()
        message(WARNING
            "CMake < 3.22: the app-tests, ui-tests and infra-tests targets cannot have their PATH set up "
            "automatically. Run them with the Qt, SlideIO and slideio-processor-data bin directories on PATH.")
    endif()
endif()
