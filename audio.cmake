pkg_check_modules(PULSE REQUIRED IMPORTED_TARGET libpulse)
target_sources(bibilabo PRIVATE audio/audio.cpp audio/monitor.cpp)
target_link_libraries(bibilabo PRIVATE PkgConfig::PULSE)
