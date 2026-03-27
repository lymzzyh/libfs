# 设置宏控制是否启用
set(KMODULE_SRC_FILES "" CACHE INTERNAL "Module source files")

dependencies_add_subdir(. ON)

file(GLOB KMODULE_SRC_FILES *.c *.S)

set(KMODULE_INCLUDE_DIRS
    ${CMAKE_CURRENT_BINARY_DIR}
)

# 引入统一模板
os_dependencies_submodule_scan()

add_library(fs_interface INTERFACE)

target_include_directories(fs_interface INTERFACE 
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(os_common_interface INTERFACE fs_interface)

generate_git_version(
    "fs"
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_BINARY_DIR}/git_version.h
)

add_dependencies(fs_interface 
    libk_interface
)
add_dependencies(fs_interface PRIVATE ${GIT_VERSION_TARGET})
