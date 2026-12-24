find_package(Python3 COMPONENTS Interpreter)

add_executable(champagne_unit_tests
    unit/main.cpp
    unit/test_macho.cpp
    unit/test_plist.cpp
    unit/test_vm.cpp
    unit/test_mapping.cpp
    unit/test_meta.cpp
    unit/test_root_image.cpp
    unit/test_vfs.cpp
    unit/test_volume.cpp
    unit/test_cpu.cpp
    unit/test_host_fs.cpp
)
target_link_libraries(champagne_unit_tests PRIVATE champagne_kernel champagne_cpu champagne_host champagne_core)
if(CHAMPAGNE_SYSTEM_UNICORN)
    # Without patch 0004 the block budget is charged in bytes.
    target_compile_definitions(champagne_unit_tests PRIVATE CHAMPAGNE_SYSTEM_UNICORN)
endif()
if(EMSCRIPTEN)
    # Run with node: node tests/champagne_unit_tests.js [name filter]
    target_link_options(champagne_unit_tests PRIVATE -sALLOW_MEMORY_GROWTH=1 -sALLOW_TABLE_GROWTH=1 -sMAXIMUM_MEMORY=4GB
        -sSTACK_SIZE=8MB -sENVIRONMENT=node -sEXIT_RUNTIME=1
        -lnodefs.js --pre-js ${CMAKE_CURRENT_SOURCE_DIR}/unit/node_env.js)
    set_property(TARGET champagne_unit_tests APPEND PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/unit/node_env.js)
endif()
add_test(NAME unit COMMAND champagne_unit_tests)
if(NOT Python3_FOUND)
    message(STATUS "no Python 3: only the unit tests are registered")
    return()
endif()
add_test(NAME layers COMMAND Python3::Interpreter ${PROJECT_SOURCE_DIR}/tools/check_layers.py ${PROJECT_SOURCE_DIR}/src)

# These need CHAMPAGNE_ROOT in the environment and are skipped without it.
add_test(NAME guest COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/guest/run_guest_tests.py $<TARGET_FILE:champagne>)
add_test(NAME gui_textedit COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/gui/run_textedit_test.py $<TARGET_FILE:champagne>)
add_test(NAME gui_apps COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/gui/run_app_smoke.py $<TARGET_FILE:champagne>)
add_test(NAME gui_scroll_hover COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/gui/run_scroll_hover_test.py $<TARGET_FILE:champagne>)
add_test(NAME gui_resize COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/gui/run_resize_test.py $<TARGET_FILE:champagne>)
add_test(NAME gui_open_panel COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/gui/run_open_panel_test.py $<TARGET_FILE:champagne>)
add_test(NAME gui_fsevents COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/gui/run_fsevents_test.py $<TARGET_FILE:champagne>)
add_test(NAME gui_fsevents_volume COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/gui/run_fsevents_test.py $<TARGET_FILE:champagne> volume)
add_test(NAME gui_multitask COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/gui/run_multitask_test.py $<TARGET_FILE:champagne>)
add_test(NAME gui_minimize COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/gui/run_minimize_test.py $<TARGET_FILE:champagne>)
add_test(NAME gui_pasteboard COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/gui/run_pasteboard_test.py $<TARGET_FILE:champagne>)
set_tests_properties(guest gui_textedit gui_apps gui_scroll_hover gui_resize gui_open_panel gui_fsevents gui_fsevents_volume gui_multitask gui_minimize gui_pasteboard PROPERTIES SKIP_RETURN_CODE 77)
