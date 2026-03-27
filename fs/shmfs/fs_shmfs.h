/****************************************************************************
 * fs/tmpfs/fs_tmpfs.h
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

#ifndef __FS_SHMFS_H
#define __FS_SHMFS_H

/****************************************************************************
 * Included Files
 ****************************************************************************/
#include <stdint.h>

#include <fs/fs.h>
#include <ttos.h>

typedef struct T_TTOS_SemaControlBlock_Struct *MUTEX_ID;
typedef struct T_TTOS_SemaControlBlock_Struct *SEMA_ID;

/****************************************************************************
 * Pre-processor Definitions
 ****************************************************************************/

/* Bit definitions for file object flags */

#define TFO_FLAG_UNLINKED (1 << 0) /* Bit 0: File is unlinked */

/****************************************************************************
 * Public Types
 ****************************************************************************/

/* TMPFS memory object types */

enum shmfs_objtype_e
{
    SHMFS_DIRECTORY = 0, /* Directory */
    SHMFS_REGULAR        /* Regular file */
};

/* Values returned by tmpfs_foreach() */

enum shmfs_foreach_e
{
    SHMFS_CONTINUE = 0, /* Continue enumeration */
    SHMFS_HALT,         /* Stop enumeration */
    SHMFS_DELETED,      /* Object and directory entry deleted */
    SHMFS_UNLINKED      /* Only the directory entry was deleted */
};

/* The form of one directory entry */

struct shmfs_dirent_s
{
    struct shmfs_object_s *tde_object;
    char                  *tde_name;
};

/* The generic form of a TMPFS memory object */

struct shmfs_object_s
{
    MUTEX_ID to_lock;

    size_t  to_alloc; /* Allocated size of the memory object */
    uint8_t to_type;  /* See enum shmfs_objtype_e */
    uint8_t to_refs;  /* Reference count */

    struct shmfs_directory_s *to_parent;
};

/* The form of a directory memory object */

struct shmfs_directory_s
{
    /* First fields must match common TMPFS object layout */

    MUTEX_ID tdo_lock;

    size_t  tdo_alloc; /* Allocated size of the directory object */
    uint8_t tdo_type;  /* See enum shmfs_objtype_e */
    uint8_t tdo_refs;  /* Reference count */
    struct shmfs_directory_s *tdo_parent;

    /* Remaining fields are unique to a directory object */

    uint16_t               tdo_nentries; /* Number of directory entries */
    struct shmfs_dirent_s *tdo_entry;
};

#define SIZEOF_SHMFS_DIRECTORY(n) ((n) * sizeof (struct shmfs_dirent_s))

/* The form of a regular file memory object
 *
 * NOTE that in this very simplified implementation, there is no per-open
 * state.  The file memory object also serves as the open file object,
 * saving an allocation.  This has the negative side effect that no per-
 * open state can be retained (such as open flags).
 */

struct shmfs_file_s
{
    /* First fields must match common TMPFS object layout */

    MUTEX_ID tfo_lock;

    size_t                    tfo_alloc; /* Allocated size of the file object */
    uint8_t                   tfo_type;  /* See enum shmfs_objtype_e */
    uint8_t                   tfo_refs;  /* Reference count */
    struct shmfs_directory_s *tfo_parent;

    /* Remaining fields are unique to a directory object */

    uint8_t  tfo_flags; /* See TFO_FLAG_* definitions */
    size_t   tfo_size;  /* Valid file size */
    uint8_t *tfo_data;  /* File data starts here */
    size_t   tfo_st_ino;
};

/* This structure represents one instance of a TMPFS file system */

struct shmfs_s
{
    /* The root directory */

    struct shmfs_dirent_s tfs_root;
    MUTEX_ID              tfs_lock;
};

/* This is the type used the tmpfs_statfs_callout to accumulate memory
 * usage
 */

struct shmfs_statfs_s
{
    size_t tsf_alloc; /* Total memory allocated */
    size_t tsf_avail; /* Total memory available */
    off_t  tsf_files; /* Total file nodes in the file system */
    off_t  tsf_ffree; /* Free directory nodes in the file system */
};

/* This is the type of the for tmpfs_foreach callback */

typedef int (*shmfs_foreach_t) (struct shmfs_directory_s *tdo,
                                unsigned int index, void *arg);

/****************************************************************************
 * Public Data
 ****************************************************************************/

#undef EXTERN
#if defined(__cplusplus)
#define EXTERN extern "C"
extern "C"
{
#else
#define EXTERN extern
#endif

EXTERN const struct mountpt_operations shmfs_operations;

/****************************************************************************
 * Public Function Prototypes
 ****************************************************************************/

#undef EXTERN
#if defined(__cplusplus)
}
#endif

#endif /* __FS_SHMFS_H */
