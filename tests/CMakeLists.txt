add_executable(champagne_unit_tests
    unit/main.cpp
    unit/test_macho.cpp
)
target_link_libraries(champagne_unit_tests PRIVATE champagne_core champagne_host)
target_compile_definitions(champagne_unit_tests PRIVATE CHAMPAGNE_SOURCE_DIR="${PROJECT_SOURCE_DIR}")
add_test(NAME unit COMMAND champagne_unit_tests)
add_test(NAME layers COMMAND python3 ${PROJECT_SOURCE_DIR}/tools/check_layers.py ${PROJECT_SOURCE_DIR}/src)
