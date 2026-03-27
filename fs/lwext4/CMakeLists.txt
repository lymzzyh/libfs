set(KMODULE_SRC_FILES "" CACHE INTERNAL "Module source files")

dependencies_add_subdir(. CONFIG_FS_LWEXT4)

file(GLOB KMODULE_SRC_FILES *.c *.S)

set(KMODULE_INCLUDE_DIRS
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# 引入统一模板
os_dependencies_submodule_scan()

