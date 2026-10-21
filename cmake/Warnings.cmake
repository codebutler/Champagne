add_library(champagne_options INTERFACE)
target_compile_definitions(champagne_options INTERFACE ${CHAMPAGNE_HOST_DEFINE})
target_include_directories(champagne_options INTERFACE ${PROJECT_SOURCE_DIR}/src)
if(MSVC)
    # /wd4100: unused parameters, as -Wno-unused-parameter below
    target_compile_options(champagne_options INTERFACE /W4 /wd4100 /permissive- /utf-8 /Zc:__cplusplus /bigobj)
    target_compile_definitions(champagne_options INTERFACE _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(champagne_options INTERFACE
        -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
        $<$<COMPILE_LANGUAGE:CXX>:-Wnon-virtual-dtor>)
endif()

# champagne_layer(NAME SOURCES... [DEPS ...])
function(champagne_layer name)
    cmake_parse_arguments(L "" "" "SOURCES;DEPS" ${ARGN})
    add_library(champagne_${name} STATIC ${L_SOURCES})
    target_link_libraries(champagne_${name} PUBLIC champagne_options ${L_DEPS})
endfunction()
