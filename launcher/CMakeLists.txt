add_executable(champagne main.cpp)
target_link_libraries(champagne PRIVATE champagne_services champagne_hle champagne_kernel)
if(MSVC)
    # Without --window the kernel runs on the main thread: give it the 8 MB macOS gives.
    target_link_options(champagne PRIVATE /STACK:8388608)
endif()
