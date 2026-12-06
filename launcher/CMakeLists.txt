add_executable(champagne main.cpp)
target_link_libraries(champagne PRIVATE champagne_services champagne_hle champagne_kernel)
if(MSVC)
    # Without --window the kernel runs on the main thread: give it the 8 MB macOS gives.
    target_link_options(champagne PRIVATE /STACK:8388608)
endif()
if(CHAMPAGNE_ATTRIBUTION AND EMSCRIPTEN)
    target_link_options(champagne PRIVATE --profiling-funcs)   # named V8 profiles
endif()
if(EMSCRIPTEN)
    target_link_options(champagne PRIVATE -lnodefs.js -sALLOW_MEMORY_GROWTH=1 -sALLOW_TABLE_GROWTH=1 -sMAXIMUM_MEMORY=4GB
        -sSTACK_SIZE=8MB -sENVIRONMENT=node -sEXIT_RUNTIME=1
        --pre-js ${PROJECT_SOURCE_DIR}/src/host/wasm/nodefs.js)
    set_property(TARGET champagne APPEND PROPERTY LINK_DEPENDS ${PROJECT_SOURCE_DIR}/src/host/wasm/nodefs.js)

    # The same launcher for a module worker in a browser (tools/browser, docs/browser.md).
    add_executable(champagne_browser main.cpp)
    target_link_libraries(champagne_browser PRIVATE champagne_services champagne_hle champagne_kernel)
    set_target_properties(champagne_browser PROPERTIES OUTPUT_NAME champagne-browser SUFFIX .mjs EXCLUDE_FROM_ALL TRUE)
    target_link_options(champagne_browser PRIVATE -lidbfs.js -sALLOW_MEMORY_GROWTH=1 -sALLOW_TABLE_GROWTH=1
        -sMAXIMUM_MEMORY=4GB -sSTACK_SIZE=8MB -sENVIRONMENT=worker -sEXIT_RUNTIME=1 -sMODULARIZE=1 -sEXPORT_ES6=1
        -sEXPORT_NAME=createChampagne --pre-js ${PROJECT_SOURCE_DIR}/src/host/wasm/browser.js)
    set_property(TARGET champagne_browser APPEND PROPERTY LINK_DEPENDS ${PROJECT_SOURCE_DIR}/src/host/wasm/browser.js)
    if(CHAMPAGNE_ATTRIBUTION)
        target_link_options(champagne_browser PRIVATE --profiling-funcs)
    endif()
endif()
