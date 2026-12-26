cmake_minimum_required(VERSION 3.21)
project(folio LANGUAGES CXX)

# Folio is packaged into /usr, and a build that names no prefix (bin/build,
# the Arch package) has always looked for its plugins there.
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
  set(CMAKE_INSTALL_PREFIX /usr CACHE PATH "Install prefix" FORCE)
endif()
include(GNUInstallDirs)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# The tests are built unless -DBUILD_TESTING=OFF, which a package can pass
# to build Folio alone, without Qt Test.
option(BUILD_TESTING "Build the tests" ON)

find_package(Qt6 REQUIRED COMPONENTS Core Gui Network Qml Quick QuickControls2 DBus Concurrent)
# On Qt 6.10+, Qt6Gui no longer auto-loads Qt6::GuiPrivate; request it
# explicitly so Wayland xdg-foreign-v2 support stays enabled.
set(QT_NO_PRIVATE_MODULE_WARNING ON)
find_package(Qt6 QUIET OPTIONAL_COMPONENTS GuiPrivate)
if(BUILD_TESTING)
  find_package(Qt6 REQUIRED COMPONENTS Test)
endif()
find_package(PkgConfig REQUIRED)
pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0 gio-unix-2.0)
pkg_check_modules(FONTCONFIG REQUIRED IMPORTED_TARGET fontconfig)
pkg_check_modules(WAYLAND_CLIENT IMPORTED_TARGET wayland-client)
find_package(ZLIB REQUIRED)

# Everything but main.cpp, shared by the app and the tests, so a new source
# file in src/ needs no line here.
file(GLOB folio_sources CONFIGURE_DEPENDS src/*.cpp src/*.h)
list(REMOVE_ITEM folio_sources ${CMAKE_SOURCE_DIR}/src/main.cpp)
# folio-cifs's rules: Folio names shares' folders and units by them too.
list(APPEND folio_sources src/cifs/rules.cpp src/cifs/rules.h)
add_library(folio_core STATIC ${folio_sources})
target_include_directories(folio_core PUBLIC src)
target_link_libraries(folio_core PUBLIC
  Qt6::Core Qt6::Gui Qt6::Network Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::DBus Qt6::Concurrent
  PkgConfig::GIO PkgConfig::FONTCONFIG ZLIB::ZLIB)
if(WAYLAND_CLIENT_FOUND AND TARGET Qt6::GuiPrivate)
  target_link_libraries(folio_core PUBLIC Qt6::GuiPrivate PkgConfig::WAYLAND_CLIENT)
  target_compile_definitions(folio_core PRIVATE FOLIO_WAYLAND_FOREIGN=1)
  message(STATUS "Wayland xdg-foreign-v2 transient-parent support: enabled")
elseif(WAYLAND_CLIENT_FOUND)
  message(WARNING "wayland-client found but Qt6::GuiPrivate missing; Wayland xdg-foreign-v2 transient parents disabled")
else()
  message(STATUS "Wayland xdg-foreign-v2 transient-parent support: disabled")
endif()
target_compile_options(folio_core PUBLIC -Wall -Wextra)

# Precompile Folio's QML and JS with qmlcachegen so cold start loads compiled
# bytecode/C++ from the binary instead of parsing QML on launch. Optional
# preview viewers (QtQuick.Pdf, QtMultimedia) stay uncompiled resources so
# builds without optional Qt modules still succeed.
file(GLOB folio_qml_files CONFIGURE_DEPENDS src/*.qml src/*.js)
set(folio_optional_qml
  ${CMAKE_SOURCE_DIR}/src/PdfPreview.qml
  ${CMAKE_SOURCE_DIR}/src/MediaPreview.qml
)
list(REMOVE_ITEM folio_qml_files ${folio_optional_qml})
foreach(f IN LISTS folio_qml_files folio_optional_qml)
  get_filename_component(name "${f}" NAME)
  set_source_files_properties("${f}" PROPERTIES QT_RESOURCE_ALIAS "${name}")
endforeach()
qt_add_qml_module(folio_core
  URI FolioUI
  VERSION 1.0
  RESOURCE_PREFIX /
  OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/FolioUI"
  NO_PLUGIN
  QML_FILES ${folio_qml_files}
  RESOURCES ${folio_optional_qml}
)

file(GLOB folio_i18n_files CONFIGURE_DEPENDS src/i18n/*.json)
qt_add_resources(folio_core "folio_assets"
  PREFIX "/"
  BASE src
  FILES src/omarchy.svg ${folio_i18n_files}
)

add_executable(folio src/main.cpp)
target_link_libraries(folio PRIVATE folio_core)

# folio-cifs, the small helper that mounts Windows and Samba shares with the
# kernel's SMB client as root, through pkexec. Plain C++, no Qt: the less
# that runs as root, the better. Its rules are in src/cifs/rules.h.
add_executable(folio-cifs src/cifs/main.cpp src/cifs/rules.cpp src/cifs/process.cpp)
# In lib/folio, where Arch keeps a package's own helpers (not libexec).
set(FOLIO_CIFS_DIR "lib/folio" CACHE STRING "Where folio-cifs is installed, under the prefix")
set(FOLIO_CIFS_PATH "${CMAKE_INSTALL_PREFIX}/${FOLIO_CIFS_DIR}/folio-cifs")
configure_file(share/org.omarchy.folio.cifs.policy.in org.omarchy.folio.cifs.policy @ONLY)
target_compile_definitions(folio_core PRIVATE FOLIO_CIFS="${FOLIO_CIFS_PATH}")

# Where an installed Folio finds its bundled plugins: /usr/share/folio/plugins
# for the usual -DCMAKE_INSTALL_PREFIX=/usr.
target_compile_definitions(folio_core PRIVATE
  FOLIO_PACKAGED_PLUGINS="${CMAKE_INSTALL_FULL_DATADIR}/folio/plugins")

if(BUILD_TESTING)
  # The tests compile the same sources, run offscreen, and read the QML they
  # check straight from src/, or whole windows from the resources.
  enable_testing()

  function(folio_add_test)
    cmake_parse_arguments(ARG "" "NAME" "SOURCES" ${ARGN})
    add_executable(${ARG_NAME} ${ARG_SOURCES} tests/test_helpers.h)
    target_link_libraries(${ARG_NAME} PRIVATE folio_core Qt6::Test)
    # Keep folio_core/folio at Release -O3 while compiling test harnesses at -O1
    # for fast parallel builds.
    target_compile_options(${ARG_NAME} PRIVATE $<$<NOT:$<CONFIG:Debug>>:-O1>)
    # The bundled plugins, which the tests run against stubs.
    target_compile_definitions(${ARG_NAME} PRIVATE FOLIO_PLUGINS="${CMAKE_SOURCE_DIR}/plugins")
    add_test(NAME ${ARG_NAME} COMMAND ${ARG_NAME})
    set_tests_properties(${ARG_NAME} PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)
  endfunction()

  folio_add_test(NAME test_fileops SOURCES tests/test_fileops.cpp)
  folio_add_test(NAME test_ui SOURCES tests/test_ui.cpp)
  folio_add_test(NAME test_media SOURCES tests/test_media.cpp)
  folio_add_test(NAME test_places_disks SOURCES tests/test_places_disks.cpp)
  folio_add_test(NAME test_plugins SOURCES tests/test_plugins.cpp)
  folio_add_test(NAME test_theme_chooser SOURCES tests/test_theme_chooser.cpp)
  add_dependencies(test_theme_chooser folio)
  folio_add_test(NAME test_i18n SOURCES tests/test_i18n.cpp)
  folio_add_test(NAME test_cifs SOURCES tests/test_cifs.cpp src/cifs/process.cpp)
endif()

# `cmake --install build` (with DESTDIR for a package) puts Folio where a
# package does, so a packager needs no list of files of their own. Tests stay
# out of it.
install(TARGETS folio RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS folio-cifs RUNTIME DESTINATION ${FOLIO_CIFS_DIR})
install(FILES "${CMAKE_BINARY_DIR}/org.omarchy.folio.cifs.policy" DESTINATION ${CMAKE_INSTALL_DATADIR}/polkit-1/actions)
install(FILES share/folio.desktop share/folio-chooser.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
# Other apps' Open and Save dialogs: `folio chooser` is an xdg-desktop-portal
# FileChooser backend, which D-Bus starts on demand.
install(FILES share/folio.portal DESTINATION ${CMAKE_INSTALL_DATADIR}/xdg-desktop-portal/portals)
# D-Bus starts the chooser and FileManager1 by their full path, so it's the
# one this install puts folio at, not the /usr/bin the source names.
foreach(service org.freedesktop.impl.portal.desktop.folio.service org.omarchy.folio.FileManager1.service)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/share/${service}")
  file(READ "share/${service}" service_body)
  string(REPLACE "/usr/bin/folio" "${CMAKE_INSTALL_FULL_BINDIR}/folio" service_body "${service_body}")
  file(WRITE "${CMAKE_BINARY_DIR}/${service}" "${service_body}")
  install(FILES "${CMAKE_BINARY_DIR}/${service}" DESTINATION ${CMAKE_INSTALL_DATADIR}/dbus-1/services)
endforeach()
install(FILES share/folio.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/folio)
install(FILES README.md docs/plugins.md DESTINATION ${CMAKE_INSTALL_DOCDIR})
# The bundled plugins keep their modes, so their commands stay executable.
install(DIRECTORY plugins DESTINATION ${CMAKE_INSTALL_DATADIR}/folio USE_SOURCE_PERMISSIONS)
