cmake_minimum_required(VERSION 3.22)
project(Arbiter VERSION 1.0.18 LANGUAGES CXX)

# The version string the program shows and the packages carry. CI passes the
# tag (v1.0.0 -> 1.0.0) or a branch build (1.0.0-dev.<sha>); a plain build
# uses the project version.
# [wm8qlabel] One counter for both branches, plain numbers: a build that leaves this PC
# takes the next number, above every release page, and no number is used twice (Andy
# 2026-11-25; the "-studyN" suffix is retired). Branch study-ask-grant took 1.0.9 while
# master is at 1.0.8; study-ask-grant took 1.0.10 too (2026-11-29, TODO 373) and 1.0.11
# (2026-12-03, the grant waits for VARA's OK to LISTEN OFF) and 1.0.12 (2026-12-03, the
# hold method removed, the layer the only method) and 1.0.13 (2026-12-03, one fault line
# reworded so CAT Watch keeps it) and 1.0.14 (2026-12-04, the setting xarantine_tx_hold:
# Xarantine's hold command) and 1.0.15 (2026-12-05, the xarantine_tx_hold start note moved
# after the two start lines, so CAT Watch finds the layer's ports again) and 1.0.16
# (2026-12-06, the "cannot ask" fault of Subspace names what is needed: build 533 or later
# and "Accept TCP Requests") and 1.0.17 (2026-12-07, the Setup box's text put right; its
# mention of the cluster PTT lock gone) and 1.0.18 (2026-12-25, CourierLink: the Arbiter
# coordinates HF Courier (K7VDA) as an optional fourth program over XML-RPC on 127.0.0.1:7390,
# ask_state / grant, the same outbound-adapter shape as fldigi; its `granted` field is "last id
# granted" / sticky, so the live transmit signal is state=="TX" and the grant lifecycle is owned
# by the arbiter), so master's next release is 1.0.19 or later.
set(ARBITER_VERSION_STRING "${PROJECT_VERSION}" CACHE STRING "version shown by the program")

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)
set(CMAKE_INCLUDE_CURRENT_DIR ON)
if(NOT MSVC)
  add_compile_options(-Wall -Wextra)
endif()

# [1.0.12] no Sql: it was only for VarAC.db (the cluster lock and VarAC's keepalive)
find_package(Qt6 6.4 REQUIRED COMPONENTS Core Network Widgets)

configure_file(src/config.h.in ${CMAKE_BINARY_DIR}/config.h @ONLY)

set(SOURCES
  src/main.cpp
  src/Settings.cpp
  src/Log.cpp
  src/XmlRpcClient.cpp
  src/FlrigWatch.cpp
  src/FldigiLink.cpp
  src/CourierLink.cpp
  src/SubspaceLink.cpp
  src/VaracFiles.cpp
  src/VaraLayer.cpp
  src/Arbiter.cpp
  src/MainWindow.cpp
  src/Settings.h
  src/Log.h
  src/XmlRpcClient.h
  src/FlrigWatch.h
  src/FldigiLink.h
  src/CourierLink.h
  src/SubspaceLink.h
  src/VaracFiles.h
  src/VaraLayer.h
  src/Arbiter.h
  src/MainWindow.h
)

# WIN32: a GUI-subsystem program on Windows (no console window); no effect elsewhere.
qt_add_executable(Arbiter WIN32 ${SOURCES})
if(WIN32)
  target_sources(Arbiter PRIVATE icons/arbiter.rc)
  set_target_properties(Arbiter PROPERTIES OUTPUT_NAME "Arbiter")
else()
  set_target_properties(Arbiter PROPERTIES OUTPUT_NAME "arbiter")
endif()
target_include_directories(Arbiter PRIVATE ${CMAKE_BINARY_DIR} src)
target_link_libraries(Arbiter PRIVATE Qt::Core Qt::Network Qt::Widgets)

# Windows: gather the exe and its Qt DLLs/plugins into build/Arbiter/, the
# folder the installer packs (the same shape Subspace Edition uses).
if(WIN32)
  get_target_property(_qmake Qt6::qmake IMPORTED_LOCATION)
  get_filename_component(_qt_bin "${_qmake}" DIRECTORY)
  add_custom_command(TARGET Arbiter POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/Arbiter"
    COMMAND ${CMAKE_COMMAND} -E copy "$<TARGET_FILE:Arbiter>" "${CMAKE_BINARY_DIR}/Arbiter/"
    COMMAND "${_qt_bin}/windeployqt" --no-translations --no-opengl-sw --no-system-d3d-compiler
            "${CMAKE_BINARY_DIR}/Arbiter/Arbiter.exe"
    COMMENT "windeployqt into build/Arbiter/")
endif()

# Linux install rules (the .deb is built from these by packaging/build-deb.sh)
if(UNIX AND NOT APPLE)
  include(GNUInstallDirs)
  install(TARGETS Arbiter RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
  install(FILES packaging/deb/arbiter.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
  install(FILES icons/arbiter.png DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/256x256/apps)
endif()
