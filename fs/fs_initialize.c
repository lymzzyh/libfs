/****************************************************************************
 * fs/fs_initialize.c
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements.  See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.  The
 * ASF licenses this file to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance with the
 * License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
 * WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.  See the
 * License for the specific language governing permissions and limitations
 * under the License.
 *
 ****************************************************************************/



#ifdef CONFIG_FS_RPMSGFS_SERVER
#include "rpmsgfs/rpmsgfs.h"
#endif
#include "inode/inode.h"
#include <errno.h>
#include <ttosProcess.h>
#include <ttos_init.h>
#include <git_version.h>
#include <git_register.h>

static struct filelist g_kernel_vfs_list;

/****************************************************************************
 * Name: sched_get_files
 *
 * Description:
 *
 *
 ****************************************************************************/

struct filelist *pcb_get_files (pcb_t pcb)
{
    if (pcb == NULL)
    {
        return &g_kernel_vfs_list;
    }
    return get_process_vfs_list (pcb);
}

struct filelist *sched_get_files (void)
{
    return pcb_get_files(ttosProcessSelf ());
}

static int vfs_initialize (void)
{
    int ret = 0;

    inode_initialize ();

    files_initlist (&g_kernel_vfs_list);

    vfs_umask (0);

#ifdef CONFIG_FS_RPMSGFS_SERVER
    rpmsgfs_server_init ();
#endif

    return ret;
}

INIT_EXPORT_SUBSYS (vfs_initialize, "vfs init");

REGISTER_GIT_INFO(fs);