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
endif()
