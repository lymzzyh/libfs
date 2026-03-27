/****************************************************************************
 * fs/fs_umask.c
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


#include <fs/fs.h>
#include <sys/stat.h>
#include <ttosProcess.h>

static mode_t g_kernel_umask;

/****************************************************************************
 * Name: umask
 *
 * Description:
 *    Set and get the file mode creation mask
 *
 * Input Parameters:
 *   mask - The process' file mode creation mask
 *
 * Returned Value:
 *   The previous value of the mask.
 *
 ****************************************************************************/

mode_t vfs_umask (mode_t mask)
{
    pcb_t  pcb = ttosProcessSelf ();
    mode_t prev;
    if (pcb != NULL)
    {
        prev        = pcb->umask;
        pcb->umask = mask;
    }
    else
    {
        prev           = g_kernel_umask;
        g_kernel_umask = mask;
    }
    return prev;
}

mode_t vfs_getumask (void)
{
    pcb_t pcb = ttosProcessSelf ();
    if (pcb != NULL)
    {
        return pcb->umask;
    }
    return g_kernel_umask;
}
