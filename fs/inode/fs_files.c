/****************************************************************************
 * fs/inode/fs_files.c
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
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <ttos.h>

#include "../inode/inode.h"
#include <fs/fs.h>

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/****************************************************************************
 * Name: files_extend
 ****************************************************************************/

static int files_extend (struct filelist *list, size_t row)
{
    struct file **tmp;
    int           i;

    if (row <= list->fl_rows)
    {
        return 0;
    }

    // if (row * CONFIG_NFILE_DESCRIPTORS_PER_BLOCK > OPEN_MAX)
    // {
    //     return -EMFILE;
    // }

    tmp = realloc (list->fl_files, sizeof (struct file *) * row);
    assert (tmp);

    if (tmp == NULL)
    {
        return -ENFILE;
    }

    i = list->fl_rows;

    do
    {
        tmp[i] = calloc (1, sizeof (struct file)
                                * CONFIG_NFILE_DESCRIPTORS_PER_BLOCK);

        if (tmp[i] == NULL)
        {
            while (--i >= list->fl_rows)
            {
                free (tmp[i]);
            }

            free (tmp);
            return -ENFILE;
        }
    } while (++i < row);

    list->fl_files = tmp;
    list->fl_rows  = row;

    /* Note: If assertion occurs, the fl_rows has a overflow.
     * And there may be file descriptors leak in system.
     */

    assert (list->fl_rows == row);
    return 0;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: files_initlist
 *
 * Description: Initializes the list of files for a new task
 *
 ****************************************************************************/

void files_initlist (struct filelist *list)
{
    assert (list);

    /* Initialize the list access mutex */
    TTOS_CreateMutex (1, 0, &list->fl_lock);
}

/****************************************************************************
 * Name: files_releaselist
 *
 * Description:
 *   Release a reference to the file list
 *
 ****************************************************************************/

void files_releaselist (struct filelist *list)
{
    int i;
    int j;

    assert (list);

    /* Close each file descriptor .. Normally, you would need take the list
     * mutex, but it is safe to ignore the mutex in this context
     * because there should not be any references in this context.
     */

    for (i = list->fl_rows - 1; i >= 0; i--)
    {
        for (j = CONFIG_NFILE_DESCRIPTORS_PER_BLOCK - 1; j >= 0; j--)
        {
            file_close (&list->fl_files[i][j]);
        }

        free (list->fl_files[i]);
    }

    /* 修复 释放空指针动作 */
    if (list->fl_files)
    {
        free (list->fl_files);
    }

    /* Destroy the mutex */

    TTOS_DeleteMutex (list->fl_lock);
}

int files_foreach (struct filelist *list, void (*f) (int fd, void *ctx),
                   void            *ctx)
{
    int i;
    int j;
    int count = 0;
    assert (list);

    /* Close each file descriptor .. Normally, you would need take the list
     * mutex, but it is safe to ignore the mutex in this context
     * because there should not be any references in this context.
     */

    for (i = list->fl_rows - 1; i >= 0; i--)
    {
        for (j = CONFIG_NFILE_DESCRIPTORS_PER_BLOCK - 1; j >= 0; j--)
        {
            if (list->fl_files[i][j].f_inode)
            {
                count++;
                if (f)
                {
                    f (i * CONFIG_NFILE_DESCRIPTORS_PER_BLOCK + j, ctx);
                }
            }
        }
    }
    return count;
}

/****************************************************************************
 * Name: files_allocate
 *
 * Description:
 *   Allocate a struct files instance and associate it with an inode
 *   instance.  Returns the file descriptor == index into the files array.
 *
 ****************************************************************************/
extern struct filelist *pcb_get_files (pcb_t pcb);
extern pcb_t ttosProcessSelf (void);
int files_allocate (struct inode *inode, int oflags, off_t pos, void *priv,
                    int minfd, int is_kernel)
{
    struct filelist *list;
    int              ret;
    int              i;
    int              j;

    /* Get the file descriptor list.  It should not be NULL in this context. */

    if(is_kernel)
    {
        list = pcb_get_files (NULL);
    }
    else
    {
        list = sched_get_files ();
    }
    assert (list != NULL);

    ret = TTOS_ObtainMutex (list->fl_lock, TTOS_WAIT_FOREVER);

    if (ret < 0)
    {
        /* Probably canceled */

        return ret;
    }

    /* Calculate minfd whether is in list->fl_files.
     * if not, allocate a new filechunk.
     */

    i = minfd / CONFIG_NFILE_DESCRIPTORS_PER_BLOCK;

    if (i >= list->fl_rows)
    {
        ret = files_extend (list, i + 1);

        if (ret < 0)
        {
            TTOS_ReleaseMutex (list->fl_lock);
            return ret;
        }
    }

    /* Find free file */

    j = minfd % CONFIG_NFILE_DESCRIPTORS_PER_BLOCK;

    do
    {
        do
        {
            if (!list->fl_files[i][j].f_inode)
            {
                list->fl_files[i][j].f_oflags = oflags;
                list->fl_files[i][j].f_pos    = pos;
                list->fl_files[i][j].f_inode  = inode;
                list->fl_files[i][j].f_priv   = priv;
                TTOS_ReleaseMutex (list->fl_lock);
                return i * CONFIG_NFILE_DESCRIPTORS_PER_BLOCK + j;
            }
        } while (++j < CONFIG_NFILE_DESCRIPTORS_PER_BLOCK);

        j = 0;
    } while (++i < list->fl_rows);

    /* The space of file array isn't enough, allocate a new filechunk */

    ret = files_extend (list, i + 1);

    if (ret >= 0)
    {
        list->fl_files[i][0].f_oflags = oflags;
        list->fl_files[i][0].f_pos    = pos;
        list->fl_files[i][0].f_inode  = inode;
        list->fl_files[i][0].f_priv   = priv;
        ret                           = i * CONFIG_NFILE_DESCRIPTORS_PER_BLOCK;
    }

    TTOS_ReleaseMutex (list->fl_lock);
    return ret;
}

/****************************************************************************
 * Name: files_duplist
 *
 * Description:
 *   Duplicate parent task's file descriptors.
 *
 ****************************************************************************/

int files_stdinout_duplist (struct filelist *plist, struct filelist *clist)
{
    int ret;
    int i;
    int j;

    ret = TTOS_ObtainMutex (plist->fl_lock, TTOS_WAIT_FOREVER);

    if (ret < 0)
    {
        /* Probably canceled */

        return ret;
    }

    for (i = 0; i < plist->fl_rows; i++)
    {
        for (j = 0; j < CONFIG_NFILE_DESCRIPTORS_PER_BLOCK; j++)
        {
            struct file *filep;
            /* Determine how many file descriptors to clone.  If
             * CONFIG_FDCLONE_DISABLE is set, no file descriptors will be
             * cloned.  If CONFIG_FDCLONE_STDIO is set, only the first
             * three descriptors (stdin, stdout, and stderr) will be
             * cloned.  Otherwise all file descriptors will be cloned.
             */

            if (i * CONFIG_NFILE_DESCRIPTORS_PER_BLOCK + j >= 3)
            {
                goto out;
            }

            filep = &plist->fl_files[i][j];

            if (filep->f_inode == NULL || (filep->f_oflags & O_CLOEXEC) != 0)
            {
                continue;
            }

            ret = files_extend (clist, i + 1);

            if (ret < 0)
            {
                goto out;
            }

            /* Yes... duplicate it for the child */

            ret = file_dup2 (filep, &clist->fl_files[i][j]);

            if (ret < 0)
            {
                goto out;
            }
        }
    }

out:
    TTOS_ReleaseMutex (plist->fl_lock);
    return ret;
}

int files_close_on_exec (struct filelist *clist)
{
    int ret;
    int i;
    int j;
    ret = TTOS_ObtainMutex (clist->fl_lock, TTOS_WAIT_FOREVER);
    if (ret != TTOS_OK)
    {
        /* Probably canceled */

        return ret;
    }
    for (i = 0; i < clist->fl_rows; i++)
    {
        for (j = 0; j < CONFIG_NFILE_DESCRIPTORS_PER_BLOCK; j++)
        {
            struct file *filep;

            filep = &clist->fl_files[i][j];

            if ((filep->f_oflags & O_CLOEXEC) != 0)
            {
                file_close (filep);
            }
        }
    }
    TTOS_ReleaseMutex (clist->fl_lock);
    return ret;
}

int files_duplist (struct filelist *plist, struct filelist *clist)
{
    int ret;
    int i;
    int j;

    ret = TTOS_ObtainMutex (plist->fl_lock, TTOS_WAIT_FOREVER);

    if (ret != TTOS_OK)
    {
        /* Probably canceled */

        return ret;
    }

    for (i = 0; i < plist->fl_rows; i++)
    {
        for (j = 0; j < CONFIG_NFILE_DESCRIPTORS_PER_BLOCK; j++)
        {
            struct file *filep;
#ifdef CONFIG_FDCLONE_STDIO

            /* Determine how many file descriptors to clone.  If
             * CONFIG_FDCLONE_DISABLE is set, no file descriptors will be
             * cloned.  If CONFIG_FDCLONE_STDIO is set, only the first
             * three descriptors (stdin, stdout, and stderr) will be
             * cloned.  Otherwise all file descriptors will be cloned.
             */

            if (i * CONFIG_NFILE_DESCRIPTORS_PER_BLOCK + j >= 3)
            {
                goto out;
            }

#endif

            filep = &plist->fl_files[i][j];

            if (filep->f_inode == NULL)
            {
                continue;
            }

            ret = files_extend (clist, i + 1);

            if (ret < 0)
            {
                goto out;
            }

            /* Yes... duplicate it for the child */

            ret = file_dup2 (filep, &clist->fl_files[i][j]);

            if (ret < 0)
            {
                goto out;
            }
        }
    }

out:
    TTOS_ReleaseMutex (plist->fl_lock);
    return ret;
}

/****************************************************************************
 * Name: fs_getfilep
 *
 * Description:
 *   Given a file descriptor, return the corresponding instance of struct
 *   file.
 *
 * Input Parameters:
 *   fd    - The file descriptor
 *   filep - The location to return the struct file instance
 *
 * Returned Value:
 *   Zero (0) is returned on success; a negated errno value is returned on
 *   any failure.
 *
 ****************************************************************************/

int fs_getfilep (int fd, struct file **filep)
{
    return fs_getfilep_by_list (fd, filep, sched_get_files ());
}

int kernel_fs_getfilep (int fd, struct file **filep)
{
    return fs_getfilep_by_list (fd, filep, pcb_get_files (NULL));
}

int fs_getfilep_by_list (int fd, struct file **filep, struct filelist *list)
{
    int ret;

    assert (filep != NULL);
    *filep = NULL;

    /* The file list can be NULL under two cases:  (1) One is an obscure
     * cornercase:  When memory management debug output is enabled.  Then
     * there may be attempts to write to stdout from malloc before the group
     * data has been allocated.  The other other is (2) if this is a kernel
     * thread.  Kernel threads have no allocated file descriptors.
     */

    if (list == NULL)
    {
        return -EAGAIN;
    }

    if (fd < 0 || fd >= list->fl_rows * CONFIG_NFILE_DESCRIPTORS_PER_BLOCK)
    {
        return -EBADF;
    }

    /* The descriptor is in a valid range to file descriptor... Get the
     * thread-specific file list.
     */

    /* And return the file pointer from the list */

    ret = TTOS_ObtainMutex (list->fl_lock, TTOS_WAIT_FOREVER);

    if (ret < 0)
    {
        return ret;
    }

    *filep = &list->fl_files[fd / CONFIG_NFILE_DESCRIPTORS_PER_BLOCK]
                            [fd % CONFIG_NFILE_DESCRIPTORS_PER_BLOCK];

    /* if f_inode is NULL, fd was closed */

    if (!(*filep)->f_inode)
    {
        *filep = NULL;
        ret    = -EBADF;
    }

    TTOS_ReleaseMutex (list->fl_lock);
    return ret;
}

/****************************************************************************
 * Name: vfs_dup2
 *
 * Description:
 *   vfs_dup2() is similar to the standard 'dup2' interface except that is
 *   not a cancellation point and it does not modify the errno variable.
 *
 *   vfs_dup2() is an internal NuttX interface and should not be called from
 *   applications.
 *
 *   Clone a file descriptor to a specific descriptor number.
 *
 * Returned Value:
 *   fd2 is returned on success; a negated errno value is return on
 *   any failure.
 *
 ****************************************************************************/

int vfs_dup2 (int fd1, int fd2)
{
    struct filelist *list;
    struct file     *filep;
    struct file      file;
    int              ret;

    if (fd1 == fd2)
    {
        return fd1;
    }

    /* Get the file descriptor list.  It should not be NULL in this context. */

    list = sched_get_files ();
    assert (list != NULL);

    if (fd1 < 0 || fd1 >= CONFIG_NFILE_DESCRIPTORS_PER_BLOCK * list->fl_rows
        || fd2 < 0)
    {
        return -EBADF;
    }

    ret = TTOS_ObtainMutex (list->fl_lock, TTOS_WAIT_FOREVER);

    if (ret < 0)
    {
        /* Probably canceled */

        return ret;
    }

    if (fd2 >= CONFIG_NFILE_DESCRIPTORS_PER_BLOCK * list->fl_rows)
    {
        ret = files_extend (list, fd2 / CONFIG_NFILE_DESCRIPTORS_PER_BLOCK + 1);

        if (ret < 0)
        {
            TTOS_ReleaseMutex (list->fl_lock);
            return ret;
        }
    }

    filep = &list->fl_files[fd2 / CONFIG_NFILE_DESCRIPTORS_PER_BLOCK]
                           [fd2 % CONFIG_NFILE_DESCRIPTORS_PER_BLOCK];
    memcpy (&file, filep, sizeof (struct file));
    memset (filep, 0, sizeof (struct file));

    /* Perform the dup2 operation */

    ret = file_dup2 (&list->fl_files[fd1 / CONFIG_NFILE_DESCRIPTORS_PER_BLOCK]
                                    [fd1 % CONFIG_NFILE_DESCRIPTORS_PER_BLOCK],
                     filep);
    TTOS_ReleaseMutex (list->fl_lock);

    if (ret < 0)
    {
        goto out;
    }

    ret = vfs_fcntl (fd2, F_GETFD);
    ret = vfs_fcntl (fd2, F_SETFD, ret & ~FD_CLOEXEC);

out:
    file_close (&file);
    return ret < 0 ? ret : fd2;
}

/****************************************************************************
 * Name: vfs_close
 *
 * Description:
 *   vfs_close() is similar to the standard 'close' interface except that is
 *   not a cancellation point and it does not modify the errno variable.
 *
 *   vfs_close() is an internal NuttX interface and should not be called from
 *   applications.
 *
 *   Close an inode (if open)
 *
 * Returned Value:
 *   Zero (0) is returned on success; A negated errno value is returned on
 *   on any failure.
 *
 * Assumptions:
 *   Caller holds the list mutex because the file descriptor will be
 *   freed.
 *
 ****************************************************************************/

int vfs_close (int fd)
{
    struct filelist *list;
    struct file     *filep;
    struct file      file;
    int              ret;

    /* Get the thread-specific file list.  It should never be NULL in this
     * context.
     */

    if (fd < 0)
    {
        return -1; /* 无效fd */
    }

    list = sched_get_files ();
    assert (list != NULL);

    /* Perform the protected close operation */

    ret = TTOS_ObtainMutex (list->fl_lock, TTOS_WAIT_FOREVER);

    if (ret < 0)
    {
        return ret;
    }

    /* If the file was properly opened, there should be an inode assigned */

    if (fd < 0 || fd >= list->fl_rows * CONFIG_NFILE_DESCRIPTORS_PER_BLOCK
        || !list->fl_files[fd / CONFIG_NFILE_DESCRIPTORS_PER_BLOCK]
                          [fd % CONFIG_NFILE_DESCRIPTORS_PER_BLOCK]
                              .f_inode)
    {
        TTOS_ReleaseMutex (list->fl_lock);
        return -EBADF;
    }

    filep = &list->fl_files[fd / CONFIG_NFILE_DESCRIPTORS_PER_BLOCK]
                           [fd % CONFIG_NFILE_DESCRIPTORS_PER_BLOCK];
    memcpy (&file, filep, sizeof (struct file));
    memset (filep, 0, sizeof (struct file));

    TTOS_ReleaseMutex (list->fl_lock);
    return file_close (&file);
}
