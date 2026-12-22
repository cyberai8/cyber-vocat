# Define source files
set(SOURCES "audio/audio_codec.cc"
            "audio/audio_service.cc"
            "audio/demuxer/ogg_demuxer.cc"
            "audio/codecs/no_audio_codec.cc"
            "audio/codecs/box_audio_codec.cc"
            "audio/codecs/es8311_audio_codec.cc"
            "audio/codecs/es8374_audio_codec.cc"
            "audio/codecs/es8388_audio_codec.cc"
            "audio/codecs/es8389_audio_codec.cc"
            "audio/codecs/dummy_audio_codec.cc"
            "audio/processors/audio_debugger.cc"
            "led/single_led.cc"
            "led/circular_strip.cc"
            "led/gpio_led.cc"
            "display/display.cc"
            "display/lcd_display.cc"
            "display/oled_display.cc"
            "display/lvgl_display/lvgl_display.cc"
            "display/alarm_pcm_player.cc"
            "display/lvgl_display/emoji_collection.cc"
            "display/lvgl_display/lvgl_theme.cc"
            "display/lvgl_display/lvgl_font.cc"
            "display/lvgl_display/lvgl_image.cc"
            "display/lvgl_display/bmp_to_frame.cc"
            "display/lvgl_display/gif/lvgl_gif.cc"
            "display/lvgl_display/gif/gifdec.c"
            "display/lvgl_display/jpg/image_to_jpeg.cpp"
            "display/lvgl_display/jpg/jpeg_to_image.c"
            "display/ring_page_clock.cc"
            "display/ring_page_home.cc"
            "display/ring_page_hourglass.cc"
            "display/ring_page_music.cc"
            "display/ring_page_picture.cc"
            "display/ring_page_settings.cc"
            "display/ring_page_video.cc"
            "display/ring_page_openclaw.cc"
            "display/ring_page_telnet.cc"
            "protocols/protocol.cc"
            "protocols/mqtt_protocol.cc"
            "protocols/websocket_protocol.cc"
            "mcp_server.cc"
            "ring_menu_modules/ring_menu_dispatcher.cc"
            "ring_menu_modules/ring_clock_module.cc"
            "ring_menu_modules/ring_home_module.cc"
            "ring_menu_modules/ring_hourglass_module.cc"
            "ring_menu_modules/ring_music_module.cc"
            "ring_menu_modules/ring_picture_module.cc"
            "ring_menu_modules/ring_settings_module.cc"
            "ring_menu_modules/ring_video_module.cc"
            "ring_menu_modules/ring_openclaw_module.cc"
            "ring_menu_modules/ring_telnet_module.cc"
            "system_info.cc"
            "system_time.cc"
            "timezone_manager.cc"
            "application.cc"
            "ota.cc"
            "settings.cc"
            "dictation_forward.cc"
            "device_state_machine.cc"
            "assets.cc"
            "main.cc"
            )

if(CONFIG_USE_BROOKESIA_UI)
    list(APPEND SOURCES
        "display/brookesia/vocat_lvgl_port.cc"
        "display/brookesia/vocat_emotion_map.cc"
        "display/brookesia/brookesia_display.cc"
        "display/brookesia/brookesia_pointer_gestures.cc"
        "display/brookesia/vocat_eaf_player.cc"
        "display/brookesia/brookesia_page_common.cc"
        "display/brookesia/brookesia_font.cc"
        "display/brookesia/font_vocat_big_30.c"
        "display/brookesia/brookesia_mmap_icon.cc"
        "display/brookesia/brookesia_subpages_core.cc"
        "display/brookesia/brookesia_page_hourglass.cc"
        "display/brookesia/brookesia_page_clock.cc"
        "display/brookesia/brookesia_page_music.cc"
        "display/brookesia/music_cover_default.c"
        "display/brookesia/alarm_icon.c"
        "display/brookesia/brookesia_page_picture.cc"
        "display/brookesia/brookesia_page_settings.cc"
        "display/emote_subtitle_util.cc"
    )
else()
    list(APPEND SOURCES
        "display/emote_display.cc"
        "display/emote_music_page.cc"
        "display/emote_picture_page.cc"
        "display/emote_clock_page.cc"
        "display/emote_hourglass_page.cc"
        "display/font_hourglass_cn_28.c"
        "display/font_power_overlay_cn_28.c"
        "display/emote_settings_page.cc"
        "display/emote_telnet_dictation_page.cc"
        "display/emote_openclaw_page.cc"
        "display/emote_subtitle_util.cc"
    )
endif()

set(INCLUDE_DIRS "." "display" "display/brookesia" "display/lvgl_display" "display/lvgl_display/jpg" "audio" "audio/demuxer" "protocols")

if(CONFIG_USE_BROOKESIA_UI)
    list(APPEND INCLUDE_DIRS
        "${CMAKE_CURRENT_LIST_DIR}/../components/espressif2022__esp_emote_gfx/include"
        "${CMAKE_CURRENT_LIST_DIR}/../components/espressif2022__esp_emote_gfx/src/lib/eaf"
    )
endif()

# Add board common files
list(APPEND SOURCES
    "boards/common/board.cc"
    "boards/common/esp32_music.cc"
    "boards/common/TF_menthod.cc"
    "boards/common/wifi_board.cc"
    "boards/common/ml307_board.cc"
    "boards/common/nt26_board.cc"
    "boards/common/dual_network_board.cc"
    "boards/common/adc_battery_monitor.cc"
    "boards/common/axp2101.cc"
    "boards/common/backlight.cc"
    "boards/common/button.cc"
    "boards/common/i2c_device.cc"
    "boards/common/knob.cc"
    "boards/common/power_save_timer.cc"
    "boards/common/press_to_talk_mcp_tool.cc"
    "boards/common/sleep_timer.cc"
    "boards/common/sy6970.cc"
    "boards/common/system_reset.cc"
)
list(APPEND INCLUDE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/boards/common)


idf_build_get_property(build_components BUILD_COMPONENTS)
# Function to find component dynamically by pattern
function(find_component_by_pattern PATTERN COMPONENT_VAR PATH_VAR)
    foreach(COMPONENT ${build_components})
        if(COMPONENT MATCHES "${PATTERN}")
            set(${COMPONENT_VAR} ${COMPONENT} PARENT_SCOPE)
            idf_component_get_property(COMPONENT_PATH ${COMPONENT} COMPONENT_DIR)
            set(${PATH_VAR} "${COMPONENT_PATH}" PARENT_SCOPE)
            break()
        endif()
    endforeach()
endfunction()

# Set default BUILTIN_TEXT_FONT and BUILTIN_ICON_FONT
set(BUILTIN_TEXT_FONT font_puhui_14_1)
set(BUILTIN_ICON_FONT font_awesome_14_1)

set(EMOTE_RESOLUTION "320_240")

# Add board files according to BOARD_TYPE
# Set default assets if the board uses partition table V2
if(CONFIG_BOARD_TYPE_ESP_VOCAT)
    set(BOARD_TYPE "esp-vocat")
    set(BUILTIN_TEXT_FONT font_puhui_20_4)
    set(BUILTIN_ICON_FONT font_awesome_20_4)
    set(DEFAULT_EMOJI_COLLECTION twemoji_64)
    set(EMOTE_RESOLUTION "360_360")
    # set(EMOTE_EXTERNAL_PATH "${CMAKE_CURRENT_SOURCE_DIR}/boards/esp-vocat/assets")
    list(APPEND BOARD_EXTRA_SOURCES
        "boards/esp-vocat/base_uart.cc"
        "boards/esp-vocat/bq27220_profile.cc"
        "boards/esp-vocat/bq27220/bq27220.c"
    )
    list(APPEND INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/boards/esp-vocat/bq27220"
    )
elseif(CONFIG_BOARD_TYPE_CYBER_VOCAT)
    set(BOARD_TYPE "cyber-vocat")
    set(BUILTIN_TEXT_FONT font_puhui_20_4)
    set(BUILTIN_ICON_FONT font_awesome_20_4)
    set(DEFAULT_EMOJI_COLLECTION twemoji_64)
    set(EMOTE_RESOLUTION "360_360")
    # set(EMOTE_EXTERNAL_PATH "${CMAKE_CURRENT_SOURCE_DIR}/boards/cyber-vocat/assets")
    list(APPEND BOARD_EXTRA_SOURCES
        "boards/cyber-vocat/base_uart.cc"
        "boards/cyber-vocat/bq27220_profile.cc"
        "boards/cyber-vocat/bq27220/bq27220.c"
    )
    list(APPEND INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/boards/cyber-vocat"
        "${CMAKE_CURRENT_SOURCE_DIR}/boards/cyber-vocat/bq27220"
    )
elseif(CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2)
    set(BOARD_TYPE "esp-vocat-v1_2")
    set(BUILTIN_TEXT_FONT font_puhui_20_4)
    set(BUILTIN_ICON_FONT font_awesome_20_4)
    set(DEFAULT_EMOJI_COLLECTION twemoji_64)
    set(EMOTE_RESOLUTION "360_360")
    list(APPEND BOARD_EXTRA_SOURCES
        "boards/esp-vocat-v1_2/base_uart.cc"
        "boards/esp-vocat-v1_2/bq27220_profile.cc"
        "boards/esp-vocat-v1_2/bq27220/bq27220.c"
    )
    list(APPEND INCLUDE_DIRS
        "${CMAKE_CURRENT_SOURCE_DIR}/boards/esp-vocat-v1_2/bq27220"
    )
endif()

if(MANUFACTURER)
    file(GLOB BOARD_SOURCES
        ${CMAKE_CURRENT_SOURCE_DIR}/boards/${MANUFACTURER}/${BOARD_TYPE}/*.cc
        ${CMAKE_CURRENT_SOURCE_DIR}/boards/${MANUFACTURER}/${BOARD_TYPE}/*.c
    )
else()
    file(GLOB BOARD_SOURCES
        ${CMAKE_CURRENT_SOURCE_DIR}/boards/${BOARD_TYPE}/*.cc
        ${CMAKE_CURRENT_SOURCE_DIR}/boards/${BOARD_TYPE}/*.c
    )
endif()
list(APPEND SOURCES ${BOARD_SOURCES})
list(APPEND SOURCES ${BOARD_EXTRA_SOURCES})

# Select audio processor according to Kconfig
if(CONFIG_USE_AUDIO_PROCESSOR)
    list(APPEND SOURCES "audio/processors/afe_audio_processor.cc")
else()
    list(APPEND SOURCES "audio/processors/no_audio_processor.cc")
endif()
if(CONFIG_IDF_TARGET_ESP32S3 OR CONFIG_IDF_TARGET_ESP32P4)
    list(APPEND SOURCES "audio/wake_words/afe_wake_word.cc")
    list(APPEND SOURCES "audio/wake_words/custom_wake_word.cc")
else()
    list(APPEND SOURCES "audio/wake_words/esp_wake_word.cc")
endif()

# Select language directory according to Kconfig
if(CONFIG_LANGUAGE_ZH_CN)
    set(LANG_DIR "zh-CN")
elseif(CONFIG_LANGUAGE_ZH_TW)
    set(LANG_DIR "zh-TW")
elseif(CONFIG_LANGUAGE_EN_US)
    set(LANG_DIR "en-US")
elseif(CONFIG_LANGUAGE_JA_JP)
    set(LANG_DIR "ja-JP")
elseif(CONFIG_LANGUAGE_KO_KR)
    set(LANG_DIR "ko-KR")
elseif(CONFIG_LANGUAGE_VI_VN)
    set(LANG_DIR "vi-VN")
elseif(CONFIG_LANGUAGE_TH_TH)
    set(LANG_DIR "th-TH")
elseif(CONFIG_LANGUAGE_DE_DE)
    set(LANG_DIR "de-DE")
elseif(CONFIG_LANGUAGE_FR_FR)
    set(LANG_DIR "fr-FR")
elseif(CONFIG_LANGUAGE_ES_ES)
    set(LANG_DIR "es-ES")
elseif(CONFIG_LANGUAGE_IT_IT)
    set(LANG_DIR "it-IT")
elseif(CONFIG_LANGUAGE_RU_RU)
    set(LANG_DIR "ru-RU")
elseif(CONFIG_LANGUAGE_AR_SA)
    set(LANG_DIR "ar-SA")
elseif(CONFIG_LANGUAGE_HI_IN)
    set(LANG_DIR "hi-IN")
elseif(CONFIG_LANGUAGE_PT_PT)
    set(LANG_DIR "pt-PT")
elseif(CONFIG_LANGUAGE_PL_PL)
    set(LANG_DIR "pl-PL")
elseif(CONFIG_LANGUAGE_CS_CZ)
    set(LANG_DIR "cs-CZ")
elseif(CONFIG_LANGUAGE_FI_FI)
    set(LANG_DIR "fi-FI")
elseif(CONFIG_LANGUAGE_TR_TR)
    set(LANG_DIR "tr-TR")
elseif(CONFIG_LANGUAGE_ID_ID)
    set(LANG_DIR "id-ID")
elseif(CONFIG_LANGUAGE_UK_UA)
    set(LANG_DIR "uk-UA")
elseif(CONFIG_LANGUAGE_RO_RO)
    set(LANG_DIR "ro-RO")
elseif(CONFIG_LANGUAGE_BG_BG)
    set(LANG_DIR "bg-BG")
elseif(CONFIG_LANGUAGE_CA_ES)
    set(LANG_DIR "ca-ES")
elseif(CONFIG_LANGUAGE_DA_DK)
    set(LANG_DIR "da-DK")
elseif(CONFIG_LANGUAGE_EL_GR)
    set(LANG_DIR "el-GR")
elseif(CONFIG_LANGUAGE_FA_IR)
    set(LANG_DIR "fa-IR")
elseif(CONFIG_LANGUAGE_FIL_PH)
    set(LANG_DIR "fil-PH")
elseif(CONFIG_LANGUAGE_HE_IL)
    set(LANG_DIR "he-IL")
elseif(CONFIG_LANGUAGE_HR_HR)
    set(LANG_DIR "hr-HR")
elseif(CONFIG_LANGUAGE_HU_HU)
    set(LANG_DIR "hu-HU")
elseif(CONFIG_LANGUAGE_MS_MY)
    set(LANG_DIR "ms-MY")
elseif(CONFIG_LANGUAGE_NB_NO)
    set(LANG_DIR "nb-NO")
elseif(CONFIG_LANGUAGE_NL_NL)
    set(LANG_DIR "nl-NL")
elseif(CONFIG_LANGUAGE_SK_SK)
    set(LANG_DIR "sk-SK")
elseif(CONFIG_LANGUAGE_SL_SI)
    set(LANG_DIR "sl-SI")
elseif(CONFIG_LANGUAGE_SV_SE)
    set(LANG_DIR "sv-SE")
elseif(CONFIG_LANGUAGE_SR_RS)
    set(LANG_DIR "sr-RS")
endif()

# Use CMAKE_CURRENT_LIST_DIR: during IDF component requirements pass,
# CMAKE_CURRENT_SOURCE_DIR may point at the build directory.
set(MAIN_COMPONENT_DIR ${CMAKE_CURRENT_LIST_DIR})
set(MAIN_ASSETS_DIR "${MAIN_COMPONENT_DIR}/assets")

set(LANG_HEADER "${MAIN_ASSETS_DIR}/lang_config.h")
set(LANG_IMPL "${CMAKE_BINARY_DIR}/lang_config_data.cc")
list(APPEND SOURCES "${LANG_IMPL}" "locale_manager.cc")
set(LOCALE_SOUND_STAGING "${CMAKE_BINARY_DIR}/locale_sounds")
set(LOCALE_SOUND_WHITELIST activation welcome wificonfig upgrade scan_bind_cyberpet net_ok_bind_cyberpet)
set(LOCALE_DIGIT_SOUND_LIST 0 1 2 3 4 5 6 7 8 9)
set(LOCALE_EMBEDDED_SOUNDS ${LOCALE_SOUND_WHITELIST} ${LOCALE_DIGIT_SOUND_LIST})
set(RUNTIME_LOCALE_CODES zh-CN en-US ru-RU)
set(LOCALE_SOUND_FALLBACK "${MAIN_ASSETS_DIR}/common/boot.ogg")

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    file(MAKE_DIRECTORY ${LOCALE_SOUND_STAGING})
    set(LANG_SOUNDS "")
    foreach(LOC_CODE IN LISTS RUNTIME_LOCALE_CODES)
        string(REPLACE "-" "_" LOC_SLUG ${LOC_CODE})
        string(TOLOWER ${LOC_SLUG} LOC_SLUG)
        foreach(SOUND_NAME IN LISTS LOCALE_EMBEDDED_SOUNDS)
            set(SRC_OGG "${MAIN_ASSETS_DIR}/locales/${LOC_CODE}/${SOUND_NAME}.ogg")
            if(NOT EXISTS "${SRC_OGG}")
                set(SRC_OGG "${MAIN_ASSETS_DIR}/locales/en-US/${SOUND_NAME}.ogg")
            endif()
            if(NOT EXISTS "${SRC_OGG}")
                set(SRC_OGG "${MAIN_ASSETS_DIR}/locales/zh-CN/${SOUND_NAME}.ogg")
            endif()
            if(NOT EXISTS "${SRC_OGG}")
                set(SRC_OGG "${LOCALE_SOUND_FALLBACK}")
                message(STATUS "Locale sound fallback boot.ogg for ${LOC_CODE}/${SOUND_NAME}")
            endif()
            set(DST_OGG "${LOCALE_SOUND_STAGING}/loc_${LOC_SLUG}_${SOUND_NAME}.ogg")
            configure_file("${SRC_OGG}" "${DST_OGG}" COPYONLY)
            list(APPEND LANG_SOUNDS "${DST_OGG}")
        endforeach()
    endforeach()
else()
    set(LANG_SOUNDS "")
endif()

file(GLOB COMMON_SOUNDS "${MAIN_ASSETS_DIR}/common/*.ogg")
file(GLOB COMMON_PCM_SOUNDS "${MAIN_ASSETS_DIR}/common/*.pcm")

# If target chip is ESP32, exclude specific files to avoid build errors
if(CONFIG_IDF_TARGET_ESP32)
    list(REMOVE_ITEM SOURCES "audio/codecs/box_audio_codec.cc"
                             "audio/codecs/es8388_audio_codec.cc"
                             "audio/codecs/es8389_audio_codec.cc"
                             "led/gpio_led.cc"
                             "display/lvgl_display/jpg/image_to_jpeg.cpp"
                             "display/lvgl_display/jpg/jpeg_to_image.c"
                             "boards/common/nt26_board.cc"
                             "boards/common/ml307_board.cc"
                             "boards/common/dual_network_board.cc"
                             )
endif()

# Include EspVideo if target is ESP32S3 or ESP32P4
if(CONFIG_IDF_TARGET_ESP32S3 OR CONFIG_IDF_TARGET_ESP32P4)
    list(APPEND SOURCES "boards/common/esp_video.cc"
                        "boards/common/rndis_board.cc"
                        )
endif()

# Include Esp32Camera if target is ESP32S3
if(CONFIG_IDF_TARGET_ESP32S3)
    list(APPEND SOURCES "boards/common/esp32_camera.cc")
endif()

set(MAIN_PRIV_REQUIRES_EXTRA "")
set(MAIN_REQUIRES_EXTRA "")
list(APPEND MAIN_REQUIRES_EXTRA
    espressif2022__esp_emote_expression
)
if(CONFIG_BOARD_TYPE_ESP_VOCAT OR CONFIG_BOARD_TYPE_CYBER_VOCAT OR CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2)
    list(APPEND INCLUDE_DIRS
        "../components/78__esp-ml307/include"
    )
    list(APPEND MAIN_PRIV_REQUIRES_EXTRA
        espressif__touch_slider_sensor
        espressif__touch_button_sensor
        espfriends__audio_doa
        espressif2022__echoear_base_control
        espressif__qma6100p
    )
    list(APPEND MAIN_REQUIRES_EXTRA
        "78__esp-ml307"
    )
endif()

if(CONFIG_USE_BROOKESIA_UI)
    list(APPEND MAIN_PRIV_REQUIRES_EXTRA
        espressif__esp_lvgl_adapter
        espressif2022__esp_emote_assets
    )
    list(APPEND MAIN_REQUIRES_EXTRA
        espressif2022__esp_emote_gfx
    )
elseif(CONFIG_USE_EMOTE_MESSAGE_STYLE)
    list(APPEND MAIN_REQUIRES_EXTRA
        espressif2022__esp_emote_expression
        espressif2022__esp_emote_gfx
        espressif2022__esp_emote_assets
    )
endif()

set(BROOKESIA_EMBED_FILES "")
if(CONFIG_USE_BROOKESIA_UI)
    # App/OTA partition blob — not expression assets mmap.
    list(APPEND BROOKESIA_EMBED_FILES
        "display/brookesia/assets/music_cover_default.bin"
        "display/brookesia/assets/alarm_icon.bin"
    )
endif()

idf_component_register(SRCS ${SOURCES}
                    EMBED_FILES ${LANG_SOUNDS} ${COMMON_SOUNDS} ${COMMON_PCM_SOUNDS} ${BROOKESIA_EMBED_FILES}
                    INCLUDE_DIRS ${INCLUDE_DIRS}
                    WHOLE_ARCHIVE
                    REQUIRES
                        ${MAIN_REQUIRES_EXTRA}
                    PRIV_REQUIRES
                        esp_pm
                        esp_psram
                        esp_netif
                        espressif__esp_mmap_assets
                        esp_driver_gpio
                        esp_driver_uart
                        esp_driver_spi
                        esp_driver_i2c
                        esp_driver_i2s
                        esp_driver_jpeg
                        esp_driver_ppa
                        esp_app_format
                        app_update
                        spi_flash
                        console
                        efuse
                        bt
                        pthread
                        blufi_wificfg
                        fatfs
                        ${MAIN_PRIV_REQUIRES_EXTRA}
                    )

# Use target_compile_definitions to define BOARD_TYPE, BOARD_NAME
# If BOARD_NAME is empty, use BOARD_TYPE
if(NOT BOARD_NAME)
    set(BOARD_NAME ${BOARD_TYPE})
endif()
target_compile_definitions(${COMPONENT_LIB}
                    PRIVATE BOARD_TYPE=\"${BOARD_TYPE}\" BOARD_NAME=\"${BOARD_NAME}\"
                    PRIVATE BUILTIN_TEXT_FONT=${BUILTIN_TEXT_FONT} BUILTIN_ICON_FONT=${BUILTIN_ICON_FONT}
                    )

# Runtime zh-CN / en-US / ru-RU (settings switch + restart)
add_custom_command(
    OUTPUT ${LANG_HEADER} ${LANG_IMPL}
    COMMAND python ${PROJECT_DIR}/scripts/gen_lang_runtime.py
            --default-language "${LANG_DIR}"
            --assets-dir "${MAIN_ASSETS_DIR}"
            --header "${LANG_HEADER}"
            --impl "${LANG_IMPL}"
    DEPENDS
        ${PROJECT_DIR}/scripts/gen_lang_runtime.py
        "${MAIN_ASSETS_DIR}/locales/zh-CN/language.json"
        "${MAIN_ASSETS_DIR}/locales/en-US/language.json"
        "${MAIN_ASSETS_DIR}/locales/ru-RU/language.json"
    COMMENT "Generating runtime language config (${LANG_DIR} default)"
)

add_custom_target(lang_header ALL
    DEPENDS ${LANG_HEADER} ${LANG_IMPL}
)

add_dependencies(${COMPONENT_LIB} lang_header)
set_source_files_properties(${LANG_IMPL} PROPERTIES GENERATED TRUE)

# Find ESP-SR component dynamically
find_component_by_pattern("espressif__esp-sr" ESP_SR_COMPONENT ESP_SR_COMPONENT_PATH)
if(ESP_SR_COMPONENT_PATH)
    set(ESP_SR_MODEL_PATH "${ESP_SR_COMPONENT_PATH}/model")
endif()

# Find xiaozhi-fonts component dynamically
find_component_by_pattern("xiaozhi-fonts" XIAOZHI_FONTS_COMPONENT XIAOZHI_FONTS_COMPONENT_PATH)
if(XIAOZHI_FONTS_COMPONENT_PATH)
    set(XIAOZHI_FONTS_PATH "${XIAOZHI_FONTS_COMPONENT_PATH}")
endif()

if(CONFIG_BOARD_TYPE_ESP_HI)
set(URL "https://github.com/espressif2022/image_player/raw/main/test_apps/test_8bit")
set(EMOJI_DIR "${CMAKE_BINARY_DIR}/emoji")
file(MAKE_DIRECTORY ${EMOJI_DIR})

# List all files to download
set(FILES_TO_DOWNLOAD "")
list(APPEND FILES_TO_DOWNLOAD "Anger_enter.aaf" "Anger_loop.aaf" "Anger_return.aaf")
list(APPEND FILES_TO_DOWNLOAD "happy_enter.aaf" "happy_loop.aaf" "happ_return.aaf")
list(APPEND FILES_TO_DOWNLOAD "sad_enter.aaf" "sad_loop.aaf" "sad_return.aaf")
list(APPEND FILES_TO_DOWNLOAD "scorn_enter.aaf" "scorn_loop.aaf" "scorn_return.aaf")
list(APPEND FILES_TO_DOWNLOAD "left_enter.aaf" "left_loop.aaf" "left_return.aaf")
list(APPEND FILES_TO_DOWNLOAD "right_enter.aaf" "right_loop.aaf" "right_return.aaf")
list(APPEND FILES_TO_DOWNLOAD "asking.aaf" "blink_once.aaf" "blink_quick.aaf")
list(APPEND FILES_TO_DOWNLOAD "connecting.aaf" "panic_enter.aaf" "panic_loop.aaf")
list(APPEND FILES_TO_DOWNLOAD "panic_return.aaf" "wake.aaf")

foreach(FILENAME IN LISTS FILES_TO_DOWNLOAD)
    set(REMOTE_FILE "${URL}/${FILENAME}")
    set(LOCAL_FILE "${EMOJI_DIR}/${FILENAME}")

    # Check if local file exists
    if(EXISTS ${LOCAL_FILE})
        message(STATUS "File ${FILENAME} already exists, skipping download")
    else()
        message(STATUS "Downloading ${FILENAME}")
        file(DOWNLOAD ${REMOTE_FILE} ${LOCAL_FILE}
             STATUS DOWNLOAD_STATUS)
        list(GET DOWNLOAD_STATUS 0 STATUS_CODE)
        if(NOT STATUS_CODE EQUAL 0)
            message(FATAL_ERROR "Failed to download ${FILENAME} from ${URL}")
        endif()
    endif()
endforeach()

endif()


# Function to build default assets based on configuration
function(build_default_assets_bin)
    # Set output path for generated assets.bin
    set(GENERATED_ASSETS_BIN "${CMAKE_BINARY_DIR}/generated_assets.bin")

    # Prepare arguments for build script
    set(BUILD_ARGS
        "--sdkconfig" "${SDKCONFIG}"
        "--output" "${GENERATED_ASSETS_BIN}"
    )

    # Add builtin text font if defined
    if(BUILTIN_TEXT_FONT)
        list(APPEND BUILD_ARGS "--builtin_text_font" "${BUILTIN_TEXT_FONT}")
    endif()

    # Add default emoji collection if defined
    if(DEFAULT_EMOJI_COLLECTION)
        list(APPEND BUILD_ARGS "--emoji_collection" "${DEFAULT_EMOJI_COLLECTION}")
    endif()

    # Add default assets extra files if defined
    if(DEFAULT_ASSETS_EXTRA_FILES)
        list(APPEND BUILD_ARGS "--extra_files" "${DEFAULT_ASSETS_EXTRA_FILES}")
    endif()

    list(APPEND BUILD_ARGS "--esp_sr_model_path" "${ESP_SR_MODEL_PATH}")
    list(APPEND BUILD_ARGS "--xiaozhi_fonts_path" "${XIAOZHI_FONTS_PATH}")

    # Create custom command to build assets
    add_custom_command(
        OUTPUT ${GENERATED_ASSETS_BIN}
        COMMAND python ${PROJECT_DIR}/scripts/build_default_assets.py ${BUILD_ARGS}
        DEPENDS
            ${SDKCONFIG}
            ${PROJECT_DIR}/scripts/build_default_assets.py
        COMMENT "Building default assets.bin based on configuration"
        VERBATIM
    )

    # Create target for generated assets
    add_custom_target(generated_default_assets ALL
        DEPENDS ${GENERATED_ASSETS_BIN}
    )

    # Set the generated file path in parent scope
    set(GENERATED_ASSETS_LOCAL_FILE ${GENERATED_ASSETS_BIN} PARENT_SCOPE)

    message(STATUS "Default assets build configured: ${GENERATED_ASSETS_BIN}")
endfunction()

# Build emote expression assets (ring icons + EAF + CJK font) for Brookesia / Emote UI.
function(build_expression_assets_bin partition_name resolution output_path)
    set(EMOTE_ASSETS_PATH "${CMAKE_CURRENT_LIST_DIR}/../components/espressif2022__esp_emote_assets")
    set(BUILD_ARGS
        "--resolution" "${resolution}"
        "--output" "${output_path}"
        "--sdkconfig" "${SDKCONFIG}"
        "--name_length" "${CONFIG_MMAP_FILE_NAME_LENGTH}"
    )
    if(ESP_SR_MODEL_PATH)
        list(APPEND BUILD_ARGS "--esp_sr_model_path" "${ESP_SR_MODEL_PATH}")
    endif()

    file(GLOB EMOJI_LARGE_BIN_FILES CONFIGURE_DEPENDS "${EMOTE_ASSETS_PATH}/emoji_large/*.bin")
    file(GLOB EMOJI_LARGE_GIF_FILES CONFIGURE_DEPENDS "${EMOTE_ASSETS_PATH}/emoji_large/*.gif")
    file(GLOB EMOJI_SMALL_BIN_FILES CONFIGURE_DEPENDS "${EMOTE_ASSETS_PATH}/emoji_small/*.bin")
    set(VOCAT_EMOTION_GIF_FILES
        "${EMOTE_ASSETS_PATH}/emoji_large/staticstate.gif"
        "${EMOTE_ASSETS_PATH}/emoji_large/happy.gif"
        "${EMOTE_ASSETS_PATH}/emoji_large/sad.gif"
        "${EMOTE_ASSETS_PATH}/emoji_large/anger.gif"
        "${EMOTE_ASSETS_PATH}/emoji_large/scare.gif"
        "${EMOTE_ASSETS_PATH}/emoji_large/buxue.gif"
    )
    set(VOCAT_BOOT_GIF_FILE "${CMAKE_CURRENT_LIST_DIR}/../素材/boot.gif")
    if(NOT EXISTS "${VOCAT_BOOT_GIF_FILE}")
        set(VOCAT_BOOT_GIF_FILE "${CMAKE_CURRENT_LIST_DIR}/../开机动画/boot.gif")
    endif()
    set(EMOTE_RES_CONFIG "${EMOTE_ASSETS_PATH}/${resolution}/config.json")
    set(ASSETS_BUILD_DEPENDS
        ${EMOTE_ASSETS_PATH}/scripts/spiffs_assets/build_all.py
        ${EMOTE_ASSETS_PATH}/scripts/spiffs_assets/build.py
        ${EMOTE_ASSETS_PATH}/scripts/spiffs_assets/spiffs_assets_gen.py
        ${SDKCONFIG})
    list(APPEND ASSETS_BUILD_DEPENDS ${EMOJI_LARGE_BIN_FILES} ${EMOJI_LARGE_GIF_FILES} ${EMOJI_SMALL_BIN_FILES}
        ${VOCAT_EMOTION_GIF_FILES})
    if(EXISTS "${VOCAT_BOOT_GIF_FILE}")
        list(APPEND ASSETS_BUILD_DEPENDS "${VOCAT_BOOT_GIF_FILE}")
    endif()
    if(EXISTS "${EMOTE_RES_CONFIG}")
        list(APPEND ASSETS_BUILD_DEPENDS "${EMOTE_RES_CONFIG}")
    endif()

    add_custom_command(
        OUTPUT ${output_path}
        COMMAND python ${EMOTE_ASSETS_PATH}/scripts/spiffs_assets/build_all.py ${BUILD_ARGS}
        DEPENDS ${ASSETS_BUILD_DEPENDS}
        COMMENT "Building expression assets for ${resolution}"
        VERBATIM
    )

    add_custom_target(generated_expression_assets ALL DEPENDS ${output_path})
    add_dependencies(flash generated_expression_assets)
    message(STATUS "Expression assets build configured: ${output_path} -> ${partition_name}")
endfunction()


# Function to get local assets file path (handles both URL and local file)
function(get_assets_local_file assets_source assets_local_file_var)
    # Check if it's a URL (starts with http:// or https://)
    if(assets_source MATCHES "^https?://")
        # It's a URL, download it
        get_filename_component(ASSETS_FILENAME "${assets_source}" NAME)
        set(ASSETS_LOCAL_FILE "${CMAKE_BINARY_DIR}/${ASSETS_FILENAME}")
        set(ASSETS_TEMP_FILE "${CMAKE_BINARY_DIR}/${ASSETS_FILENAME}.tmp")

        # Check if local file exists
        if(EXISTS ${ASSETS_LOCAL_FILE})
            message(STATUS "Assets file ${ASSETS_FILENAME} already exists, skipping download")
        else()
            message(STATUS "Downloading ${ASSETS_FILENAME}")

            # Clean up any existing temp file
            if(EXISTS ${ASSETS_TEMP_FILE})
                file(REMOVE ${ASSETS_TEMP_FILE})
            endif()

            # Download to temporary file first
            file(DOWNLOAD ${assets_source} ${ASSETS_TEMP_FILE}
                 STATUS DOWNLOAD_STATUS)
            list(GET DOWNLOAD_STATUS 0 STATUS_CODE)
            if(NOT STATUS_CODE EQUAL 0)
                # Clean up temp file on failure
                if(EXISTS ${ASSETS_TEMP_FILE})
                    file(REMOVE ${ASSETS_TEMP_FILE})
                endif()
                message(FATAL_ERROR "Failed to download ${ASSETS_FILENAME} from ${assets_source}")
            endif()

            # Move temp file to final location (atomic operation)
            file(RENAME ${ASSETS_TEMP_FILE} ${ASSETS_LOCAL_FILE})
            message(STATUS "Successfully downloaded ${ASSETS_FILENAME}")
        endif()
    else()
        # It's a local file path
        if(IS_ABSOLUTE "${assets_source}")
            set(ASSETS_LOCAL_FILE "${assets_source}")
        else()
            set(ASSETS_LOCAL_FILE "${CMAKE_CURRENT_SOURCE_DIR}/${assets_source}")
        endif()

        # Check if local file exists
        if(NOT EXISTS ${ASSETS_LOCAL_FILE})
            message(FATAL_ERROR "Assets file not found: ${ASSETS_LOCAL_FILE}")
        endif()

        message(STATUS "Using assets file: ${ASSETS_LOCAL_FILE}")
    endif()

    set(${assets_local_file_var} ${ASSETS_LOCAL_FILE} PARENT_SCOPE)
endfunction()


partition_table_get_partition_info(size "--partition-name assets" "size")
partition_table_get_partition_info(offset "--partition-name assets" "offset")
if ("${size}" AND "${offset}")
    # Flash assets based on configuration
    if(CONFIG_FLASH_DEFAULT_ASSETS)
        # Build default assets based on configuration
        build_default_assets_bin()
        esptool_py_flash_to_partition(flash "assets" "${GENERATED_ASSETS_LOCAL_FILE}")
        message(STATUS "Generated default assets flash configured: ${GENERATED_ASSETS_LOCAL_FILE} -> assets partition")
    elseif(CONFIG_FLASH_CUSTOM_ASSETS)
        # Flash custom assets
        get_assets_local_file("${CONFIG_CUSTOM_ASSETS_FILE}" ASSETS_LOCAL_FILE)
        esptool_py_flash_to_partition(flash "assets" "${ASSETS_LOCAL_FILE}")
        message(STATUS "Custom assets flash configured: ${ASSETS_LOCAL_FILE} -> assets partition")
    elseif(CONFIG_FLASH_EXPRESSION_ASSETS)
        set(ASSETS_NAME "expression_assets")
        set(ASSETS_PARTITION "assets")
        set(ASSETS_FILE "${CMAKE_BINARY_DIR}/${ASSETS_NAME}.bin")

        build_expression_assets_bin("${ASSETS_PARTITION}" ${EMOTE_RESOLUTION} ${ASSETS_FILE})
        message(STATUS "Generated emote assets: ${ASSETS_FILE} -> ${ASSETS_PARTITION} partition")
        esptool_py_flash_to_partition(flash "${ASSETS_PARTITION}" "${ASSETS_FILE}")
    elseif(CONFIG_FLASH_NONE_ASSETS)
        message(STATUS "Assets flashing disabled (FLASH_NONE_ASSETS)")
    endif()
else()
    message(STATUS "Assets partition not found, using v1 partition table")
endif()
