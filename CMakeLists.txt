cmake_minimum_required(VERSION 3.28)

project(NativeWebSocket VERSION 1.2.0 LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 23)
# set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -m32")
# set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -m32")

set(CMAKE_ROOT_DIRECTORY ${PROJECT_SOURCE_DIR})
set(CMAKE_BUILD_DIRECTORY ${PROJECT_BINARY_DIR})
set(CMAKE_CONFIG_DIRECTORY ${CMAKE_BUILD_DIRECTORY}/config)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BUILD_DIRECTORY}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BUILD_DIRECTORY}/bin)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BUILD_DIRECTORY}/bin)

message(STATUS "Windows Target version: ${CMAKE_VS_WINDOWS_TARGET_PLATFORM_VERSION}")

# Every build stamps the dll (VERSIONINFO, ProductVersion "1.1.0+<git>") and writes the same
# string to .sidecar_ver beside it; the client re-extracts the dll only when the two differ.
add_custom_command(
        OUTPUT ${CMAKE_BUILD_DIRECTORY}/version.rc ${CMAKE_BUILD_DIRECTORY}/always-stamp
        COMMAND ${CMAKE_COMMAND}
                -DSOURCE_DIR=${PROJECT_SOURCE_DIR}
                -DVERSION=${PROJECT_VERSION}
                -DOUT_DIR=${CMAKE_BUILD_DIRECTORY}
                -P ${PROJECT_SOURCE_DIR}/cmake/stamp.cmake
        COMMENT "stamping the sidecar version"
)
set_source_files_properties(${CMAKE_BUILD_DIRECTORY}/always-stamp PROPERTIES SYMBOLIC TRUE)

add_library(
        NativeWebSocket
        SHARED
        library.cpp
        webrtc.cpp
        ${CMAKE_BUILD_DIRECTORY}/version.rc
)

add_custom_command(
        TARGET NativeWebSocket POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${CMAKE_BUILD_DIRECTORY}/sidecar_ver
                $<TARGET_FILE_DIR:NativeWebSocket>/.sidecar_ver
)

find_package(ixwebsocket CONFIG REQUIRED)
find_path(IXWEBSOCKET_INCLUDE_DIR ixwebsocket/IXWebSocket.h)
find_package(LibDataChannel CONFIG REQUIRED)
target_link_libraries(
        ${PROJECT_NAME}
        wsock32
        ws2_32
        bcrypt # mbedtls entropy (BCryptGenRandom) when linked statically
        iphlpapi # libjuice enumerates local interfaces for ICE candidates
        ixwebsocket::ixwebsocket
        LibDataChannel::LibDataChannel
)

# A second peer for testing the data channel without a second machine. Links the built sidecar,
# so it exercises the same exports the game binds rather than a copy of them.
add_executable(ghostmock ghostmock.cpp)
target_link_libraries(ghostmock NativeWebSocket)

target_include_directories(
        NativeWebSocket
        PUBLIC
        .
        ${CMAKE_CONFIG_DIRECTORY}
        ${CMAKE_ENGINE_DIRECTORY}
        ${IXWEBSOCKET_INCLUDE_DIR}
        SYSTEM
)
