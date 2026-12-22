# Get all source files recursively from src directory
file(GLOB_RECURSE SRC_FILES "src/*.c")

idf_component_register(
    SRCS ${SRC_FILES}
    INCLUDE_DIRS
        "include"
        "src/lib/eaf"
    PRIV_INCLUDE_DIRS
        "src"
    REQUIRES esp_timer
)
