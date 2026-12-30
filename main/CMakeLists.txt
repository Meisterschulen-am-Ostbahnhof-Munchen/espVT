if(CONFIG_ISOVT_ENABLE_AGISOSTACK)
    # AgIsoStack++ is a regular CMake project, so include it before this
    # component links against its targets. TWAI is the ESP32 CAN controller.
    set(CAN_DRIVER "TWAI")
    set(CAN_STACK_DISABLE_THREADS OFF)
    add_subdirectory(
        "${CMAKE_SOURCE_DIR}/third_party/AgIsoStack-plus-plus"
        "${CMAKE_BINARY_DIR}/agisostack"
    )
    target_compile_definitions(HardwareIntegration PRIVATE ESP_PLATFORM)
endif()

set(ISOVT_SOURCES
    "app_main.cpp"
    "aux_n_manager.cpp"
    "can_monitor.cpp"
    "gc_canvas.cpp"
    "gnss_um982.cpp"
    "isobus_terminal_server.cpp"
    "lcd_panel.cpp"
    "lvgl_terminal_view.cpp"
    "network_share.cpp"
    "logo_image.cpp"
    "object_pool_store.cpp"
    "screen_capture.cpp"
    "section_control.cpp"
    "stb_truetype_impl.c"
    "vt_audio.cpp"
    "ui_text.cpp"
    "user_layout.cpp"
    "vt_font.cpp"
    "vt_graphic_cache.cpp"
    "vt_graphics_context.cpp"
    "vt_scene_renderer.cpp"
    "../third_party/lodepng/lodepng.cpp"
)
# Requirements are resolved before sdkconfig is loaded, so they follow the chip.
set(ISOVT_BOARD_REQUIRES)
if(IDF_TARGET STREQUAL "esp32p4")
    list(APPEND ISOVT_BOARD_REQUIRES esp_driver_ppa esp_driver_rmt esp_lcd_touch_gsl3680 fatfs vfs)
endif()
if(CONFIG_ISOVT_BOARD_GUITION_JC8012P4A1C)
    list(APPEND ISOVT_SOURCES
        "board_support_jc8012p4.cpp"
        "jc8012_lcd_init.c"
        "lcd_backend_dsi.cpp"
        "touch_gsl3680.cpp"
    )
    if(CONFIG_ISOVT_KEYPAD)
        list(APPEND ISOVT_SOURCES "keypad.cpp" "keypad_leds.cpp")
    endif()
else()
    if(CONFIG_ISOVT_BOARD_WAVESHARE_ESP32S3_TOUCH_LCD_5)
        list(APPEND ISOVT_SOURCES "board_support_waveshare5.cpp")
    else()
        list(APPEND ISOVT_SOURCES "board_support_waveshare7b.cpp")
    endif()
    list(APPEND ISOVT_SOURCES
        "lcd_backend_rgb.cpp"
        "touch_gt911.cpp"
    )
endif()

idf_component_register(
    SRCS
        ${ISOVT_SOURCES}
    INCLUDE_DIRS
        "."
    PRIV_INCLUDE_DIRS
        "../third_party/lodepng"
        "../third_party/stb"
    REQUIRES
        driver
        esp_app_format
        esp_driver_gpio
        esp_driver_i2c
        esp_driver_i2s
        esp_driver_uart
        esp_event
        esp_http_client
        esp_lcd
        esp_mm
        esp_netif
        esp_timer
        esp_wifi
        lwip
        mbedtls
        nvs_flash
        pthread
        spiffs
        ${ISOVT_BOARD_REQUIRES}
    EMBED_FILES
        "../assets/fonts/RobotoMono-Regular.ttf"
        "../assets/fonts/Roboto-Regular.ttf"
        "../assets/fonts/RobotoMono-Italic.ttf"
)

# Third-party rasterizer, compiled as shipped.
set_source_files_properties("stb_truetype_impl.c" PROPERTIES COMPILE_OPTIONS "-w")
# PNG decoder for Graphic Data objects: only the decoder, with the allocators of
# vt_graphic_cache.cpp. Both files need the same configuration of lodepng.h.
set_source_files_properties("../third_party/lodepng/lodepng.cpp" "vt_graphic_cache.cpp" PROPERTIES
    COMPILE_DEFINITIONS "LODEPNG_NO_COMPILE_ENCODER;LODEPNG_NO_COMPILE_DISK;LODEPNG_NO_COMPILE_ANCILLARY_CHUNKS;LODEPNG_NO_COMPILE_ERROR_TEXT;LODEPNG_NO_COMPILE_ALLOCATORS;LODEPNG_NO_COMPILE_CPP")

find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(LOGO_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(LOGO_HEADER "${LOGO_GENERATED_DIR}/logo_rgb565.hpp")
# The boot logo is drawn in the UI area; on the 10.1" board that area is scaled
# by 5/4, so the asset is generated at that size and copied 1:1.
if(CONFIG_ISOVT_BOARD_GUITION_JC8012P4A1C)
    set(LOGO_MAX_WIDTH 900)
    set(LOGO_MAX_HEIGHT 350)
    set(LOGO_PADDING 15)
else()
    set(LOGO_MAX_WIDTH 720)
    set(LOGO_MAX_HEIGHT 280)
    set(LOGO_PADDING 12)
endif()
if(CONFIG_ISOVT_BOOT_LOGO_MEISTERSCHULEN)
    # The image already contains the protection zone of the corporate design;
    # a padding larger than the image keeps it instead of cropping to the logo.
    set(LOGO_SOURCE "${CMAKE_SOURCE_DIR}/assets/logos/meisterschulen_am_ostbahnhof.png")
    set(LOGO_PADDING 100000)
else()
    set(LOGO_SOURCE "${CMAKE_SOURCE_DIR}/logo.png")
endif()
add_custom_command(
    OUTPUT "${LOGO_HEADER}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${LOGO_GENERATED_DIR}"
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/tools/bmp_to_rgb565.py"
            "${LOGO_SOURCE}" "${LOGO_HEADER}" --max-width ${LOGO_MAX_WIDTH} --max-height ${LOGO_MAX_HEIGHT} --padding ${LOGO_PADDING}
    DEPENDS "${LOGO_SOURCE}" "${CMAKE_SOURCE_DIR}/tools/bmp_to_rgb565.py" "${CMAKE_CURRENT_LIST_FILE}"
    COMMENT "Preparing RGB565 boot logo"
    VERBATIM
)
add_custom_target(isovt_logo_asset DEPENDS "${LOGO_HEADER}")
add_dependencies(${COMPONENT_LIB} isovt_logo_asset)
target_include_directories(${COMPONENT_LIB} PRIVATE "${LOGO_GENERATED_DIR}")

if(CONFIG_ISOVT_ENABLE_AGISOSTACK)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ISOVT_ENABLE_AGISOSTACK=1)
    target_link_libraries(Isobus PRIVATE idf::pthread idf::heap)
    # At -O2 GCC gives the VT server's process_connection_dependent_messages()
    # a 7 KB stack frame (480 bytes at -Os), and every nested macro runs it
    # again on the CAN thread's 24 KB stack.
    set_source_files_properties(
        "${CMAKE_SOURCE_DIR}/third_party/AgIsoStack-plus-plus/isobus/src/isobus_virtual_terminal_server.cpp"
        TARGET_DIRECTORY Isobus
        PROPERTIES COMPILE_OPTIONS "-Os")
    target_link_libraries(${COMPONENT_LIB} PRIVATE isobus::Isobus isobus::HardwareIntegration isobus::Utility)
endif()
