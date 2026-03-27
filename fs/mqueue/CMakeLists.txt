
set(KMODULE_SRC_FILES "" CACHE INTERNAL "Module source files")

if(NOT CONFIG_DISABLE_MQUEUE)

    dependencies_add_subdir(. ON)

    file(GLOB KMODULE_SRC_FILES *.c *.S)

else()

    dependencies_add_subdir(. CONFIG_DISABLE_MQUEUE)
endif()

# 引入统一模板
os_dependencies_submodule_scan()