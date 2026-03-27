# 设置宏控制是否启用
set(KMODULE_SRC_FILES "" CACHE INTERNAL "Module source files")

dependencies_add_subdir(. CONFIG_FS_TMPFS)

file(GLOB KMODULE_SRC_FILES *.c *.S)

# 引入统一模板
os_dependencies_submodule_scan()