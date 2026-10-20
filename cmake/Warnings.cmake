add_library(champagne_options INTERFACE)
target_compile_definitions(champagne_options INTERFACE ${CHAMPAGNE_HOST_DEFINE})
target_include_directories(champagne_options INTERFACE ${PROJECT_SOURCE_DIR}/src)
if(MSVC)
    target_compile_options(champagne_options INTERFACE /W4 /permissive-)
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
