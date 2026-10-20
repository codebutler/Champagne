# Host platform detection. CHAMPAGNE_HOST picks the host layer implementation.
if(APPLE)
    set(_default_host macos)
elseif(WIN32)
    set(_default_host windows)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(_default_host linux)
else()
    set(_default_host posix)
endif()
set(CHAMPAGNE_HOST ${_default_host} CACHE STRING "Host layer: macos, linux, windows")
set_property(CACHE CHAMPAGNE_HOST PROPERTY STRINGS macos linux windows)

if(CHAMPAGNE_HOST STREQUAL "windows")
    message(FATAL_ERROR "the Windows host layer is not written yet")
endif()

# Compile definitions every layer may test (only host/ and cpu/native/ may
# include platform headers, but all code may know which host it is built for).
set(CHAMPAGNE_HOST_DEFINE CHAMPAGNE_HOST_${CHAMPAGNE_HOST})
string(TOUPPER ${CHAMPAGNE_HOST_DEFINE} CHAMPAGNE_HOST_DEFINE)
