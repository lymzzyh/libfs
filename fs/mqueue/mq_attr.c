/****************************************************************************
 * fs/mqueue/mq_attr.c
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

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <stdlib.h>
#include <ttos.h>

#include "../inode/inode.h"
#include "mqueue.h"

int _mq_setattr (mqd_t mqdes, struct mq_attr *new, struct mq_attr *old)
{
    struct file           *filep;
    int                    ret;
    struct mqueue_inode_s *msgq;

    ret = fs_getfilep (mqdes, &filep);
    if (ret < 0)
    {
        return ret;
    }

    if(!INODE_IS_MQUEUE(filep->f_inode))
    {
        return -EBADFD;
    }

    msgq = filep->f_inode->i_private;

    /* 获取旧的属性 */
    if (old != NULL)
    {
        memcpy (old, &(msgq->ttos_msgq->attr), sizeof (struct mq_attr));
    }

    /* 设置新属性 */
    if ((new != NULL) && (new->mq_flags & O_NONBLOCK))
    {
        msgq->ttos_msgq->attr.mq_flags |= O_NONBLOCK;
    }

    return 0;
}
