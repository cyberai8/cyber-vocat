# components/espressif__libjpeg-turbo/CMakeLists.txt is already patched to use
# ${COMPONENT_LIB} for IDF 5.5 compatibility. Warn instead of mutating sources
# during configure if an unpatched copy is ever introduced.
set(_LJT_CMAKE "${CMAKE_SOURCE_DIR}/components/espressif__libjpeg-turbo/CMakeLists.txt")
if(NOT EXISTS "${_LJT_CMAKE}")
    set(_LJT_CMAKE "${CMAKE_SOURCE_DIR}/managed_components/espressif__libjpeg-turbo/CMakeLists.txt")
endif()
if(EXISTS "${_LJT_CMAKE}")
    file(READ "${_LJT_CMAKE}" _ljt_cmake)
    if(_ljt_cmake MATCHES "idf::libjpeg-turbo")
        message(WARNING "libjpeg-turbo CMakeLists.txt still references idf::libjpeg-turbo; replace it with \${COMPONENT_LIB} for IDF 5.5 compatibility.")
    endif()
endif()
