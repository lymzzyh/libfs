/****************************************************************************
 * fs/shmfs/fs_shmfs.c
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

#define _GNU_SOURCE 1

#include <sys/stat.h>
#include <sys/statfs.h>

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <fs/dirent.h>
#include <fs/fs.h>
#include <fs/ioctl.h>
#include <fs/statfs.h>
#include <kmalloc.h>
#include <linux/macros.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <ttosProcess.h>
#include <ttos_init.h>

#include "fs_shmfs.h"

#define KLOG_TAG "shmfs"
#include <klog.h>

#ifndef CONFIG_DISABLE_MOUNTPOINT

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

#if CONFIG_FS_SHMFS_DIRECTORY_FREEGUARD <= CONFIG_FS_SHMFS_DIRECTORY_ALLOCGUARD
#warning CONFIG_FS_SHMFS_DIRECTORY_FREEGUARD needs to be > ALLOCGUARD
#endif

#if CONFIG_FS_SHMFS_FILE_FREEGUARD <= CONFIG_FS_SHMFS_FILE_ALLOCGUARD
#warning CONFIG_FS_SHMFS_FILE_FREEGUARD needs to be > ALLOCGUARD
#endif

#define shmfs_lock(fs) TTOS_ObtainMutex(fs->tfs_lock, TTOS_WAIT_FOREVER)
#define shmfs_lock_object(to) TTOS_ObtainMutex(to->to_lock, TTOS_WAIT_FOREVER)
#define shmfs_lock_file(tfo) TTOS_ObtainMutex(tfo->tfo_lock, TTOS_WAIT_FOREVER)
#define shmfs_lock_directory(tdo) TTOS_ObtainMutex(tdo->tdo_lock, TTOS_WAIT_FOREVER)
#define shmfs_unlock(fs) TTOS_ReleaseMutex(fs->tfs_lock)
#define shmfs_unlock_object(to) TTOS_ReleaseMutex(to->to_lock)
#define shmfs_unlock_file(tfo) TTOS_ReleaseMutex(tfo->tfo_lock)
#define shmfs_unlock_directory(tdo) TTOS_ReleaseMutex(tdo->tdo_lock)
#ifndef F_GETPATH
#define F_GETPATH 18
#endif

static MUTEX_ID st_ino_lock;

/****************************************************************************
 * Private Types
 ****************************************************************************/

struct shmfs_dir_s
{
    struct fs_dirent_s tf_base;       /* Vfs directory structure */
    struct shmfs_directory_s *tf_tdo; /* Directory being enumerated */
    unsigned int tf_index;            /* Directory index */
};

/****************************************************************************
 * Private Function Prototypes
 ****************************************************************************/

/* SHMFS helpers */

static int shmfs_realloc_directory(struct shmfs_directory_s *tdo, unsigned int nentries);
static int shmfs_realloc_file(struct shmfs_file_s *tfo, size_t newsize);
static void shmfs_release_lockedobject(struct shmfs_object_s *to);
static void shmfs_release_lockedfile(struct shmfs_file_s *tfo);
static int shmfs_release_file(struct shmfs_file_s *tfo);
static int shmfs_find_dirent(struct shmfs_directory_s *tdo, const char *name, size_t len);
static int shmfs_remove_dirent(struct shmfs_directory_s *tdo, const char *name);
static int shmfs_add_dirent(struct shmfs_directory_s *tdo, struct shmfs_object_s *to,
                            const char *name);
static struct shmfs_file_s *shmfs_alloc_file(struct shmfs_directory_s *parent);
static int shmfs_create_file(struct shmfs_s *fs, const char *relpath, struct shmfs_file_s **tfo,
                             struct shmfs_file_s *newtfo);
static struct shmfs_directory_s *shmfs_alloc_directory(struct shmfs_directory_s *parent);
static int shmfs_create_directory(struct shmfs_s *fs, const char *relpath,
                                  struct shmfs_directory_s **tdo);
static int shmfs_find_object(struct shmfs_s *fs, const char *relpath, size_t len,
                             struct shmfs_object_s **object, struct shmfs_directory_s **parent);
static int shmfs_find_file(struct shmfs_s *fs, const char *relpath, struct shmfs_file_s **tfo,
                           struct shmfs_directory_s **parent);
static int shmfs_find_directory(struct shmfs_s *fs, const char *relpath, size_t len,
                                struct shmfs_directory_s **tdo, struct shmfs_directory_s **parent);
static int shmfs_statfs_callout(struct shmfs_directory_s *tdo, unsigned int index, void *arg);
static int shmfs_free_callout(struct shmfs_directory_s *tdo, unsigned int index, void *arg);
static int shmfs_foreach(struct shmfs_directory_s *tdo, shmfs_foreach_t callout, void *arg);

/* File system operations */

static int shmfs_open(struct file *filep, const char *relpath, int oflags, mode_t mode);
static int shmfs_close(struct file *filep);
static ssize_t shmfs_read(struct file *filep, char *buffer, size_t buflen);
static ssize_t shmfs_write(struct file *filep, const char *buffer, size_t buflen);
static off_t shmfs_seek(struct file *filep, off_t offset, int whence);
static int shmfs_ioctl(struct file *filep, int cmd, unsigned long arg);
static int shmfs_sync(struct file *filep);
static int shmfs_dup(const struct file *oldp, struct file *newp);
static int shmfs_fstat(const struct file *filep, struct stat *buf);
static int shmfs_truncate(struct file *filep, off_t length);
static int shmfs_mmap(struct file *filep, struct mm_region *map);

static int shmfs_opendir(struct inode *mountpt, const char *relpath, struct fs_dirent_s **dir);
static int shmfs_closedir(struct inode *mountpt, struct fs_dirent_s *dir);
static int shmfs_readdir(struct inode *mountpt, struct fs_dirent_s *dir, struct dirent *entry);
static int shmfs_rewinddir(struct inode *mountpt, struct fs_dirent_s *dir);
static int shmfs_bind(struct inode *blkdriver, const void *data, void **handle);
static int shmfs_unbind(void *handle, struct inode **blkdriver, unsigned int flags);
static int shmfs_statfs(struct inode *mountpt, struct statfs *buf);
static int shmfs_unlink(struct inode *mountpt, const char *relpath);
static int shmfs_mkdir(struct inode *mountpt, const char *relpath, mode_t mode);
static int shmfs_rmdir(struct inode *mountpt, const char *relpath);
static int shmfs_rename(struct inode *mountpt, const char *oldrelpath, const char *newrelpath);
static void shmfs_stat_common(struct shmfs_object_s *to, struct stat *buf);
static int shmfs_stat(struct inode *mountpt, const char *relpath, struct stat *buf);
static int shmfs_link(struct inode *mountpt, const char *target, const char *link_relpath);
int inode_getpath(struct inode *node, char *path, size_t len);

/****************************************************************************
 * Public Data
 ****************************************************************************/

const struct mountpt_operations shmfs_operations = {
    shmfs_open,  /* open */
    shmfs_close, /* close */
    shmfs_read,  /* read */
    shmfs_write, /* write */
    shmfs_seek,  /* seek */
    shmfs_ioctl, /* ioctl */
    shmfs_mmap,  /* mmap */
    NULL,        /* poll */

    shmfs_sync,  /* sync */
    shmfs_dup,   /* dup */
    shmfs_fstat, /* fstat */
    NULL,        /* fchstat */

    shmfs_truncate,  /* truncate */
    shmfs_opendir,   /* opendir */
    shmfs_closedir,  /* closedir */
    shmfs_readdir,   /* readdir */
    shmfs_rewinddir, /* rewinddir */

    shmfs_bind,   /* bind */
    shmfs_unbind, /* unbind */
    shmfs_statfs, /* statfs */

    shmfs_unlink, /* unlink */
    shmfs_mkdir,  /* mkdir */
    shmfs_rmdir,  /* rmdir */
    shmfs_rename, /* rename */
    shmfs_stat,   /* stat */
    NULL,         /* chstat */
    NULL,         /* readlink */
    NULL,         /* symlink */
    shmfs_link    /* link */
};

/****************************************************************************
 * Private Functions
 ****************************************************************************/

/****************************************************************************
 * Name: shmfs_realloc_directory
 ****************************************************************************/
static int path_to_st_ino(struct inode *mp, const char *relpath, ino_t *st_ino, uint8_t st_type)
{
    int ret = 0;
    struct file filep;
    struct fs_dirent_s *tdo;

    if (SHMFS_REGULAR == st_type)
    {
        /* 从shmfs挂载点开始查找相对路径获取inode号 */
        filep.f_inode = mp;
        filep.f_oflags = O_RDONLY;
        filep.f_pos = 0;
        filep.f_priv = NULL;

        ret = shmfs_open(&filep, relpath, O_RDONLY, 0666);
        if (ret < 0)
        {
            KLOG_E("%s fail at line:%d", __func__, __LINE__);
            return ret;
        }

        *st_ino = (ino_t)((struct shmfs_file_s *)filep.f_priv)->tfo_st_ino;

        shmfs_close(&filep);
    }
    else
    {
        ret = shmfs_opendir(mp, relpath, &tdo);
        if (ret < 0)
        {
            KLOG_E("%s fail at line:%d", __func__, __LINE__);
            return ret;
        }

        *st_ino = tdo->fd_root->i_ino;

        shmfs_closedir(mp, tdo);
    }

    return 0;
}

unsigned long shmfs_ino_alloc(void)
{
    unsigned long tmp_no = 0;
    static unsigned long st_no = 1;

    TTOS_ObtainMutex(st_ino_lock, TTOS_WAIT_FOREVER);

    tmp_no = st_no;
    st_no++;

    TTOS_ReleaseMutex(st_ino_lock);

    return tmp_no;
}

static int shmfs_realloc_directory(struct shmfs_directory_s *tdo, unsigned int nentries)
{
    struct shmfs_dirent_s *newentry;
    size_t objsize;
    int ret = tdo->tdo_nentries;

    /* Get the new object size */

    objsize = SIZEOF_SHMFS_DIRECTORY(nentries);
    if (objsize <= tdo->tdo_alloc)
    {
        /* Already big enough.
         * REVISIT: Missing logic to shrink directory objects.
         */

        tdo->tdo_nentries = nentries;
        return ret;
    }

    /* Added some additional amount to the new size to account frequent
     * reallocations.
     */

    objsize += CONFIG_FS_SHMFS_DIRECTORY_ALLOCGUARD;

    /* Realloc the directory object */

    newentry = realloc(tdo->tdo_entry, objsize);
    if (newentry == NULL)
    {
        return -ENOMEM;
    }

    /* Return the new address of the reallocated directory object */

    tdo->tdo_alloc = objsize;
    tdo->tdo_nentries = nentries;
    tdo->tdo_entry = newentry;

    /* Return the index to the first, newly allocated directory entry */

    return ret;
}

/****************************************************************************
 * Name: shmfs_realloc_file
 ****************************************************************************/

static int shmfs_realloc_file(struct shmfs_file_s *tfo, size_t newsize)
{
    size_t allocsize;
    size_t delta;

    /* Are we growing or shrinking the object? */

    if (newsize <= tfo->tfo_alloc)
    {
        /* Shrinking ... Shrink unconditionally if the size is shrinking to
         * zero.
         */

        if (newsize > 0)
        {
            /* Otherwise, don't realloc unless the object has shrunk by a
             * lot.
             */

            delta = tfo->tfo_alloc - newsize;
            if (delta <= CONFIG_FS_SHMFS_FILE_FREEGUARD)
            {
                /* Hasn't shrunk enough.. Return doing nothing for now */

                tfo->tfo_size = newsize;
                return 0;
            }
        }
    }

    /* Added some additional amount to the new size to account frequent
     * reallocations.
     */

    allocsize = newsize + CONFIG_FS_SHMFS_FILE_ALLOCGUARD;
    if (allocsize < newsize)
    {
        /* There must have been an integer overflow */

        return -ENOMEM;
    }

    /* Realloc the file object */

    tfo->tfo_data = realloc(tfo->tfo_data, allocsize);
    if (tfo->tfo_data == NULL)
    {
        return -ENOMEM;
    }

    void *p = memalign(0x1000, allocsize);
    if (p == NULL)
    {
        KLOG_E("fail at %s:%d\n", __FILE__, __LINE__);
        return -ENOMEM;
    }

    memcpy(p, tfo->tfo_data, allocsize);
    free(tfo->tfo_data);

    tfo->tfo_data = p;

    /* Return the new address of the reallocated file object */

    tfo->tfo_alloc = allocsize;
    tfo->tfo_size = newsize;
    return 0;
}

/****************************************************************************
 * Name: shmfs_release_lockedobject
 ****************************************************************************/

static void shmfs_release_lockedobject(struct shmfs_object_s *to)
{
    assert(to && to->to_refs > 0);

    /* Is this a file object? */

    if (to->to_type == SHMFS_REGULAR)
    {
        shmfs_release_lockedfile((struct shmfs_file_s *)to);
    }
    else
    {
        to->to_refs--;
        shmfs_unlock_object(to);
    }
}

/****************************************************************************
 * Name: shmfs_release_lockedfile
 ****************************************************************************/

static void shmfs_release_lockedfile(struct shmfs_file_s *tfo)
{
    assert(tfo && tfo->tfo_refs > 0);

    /* If there are no longer any references to the file and the file has been
     * unlinked from its parent directory, then free the file object now.
     */

    if (tfo->tfo_refs == 1 && (tfo->tfo_flags & TFO_FLAG_UNLINKED) != 0)
    {
        shmfs_unlock_file(tfo);
        TTOS_DeleteMutex(tfo->tfo_lock);
        free(tfo->tfo_data);
        free(tfo);
    }

    /* Otherwise, just decrement the reference count on the file object */

    else
    {
        tfo->tfo_refs--;
        shmfs_unlock_file(tfo);
    }
}

/****************************************************************************
 * Name: shmfs_release_file
 ****************************************************************************/

static int shmfs_release_file(struct shmfs_file_s *tfo)
{
    int ret;

    assert(tfo);

    /* Get exclusive access to the file */

    ret = shmfs_lock_file(tfo);
    if (ret < 0)
    {
        return ret;
    }

    shmfs_release_lockedfile(tfo);
    return 0;
}

/****************************************************************************
 * Name: shmfs_find_dirent
 ****************************************************************************/

static int shmfs_find_dirent(struct shmfs_directory_s *tdo, const char *name, size_t len)
{
    int i;

    if (len == 0)
    {
        return -EINVAL;
    }
    else if (name[len - 1] == '/')
    {
        /* Ignore the tail '/' */

        if (--len == 0)
        {
            return -EINVAL;
        }
    }

    /* Search the list of directory entries for a match */

    for (i = 0; i < tdo->tdo_nentries && (strncmp(tdo->tdo_entry[i].tde_name, name, len) != 0 ||
                                          tdo->tdo_entry[i].tde_name[len] != 0);
         i++)
        ;

    /* Return what we found, if anything */

    return i < tdo->tdo_nentries ? i : -ENOENT;
}

/****************************************************************************
 * Name: shmfs_remove_dirent
 ****************************************************************************/

static int shmfs_remove_dirent(struct shmfs_directory_s *tdo, const char *name)
{
    int index;
    int last;

    /* Search the list of directory entries for a match */

    index = shmfs_find_dirent(tdo, name, strlen(name));
    if (index < 0)
    {
        return index;
    }

    /* Free the object name */

    if (tdo->tdo_entry[index].tde_name != NULL)
    {
        free(tdo->tdo_entry[index].tde_name);
    }

    /* Remove by replacing this entry with the final directory entry */

    last = tdo->tdo_nentries - 1;
    if (index != last)
    {
        tdo->tdo_entry[index] = tdo->tdo_entry[last];
    }

    /* And decrement the count of directory entries */

    tdo->tdo_nentries = last;
    return 0;
}

/****************************************************************************
 * Name: shmfs_add_dirent
 ****************************************************************************/

static int shmfs_add_dirent(struct shmfs_directory_s *tdo, struct shmfs_object_s *to,
                            const char *name)
{
    struct shmfs_dirent_s *tde;
    char *newname;
    unsigned int nentries;
    size_t namelen;
    int index;

    /* Copy the name string so that it will persist as long as the
     * directory entry.
     */

    namelen = strlen(name);
    if (namelen == 0)
    {
        return -EINVAL;
    }
    else if (name[namelen - 1] == '/')
    {
        /* Don't copy the tail '/' */

        if (--namelen == 0)
        {
            return -EINVAL;
        }
    }

    newname = strndup(name, namelen);
    if (newname == NULL)
    {
        return -ENOMEM;
    }

    /* Get the new number of entries */

    nentries = tdo->tdo_nentries + 1;

    /* Reallocate the directory object (if necessary) */

    index = shmfs_realloc_directory(tdo, nentries);
    if (index < 0)
    {
        free(newname);
        return index;
    }

    /* Save the new object info in the new directory entry */

    to->to_parent = tdo;
    tde = &tdo->tdo_entry[index];
    tde->tde_object = to;
    tde->tde_name = newname;

    return 0;
}

/****************************************************************************
 * Name: shmfs_alloc_file
 ****************************************************************************/

static struct shmfs_file_s *shmfs_alloc_file(struct shmfs_directory_s *parent)
{
    struct shmfs_file_s *tfo;

    /* Create a new zero length file object */

    tfo = malloc(sizeof(*tfo));
    if (tfo == NULL)
    {
        return NULL;
    }

    /* Initialize the new file object.  NOTE that the initial state is
     * locked with one reference count.
     */

    tfo->tfo_alloc = 0;
    tfo->tfo_type = SHMFS_REGULAR;
    tfo->tfo_refs = 1;
    tfo->tfo_parent = parent;
    tfo->tfo_flags = 0;
    tfo->tfo_size = 0;
    tfo->tfo_data = NULL;
    tfo->tfo_st_ino = shmfs_ino_alloc();

    TTOS_CreateMutex(1, 0, &tfo->tfo_lock);
    shmfs_lock_file(tfo);

    return tfo;
}

/****************************************************************************
 * Name: shmfs_create_file
 ****************************************************************************/

static int shmfs_create_file(struct shmfs_s *fs, const char *relpath, struct shmfs_file_s **tfo,
                             struct shmfs_file_s *newtfo)
{
    struct shmfs_directory_s *parent;
    const char *name;
    int ret;

    /* Separate the path into the file name and the path to the parent
     * directory.
     */

    name = strrchr(relpath, '/');
    if (name == NULL)
    {
        /* No subdirectories... use the root directory */

        name = relpath;
        parent = (struct shmfs_directory_s *)fs->tfs_root.tde_object;

        /* Lock the root directory to emulate the behavior of
         * shmfs_find_directory()
         */

        ret = shmfs_lock_directory(parent);
        if (ret < 0)
        {
            return ret;
        }

        parent->tdo_refs++;
    }
    else if (name[1] != '\0')
    {
        /* Locate the parent directory that should contain this name.
         * On success, shmfs_find_directory() will lock the parent
         * directory and increment the reference count.
         */

        ret = shmfs_find_directory(fs, relpath, name - relpath, &parent, NULL);
        if (ret < 0)
        {
            return ret;
        }

        /* Skip the '/' path separator */

        name++;
    }
    else
    {
        return -EISDIR;
    }

    /* Verify that no object of this name already exists in the directory */

    ret = shmfs_find_dirent(parent, name, strlen(name));
    if (ret != -ENOENT)
    {
        /* Something with this name already exists in the directory.
         * OR perhaps some fatal error occurred.
         */

        if (ret >= 0)
        {
            ret = -EEXIST;
        }

        goto errout_with_parent;
    }

    /* Allocate an empty file.  The initial state of the file is locked with
     * one reference count.
     */

    if (!newtfo)
    {
        newtfo = shmfs_alloc_file(parent);
        if (newtfo == NULL)
        {
            ret = -ENOMEM;
            goto errout_with_parent;
        }
    }

    /* Then add the new, empty file to the directory */

    ret = shmfs_add_dirent(parent, (struct shmfs_object_s *)newtfo, name);
    if (ret < 0)
    {
        goto errout_with_file;
    }

    /* Release the reference and lock on the parent directory */

    parent->tdo_refs--;
    shmfs_unlock_directory(parent);

    /* Return success */

    *tfo = newtfo;
    return 0;

    /* Error exits */

errout_with_file:
    TTOS_DeleteMutex(newtfo->tfo_lock);
    free(newtfo);

errout_with_parent:
    parent->tdo_refs--;
    shmfs_unlock_directory(parent);
    return ret;
}

/****************************************************************************
 * Name: shmfs_alloc_directory
 ****************************************************************************/

static struct shmfs_directory_s *shmfs_alloc_directory(struct shmfs_directory_s *parent)
{
    struct shmfs_directory_s *tdo;

    /* Create a new zero length directory object */

    tdo = malloc(sizeof(*tdo));
    if (tdo == NULL)
    {
        return NULL;
    }

    /* Initialize the new directory object */

    tdo->tdo_alloc = 0;
    tdo->tdo_type = SHMFS_DIRECTORY;
    tdo->tdo_refs = 0;
    tdo->tdo_parent = parent;
    tdo->tdo_nentries = 0;
    tdo->tdo_entry = NULL;

    TTOS_CreateMutex(1, 0, &tdo->tdo_lock);

    return tdo;
}

/****************************************************************************
 * Name: shmfs_create_directory
 ****************************************************************************/

static int shmfs_create_directory(struct shmfs_s *fs, const char *relpath,
                                  struct shmfs_directory_s **tdo)
{
    struct shmfs_directory_s *parent;
    struct shmfs_directory_s *newtdo;
    const char *name;
    int ret;

    /* Separate the path into the file name and the path to the parent
     * directory.
     */

    name = strrchr(relpath, '/');
    if (name && name[1] == '\0')
    {
        /* Ignore the tail '/' */

        name = memrchr(relpath, '/', name - relpath);
    }

    if (name == NULL)
    {
        /* No subdirectories... use the root directory */

        name = relpath;
        parent = (struct shmfs_directory_s *)fs->tfs_root.tde_object;

        ret = shmfs_lock_directory(parent);
        if (ret < 0)
        {
            return ret;
        }

        parent->tdo_refs++;
    }
    else
    {
        /* Locate the parent directory that should contain this name.
         * On success, shmfs_find_directory() will lockthe parent
         * directory and increment the reference count.
         */

        ret = shmfs_find_directory(fs, relpath, name - relpath, &parent, NULL);
        if (ret < 0)
        {
            return ret;
        }

        /* Skip the '/' path separator */

        name++;
    }

    /* Verify that no object of this name already exists in the directory */

    ret = shmfs_find_dirent(parent, name, strlen(name));
    if (ret != -ENOENT)
    {
        /* Something with this name already exists in the directory.
         * OR perhaps some fatal error occurred.
         */

        if (ret >= 0)
        {
            ret = -EEXIST;
        }

        goto errout_with_parent;
    }

    /* Allocate an empty directory object.  NOTE that there is no reference on
     * the new directory and the object is not locked.
     */

    newtdo = shmfs_alloc_directory(parent);
    if (newtdo == NULL)
    {
        ret = -ENOMEM;
        goto errout_with_parent;
    }

    /* Then add the new, empty file to the directory */

    ret = shmfs_add_dirent(parent, (struct shmfs_object_s *)newtdo, name);
    if (ret < 0)
    {
        goto errout_with_directory;
    }

    /* Free the copy of the relpath, release our reference to the parent
     * directory, and return success
     */

    parent->tdo_refs--;
    shmfs_unlock_directory(parent);

    /* Return the (unlocked, unreferenced) directory object to the caller */

    if (tdo != NULL)
    {
        *tdo = newtdo;
    }

    return 0;

    /* Error exits */

errout_with_directory:
    TTOS_DeleteMutex(newtdo->tdo_lock);
    free(newtdo);

errout_with_parent:
    parent->tdo_refs--;
    shmfs_unlock_directory(parent);
    return ret;
}

/****************************************************************************
 * Name: shmfs_find_object
 ****************************************************************************/

static int shmfs_find_object(struct shmfs_s *fs, const char *relpath, size_t len,
                             struct shmfs_object_s **object, struct shmfs_directory_s **parent)
{
    struct shmfs_object_s *to = NULL;
    struct shmfs_directory_s *tdo = NULL;
    struct shmfs_directory_s *next_tdo;
    const char *segment;
    const char *next_segment;
    int index;
    int ret;

    /* Traverse the file system for any object with the matching name */

    to = fs->tfs_root.tde_object;
    next_tdo = (struct shmfs_directory_s *)fs->tfs_root.tde_object;

    for (segment = relpath; len != 0; segment = next_segment + 1)
    {
        /* Get the next segment after the one we are currently working on.
         * This will be NULL is we are working on the final segment of the
         * relpath.
         */

        next_segment = memchr(segment, '/', len);
        if (next_segment)
        {
            len -= next_segment + 1 - segment;
        }
        else
        {
            next_segment = segment + len;
            len = 0;
        }

        /* Search the next directory. */

        tdo = next_tdo;

        /* Find the SHMFS object with the next segment name in the current
         * directory.
         */

        index = shmfs_find_dirent(tdo, segment, next_segment - segment);
        if (index < 0)
        {
            /* No object with this name exists in the directory. */

            return index;
        }

        to = tdo->tdo_entry[index].tde_object;

        /* Is this object another directory? */

        if (to->to_type != SHMFS_DIRECTORY)
        {
            /* No.  Was this the final segment in the path? */

            if (len == 0 && *next_segment != '/')
            {
                /* Then we can break out of the loop now */

                break;
            }

            /* No, this was not the final segment of the relpath.
             * We cannot continue the search if any of the intermediate
             * segments do no correspond to directories.
             */

            return -ENOTDIR;
        }

        /* Search this directory for the next segment.  If we
         * exit the loop, tdo will still refer to the parent
         * directory of to.
         */

        next_tdo = (struct shmfs_directory_s *)to;
    }

    /* When we exit this loop (successfully), to will point to the SHMFS
     * object associated with the terminal segment of the relpath.
     * Increment the reference count on the located object.
     */

    /* Return what we found */

    if (parent)
    {
        if (tdo != NULL)
        {
            /* Get exclusive access to the parent and increment the reference
             * count on the object.
             */

            ret = shmfs_lock_directory(tdo);
            if (ret < 0)
            {
                return ret;
            }

            tdo->tdo_refs++;
        }

        *parent = tdo;
    }

    if (object)
    {
        if (to != NULL)
        {
            /* Get exclusive access to the object and increment the reference
             * count on the object.
             */

            ret = shmfs_lock_object(to);
            if (ret < 0)
            {
                return ret;
            }

            to->to_refs++;
        }

        *object = to;
    }

    return 0;
}

/****************************************************************************
 * Name: shmfs_find_file
 ****************************************************************************/

static int shmfs_find_file(struct shmfs_s *fs, const char *relpath, struct shmfs_file_s **tfo,
                           struct shmfs_directory_s **parent)
{
    struct shmfs_object_s *to;
    size_t len;
    int ret;

    len = strlen(relpath);
    if (len == 0)
    {
        return -EINVAL;
    }
    else if (relpath[len - 1] == '/')
    {
        return -EISDIR;
    }

    /* Find the object at this path.  If successful, shmfs_find_object() will
     * lock both the object and the parent directory and will increment the
     * reference count on both.
     */

    ret = shmfs_find_object(fs, relpath, len, &to, parent);
    if (ret >= 0)
    {
        /* We found it... but is it a regular file? */

        if (to->to_type != SHMFS_REGULAR)
        {
            /* No... unlock the object and its parent and return an error */

            shmfs_release_lockedobject(to);

            if (parent)
            {
                struct shmfs_directory_s *tdo = *parent;

                tdo->tdo_refs--;
                shmfs_unlock_directory(tdo);
            }

            ret = -EISDIR;
        }

        /* Return the verified file object */

        *tfo = (struct shmfs_file_s *)to;
    }

    return ret;
}

/****************************************************************************
 * Name: shmfs_find_directory
 ****************************************************************************/

static int shmfs_find_directory(struct shmfs_s *fs, const char *relpath, size_t len,
                                struct shmfs_directory_s **tdo, struct shmfs_directory_s **parent)
{
    struct shmfs_object_s *to;
    int ret;

    /* Find the object at this path */

    ret = shmfs_find_object(fs, relpath, len, &to, parent);
    if (ret >= 0)
    {
        /* We found it... but is it a regular file? */

        if (to->to_type != SHMFS_DIRECTORY)
        {
            /* No... unlock the object and its parent and return an error */

            shmfs_release_lockedobject(to);

            if (parent)
            {
                struct shmfs_directory_s *tmptdo = *parent;

                tmptdo->tdo_refs--;
                shmfs_unlock_directory(tmptdo);
            }

            ret = -ENOTDIR;
        }

        /* Return the verified file object */

        *tdo = (struct shmfs_directory_s *)to;
    }

    return ret;
}

/****************************************************************************
 * Name: shmfs_getpath
 ****************************************************************************/

static int shmfs_getpath(struct shmfs_object_s *to, char *path, size_t len)
{
    struct shmfs_dirent_s *tde = NULL;
    struct shmfs_directory_s *tdo;
    uint16_t i;

    if (to->to_parent != NULL)
    {
        int ret = shmfs_getpath((struct shmfs_object_s *)to->to_parent, path, len);
        if (ret < 0)
        {
            return ret;
        }

        tdo = to->to_parent;

        for (i = 0; i < tdo->tdo_nentries; i++)
        {
            tde = &tdo->tdo_entry[i];
            if (to == tde->tde_object)
            {
                break;
            }
        }

        if (i == tdo->tdo_nentries)
        {
            return -ENOENT;
        }

        strlcat(path, tde->tde_name, len);
        if (to->to_type == SHMFS_DIRECTORY)
        {
            strlcat(path, "/", len);
        }
    }

    return 0;
}

/****************************************************************************
 * Name: shmfs_statfs_callout
 ****************************************************************************/

static int shmfs_statfs_callout(struct shmfs_directory_s *tdo, unsigned int index, void *arg)
{
    struct shmfs_object_s *to;
    struct shmfs_statfs_s *tmpbuf;

    assert(tdo != NULL && arg != NULL && index < tdo->tdo_nentries);

    to = tdo->tdo_entry[index].tde_object;
    tmpbuf = (struct shmfs_statfs_s *)arg;

    assert(to != NULL);

    /* Accumulate statistics.  Save the total memory allocated
     * for this object.
     */

    tmpbuf->tsf_alloc += to->to_alloc + strlen(tdo->tdo_entry[index].tde_name) + 1;

    /* Is this directory entry a file object? */

    if (to->to_type == SHMFS_REGULAR)
    {
        struct shmfs_file_s *tmptfo;

        /* It is a file object.  Increment the number of files and update the
         * amount of memory in use.
         */

        tmptfo = (struct shmfs_file_s *)to;
        tmpbuf->tsf_alloc += sizeof(struct shmfs_file_s);
        tmpbuf->tsf_avail += to->to_alloc - tmptfo->tfo_size;
        tmpbuf->tsf_files++;
    }
    else /* if (to->to_type == SHMFS_DIRECTORY) */
    {
        struct shmfs_directory_s *tmptdo;
        size_t avail;

        /* It is a directory object.  Update the amount of memory in use
         * for the directory and estimate the number of free directory nodes.
         */

        tmptdo = (struct shmfs_directory_s *)to;
        avail = tmptdo->tdo_alloc - SIZEOF_SHMFS_DIRECTORY(tmptdo->tdo_nentries);

        tmpbuf->tsf_alloc += sizeof(struct shmfs_directory_s);
        tmpbuf->tsf_avail += avail;
        tmpbuf->tsf_ffree += avail / sizeof(struct shmfs_dirent_s);
    }

    return SHMFS_CONTINUE;
}

/****************************************************************************
 * Name: shmfs_free_callout
 ****************************************************************************/

static int shmfs_free_callout(struct shmfs_directory_s *tdo, unsigned int index, void *arg)
{
    struct shmfs_dirent_s *tde;
    struct shmfs_object_s *to;
    struct shmfs_file_s *tfo;
    unsigned int last;

    /* Free the object name */

    if (tdo->tdo_entry[index].tde_name != NULL)
    {
        free(tdo->tdo_entry[index].tde_name);
    }

    /* Remove by replacing this entry with the final directory entry */

    tde = &tdo->tdo_entry[index];
    to = tde->tde_object;
    last = tdo->tdo_nentries - 1;

    if (index != last)
    {
        /* Move the directory entry */

        *tde = tdo->tdo_entry[last];
    }

    /* And decrement the count of directory entries */

    tdo->tdo_nentries = last;

    /* Is this directory entry a file object? */

    if (to->to_type == SHMFS_REGULAR)
    {
        tfo = (struct shmfs_file_s *)to;

        /* Are there references to the file? */

        if (tfo->tfo_refs > 0)
        {
            /* Yes.. We cannot delete the file now. Just mark it as unlinked. */

            tfo->tfo_flags |= TFO_FLAG_UNLINKED;
            return SHMFS_UNLINKED;
        }

        free(tfo->tfo_data);
    }
    else /* if (to->to_type == SHMFS_DIRECTORY) */
    {
        tdo = (struct shmfs_directory_s *)to;

        free(tdo->tdo_entry);
    }

    /* Free the object now */

    TTOS_DeleteMutex(to->to_lock);
    free(to);
    return SHMFS_DELETED;
}

/****************************************************************************
 * Name: shmfs_foreach
 ****************************************************************************/

static int shmfs_foreach(struct shmfs_directory_s *tdo, shmfs_foreach_t callout, void *arg)
{
    struct shmfs_object_s *to;
    unsigned int index;
    int ret;

    /* Visit each directory entry */

    for (index = 0; index < tdo->tdo_nentries;)
    {
        /* Lock the object and take a reference */

        to = tdo->tdo_entry[index].tde_object;
        ret = shmfs_lock_object(to);
        if (ret < 0)
        {
            return ret;
        }

        to->to_refs++;

        /* Is the next entry a directory? */

        if (to->to_type == SHMFS_DIRECTORY)
        {
            struct shmfs_directory_s *next = (struct shmfs_directory_s *)to;

            /* Yes.. traverse its children first in the case the final
             * action will be to delete the directory.
             */

            ret = shmfs_foreach(next, callout, arg);
            if (ret < 0)
            {
                return -ECANCELED;
            }
        }

        /* Perform the callout */

        ret = callout(tdo, index, arg);
        switch (ret)
        {
        case SHMFS_CONTINUE: /* Continue enumeration */

            /* Release the object and index to the next entry */

            shmfs_release_lockedobject(to);
            index++;
            break;

        case SHMFS_HALT: /* Stop enumeration */

            /* Release the object and cancel the traversal */

            shmfs_release_lockedobject(to);
            return -ECANCELED;

        case SHMFS_UNLINKED: /* Only the directory entry was deleted */

            /* Release the object and continue with the same index */

            shmfs_release_lockedobject(to);

        case SHMFS_DELETED: /* Object and directory entry deleted */
            break;          /* Continue with the same index */
        }
    }

    return 0;
}

/****************************************************************************
 * Name: shmfs_open
 ****************************************************************************/

static int shmfs_open(struct file *filep, const char *relpath, int oflags, mode_t mode)
{
    struct inode *inode;
    struct shmfs_s *fs;
    struct shmfs_file_s *tfo;
    off_t offset;
    int ret;

    KLOG_D("filep: %p", filep);
    assert(filep->f_priv == NULL);

    /* Get the mountpoint inode reference from the file structure and the
     * mountpoint private data from the inode structure
     */

    inode = filep->f_inode;
    fs = inode->i_private;

    assert(fs != NULL && fs->tfs_root.tde_object != NULL);

    /* Get exclusive access to the file system */

    ret = shmfs_lock(fs);
    if (ret < 0)
    {
        return ret;
    }

    /* Skip over any leading directory separators (shouldn't be any) */

    for (; *relpath == '/'; relpath++)
        ;

    /* Find the file object associated with this relative path.
     * If successful, this action will lock both the parent directory and
     * the file object, adding one to the reference count of both.
     * In the event that -ENOENT, there will still be a reference and
     * lock on the returned directory.
     */

    ret = shmfs_find_file(fs, relpath, &tfo, NULL);
    if (ret >= 0)
    {
        /* The file exists.  We hold the lock and one reference count
         * on the file object.
         *
         * It would be an error if we are asked to create it exclusively
         */

        if ((oflags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL))
        {
            /* Already exists -- can't create it exclusively */

            ret = -EEXIST;
            goto errout_with_filelock;
        }

        /* Check if the caller has sufficient privileges to open the file.
         * REVISIT: No file protection implemented
         */

        /* If O_TRUNC is specified and the file is opened for writing,
         * then truncate the file.  This operation requires that the file is
         * writeable, but we have already checked that. O_TRUNC without write
         * access is ignored.
         */

        if ((oflags & (O_TRUNC | O_WRONLY)) == (O_TRUNC | O_WRONLY))
        {
            /* Truncate the file to zero length (if it is not already
             * zero length)
             */

            if (tfo->tfo_size > 0)
            {
                ret = shmfs_realloc_file(tfo, 0);
                if (ret < 0)
                {
                    goto errout_with_filelock;
                }
            }
        }
    }

    /* ENOENT would be returned by shmfs_find_file() if the full directory
     * path was found, but the file was not found in the final directory.
     */

    else if (ret == -ENOENT)
    {
        /* The file does not exist.  Were we asked to create it? */

        if ((oflags & O_CREAT) == 0)
        {
            /* No.. then we fail with -ENOENT */

            ret = -ENOENT;
            goto errout_with_fslock;
        }

        /* Yes.. create the file object.  There will be a reference and a lock
         * on the new file object.
         */

        ret = shmfs_create_file(fs, relpath, &tfo, NULL);
        if (ret < 0)
        {
            goto errout_with_fslock;
        }
    }

    /* Some other error occurred */

    else
    {
        goto errout_with_fslock;
    }

    /* Save the struct shmfs_file_s instance as the file private data */

    filep->f_priv = tfo;

    /* In write/append mode, we need to set the file pointer to the end of the
     * file.
     */

    offset = 0;

    filep->f_pos = offset;

    /* Unlock the file file object, but retain the reference count */

    KLOG_D("%s->%s tfo:0x%x ref:%d", __func__, relpath, tfo, tfo->tfo_refs);

    shmfs_unlock_file(tfo);
    shmfs_unlock(fs);
    return 0;

    /* Error exits */

errout_with_filelock:
    shmfs_release_lockedfile(tfo);

errout_with_fslock:
    shmfs_unlock(fs);
    return ret;
}

/****************************************************************************
 * Name: shmfs_close
 ****************************************************************************/

static int shmfs_close(struct file *filep)
{
    struct shmfs_file_s *tfo;
    int ret;

    KLOG_D("filep: %p", filep);
    assert(filep->f_priv != NULL);

    tfo = filep->f_priv;
    ret = shmfs_release_file(tfo);
    if (ret >= 0)
    {
        filep->f_priv = NULL;
    }

    return ret;
}

/****************************************************************************
 * Name: shmfs_read
 ****************************************************************************/

static ssize_t shmfs_read(struct file *filep, char *buffer, size_t buflen)
{
    struct shmfs_file_s *tfo;
    ssize_t nread;
    off_t startpos;
    off_t endpos;
    int ret;

    KLOG_D("filep: %p buffer: %p buflen: %lu", filep, buffer, (unsigned long)buflen);
    assert(filep->f_priv != NULL);

    /* Recover our private data from the struct file instance */

    tfo = filep->f_priv;

    /* Directly return when the f_pos bigger then tfo_size */

    if (filep->f_pos > tfo->tfo_size)
    {
        return 0;
    }

    /* Get exclusive access to the file */

    ret = shmfs_lock_file(tfo);
    if (ret < 0)
    {
        return ret;
    }

    /* Handle attempts to read beyond the end of the file. */

    startpos = filep->f_pos;
    nread = buflen;
    endpos = startpos + buflen;

    if (endpos > tfo->tfo_size)
    {
        endpos = tfo->tfo_size;
        nread = endpos - startpos;
    }

    /* Copy data from the memory object to the user buffer */

    if (tfo->tfo_data != NULL)
    {
        memcpy(buffer, &tfo->tfo_data[startpos], nread);
        filep->f_pos += nread;
    }
    else
    {
        assert(tfo->tfo_size == 0 && nread == 0);
    }

    /* Release the lock on the file */

    shmfs_unlock_file(tfo);
    return nread;
}

/****************************************************************************
 * Name: shmfs_write
 ****************************************************************************/

static ssize_t shmfs_write(struct file *filep, const char *buffer, size_t buflen)
{
    struct shmfs_file_s *tfo;
    ssize_t nwritten;
    off_t startpos;
    off_t endpos;
    int ret;

    KLOG_D("filep: %p buffer: %p buflen: %lu", filep, buffer, (unsigned long)buflen);
    assert(filep->f_priv != NULL);

    /* Recover our private data from the struct file instance */

    tfo = filep->f_priv;

    /* Get exclusive access to the file */

    ret = shmfs_lock_file(tfo);
    if (ret < 0)
    {
        return ret;
    }

    /* Handle attempts to write beyond the end of the file */

    startpos = filep->f_pos;
    nwritten = buflen;
    endpos = startpos + buflen;

    if (endpos > tfo->tfo_size)
    {
        /* Reallocate the file to handle the write past the end of the file. */

        ret = shmfs_realloc_file(tfo, (size_t)endpos);
        if (ret < 0)
        {
            goto errout_with_lock;
        }
    }

    /* Copy data from the memory object to the user buffer */

    if (tfo->tfo_data != NULL)
    {
        memcpy(&tfo->tfo_data[startpos], buffer, nwritten);
        filep->f_pos += nwritten;
    }
    else
    {
        assert(tfo->tfo_size == 0 && nwritten == 0);
    }

    /* Release the lock on the file */

    shmfs_unlock_file(tfo);
    return nwritten;

errout_with_lock:
    shmfs_unlock_file(tfo);
    return (ssize_t)ret;
}

/****************************************************************************
 * Name: shmfs_seek
 ****************************************************************************/

static off_t shmfs_seek(struct file *filep, off_t offset, int whence)
{
    struct shmfs_file_s *tfo;
    off_t position;

    KLOG_D("filep: %p", filep);
    assert(filep->f_priv != NULL);

    /* Recover our private data from the struct file instance */

    tfo = filep->f_priv;

    /* Map the offset according to the whence option */

    switch (whence)
    {
    case SEEK_SET: /* The offset is set to offset bytes. */
        position = offset;
        break;

    case SEEK_CUR: /* The offset is set to its current location plus
                    * offset bytes. */
        position = offset + filep->f_pos;
        break;

    case SEEK_END: /* The offset is set to the size of the file plus
                    * offset bytes. */
        position = offset + tfo->tfo_size;
        break;

    default:
        return -EINVAL;
    }

    /* Save the new file position */

    filep->f_pos = position;
    return position;
}

static int shmfs_unmap(struct mm_region *entry)
{
    struct shmfs_file_s *tfo = entry->priv.p;
    shmfs_release_file(tfo);
    return 0;
}

static void shmfs_dofork(struct mm_region *entry)
{
    struct shmfs_file_s *tfo = entry->priv.p;

    tfo->tfo_refs++;
}

static int shmfs_mmap(struct file *filep, struct mm_region *map)
{
    struct shmfs_file_s *tfo;
    int ret = 0;

    assert(filep->f_priv != NULL);

    /* Recover our private data from the struct file instance */

    tfo = filep->f_priv;

    assert(tfo != NULL);

    if (0 == tfo->tfo_size)
    {
        ret = shmfs_truncate(filep,
                             ALIGN_UP(map->region_page_count * PAGE_SIZE + map->offset, PAGE_SIZE));
    }

    map->priv.p = tfo;
    map->do_fork = shmfs_dofork;
    map->munmap = shmfs_unmap;
    map->physical_address = mm_kernel_v2p((virt_addr_t)tfo->tfo_data);

    shmfs_lock_file(tfo);
    tfo->tfo_refs++;
    shmfs_unlock_file(tfo);
    return ret;
}

/****************************************************************************
 * Name: shmfs_ioctl
 ****************************************************************************/

static int shmfs_ioctl(struct file *filep, int cmd, unsigned long arg)
{
    struct shmfs_file_s *tfo;
    int ret = -ENOTTY;

    /* Sanity checks */

    assert(filep->f_priv != NULL);

    /* Recover our private data from the struct file instance */

    tfo = filep->f_priv;

    /* Only one ioctl command is supported */

    if (cmd == FIOC_FILEPATH)
    {
        char *ptr = (char *)((uintptr_t)arg);
        ret = inode_getpath(filep->f_inode, ptr, PATH_MAX);
        if (ret < 0)
        {
            return ret;
        }

        ret = shmfs_getpath((struct shmfs_object_s *)tfo, ptr, PATH_MAX);
        if (ret < 0)
        {
            return ret;
        }
    }

    return ret;
}

/****************************************************************************
 * Name: shmfs_sync
 ****************************************************************************/

static int shmfs_sync(struct file *filep)
{
    return 0;
}

/****************************************************************************
 * Name: shmfs_dup
 ****************************************************************************/

static int shmfs_dup(const struct file *oldp, struct file *newp)
{
    struct shmfs_file_s *tfo;
    int ret;

    KLOG_D("Dup %p->%p", oldp, newp);
    assert(oldp->f_priv != NULL && oldp->f_inode != NULL && newp->f_priv == NULL &&
           newp->f_inode != NULL);

    /* Recover our private data from the struct file instance */

    tfo = oldp->f_priv;
    assert(tfo != NULL);

    /* Increment the reference count (atomically) */

    ret = shmfs_lock_file(tfo);
    if (ret >= 0)
    {
        tfo->tfo_refs++;
        shmfs_unlock_file(tfo);

        /* Save a copy of the file object as the dup'ed file.  This
         * simple implementation does not many any per-open data
         * structures so there is not really much to the dup operation.
         */

        newp->f_priv = tfo;
        ret = 0;
    }

    return ret;
}

/****************************************************************************
 * Name: shmfs_fstat
 *
 * Description:
 *   Obtain information about an open file associated with the file
 *   descriptor 'fd', and will write it to the area pointed to by 'buf'.
 *
 ****************************************************************************/

static int shmfs_fstat(const struct file *filep, struct stat *buf)
{
    struct shmfs_file_s *tfo;
    int ret;

    KLOG_D("Fstat %p", buf);
    assert(buf != NULL);

    /* Recover our private data from the struct file instance */

    assert(filep->f_priv != NULL);
    tfo = filep->f_priv;

    /* Get exclusive access to the file */

    ret = shmfs_lock_file(tfo);
    if (ret < 0)
    {
        return ret;
    }

    /* Return information about the file in the stat buffer. */

    shmfs_stat_common((struct shmfs_object_s *)tfo, buf);

    buf->st_ino = tfo->tfo_st_ino;
    /* Release the lock on the file and return success. */

    shmfs_unlock_file(tfo);
    return 0;
}

/****************************************************************************
 * Name: shmfs_truncate
 ****************************************************************************/

static int shmfs_truncate(struct file *filep, off_t length)
{
    struct shmfs_file_s *tfo;
    size_t oldsize;
    int ret;

    KLOG_D("filep: %p length: %ld", filep, (long)length);
    assert(length >= 0);

    /* Recover our private data from the struct file instance */

    tfo = filep->f_priv;

    /* Get exclusive access to the file */

    ret = shmfs_lock_file(tfo);
    if (ret < 0)
    {
        return ret;
    }

    /* Get the old size of the file.  Do nothing if the file size is not
     * changing.
     */

    oldsize = tfo->tfo_size;
    if (oldsize != length)
    {
        /* The size is changing.. up or down.  Reallocate the file memory. */

        ret = shmfs_realloc_file(tfo, (size_t)length);
        if (ret < 0)
        {
            goto errout_with_lock;
        }

        /* If the size has increased, then we need to zero the newly added
         * memory.
         */

        if (length > oldsize)
        {
            memset(&tfo->tfo_data[oldsize], 0, length - oldsize);
        }

        ret = 0;
    }

    /* Release the lock on the file */

errout_with_lock:
    shmfs_unlock_file(tfo);
    return ret;
}

/****************************************************************************
 * Name: shmfs_opendir
 ****************************************************************************/

static int shmfs_opendir(struct inode *mountpt, const char *relpath, struct fs_dirent_s **dir)
{
    struct shmfs_s *fs;
    struct shmfs_dir_s *tdir;
    struct shmfs_directory_s *tdo;
    int ret;

    KLOG_D("mountpt: %p relpath: %s dir: %p", mountpt, relpath, dir);
    assert(mountpt != NULL && relpath != NULL && dir != NULL);

    /* Get the mountpoint private data from the inode structure */

    fs = mountpt->i_private;
    assert(fs != NULL && fs->tfs_root.tde_object != NULL);

    tdir = zalloc(sizeof(*tdir));
    if (tdir == NULL)
    {
        return -ENOMEM;
    }

    /* Get exclusive access to the file system */

    ret = shmfs_lock(fs);
    if (ret < 0)
    {
        free(tdir);
        return ret;
    }

    /* Skip over any leading directory separators (shouldn't be any) */

    for (; *relpath == '/'; relpath++)
        ;

    /* Find the directory object associated with this relative path.
     * If successful, this action will lock both the parent directory and
     * the file object, adding one to the reference count of both.
     * In the event that -ENOENT, there will still be a reference and
     * lock on the returned directory.
     */

    ret = shmfs_find_directory(fs, relpath, strlen(relpath), &tdo, NULL);
    if (ret >= 0)
    {
        tdir->tf_tdo = tdo;
        tdir->tf_index = tdo->tdo_nentries;

        shmfs_unlock_directory(tdo);
    }

    /* Release the lock on the file system and return the result */

    shmfs_unlock(fs);
    *dir = &tdir->tf_base;
    return ret;
}

/****************************************************************************
 * Name: shmfs_closedir
 ****************************************************************************/

static int shmfs_closedir(struct inode *mountpt, struct fs_dirent_s *dir)
{
    struct shmfs_directory_s *tdo;

    KLOG_D("mountpt: %p dir: %p", mountpt, dir);
    assert(mountpt != NULL && dir != NULL);

    /* Get the directory structure from the dir argument */

    tdo = ((struct shmfs_dir_s *)dir)->tf_tdo;
    assert(tdo != NULL);

    /* Decrement the reference count on the directory object */

    shmfs_lock_directory(tdo);
    tdo->tdo_refs--;
    shmfs_unlock_directory(tdo);
    free(dir);
    return 0;
}

/****************************************************************************
 * Name: shmfs_readdir
 ****************************************************************************/

static int shmfs_readdir(struct inode *mountpt, struct fs_dirent_s *dir, struct dirent *entry)
{
    struct shmfs_directory_s *tdo;
    struct shmfs_dir_s *tdir;
    unsigned int index;
    int ret;

    KLOG_D("mountpt: %p dir: %p", mountpt, dir);
    assert(mountpt != NULL && dir != NULL);

    /* Get the directory structure from the dir argument and lock it */

    tdir = (struct shmfs_dir_s *)dir;
    tdo = tdir->tf_tdo;
    assert(tdo != NULL);

    shmfs_lock_directory(tdo);

    /* Have we reached the end of the directory? */

    index = tdir->tf_index;
    if (index-- == 0)
    {
        /* We signal the end of the directory by returning the special error:
         * -ENOENT
         */

        KLOG_D("End of directory");
        ret = -ENOENT;
    }
    else
    {
        struct shmfs_dirent_s *tde;
        struct shmfs_object_s *to;

        /* Does this entry refer to a file or a directory object? */

        tde = &tdo->tdo_entry[index];
        to = tde->tde_object;
        assert(to != NULL);

        if (to->to_type == SHMFS_DIRECTORY)
        {
            /* A directory */

            entry->d_type = DTYPE_DIRECTORY;
        }
        else /* to->to_type == SHMFS_REGULAR) */
        {
            /* A regular file */

            entry->d_type = DTYPE_FILE;
        }

        /* Copy the entry name */

        strlcpy(entry->d_name, tde->tde_name, sizeof(entry->d_name));

        /* Save the index for next time */

        tdir->tf_index = index;
        ret = 0;
    }

    shmfs_unlock_directory(tdo);
    return ret;
}

/****************************************************************************
 * Name: shmfs_rewinddir
 ****************************************************************************/

static int shmfs_rewinddir(struct inode *mountpt, struct fs_dirent_s *dir)
{
    struct shmfs_directory_s *tdo;
    struct shmfs_dir_s *tdir;

    KLOG_D("mountpt: %p dir: %p", mountpt, dir);
    assert(mountpt != NULL && dir != NULL);

    /* Get the directory structure from the dir argument and lock it */

    tdir = (struct shmfs_dir_s *)dir;
    tdo = tdir->tf_tdo;
    assert(tdo != NULL);

    /* Set the readdir index pass the end */

    tdir->tf_index = tdo->tdo_nentries;
    return 0;
}

/****************************************************************************
 * Name: shmfs_bind
 ****************************************************************************/

static int shmfs_bind(struct inode *blkdriver, const void *data, void **handle)
{
    struct shmfs_directory_s *tdo;
    struct shmfs_s *fs;

    KLOG_D("blkdriver: %p data: %p handle: %p", blkdriver, data, handle);
    assert(blkdriver == NULL && handle != NULL);

    /* Create an instance of the shmfs file system */

    fs = zalloc(sizeof(struct shmfs_s));
    if (fs == NULL)
    {
        return -ENOMEM;
    }

    /* Create a root file system.  This is like a single directory entry in
     * the file system structure.
     */

    tdo = shmfs_alloc_directory(NULL);
    if (tdo == NULL)
    {
        free(fs);
        return -ENOMEM;
    }

    fs->tfs_root.tde_object = (struct shmfs_object_s *)tdo;
    fs->tfs_root.tde_name = "";

    /* Initialize the file system state */

    TTOS_CreateMutex(1, 0, &fs->tfs_lock);

    /* Return the new file system handle */

    *handle = (void *)fs;
    return 0;
}

/****************************************************************************
 * Name: shmfs_unbind
 ****************************************************************************/

static int shmfs_unbind(void *handle, struct inode **blkdriver, unsigned int flags)
{
    struct shmfs_s *fs = (struct shmfs_s *)handle;
    struct shmfs_directory_s *tdo;
    int ret;

    KLOG_D("handle: %p blkdriver: %p flags: %02x", handle, blkdriver, flags);
    assert(fs != NULL && fs->tfs_root.tde_object != NULL);

    /* Lock the file system */

    ret = shmfs_lock(fs);
    if (ret < 0)
    {
        return ret;
    }

    /* Traverse all directory entries (recursively), freeing all resources. */

    tdo = (struct shmfs_directory_s *)fs->tfs_root.tde_object;
    ret = shmfs_foreach(tdo, shmfs_free_callout, NULL);

    /* Now we can destroy the root file system and the file system itself. */

    if (tdo)
    {
        TTOS_DeleteMutex(tdo->tdo_lock);
        if (tdo->tdo_entry)
        {
            free(tdo->tdo_entry);
        }
        free(tdo);
    }

    shmfs_unlock(fs);
    TTOS_DeleteMutex(fs->tfs_lock);
    free(fs);
    return ret;
}

/****************************************************************************
 * Name: shmfs_statfs
 ****************************************************************************/

static int shmfs_statfs(struct inode *mountpt, struct statfs *buf)
{
    struct shmfs_s *fs;
    struct shmfs_directory_s *tdo;
    struct shmfs_statfs_s tmpbuf;
    size_t avail;
    off_t blkalloc;
    off_t blkavail;
    int ret;

    KLOG_D("mountpt: %p buf: %p", mountpt, buf);
    assert(mountpt != NULL && buf != NULL);

    /* Get the file system structure from the inode reference. */

    fs = mountpt->i_private;
    assert(fs != NULL && fs->tfs_root.tde_object != NULL);

    /* Get exclusive access to the file system */

    ret = shmfs_lock(fs);
    if (ret < 0)
    {
        return ret;
    }

    /* Set up the memory use for the file system and root directory object */

    tdo = (struct shmfs_directory_s *)fs->tfs_root.tde_object;
    avail = tdo->tdo_alloc - SIZEOF_SHMFS_DIRECTORY(tdo->tdo_nentries);

    tmpbuf.tsf_alloc = sizeof(struct shmfs_s) + sizeof(struct shmfs_directory_s) + tdo->tdo_alloc;
    tmpbuf.tsf_avail = avail;
    tmpbuf.tsf_files = 0;
    tmpbuf.tsf_ffree = avail / sizeof(struct shmfs_dirent_s);

    /* Traverse the file system to accurmulate statistics */

    ret = shmfs_foreach(tdo, shmfs_statfs_callout, (void *)&tmpbuf);
    if (ret < 0)
    {
        return -ECANCELED;
    }

    /* Return something for the file system description */

    blkalloc = (tmpbuf.tsf_alloc + CONFIG_FS_SHMFS_BLOCKSIZE - 1) / CONFIG_FS_SHMFS_BLOCKSIZE;
    blkavail = (tmpbuf.tsf_avail + CONFIG_FS_SHMFS_BLOCKSIZE - 1) / CONFIG_FS_SHMFS_BLOCKSIZE;

    buf->f_type = SHMFS_MAGIC;
    buf->f_namelen = NAME_MAX;
    buf->f_bsize = CONFIG_FS_SHMFS_BLOCKSIZE;
    buf->f_blocks = blkalloc;
    buf->f_bfree = blkavail;
    buf->f_bavail = blkavail;
    buf->f_files = tmpbuf.tsf_files;
    buf->f_ffree = tmpbuf.tsf_ffree;

    /* Release the lock on the file system */

    shmfs_unlock(fs);
    return 0;
}

/****************************************************************************
 * Name: shmfs_unlink
 ****************************************************************************/

static int shmfs_unlink(struct inode *mountpt, const char *relpath)
{
    struct shmfs_s *fs;
    struct shmfs_directory_s *tdo;
    struct shmfs_file_s *tfo = NULL;
    const char *name;
    int ret;

    KLOG_D("mountpt: %p relpath: %s", mountpt, relpath);
    assert(mountpt != NULL && relpath != NULL);

    /* Get the file system structure from the inode reference. */

    fs = mountpt->i_private;
    assert(fs != NULL && fs->tfs_root.tde_object != NULL);

    /* Get exclusive access to the file system */

    ret = shmfs_lock(fs);
    if (ret < 0)
    {
        return ret;
    }

    /* Find the file object and parent directory associated with this relative
     * path.  If successful, shmfs_find_file will lock both the file object
     * and the parent directory and take one reference count on each.
     */

    ret = shmfs_find_file(fs, relpath, &tfo, &tdo);
    if (ret < 0)
    {
        goto errout_with_lock;
    }

    assert(tfo != NULL);

    /* Get the file name from the relative path */

    name = strrchr(relpath, '/');
    if (name != NULL)
    {
        /* Skip over the file '/' character */

        name++;
    }
    else
    {
        /* The name must lie in the root directory */

        name = relpath;
    }

    /* Remove the file from parent directory */

    ret = shmfs_remove_dirent(tdo, name);
    if (ret < 0)
    {
        goto errout_with_objects;
    }

    /* If the reference count is not one, then just mark the file as
     * unlinked
     */

    if (tfo->tfo_refs > 1)
    {
        /* Make the file object as unlinked */

        tfo->tfo_flags |= TFO_FLAG_UNLINKED;

        /* Release the reference count on the file object */

        tfo->tfo_refs--;
        shmfs_unlock_file(tfo);
    }

    /* Otherwise we can free the object now */

    else
    {
        TTOS_ReleaseMutex(tfo->tfo_lock);
        TTOS_DeleteMutex(tfo->tfo_lock);
        free(tfo->tfo_data);
        free(tfo);
    }

    /* Release the reference and lock on the parent directory */

    tdo->tdo_refs--;
    shmfs_unlock_directory(tdo);
    shmfs_unlock(fs);

    return 0;

errout_with_objects:
    shmfs_release_lockedfile(tfo);

    tdo->tdo_refs--;
    shmfs_unlock_directory(tdo);

errout_with_lock:
    shmfs_unlock(fs);
    return ret;
}

/****************************************************************************
 * Name: shmfs_mkdir
 ****************************************************************************/

static int shmfs_mkdir(struct inode *mountpt, const char *relpath, mode_t mode)
{
    struct shmfs_s *fs;
    int ret;

    KLOG_D("mountpt: %p relpath: %s mode: %04x", mountpt, relpath, mode);
    assert(mountpt != NULL && relpath != NULL);

    /* Get the file system structure from the inode reference. */

    fs = mountpt->i_private;
    assert(fs != NULL && fs->tfs_root.tde_object != NULL);

    /* Get exclusive access to the file system */

    ret = shmfs_lock(fs);
    if (ret < 0)
    {
        return ret;
    }

    /* Create the directory. */

    ret = shmfs_create_directory(fs, relpath, NULL);
    shmfs_unlock(fs);
    return ret;
}

/****************************************************************************
 * Name: shmfs_rmdir
 ****************************************************************************/

static int shmfs_rmdir(struct inode *mountpt, const char *relpath)
{
    struct shmfs_s *fs;
    struct shmfs_directory_s *parent;
    struct shmfs_directory_s *tdo;
    const char *name;
    int ret;

    KLOG_D("mountpt: %p relpath: %s", mountpt, relpath);
    assert(mountpt != NULL && relpath != NULL);

    /* Get the file system structure from the inode reference. */

    fs = mountpt->i_private;
    assert(fs != NULL && fs->tfs_root.tde_object != NULL);

    /* Get exclusive access to the file system */

    ret = shmfs_lock(fs);
    if (ret < 0)
    {
        return ret;
    }

    /* Find the directory object and parent directory associated with this
     * relative path.  If successful, shmfs_find_file will lock both the
     * directory object and the parent directory and take one reference count
     * on each.
     */

    ret = shmfs_find_directory(fs, relpath, strlen(relpath), &tdo, &parent);
    if (ret < 0)
    {
        goto errout_with_lock;
    }

    /* Is the directory empty?  We cannot remove directories that still
     * contain references to file system objects.  No can we remove the
     * directory if there are outstanding references on it (other than
     * our reference).
     */

    if (tdo->tdo_nentries > 0 || tdo->tdo_refs > 1)
    {
        ret = -EBUSY;
        goto errout_with_objects;
    }

    /* Get the directory name from the relative path */

    name = strrchr(relpath, '/');
    if (name && name[1] == '\0')
    {
        /* Ignore the tail '/' */

        name = memrchr(relpath, '/', name - relpath);
    }

    if (name != NULL)
    {
        /* Skip over the fidirectoryle '/' character */

        name++;
    }
    else
    {
        /* The name must lie in the root directory */

        name = relpath;
    }

    /* Remove the directory from parent directory */

    ret = shmfs_remove_dirent(parent, name);
    if (ret < 0)
    {
        goto errout_with_objects;
    }

    /* Free the directory object */

    TTOS_DeleteMutex(tdo->tdo_lock);
    free(tdo->tdo_entry);
    free(tdo);

    /* Release the reference and lock on the parent directory */

    parent->tdo_refs--;
    shmfs_unlock_directory(parent);
    shmfs_unlock(fs);

    return 0;

errout_with_objects:
    tdo->tdo_refs--;
    shmfs_unlock_directory(tdo);

    parent->tdo_refs--;
    shmfs_unlock_directory(parent);

errout_with_lock:
    shmfs_unlock(fs);
    return ret;
}

/****************************************************************************
 * Name: shmfs_rename
 ****************************************************************************/

static int shmfs_rename(struct inode *mountpt, const char *oldrelpath, const char *newrelpath)
{
    struct shmfs_directory_s *oldparent;
    struct shmfs_directory_s *newparent;
    struct shmfs_object_s *to;
    struct shmfs_s *fs;
    const char *oldname;
    const char *newname;
    int ret;

    KLOG_D("mountpt: %p oldrelpath: %s newrelpath: %s", mountpt, oldrelpath, newrelpath);
    assert(mountpt != NULL && oldrelpath != NULL && newrelpath != NULL);

    /* Get the file system structure from the inode reference. */

    fs = mountpt->i_private;
    assert(fs != NULL && fs->tfs_root.tde_object != NULL);

    /* Get exclusive access to the file system */

    ret = shmfs_lock(fs);
    if (ret < 0)
    {
        return ret;
    }

    /* Separate the new path into the new file name and the path to the new
     * parent directory.
     */

    newname = strrchr(newrelpath, '/');
    if (newname && newname[1] == '\0')
    {
        /* Ignore the tail '/' */

        newname = memrchr(newrelpath, '/', newname - newrelpath);
    }

    if (newname == NULL)
    {
        /* No subdirectories... use the root directory */

        newname = newrelpath;
        newparent = (struct shmfs_directory_s *)fs->tfs_root.tde_object;

        shmfs_lock_directory(newparent);
        newparent->tdo_refs++;
    }
    else
    {
        /* Locate the parent directory that should contain this name.
         * On success, shmfs_find_directory() will lockthe parent
         * directory and increment the reference count.
         */

        ret = shmfs_find_directory(fs, newrelpath, newname - newrelpath, &newparent, NULL);
        if (ret < 0)
        {
            goto errout_with_lock;
        }

        /* Skip the '/' path separator */

        newname++;
    }

    /* Verify that no object of this name already exists in the destination
     * directory.
     */

    ret = shmfs_find_dirent(newparent, newname, strlen(newname));
    if (ret != -ENOENT)
    {
        /* Something with this name already exists in the directory.
         * OR perhaps some fatal error occurred.
         */

        if (ret >= 0)
        {
            ret = -EEXIST;
        }

        goto errout_with_newparent;
    }

    /* Find the old object at oldpath.  If successful, shmfs_find_object()
     * will lock both the object and the parent directory and will increment
     * the reference count on both.
     */

    ret = shmfs_find_object(fs, oldrelpath, strlen(oldrelpath), &to, &oldparent);
    if (ret < 0)
    {
        goto errout_with_newparent;
    }

    /* Get the old file name from the relative path */

    oldname = strrchr(oldrelpath, '/');
    if (oldname && oldname[1] == '\0')
    {
        /* Ignore the tail '/' */

        oldname = memrchr(oldrelpath, '/', oldname - oldrelpath);
    }

    if (oldname != NULL)
    {
        /* Skip over the file '/' character */

        oldname++;
    }
    else
    {
        /* The name must lie in the root directory */

        oldname = oldrelpath;
    }

    /* Remove the entry from the parent directory */

    ret = shmfs_remove_dirent(oldparent, oldname);
    if (ret < 0)
    {
        goto errout_with_oldparent;
    }

    /* Add an entry to the new parent directory. */

    ret = shmfs_add_dirent(newparent, to, newname);

errout_with_oldparent:
    oldparent->tdo_refs--;
    shmfs_unlock_directory(oldparent);

    shmfs_release_lockedobject(to);

errout_with_newparent:
    newparent->tdo_refs--;
    shmfs_unlock_directory(newparent);

errout_with_lock:
    shmfs_unlock(fs);
    return ret;
}

/****************************************************************************
 * Name: shmfs_stat_common
 ****************************************************************************/

static void shmfs_stat_common(struct shmfs_object_s *to, struct stat *buf)
{
    size_t objsize;

    /* Is the shmfs object a regular file? */

    memset(buf, 0, sizeof(struct stat));

    if (to->to_type == SHMFS_REGULAR)
    {
        struct shmfs_file_s *tfo = (struct shmfs_file_s *)to;

        /* -rwxrwxrwx */

        buf->st_mode = S_IRWXO | S_IRWXG | S_IRWXU | S_IFREG;

        /* Get the size of the object */

        objsize = tfo->tfo_size;
    }
    else /* if (to->to_type == SHMFS_DIRECTORY) */
    {
        struct shmfs_directory_s *tdo = (struct shmfs_directory_s *)to;

        /* drwxrwxrwx */

        buf->st_mode = S_IRWXO | S_IRWXG | S_IRWXU | S_IFDIR;

        /* Get the size of the object */

        objsize = SIZEOF_SHMFS_DIRECTORY(tdo->tdo_nentries);
    }

    /* Fake the rest of the information */

    buf->st_size = objsize;
    buf->st_blksize = CONFIG_FS_SHMFS_BLOCKSIZE;
    buf->st_blocks = (objsize + CONFIG_FS_SHMFS_BLOCKSIZE - 1) / CONFIG_FS_SHMFS_BLOCKSIZE;
}

/****************************************************************************
 * Name: shmfs_stat
 ****************************************************************************/

static int shmfs_stat(struct inode *mountpt, const char *relpath, struct stat *buf)
{
    struct shmfs_s *fs;
    struct shmfs_object_s *to;
    int ret;

    KLOG_D("mountpt=%p relpath=%s buf=%p", mountpt, relpath, buf);
    assert(mountpt != NULL && relpath != NULL && buf != NULL);

    /* Get the file system structure from the inode reference. */

    fs = mountpt->i_private;
    assert(fs != NULL && fs->tfs_root.tde_object != NULL);

    /* Get exclusive access to the file system */

    ret = shmfs_lock(fs);
    if (ret < 0)
    {
        return ret;
    }

    /* Find the shmfs object at the relpath.  If successful,
     * shmfs_find_object() will lock the object and increment the
     * reference count on the object.
     */

    ret = shmfs_find_object(fs, relpath, strlen(relpath), &to, NULL);
    if (ret < 0)
    {
        goto errout_with_fslock;
    }

    /* We found it... Return information about the file object in the stat
     * buffer.
     */

    assert(to != NULL);
    shmfs_stat_common(to, buf);

    /* 处理inode号获取失败情况 */
    ret = path_to_st_ino(mountpt, relpath, &buf->st_ino, to->to_type);
    if (0 != ret)
    {
        goto errout_with_locked_obj;
    }

    ret = 0;

errout_with_locked_obj:
    /* Unlock the object */

    shmfs_release_lockedobject(to);

errout_with_fslock:
    shmfs_unlock(fs);
    return ret;
}

static int shmfs_link(struct inode *mountpt, const char *target, const char *link_relpath)
{
    struct shmfs_s *fs;
    struct shmfs_directory_s *target_tdo;
    struct shmfs_file_s *target_tfo = NULL;
    struct shmfs_file_s *link_tfo = NULL;
    int ret;

    KLOG_D("mountpt: %p relpath: %s", mountpt, link_relpath);
    assert(mountpt != NULL && link_relpath != NULL);

    /* Get the file system structure from the inode reference. */

    fs = mountpt->i_private;
    assert(fs != NULL && fs->tfs_root.tde_object != NULL);

    /* Get exclusive access to the file system */

    ret = shmfs_lock(fs);
    if (ret < 0)
    {
        return ret;
    }

    int len = strlen("/dev/shm/");
    target += len;

    ret = shmfs_find_file(fs, target, &target_tfo, &target_tdo);
    if (ret < 0)
    {
        shmfs_unlock(fs);
        return ret;
    }

    ret = shmfs_create_file(fs, link_relpath, &link_tfo, target_tfo);
    if (!ret)
    {
        target_tfo->tfo_refs++;
        shmfs_unlock_file(target_tfo);
    }

    shmfs_unlock_directory(target_tdo);
    shmfs_unlock(fs);

    return ret;
}

static int shmfs_init(void)
{
    int ret = vfs_mount(NULL, "/dev/shm", "shmfs", 0, NULL);

    if (ret < 0)
    {
        KLOG_E("ERROR: Failed to mount shmfs at %s: %d\n", CONFIG_LIBC_TMPDIR, ret);
    }

    TTOS_CreateMutex(1, 0, &st_ino_lock);

    return ret;
}
INIT_EXPORT_SERVE_FS(shmfs_init, "shmfs init");

/****************************************************************************
 * Public Functions
 ****************************************************************************/

#endif /* CONFIG_DISABLE_MOUNTPOINT */
