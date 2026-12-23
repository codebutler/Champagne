# Live windows on Linux: the Wayland client library, libxkbcommon and the
# protocols' descriptions. Without them champagne is built without --window.
find_package(PkgConfig)
find_program(CHAMPAGNE_WAYLAND_SCANNER wayland-scanner)
if(PkgConfig_FOUND)
    pkg_check_modules(CHAMPAGNE_WAYLAND IMPORTED_TARGET wayland-client>=1.22 xkbcommon)
    pkg_get_variable(_protocols wayland-protocols pkgdatadir)
endif()
if(NOT CHAMPAGNE_WAYLAND_FOUND OR NOT _protocols OR NOT CHAMPAGNE_WAYLAND_SCANNER)
    message(STATUS "Live windows: off (they need wayland-client, xkbcommon, wayland-scanner and wayland-protocols)")
    return()
endif()

set(CHAMPAGNE_WAYLAND_SOURCES linux/display.cpp linux/surface.cpp linux/keyboard.cpp)
set(_out ${CMAKE_CURRENT_BINARY_DIR}/wayland)
file(MAKE_DIRECTORY ${_out})
foreach(_xml
        ${_protocols}/stable/xdg-shell/xdg-shell.xml
        ${_protocols}/stable/tablet/tablet-v2.xml                       # cursor-shape names its types
        ${_protocols}/staging/cursor-shape/cursor-shape-v1.xml
        ${_protocols}/staging/xdg-activation/xdg-activation-v1.xml
        ${CMAKE_CURRENT_SOURCE_DIR}/linux/xx-zones-v1.xml)
    get_filename_component(_name ${_xml} NAME_WE)
    add_custom_command(OUTPUT ${_out}/${_name}.c ${_out}/${_name}.h
        COMMAND ${CHAMPAGNE_WAYLAND_SCANNER} private-code ${_xml} ${_out}/${_name}.c
        COMMAND ${CHAMPAGNE_WAYLAND_SCANNER} client-header ${_xml} ${_out}/${_name}.h
        DEPENDS ${_xml} VERBATIM)
    set_source_files_properties(${_out}/${_name}.c PROPERTIES COMPILE_OPTIONS -w)
    list(APPEND CHAMPAGNE_WAYLAND_SOURCES ${_out}/${_name}.c ${_out}/${_name}.h)
endforeach()
