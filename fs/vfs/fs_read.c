/****************************************************************************
 * fs/vfs/fs_read.c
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
#include <sched.h>
#include <sys/types.h>
#include <unistd.h>
#include <sys/stat.h>
#include <fs/fs.h>

#define KLOG_TAG "fs.read"
#include <klog.h>


/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: file_read
 *
 * Description:
 *   file_read() is an internal OS interface.  It is functionally similar to
 *   the standard read() interface except:
 *
 *    - It does not modify the errno variable,
 *    - It is not a cancellation point,
 *    - It accepts a file structure instance instead of file descriptor.
 *
 * Input Parameters:
 *   filep  - File structure instance
 *   buf    - User-provided to save the data
 *   nbytes - The maximum size of the user-provided buffer
 *
 * Returned Value:
 *   The positive non-zero number of bytes read on success, 0 on if an
 *   end-of-file condition, or a negated errno value on any failure.
 *
 ****************************************************************************/

ssize_t file_read (struct file *filep, void *buf, size_t nbytes)
{
    struct inode *inode;
    int           ret = -EBADF;

    assert (filep);
    inode = filep->f_inode;

    /* Was this file opened for read access? */

    if ((filep->f_oflags & O_WRONLY) == O_WRONLY)
    {
        /* No.. File is not read-able */

        ret = -EACCES;
    }

    /* Is a driver or mountpoint registered? If so, does it support the read
     * method?
     */

    else if (inode != NULL && inode->u.i_ops && inode->u.i_ops->read)
    {
        /* Yes.. then let it perform the read.  NOTE that for the case of the
         * mountpoint, we depend on the read methods being identical in
         * signature and position in the operations vtable.
         */

        ret = (int)inode->u.i_ops->read (filep, (char *)buf, (size_t)nbytes);
    }

    /* Return the number of bytes read (or possibly an error code) */
    if (ret == -EBADF)
    {
        KLOG_E ("file read return EBADF\n");
    }

    return ret;
}

/****************************************************************************
 * Name: vfs_read
 *
 * Description:
 *   vfs_read() is an internal OS interface.  It is functionally similar to
 *   the standard read() interface except:
 *
 *    - It does not modify the errno variable, and
 *    - It is not a cancellation point.
 *
 * Input Parameters:
 *   fd     - File descriptor to read from
 *   buf    - User-provided to save the data
 *   nbytes - The maximum size of the user-provided buffer
 *
 * Returned Value:
 *   The positive non-zero number of bytes read on success, 0 on if an
 *   end-of-file condition, or a negated errno value on any failure.
 *
 ****************************************************************************/

ssize_t vfs_read (int fd, void *buf, size_t nbytes)
{
    struct file *filep;
    ssize_t      ret;

    /* First, get the file structure.  Note that on failure,
     * fs_getfilep() will return the errno.
     */

    ret = (ssize_t)fs_getfilep (fd, &filep);

    if (ret < 0)
    {
        return ret;
    }

    /* Then let file_read do all of the work. */

    return file_read (filep, buf, nbytes);
}
