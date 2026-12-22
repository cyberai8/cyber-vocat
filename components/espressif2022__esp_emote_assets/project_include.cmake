# Export asset build helpers to project scope.
# This file is loaded by ESP-IDF before processing project CMakeLists,
# so functions here can be called from main/CMakeLists.txt.

function(get_component_path component_name output_var)
    idf_build_get_property(build_components BUILD_COMPONENTS)
    set(TARGET_COMPONENT "")
    foreach(COMPONENT ${build_components})
        if(COMPONENT MATCHES "${component_name}" OR COMPONENT MATCHES ".*__${component_name}")
            set(TARGET_COMPONENT ${COMPONENT})
            break()
        endif()
    endforeach()

    if(TARGET_COMPONENT STREQUAL "")
        message(FATAL_ERROR "Component '${component_name}' not found.")
    else()
        idf_component_get_property(COMPONENT_PATH ${TARGET_COMPONENT} COMPONENT_DIR)
        set(${output_var} ${COMPONENT_PATH} PARENT_SCOPE)
    endif()
endfunction()

function(validate_partition_size partition_name output_file)
    partition_table_get_partition_info(partition_size "--partition-name ${partition_name}" "size")
    if(EXISTS ${output_file})
        file(SIZE ${output_file} file_size)
        if(file_size GREATER partition_size)
            math(EXPR partition_size_kb "${partition_size} / 1024")
            math(EXPR file_size_kb "${file_size} / 1024")
            math(EXPR recommended_size_kb "${file_size} / 1024 + 1")
            message(FATAL_ERROR
                "ERROR: Binary size exceeds partition size!\n"
                "  File size: ${file_size_kb}K (${file_size} bytes)\n"
                "  Partition size: ${partition_size_kb}K (${partition_size} bytes)\n"
                "  Recommended partition size: ${recommended_size_kb}K\n"
                "  Please increase partition size in partitions.csv or reduce asset content.")
        endif()
    endif()
endfunction()

# Usage: build_speaker_assets_bin(partition_name resolution output_path [name_length] [external_path])
function(build_speaker_assets_bin partition_name resolution output_path)
    get_component_path("esp_emote_assets" component_path)
    get_component_path("esp-sr" esp_sr_component_path)

    set(BUILD_ARGS
        "--resolution" "${resolution}"
        "--output" "${output_path}"
        "--sdkconfig" "${SDKCONFIG}"
        "--esp_sr_model_path" "${esp_sr_component_path}/model"
    )
    if(ARGC GREATER 3)
        list(APPEND BUILD_ARGS "--name_length" "${ARGV3}")
    endif()
    if(ARGC GREATER 4)
        list(APPEND BUILD_ARGS "--external_path" "${ARGV4}")
    endif()

    file(GLOB EMOJI_LARGE_BIN_FILES CONFIGURE_DEPENDS "${component_path}/emoji_large/*.bin")
    file(GLOB EMOJI_SMALL_BIN_FILES CONFIGURE_DEPENDS "${component_path}/emoji_small/*.bin")
    set(EMOTE_RES_CONFIG "${component_path}/${resolution}/config.json")
    set(ASSETS_BUILD_DEPENDS ${component_path}/scripts/spiffs_assets/build_all.py ${SDKCONFIG})
    list(APPEND ASSETS_BUILD_DEPENDS ${EMOJI_LARGE_BIN_FILES} ${EMOJI_SMALL_BIN_FILES})
    if(EXISTS "${EMOTE_RES_CONFIG}")
        list(APPEND ASSETS_BUILD_DEPENDS "${EMOTE_RES_CONFIG}")
    endif()

    add_custom_command(
        OUTPUT ${output_path}
        COMMAND python ${component_path}/scripts/spiffs_assets/build_all.py ${BUILD_ARGS}
        DEPENDS ${ASSETS_BUILD_DEPENDS}
        COMMENT "Building emote_assets.bin based on configuration"
        VERBATIM
    )

    add_custom_target(generated_speaker_assets ALL DEPENDS ${output_path})
    add_dependencies(flash generated_speaker_assets)
    validate_partition_size(${partition_name} ${output_path})
endfunction()

# Usage: build_boot_assets_bin(partition_name boot_src output_path [name_length] [external_path])
function(build_boot_assets_bin partition_name boot_src output_path)
    get_component_path("esp_emote_assets" component_path)

    set(BUILD_ARGS
        "--src" "${boot_src}"
        "--output" "${output_path}"
    )
    if(ARGC GREATER 3 AND NOT "${ARGV3}" STREQUAL "")
        list(APPEND BUILD_ARGS "--name_length" "${ARGV3}")
    endif()
    if(ARGC GREATER 4)
        list(APPEND BUILD_ARGS "--external_path" "${ARGV4}")
    endif()

    add_custom_command(
        OUTPUT ${output_path}
        COMMAND python ${component_path}/scripts/spiffs_assets/build_boot.py ${BUILD_ARGS}
        DEPENDS ${component_path}/scripts/spiffs_assets/build_boot.py
        COMMENT "Building boot_assets.bin based on configuration"
        VERBATIM
    )

    add_custom_target(generated_boot_assets ALL DEPENDS ${output_path})
    add_dependencies(flash generated_boot_assets)
    validate_partition_size(${partition_name} ${output_path})
endfunction()

