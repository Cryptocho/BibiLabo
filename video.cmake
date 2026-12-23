target_sources(bibilabo PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/video/video.cpp
)

target_link_libraries(bibilabo PRIVATE
    Qt6::DBus
    PkgConfig::GST
)
