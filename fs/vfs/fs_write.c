/****************************************************************************
 * fs/vfs/fs_write.c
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

#include "../inode/inode.h"

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: file_write
 *
 * Description:
 *   Equivalent to the standard write() function except that is accepts a
 *   struct file instance instead of a file descriptor.  It is functionally
 *   equivalent to write() except that in addition to the differences in
 *   input parameters:
 *
 *  - It does not modify the errno variable,
 *  - It is not a cancellation point, and
 *
 * Input Parameters:
 *   filep  - Instance of struct file to use with the write
 *   buf    - Data to write
 *   nbytes - Length of data to write
 *
 * Returned Value:
 *  On success, the number of bytes written are returned (zero indicates
 *  nothing was written).  On any failure, a negated errno value is returned
 *  (see comments withwrite() for a description of the appropriate errno
 *  values).
 *
 ****************************************************************************/

ssize_t file_write (struct file *filep, const void *buf, size_t nbytes)
{
    struct inode *inode;
    int ret = 0;
    /* Was this file opened for write access? */

    if ((filep->f_oflags & O_WRONLY) == 0 && (filep->f_oflags & O_RDWR) == 0)
    {
        return -EACCES;
    }

    /* Is a driver registered? Does it support the write method? */

    inode = filep->f_inode;

    if (!inode || !inode->u.i_ops || !inode->u.i_ops->write)
    {
        return -EBADF;
    }

    /* Yes, then let the driver perform the write */

    ret = inode->u.i_ops->write (filep, buf, nbytes);
    return ret;
}

/****************************************************************************
 * Name: _write
 *
 * Description:
 *  _write() writes up to nytes bytes to the file referenced by the file
 *  descriptor fd from the buffer starting at buf.  _write() is an
 *  internal OS function.  It is functionally equivalent to write() except
 *  that:
 *
 *  - It does not modify the errno variable, and
 *  - It is not a cancellation point.
 *
 * Input Parameters:
 *   fd     - file descriptor to write to
 *   buf    - Data to write
 *   nbytes - Length of data to write
 *
 * Returned Value:
 *  On success, the number of bytes written are returned (zero indicates
 *  nothing was written).  On any failure, a negated errno value is returned
 *  (see comments withwrite() for a description of the appropriate errno
 *   values).
 *
 ****************************************************************************/

ssize_t vfs_write (int fd, const void *buf, size_t nbytes)
{
    struct file *filep;
    ssize_t      ret;

    if (buf == NULL)
    {
        return -EINVAL;
    }

    /* First, get the file structure.
     * Note that fs_getfilep() will return the errno on failure.
     */

    ret = (ssize_t)fs_getfilep (fd, &filep);

    if (ret >= 0)
    {
        /* Perform the write operation using the file descriptor as an
         * index.  Note that file_write() will return the errno on failure.
         */
        

        if ((filep->f_oflags & O_APPEND) != 0)
        {
            off_t seek = file_seek(filep, 0, SEEK_CUR);
            file_seek (filep, 0, SEEK_END);
            ret = file_write (filep, buf, nbytes);
            file_seek (filep, seek, SEEK_SET);
        }
        else
        {
            ret = file_write (filep, buf, nbytes);
        }
    }

    return ret;
}
