cmake_minimum_required(VERSION 3.20)
project(NppDocShare VERSION 1.0.0 LANGUAGES CXX OBJCXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_OBJCXX_STANDARD 17)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0")
set(CMAKE_OSX_ARCHITECTURES "arm64;x86_64")
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# Host plugin interface + Scintilla headers (read-only; NO host changes).
set(NPP_MACOS_DIR      "${CMAKE_SOURCE_DIR}/../../notepad-plus-plus-macos")
set(NPP_PLUGIN_INCLUDE "${NPP_MACOS_DIR}/src")
set(SCINTILLA_INCLUDE  "${NPP_MACOS_DIR}/scintilla/include")

# Upstream code (chcg/NppDocShare 0fcbe05, v0.2 "NppNetNote"): DocView (the
# merge engine) and MD5 are verbatim (one 32-bit-type fix in MD5.h); Packet
# keeps the Windows 0.2 wire format (char16_t where Windows has 2-byte
# wchar_t); Socket/ServerSocket/PacketQueue are portable rewrites of the
# WinSock/Win32-thread layers. NppDocShare.mm is the macOS platform layer.
set(NDS_PORTABLE_SOURCES
    src/DocView.cpp
    src/MD5.cpp
    src/Packet.cpp
    src/PacketQueue.cpp
    src/Socket.cpp
    src/ServerSocket.cpp
    src/ThreadManager.cpp
    src/Logging.cpp)

add_library(NppDocShare SHARED
    src/NppDocShare.mm
    ${NDS_PORTABLE_SOURCES})
target_include_directories(NppDocShare PRIVATE src ${NPP_PLUGIN_INCLUDE} ${SCINTILLA_INCLUDE})
target_link_libraries(NppDocShare PRIVATE "-framework Cocoa")
target_compile_options(NppDocShare PRIVATE
    -Wall -Wno-unused-parameter -fvisibility=hidden
    $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
set_target_properties(NppDocShare PROPERTIES PREFIX "" SUFFIX ".dylib")
target_link_options(NppDocShare PRIVATE "-Wl,-current_version,${PROJECT_VERSION}")
target_compile_definitions(NppDocShare PRIVATE NDS_VERSION_STR="${PROJECT_VERSION}")

# ── Tests ────────────────────────────────────────────────────────────────
enable_testing()

# DocView merge-engine scenarios (pure C++, port-written: upstream has none).
add_executable(nds_docview_tests
    tests/DocViewTests.cpp
    src/DocView.cpp)
target_include_directories(nds_docview_tests PRIVATE src)
add_test(NAME nds_docview_tests COMMAND nds_docview_tests)

# Wire-format goldens + loopback roundtrip over a real socketpair.
add_executable(nds_packet_tests
    tests/PacketTests.cpp
    src/Packet.cpp
    src/Socket.cpp
    src/ServerSocket.cpp
    src/PacketQueue.cpp
    src/MD5.cpp
    src/Logging.cpp)
target_include_directories(nds_packet_tests PRIVATE src)
add_test(NAME nds_packet_tests COMMAND nds_packet_tests)

# Headless protocol peer for integration tests against the live plugin:
# speaks the NppNetNote 0.2 wire protocol as server or client.
add_executable(nds_peer
    tools/nds_peer.cpp
    src/Packet.cpp
    src/Socket.cpp
    src/ServerSocket.cpp
    src/DocView.cpp
    src/MD5.cpp
    src/Logging.cpp)
target_include_directories(nds_peer PRIVATE src)

# ── Toolbar icon generator (run manually; the PNGs are committed) ────────
add_executable(nds_icons tools/make_toolbar_icons.mm)
target_link_libraries(nds_icons PRIVATE "-framework Cocoa")
target_compile_options(nds_icons PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)

# Install layout (loader rule: <folder>/<folder>.dylib). The icon PNGs go to
# resources/, where the host's toolbar hint lookup finds them.
set(PLUGIN_INSTALL_DIR "$ENV{HOME}/Library/Application Support/Nextpad++/plugins/NppDocShare"
    CACHE PATH "Install folder of the plugin")
install(TARGETS NppDocShare DESTINATION "${PLUGIN_INSTALL_DIR}")
install(FILES "${CMAKE_SOURCE_DIR}/LICENSE" DESTINATION "${PLUGIN_INSTALL_DIR}")
install(DIRECTORY "${CMAKE_SOURCE_DIR}/resources/icons/" DESTINATION "${PLUGIN_INSTALL_DIR}/resources"
        FILES_MATCHING PATTERN "*.png")
