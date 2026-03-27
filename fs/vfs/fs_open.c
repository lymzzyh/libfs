/****************************************************************************
 * fs/vfs/fs_open.c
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

/****************************************************************************
 * Included Files
 ****************************************************************************/

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <fs/fs.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <ttosProcess.h>
#include <fs/ioctl.h>

#include "../driver/driver.h"
#include "../inode/inode.h"
/****************************************************************************
 * Private Functions
 ****************************************************************************/
extern char* basename(const char*);

/****************************************************************************
 * Name: file_vopen
 ****************************************************************************/

/****************************************************************************
 * Name: file_vopen
 *
 * Description:
 *   file_vopen() is similar to the standard 'open' interface except that it
 *   populates an instance of 'struct file' rather than return a file
 *   descriptor.  It also is not a cancellation point and does not modify
 *   the errno variable.
 *
 * Input Parameters:
 *   filep  - The caller provided location in which to return the 'struct
 *            file' instance.
 *   path   - The full path to the file to be opened.
 *   oflags - open flags.
 *   umask  - File mode creation mask. Overrides the open flags.
 *   ap     - Variable argument list, may include 'mode_t mode'
 *
 * Returned Value:
 *   Zero (0) is returned on success.  On failure, a negated errno value is
 *   returned.
 *
 ****************************************************************************/

static int file_vopen (struct file *filep, const char *path, int oflags,
                       mode_t umask, va_list ap)
{
    struct inode_search_s desc;
    struct inode         *inode;
    struct stat st_buf; /* 用于更新最后访问时间 */
#ifndef CONFIG_DISABLE_MOUNTPOINT
    mode_t mode = 0666;
#endif
    int ret = 0;
    char *filename = NULL;

    if (path == NULL)
    {
        return -EINVAL;
    }

    filename = basename(path);
    if(strlen(filename) > NAME_MAX)
    {
        return -ENAMETOOLONG;
    }
    if (!(oflags & O_NOFOLLOW))
    {
        char   *linkpath = malloc (PATH_MAX);
        if (linkpath == NULL)
        {
            return -ENOMEM;
        }
        path = realpath (path, linkpath);
        if (path == NULL)
        {
            free (linkpath);
            return -errno;
        }
    }
    else
    {
        path = strdup (path);
    }

#ifndef CONFIG_DISABLE_MOUNTPOINT

    /* If the file is opened for creation, then get the mode bits */

    if ((oflags & (O_WRONLY | O_CREAT)) != 0)
    {
        mode = va_arg (ap, mode_t);
    }

    mode &= ~umask;
#endif

    /* Get an inode for this file */

    SETUP_SEARCH (&desc, path, false);

    ret = inode_find (&desc);

    if (ret < 0)
    {
        /* "O_CREAT is not set and the named file does not exist.  Or, a
         * directory component in pathname does not exist or is a dangling
         * symbolic link."
         */

        goto errout_with_search;
    }

    /* Get the search results */

    inode = desc.node;
    assert (inode != NULL);

#if defined(CONFIG_BCH) && !defined(CONFIG_DISABLE_MOUNTPOINT)                 \
    && !defined(CONFIG_DISABLE_PSEUDOFS_OPERATIONS)
    /* If the inode is block driver, then we may return a character driver
     * proxy for the block driver.  block_proxy() will instantiate a BCH
     * character driver wrapper around the block driver, open(), then
     * unlink() the character driver.
     *
     * NOTE: This will recurse to open the character driver proxy.
     */

    if (INODE_IS_BLOCK (inode) || INODE_IS_MTD (inode))
    {
        /* Release the inode reference */

        inode_release (inode);
        RELEASE_SEARCH (&desc);

        /* Get the file structure of the opened character driver proxy */

        return block_proxy (filep, path, oflags);
    }

#endif

    /* Make sure that the inode supports the requested access */

    ret = inode_checkflags (inode, oflags);

    if (ret < 0)
    {
        goto errout_with_inode;
    }

    /* Associate the inode with a file structure */

    filep->f_oflags = oflags;
    filep->f_pos    = 0;
    filep->f_inode  = inode;
    filep->f_priv   = NULL;

    /* Perform the driver open operation.  NOTE that the open method may be
     * called many times.  The driver/mountpoint logic should handle this
     * because it may also be closed that many times.
     */

    if (oflags & O_DIRECTORY)
    {
        ret = dir_allocate (filep, desc.relpath);
    }

#ifndef CONFIG_DISABLE_MOUNTPOINT
    else if (INODE_IS_MOUNTPT (inode))
    {
        if (inode->u.i_mops->open != NULL)
        {
            ret = inode->u.i_mops->open (filep, desc.relpath, oflags, mode);
            if(ret == 0)
            {
                if( ((oflags & O_CREAT) == O_CREAT) || ((oflags & O_TRUNC) == O_TRUNC) )
                {

                    st_buf.st_atim.tv_nsec = UTIME_NOW;
                    st_buf.st_mtim.tv_nsec = UTIME_NOW;
                    (void)file_fchstat (filep, &st_buf, CH_STAT_ATIME | CH_STAT_MTIME);
                }
            }
        }
    }

#endif
    else if (INODE_IS_DRIVER (inode) || INODE_IS_PIPE (inode))
    {
        if (inode->u.i_ops->open != NULL)
        {
            ret = inode->u.i_ops->open (filep);
        }
    }
    else
    {
        ret = -ENXIO;
    }

    if (ret == -EISDIR)
    {
        ret = dir_allocate (filep, desc.relpath);
    }

    if (ret < 0)
    {
        goto errout_with_inode;
    }

    RELEASE_SEARCH (&desc);
    free ((void *)path);

    if(oflags & O_ASYNC)
    {
        ret = file_ioctl (filep, FIOASYNC, 1);
    }
    return ret;

errout_with_inode:
    filep->f_inode = NULL;
    inode_release (inode);

errout_with_search:
    RELEASE_SEARCH (&desc);
    free ((void *)path);
    return ret;
}

/****************************************************************************
 * Name: vfs_vopen
 *
 * Description:
 *   vfs_vopen() is similar to the standard 'open' interface except that it
 *   is not a cancellation point and it does not modify the errno variable.
 *
 *   nx_open() is an internal NuttX interface and should not be called from
 *   applications.
 *
 * Input Parameters:
 *   path   - The full path to the file to be opened.
 *   oflags - open flags.
 *   ap     - Variable argument list, may include 'mode_t mode'
 *
 * Returned Value:
 *   The new file descriptor is returned on success; a negated errno value is
 *   returned on any failure.
 *
 ****************************************************************************/

static int vfs_vopen (const char *path, int oflags, va_list ap)
{
    struct file filep;
    int         ret = 0;
    int         fd;

    /* Let file_vopen() do all of the work */

    if (oflags < 0) /* 检查flag是否合法 */
    {
        return -EINVAL;
    }

    memset(&filep, 0, sizeof(struct file));
    ret = file_vopen(&filep, path, oflags, vfs_getumask(), ap);

    if (ret < 0)
    {
        return ret;
    }

    /* Allocate a new file descriptor for the inode */

    if (filep.f_inode == NULL)
    {
        file_close(&filep);
        return -ENOENT;
    }

    fd = files_allocate (filep.f_inode, filep.f_oflags, filep.f_pos,
                         filep.f_priv, ttosProcessSelf () == NULL ? 3 : 0, 0);

    if (fd < 0)
    {
        file_close (&filep);
        return fd;
    }

    return fd;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: inode_checkflags
 *
 * Description:
 *   Check if the access described by 'oflags' is supported on 'inode'
 *
 *   inode_checkflags() is an internal NuttX interface and should not be
 *   called from applications.
 *
 * Input Parameters:
 *   inode  - The inode to check
 *   oflags - open flags.
 *
 * Returned Value:
 *   Zero (0) is returned on success.  On failure, a negated errno value is
 *   returned.
 *
 ****************************************************************************/

int inode_checkflags (struct inode *inode, int oflags)
{
    if (INODE_IS_PSEUDODIR (inode))
    {
        return 0;
    }

    if (inode->u.i_ops == NULL)
    {
        return -ENXIO;
    }

    if ((((oflags & O_WRONLY) != O_WRONLY) && !inode->u.i_ops->read)
        || ((((oflags & O_WRONLY) == O_WRONLY) || ((oflags & O_RDWR) == O_RDWR))
            && !inode->u.i_ops->write))
    {
        return -EACCES;
    }
    else
    {
        return 0;
    }
}

/****************************************************************************
 * Name: file_open
 *
 * Description:
 *   file_open() is similar to the standard 'open' interface except that it
 *   populates an instance of 'struct file' rather than return a file
 *   descriptor.  It also is not a cancellation point and does not modify
 *   the errno variable.
 *
 * Input Parameters:
 *   filep  - The caller provided location in which to return the 'struct
 *            file' instance.
 *   path   - The full path to the file to be opened.
 *   oflags - open flags.
 *   ...    - Variable number of arguments, may include 'mode_t mode'
 *
 * Returned Value:
 *   Zero (0) is returned on success.  On failure, a negated errno value is
 *   returned.
 *
 ****************************************************************************/

int file_open (struct file *filep, const char *path, int oflags, ...)
{
    va_list ap;
    int     ret;

    va_start (ap, oflags);
    ret = file_vopen (filep, path, oflags, 0, ap);
    va_end (ap);

    return ret;
}

/****************************************************************************
 * Name: nx_open
 *
 * Description:
 *   nx_open() is similar to the standard 'open' interface except that it is
 *   not a cancellation point and it does not modify the errno variable.
 *
 *   nx_open() is an internal NuttX interface and should not be called from
 *   applications.
 *
 * Input Parameters:
 *   path   - The full path to the file to be opened.
 *   oflags - open flags.
 *   ...    - Variable number of arguments, may include 'mode_t mode'
 *
 * Returned Value:
 *   The new file descriptor is returned on success; a negated errno value is
 *   returned on any failure.
 *
 ****************************************************************************/

int vfs_open (const char *path, int oflags, ...)
{
    va_list ap;
    int     fd;

    /* Let vfs_vopen() do all of the work */

    va_start (ap, oflags);
    fd = vfs_vopen (path, oflags, ap);
    va_end (ap);

    return fd;
}
