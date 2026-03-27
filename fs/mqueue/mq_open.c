/****************************************************************************
 * fs/mqueue/mq_open.c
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
#include <fs/kpoll.h>
#include <mqueue.h>
#include <poll.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <sys/stat.h>
#include <ttos.h>
#include <ttosInterHal.h>
#include <ttosBase.h>

#include "../inode/inode.h"
#include "mqueue.h"

/****************************************************************************
 * Private Functions Prototypes
 ****************************************************************************/

static int mq_file_close (struct file *filep);
static int mq_file_poll (struct file *filep, struct kpollfd *fds, bool setup);

/****************************************************************************
 * Private Data
 ****************************************************************************/

static const struct file_operations g_nxmq_fileops = {
    NULL,          /* open */
    mq_file_close, /* close */
    NULL,          /* read */
    NULL,          /* write */
    NULL,          /* seek */
    NULL,          /* ioctl */
    NULL,          /* mmap  */
    mq_file_poll   /* poll */
#ifndef CONFIG_DISABLE_PSEUDOFS_OPERATIONS
    ,
    NULL /* unlink */
#endif
};

/****************************************************************************
 * Private Functions
 ****************************************************************************/

static int mq_file_close (struct file *filep)
{
    struct inode *inode = filep->f_inode;

    if(!INODE_IS_MQUEUE(filep->f_inode))
    {
        return -EBADFD;
    }

    if (inode->i_crefs <= 1 && (inode->i_flags & FSNODEFLAG_DELETED))
    {
        struct mqueue_inode_s *msgq = inode->i_private;

        if (msgq)
        {
            TTOS_DeleteMsgq (msgq->ttos_msgq);
            free (msgq);
            inode->i_private = NULL;
        }
    }

    return 0;
}

static int mq_file_poll (struct file *filep, struct kpollfd *fds, bool setup)
{
    struct inode          *inode    = filep->f_inode;
    struct mqueue_inode_s *msgq     = inode->i_private;
    short                  eventset = 0;
    int                    ret = 0;
    int                    i;
    T_UWORD                my_count;

    if(INODE_IS_MQUEUE(filep->f_inode) == false)
    {
        return -EBADFD;
    }

    ttosDisableTaskDispatchWithLock();

    if (setup)
    {
        for (i = 0; i < CONFIG_FS_MQUEUE_NPOLLWAITERS; i++)
        {
            /* Find an available slot */

            if (!msgq->fds[i])
            {
                /* Bind the poll structure and this slot */

                msgq->fds[i] = fds;
                fds->priv    = &msgq->fds[i];
                break;
            }
        }

        if (i >= CONFIG_FS_MQUEUE_NPOLLWAITERS)
        {
            fds->priv = NULL;
            ret       = -EBUSY;
            goto errout;
        }

        /* Immediately notify on any of the requested events */
        TTOS_GetMsgqPendingCount (msgq->ttos_msgq, &my_count);
        if (my_count < msgq->ttos_msgq->maxMsgSize)
        {
            eventset |= POLLOUT;
        }

        if (my_count)
        {
            eventset |= POLLIN;
        }
        kpoll_notify (msgq->fds, CONFIG_FS_MQUEUE_NPOLLWAITERS, eventset, NULL);
    }
    else if (fds->priv != NULL)
    {
        for (i = 0; i < CONFIG_FS_MQUEUE_NPOLLWAITERS; i++)
        {
            if (fds == msgq->fds[i])
            {
                msgq->fds[i] = NULL;
                fds->priv    = NULL;
                break;
            }
        }
    }

errout:
    ttosEnableTaskDispatchWithLock();
    return ret;
}

static int file_mq_vopen (struct file *mq, const char *mq_name, int oflags,
                          mode_t umask, va_list ap, int *created)
{
    struct inode          *inode;
    struct mqueue_inode_s *msgq;
    struct mq_attr        *attr = NULL;
    struct inode_search_s  desc;
    char                   fullpath[MAX_MQUEUE_PATH];
    mode_t                 mode = 0;
    int                    ret;

    /* Make sure that a non-NULL name is supplied */

    if (!mq || !mq_name || *mq_name == '\0')
    {
        ret = -EINVAL;
        goto errout;
    }

    if (sizeof (CONFIG_FS_MQUEUE_VFS_PATH) + 1 + strlen (mq_name)
        >= MAX_MQUEUE_PATH)
    {
        ret = -ENAMETOOLONG;
        goto errout;
    }

    /* Were we asked to create it? */

    if ((oflags & O_CREAT) != 0)
    {
        /* We have to extract the additional
         * parameters from the variable argument list.
         */

        mode = va_arg (ap, mode_t);
        attr = va_arg (ap, struct mq_attr *);
    }

    mode &= ~umask;

    /* Skip over any leading '/'.  All message queue paths are relative to
     * CONFIG_FS_MQUEUE_VFS_PATH.
     */

    while (*mq_name == '/')
    {
        mq_name++;
    }

    /* Get the full path to the message queue */

    snprintf (fullpath, MAX_MQUEUE_PATH, CONFIG_FS_MQUEUE_VFS_PATH "/%s",
              mq_name);

    /* Make sure that the check for the existence of the message queue
     * and the creation of the message queue are atomic with respect to
     * other processes executing mq_open().  A simple sched_lock() should
     * be sufficient.
     */

    TTOS_KERNEL_LOCK ();

    /* Get the inode for this mqueue.  This should succeed if the message
     * queue has already been created.  In this case, inode_find() will
     * have incremented the reference count on the inode.
     */

    SETUP_SEARCH (&desc, fullpath, false);

    ret = inode_find (&desc);
    if (ret >= 0)
    {
        /* Something exists at this path.  Get the search results */

        inode = desc.node;
        assert (inode != NULL);

        /* Verify that the inode is a message queue */

        if (!INODE_IS_MQUEUE (inode))
        {
            ret = -ENXIO;
            goto errout_with_inode;
        }

        /* It exists and is a message queue.  Check if the caller wanted to
         * create a new mqueue with this name.
         */

        if ((oflags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
        {
            ret = -EEXIST;
            goto errout_with_inode;
        }

        /* Associate the inode with a file structure */

        mq->f_oflags = oflags;
        mq->f_pos    = 0;
        mq->f_inode  = inode;
        mq->f_priv   = NULL;

        if (created)
        {
            *created = 1;
        }
    }
    else
    {
        /* The mqueue does not exists.  Were we asked to create it? */

        if ((oflags & O_CREAT) == 0)
        {
            /* The mqueue does not exist and O_CREAT is not set */

            ret = -ENOENT;
            goto errout_with_lock;
        }

        /* Create an inode in the pseudo-filesystem at this path */

        ret = inode_lock ();
        if (ret < 0)
        {
            goto errout_with_lock;
        }

        ret = inode_reserve (fullpath, mode, &inode);
        inode_unlock ();

        if (ret < 0)
        {
            goto errout_with_lock;
        }

        /* Allocate memory for the new message queue.  The new inode will
         * be created with a reference count of zero.
         */
        msgq = calloc (1, sizeof (*msgq));
        ret  = TTOS_CreateMsgqEx (attr->mq_msgsize, attr->mq_maxmsg,
                                  &msgq->ttos_msgq);
        if (ret != TTOS_OK)
        {
            free (msgq);
            goto errout_with_inode;
        }
        if (msgq != NULL)
        {
            msgq->ttos_msgq->attr.mq_flags   = 0;
            msgq->ttos_msgq->attr.mq_maxmsg  = attr->mq_maxmsg;
            msgq->ttos_msgq->attr.mq_msgsize = attr->mq_msgsize;
            msgq->ttos_msgq->attr.mq_curmsgs = 0;
            if (oflags & O_NONBLOCK)
            {
                msgq->ttos_msgq->attr.mq_flags |= O_NONBLOCK;
            }
        }

        /* Associate the inode with a file structure */

        mq->f_oflags = oflags;
        mq->f_pos    = 0;
        mq->f_inode  = inode;
        mq->f_priv   = NULL;

        INODE_SET_MQUEUE (inode);
        inode->u.i_ops   = &g_nxmq_fileops;
        inode->i_private = msgq;
        if (msgq != NULL)
        {
            msgq->inode = inode;
        }

        /* Set the initial reference count on this inode to one */

        inode->i_crefs = 1;

        if (created)
        {
            *created = 0;
        }
    }

    RELEASE_SEARCH (&desc);
    TTOS_KERNEL_UNLOCK ();
    return 0;

errout_with_inode:
    inode_release (inode);

errout_with_lock:
    RELEASE_SEARCH (&desc);
    TTOS_KERNEL_UNLOCK ();

errout:
    return ret;
}

static mqd_t vfs_mq_vopen (const char *mq_name, int oflags, va_list ap)
{
    struct file mq = {0};
    int         created = 0;
    int         ret;

    ret = file_mq_vopen (&mq, mq_name, oflags, vfs_getumask (), ap, &created);
    if (ret < 0)
    {
        return ret;
    }

    ret = files_allocate (mq.f_inode, mq.f_oflags, mq.f_pos, mq.f_priv, 0, 0);
    if (ret < 0)
    {
        file_mq_close (&mq);

        if (created)
        {
            file_mq_unlink (mq_name);
        }
    }

    return ret;
}

/****************************************************************************
 * Public Functions
 ****************************************************************************/

/****************************************************************************
 * Name: file_mq_open
 *
 * Description:
 *   This function establish a connection between a named message queue and
 *   the calling task. This is an internal OS interface.  It is functionally
 *   equivalent to mq_open() except that:
 *
 *   - It is not a cancellation point, and
 *   - It does not modify the errno value.
 *
 *  See comments with mq_open() for a more complete description of the
 *  behavior of this function
 *
 * Input Parameters:
 *   mq_name - Name of the queue to open
 *   oflags - open flags
 *   Optional parameters.  When the O_CREAT flag is specified, two optional
 *   parameters are expected:
 *
 *     1. mode_t mode, and
 *     2. struct mq_attr *attr.  The mq_maxmsg attribute
 *        is used at the time that the message queue is
 *        created to determine the maximum number of
 *        messages that may be placed in the message queue.
 *
 * Returned Value:
 *   This is an internal OS interface and should not be used by applications.
 *   It follows the NuttX internal error return policy:  Zero (0) is
 *   returned on success, mqdes point to the new message queue descriptor.
 *   A negated errno value is returned on failure.
 *
 ****************************************************************************/

mqd_t file_mq_open (struct file *mq, const char *mq_name, int oflags, ...)
{
    va_list ap;
    int     ret;

    va_start (ap, oflags);
    ret = file_mq_vopen (mq, mq_name, oflags, 0, ap, NULL);
    va_end (ap);

    return ret;
}

/****************************************************************************
 * Name: vfs_mq_open
 *
 * Description:
 *   This function establish a connection between a named message queue and
 *   the calling task. This is an internal OS interface.  It is functionally
 *   equivalent to mq_open() except that:
 *
 *   - It is not a cancellation point, and
 *   - It does not modify the errno value.
 *
 *  See comments with mq_open() for a more complete description of the
 *  behavior of this function
 *
 * Input Parameters:
 *   mq_name - Name of the queue to open
 *   oflags - open flags
 *   Optional parameters.  When the O_CREAT flag is specified, two optional
 *   parameters are expected:
 *
 *     1. mode_t mode, and
 *     2. struct mq_attr *attr.  The mq_maxmsg attribute
 *        is used at the time that the message queue is
 *        created to determine the maximum number of
 *        messages that may be placed in the message queue.
 *
 * Returned Value:
 *   This is an internal OS interface and should not be used by applications.
 *   It follows the NuttX internal error return policy:  Zero (0) is
 *   returned on success, mqdes point to the new message queue descriptor.
 *   A negated errno value is returned on failure.
 *
 ****************************************************************************/

mqd_t vfs_mq_open (const char *mq_name, int oflags, ...)
{
    va_list ap;
    int     ret;

    va_start (ap, oflags);
    ret = vfs_mq_vopen (mq_name, oflags, ap);
    va_end (ap);

    return ret;
}
