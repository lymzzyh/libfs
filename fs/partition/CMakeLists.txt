set(KMODULE_SRC_FILES "" CACHE INTERNAL "Module source files")

if(NOT CONFIG_DISABLE_MOUNTPOINT)
    # 设置宏控制是否启用
    dependencies_add_subdir(. ON)

    list(APPEND KMODULE_SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/fs_partition.c)
    list(APPEND KMODULE_SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/crc32.c)

    if(CONFIG_PTABLE_PARTITION)
        list(APPEND KMODULE_SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/fs_ptable.c)
    endif()

    if(CONFIG_MBR_PARTITION)
        list(APPEND KMODULE_SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/fs_mbr.c)
    endif()

    if(CONFIG_GPT_PARTITION)
        list(APPEND KMODULE_SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/fs_gpt.c)
    endif()

    if(CONFIG_TXTABLE_PARTITION)
        list(APPEND KMODULE_SRC_FILES ${CMAKE_CURRENT_SOURCE_DIR}/fs_txtable.c)
    endif()

else()

    dependencies_add_subdir(. CONFIG_DISABLE_MOUNTPOINT)
endif()

# 引入统一模板
os_dependencies_submodule_scan()