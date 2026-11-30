cmake_minimum_required(VERSION 3.16)

# Every build directory carries its own sdkconfig (see make_espVT.sh), so the
# board and feature variants never overwrite each other's configuration.
set(SDKCONFIG "${CMAKE_BINARY_DIR}/sdkconfig")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

idf_build_set_property(DEPENDENCIES_LOCK dependencies.lock.${IDF_TARGET})
if(IDF_TARGET STREQUAL "esp32p4")
    # The riscv32 libstdc++ of the ESP-IDF 6.1 toolchain lacks the atomic lock
    # policy, so every std::shared_ptr control block creates its own pthread
    # mutex (a FreeRTOS semaphore in internal RAM) and ignores a failed create.
    # A large object pool exhausts internal RAM that way, and the next control
    # block with an uninitialised mutex crashes when it is destroyed. The P4 has
    # atomics, so use the atomic policy for all C++ code we compile. libstdc++
    # code that passes shared_ptr across its own boundary (std::future,
    # std::filesystem) is not used. This is the workaround Espressif gives in
    # espressif/crosstool-NG#82; ESP-IDF master has CONFIG_COMPILER_CXX_ATOMIC_LOCK_POLICY
    # for it, which can replace this once our ESP-IDF version has it.
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-D_GLIBCXX_HAVE_ATOMIC_LOCK_POLICY=1>)
endif()
if(NOT IDF_TARGET STREQUAL "esp32p4")
    # Touch driver of the ESP32-P4 board; its registry dependencies are P4-only.
    list(APPEND EXCLUDE_COMPONENTS esp_lcd_touch_gsl3680)
endif()

project(esp_isobus_vt)
