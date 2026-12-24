find_package(OpenSSL REQUIRED COMPONENTS SSL Crypto)

target_sources(bibilabo PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/api.h"
    "${CMAKE_CURRENT_LIST_DIR}/net/link.cpp"
)
target_link_libraries(bibilabo PRIVATE OpenSSL::SSL OpenSSL::Crypto Qt6::Network)

if(WIN32)
    target_link_libraries(bibilabo PRIVATE ws2_32)
endif()
