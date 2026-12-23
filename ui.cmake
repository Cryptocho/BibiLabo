find_package(LayerShellQt 6.6 REQUIRED)
find_package(Qt6 REQUIRED COMPONENTS QuickControls2)

target_sources(bibilabo PRIVATE ui/ui.cpp ui/ui.h)
target_link_libraries(bibilabo PRIVATE LayerShellQt::Interface Qt6::QuickControls2)
qt_add_resources(bibilabo shell
    PREFIX "/"
    FILES
        ui/Capsule.qml
        ui/Glyph.qml
        ui/KeyButton.qml
        ui/Viewer.qml
        ui/Volume.qml
)
