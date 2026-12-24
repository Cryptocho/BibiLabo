find_package(Qt6 REQUIRED COMPONENTS QuickControls2)

target_sources(bibilabo PRIVATE ui/ui.cpp ui/ui.h)
target_link_libraries(bibilabo PRIVATE Qt6::QuickControls2)
if(NOT WIN32)
    find_package(LayerShellQt 6.3 REQUIRED)
    target_link_libraries(bibilabo PRIVATE LayerShellQt::Interface)
endif()
qt_add_resources(bibilabo shell
    PREFIX "/"
    FILES
        ui/Capsule.qml
        ui/Diagnostics.qml
        ui/Glyph.qml
        ui/KeyButton.qml
        ui/Viewer.qml
        ui/Volume.qml
)
