cmake_minimum_required(VERSION 3.20)
project(hyprsharepicker VERSION 0.1.1 LANGUAGES C CXX)

include(GNUInstallDirs)
find_package(PkgConfig REQUIRED)
pkg_check_modules(TOOLKIT REQUIRED IMPORTED_TARGET hyprtoolkit>=0.7.0 hyprutils)
pkg_check_modules(WAYLAND REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(CAIRO REQUIRED IMPORTED_TARGET cairo)
pkg_check_modules(XKB REQUIRED IMPORTED_TARGET xkbcommon)
pkg_check_modules(PROTOCOLS REQUIRED wayland-protocols>=1.40)
pkg_get_variable(WAYLAND_PROTOCOLS wayland-protocols pkgdatadir)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

set(PROTOCOL_SOURCES)
function(add_protocol name xml)
    set(header "${CMAKE_CURRENT_BINARY_DIR}/${name}-client.h")
    set(code "${CMAKE_CURRENT_BINARY_DIR}/${name}-protocol.c")
    add_custom_command(OUTPUT "${header}" "${code}"
        COMMAND "${WAYLAND_SCANNER}" client-header "${xml}" "${header}"
        COMMAND "${WAYLAND_SCANNER}" private-code "${xml}" "${code}"
        DEPENDS "${xml}"
        VERBATIM)
    set(PROTOCOL_SOURCES ${PROTOCOL_SOURCES} "${header}" "${code}" PARENT_SCOPE)
endfunction()

foreach(protocol ext-image-copy-capture ext-image-capture-source ext-foreign-toplevel-list ext-workspace)
    add_protocol(${protocol}-v1 "${WAYLAND_PROTOCOLS}/staging/${protocol}/${protocol}-v1.xml")
endforeach()
add_protocol(xdg-output-unstable-v1 "${WAYLAND_PROTOCOLS}/unstable/xdg-output/xdg-output-unstable-v1.xml")
foreach(protocol hyprland-toplevel-mapping-v1 hyprland-workspace-image-capture-source-v1 wlr-foreign-toplevel-management-unstable-v1)
    add_protocol(${protocol} "${CMAKE_CURRENT_SOURCE_DIR}/protocols/${protocol}.xml")
endforeach()

add_executable(hyprsharepicker src/main.cpp src/Portal.cpp src/Capture.cpp ${PROTOCOL_SOURCES})
target_compile_features(hyprsharepicker PRIVATE cxx_std_23)
target_compile_options(hyprsharepicker PRIVATE -Wall -Wextra -Wpedantic)
target_include_directories(hyprsharepicker PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(hyprsharepicker PRIVATE PkgConfig::TOOLKIT PkgConfig::WAYLAND PkgConfig::CAIRO PkgConfig::XKB)
install(TARGETS hyprsharepicker RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
