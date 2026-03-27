/****************************************************************************
 * fs/vfs/fs_access.c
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
#include <unistd.h>
int vfs_access (const char *path, int amode)
{
    int         ret = 0;
    struct stat s;
    ret = vfs_stat (path, &s, 1);
    if (ret != 0)
    {
        return ret;
    }

    if (amode & X_OK)
    {
        if (!(s.st_mode & S_IXUSR))
        {
            return -1;
        }
    }

    if (amode & W_OK)
    {
        if (!(s.st_mode & S_IWUSR))
        {
            return -1;
        }
    }

    if (amode & R_OK)
    {
        if (!(s.st_mode & S_IRUSR))
        {
            return -1;
        }
    }

    return 0;
}