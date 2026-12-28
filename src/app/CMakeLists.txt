add_library(slideio-viewer-app STATIC
    src/SlideViewerService.cpp
    src/AnnotationModel.cpp
    src/AnnotationPersistenceService.cpp
    src/UndoRedoStack.cpp
    src/AnnotationEditCommand.cpp
    src/AnnotationRetagCommand.cpp
    src/AnnotationImportCommand.cpp
    src/AnnotationImport.cpp
    src/AsapXmlImport.cpp
    src/AnnotationEditing.cpp
    src/WorkspaceSwitch.cpp
    src/ResultsOverlayService.cpp
    src/JsonRpc.cpp
    src/AutomationInstanceFile.cpp
    src/AutomationServer.cpp
    # Listed so AUTOMOC runs moc on them: it does not scan headers that live in a
    # different directory from their .cpp.
    include/slideio/viewer/app/AnnotationModel.h
    include/slideio/viewer/app/AnnotationPersistenceService.h
    include/slideio/viewer/app/AutomationServer.h
)

target_include_directories(slideio-viewer-app PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)

target_link_libraries(slideio-viewer-app
    PUBLIC slideio-viewer-core
    PUBLIC Qt6::Core
    # QLocalServer, for AutomationServer; no app header includes it.
    PRIVATE Qt6::Network
)

target_compile_features(slideio-viewer-app PUBLIC cxx_std_17)

include(CompilerWarnings)
set_project_warnings(slideio-viewer-app)
