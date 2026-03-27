/*
 * Copyright 2026 The Waiwang Authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <ext4_balloc.h>
#include <ext4_crc32.h>
#include <ext4_errno.h>
#include <ext4_fs.h>
#include <ext4_inode.h>
#include <ext4_misc.h>
#include <ext4_super.h>
#include <ext4_trans.h>
#include <ext4_xattr.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#define EXT4_XATTR_MAGIC 0xEA020000u
#define EXT4_XATTR_PAD   4u

#define EXT4_XATTR_INDEX_USER                1u
#define EXT4_XATTR_INDEX_POSIX_ACL_ACCESS    2u
#define EXT4_XATTR_INDEX_POSIX_ACL_DEFAULT   3u
#define EXT4_XATTR_INDEX_TRUSTED             4u
#define EXT4_XATTR_INDEX_SECURITY            6u
#define EXT4_XATTR_INDEX_SYSTEM              7u
#define EXT4_XATTR_INDEX_RICHACL             8u

#define EXT4_XATTR_NAME_HASH_SHIFT  5u
#define EXT4_XATTR_VALUE_HASH_SHIFT 16u
#define EXT4_XATTR_BLOCK_HASH_SHIFT 16u

#pragma pack(push, 1)

struct ext4_xattr_header
{
    uint32_t h_magic;
    uint32_t h_refcount;
    uint32_t h_blocks;
    uint32_t h_hash;
    uint32_t h_checksum;
    uint32_t h_reserved[3];
};

struct ext4_xattr_ibody_header
{
    uint32_t h_magic;
};

struct ext4_xattr_entry
{
    uint8_t  e_name_len;
    uint8_t  e_name_index;
    uint16_t e_value_offs;
    uint32_t e_value_block;
    uint32_t e_value_size;
    uint32_t e_hash;
};

#pragma pack(pop)

struct ext4_xattr_prefix_desc
{
    uint8_t     name_index;
    const char *prefix;
    size_t      prefix_len;
    bool        requires_short_name;
};

struct ext4_xattr_record
{
    uint8_t  name_index;
    char    *name;
    size_t   name_len;
    uint8_t *value;
    size_t   value_len;
};

struct ext4_xattr_table
{
    struct ext4_xattr_record *records;
    size_t                    count;
    size_t                    capacity;
};

struct ext4_xattr_ibody_region
{
    struct ext4_xattr_ibody_header *header;
    uint8_t                        *entries_start;
    uint8_t                        *end;
    size_t                          capacity;
    bool                            present;
};

struct ext4_xattr_block_ctx
{
    struct ext4_block         block;
    struct ext4_xattr_header *header;
    ext4_fsblk_t              blocknr;
    bool                      loaded;
};

static const struct ext4_xattr_prefix_desc ext4_xattr_prefix_tbl[] = {
    { EXT4_XATTR_INDEX_USER, "user.", sizeof ("user.") - 1, true },
    { EXT4_XATTR_INDEX_POSIX_ACL_ACCESS,
      "system.posix_acl_access",
      sizeof ("system.posix_acl_access") - 1,
      false },
    { EXT4_XATTR_INDEX_POSIX_ACL_DEFAULT,
      "system.posix_acl_default",
      sizeof ("system.posix_acl_default") - 1,
      false },
    { EXT4_XATTR_INDEX_TRUSTED, "trusted.", sizeof ("trusted.") - 1, true },
    { EXT4_XATTR_INDEX_SECURITY, "security.", sizeof ("security.") - 1, true },
    { EXT4_XATTR_INDEX_SYSTEM, "system.", sizeof ("system.") - 1, true },
    { EXT4_XATTR_INDEX_RICHACL,
      "system.richacl",
      sizeof ("system.richacl") - 1,
      false },
};

static uint32_t ext4_xattr_align (uint32_t value)
{
    return (uint32_t)EXT4_ALIGN (value, EXT4_XATTR_PAD);
}

static size_t ext4_xattr_entry_size (size_t name_len)
{
    return ext4_xattr_align ((uint32_t)(sizeof (struct ext4_xattr_entry)
                                        + name_len));
}

static size_t ext4_xattr_value_size (size_t value_len)
{
    return ext4_xattr_align ((uint32_t)value_len);
}

static const char *
ext4_xattr_entry_name (const struct ext4_xattr_entry *entry)
{
    return (const char *)entry + sizeof (*entry);
}

static struct ext4_xattr_entry *
ext4_xattr_next_entry (struct ext4_xattr_entry *entry)
{
    return (struct ext4_xattr_entry *)((uint8_t *)entry
                                       + ext4_xattr_entry_size (
                                           entry->e_name_len));
}

static const struct ext4_xattr_entry *
ext4_xattr_next_const_entry (const struct ext4_xattr_entry *entry)
{
    return (const struct ext4_xattr_entry *)((const uint8_t *)entry
                                             + ext4_xattr_entry_size (
                                                 entry->e_name_len));
}

static bool ext4_xattr_is_last_entry (const struct ext4_xattr_entry *entry)
{
    return *((const uint32_t *)entry) == 0;
}

static bool ext4_xattr_name_index_known (uint8_t name_index)
{
    size_t i;

    for (i = 0; i < sizeof (ext4_xattr_prefix_tbl) / sizeof (ext4_xattr_prefix_tbl[0]);
         ++i)
    {
        if (ext4_xattr_prefix_tbl[i].name_index == name_index)
            return true;
    }

    return false;
}

static int ext4_xattr_compare_key (uint8_t a_index, const char *a_name,
                                   size_t a_len, uint8_t b_index,
                                   const char *b_name, size_t b_len)
{
    int cmp;

    if (a_index != b_index)
        return (a_index < b_index) ? -1 : 1;
    if (a_len != b_len)
        return (a_len < b_len) ? -1 : 1;
    if (a_len == 0)
        return 0;

    cmp = memcmp (a_name, b_name, a_len);
    if (cmp < 0)
        return -1;
    if (cmp > 0)
        return 1;
    return 0;
}

static void ext4_xattr_record_fini (struct ext4_xattr_record *record)
{
    if (record == NULL)
        return;

    if (record->name != NULL)
        ext4_free (record->name);
    if (record->value != NULL)
        ext4_free (record->value);
    memset (record, 0, sizeof (*record));
}

static int
ext4_xattr_record_copy (struct ext4_xattr_record *record, uint8_t name_index,
                        const char *name, size_t name_len, const void *value,
                        size_t value_len)
{
    uint8_t *value_copy = NULL;
    char    *name_copy  = NULL;

    if (!ext4_xattr_name_index_known (name_index))
        return EINVAL;
    if (name_len > UINT8_MAX)
        return EINVAL;
    if (name_len > 0 && name == NULL)
        return EINVAL;
    if (value_len > 0 && value == NULL)
        return EINVAL;

    if (name_len > 0)
    {
        name_copy = ext4_malloc (name_len);
        if (name_copy == NULL)
            return ENOMEM;
        memcpy (name_copy, name, name_len);
    }

    if (value_len > 0)
    {
        value_copy = ext4_malloc (value_len);
        if (value_copy == NULL)
        {
            ext4_free (name_copy);
            return ENOMEM;
        }
        memcpy (value_copy, value, value_len);
    }

    record->name_index = name_index;
    record->name       = name_copy;
    record->name_len   = name_len;
    record->value      = value_copy;
    record->value_len  = value_len;
    return EOK;
}

static void ext4_xattr_table_fini (struct ext4_xattr_table *table)
{
    size_t i;

    if (table == NULL)
        return;

    for (i = 0; i < table->count; ++i)
        ext4_xattr_record_fini (&table->records[i]);

    if (table->records != NULL)
        ext4_free (table->records);
    memset (table, 0, sizeof (*table));
}

static int ext4_xattr_table_ensure_capacity (struct ext4_xattr_table *table,
                                             size_t                   need)
{
    void  *new_records;
    size_t new_capacity;

    if (need <= table->capacity)
        return EOK;

    new_capacity = table->capacity ? (table->capacity * 2) : 8;
    while (new_capacity < need)
        new_capacity *= 2;

    new_records = ext4_realloc (table->records,
                                new_capacity
                                    * sizeof (struct ext4_xattr_record));
    if (new_records == NULL)
        return ENOMEM;

    table->records  = new_records;
    table->capacity = new_capacity;
    return EOK;
}

static int ext4_xattr_table_find_slot (const struct ext4_xattr_table *table,
                                       uint8_t name_index,
                                       const char *name, size_t name_len,
                                       size_t *slot, bool *found)
{
    size_t lo = 0;
    size_t hi = table->count;

    while (lo < hi)
    {
        size_t mid = lo + ((hi - lo) / 2);
        int    cmp = ext4_xattr_compare_key (
            name_index, name, name_len, table->records[mid].name_index,
            table->records[mid].name, table->records[mid].name_len);

        if (cmp < 0)
        {
            hi = mid;
        }
        else if (cmp > 0)
        {
            lo = mid + 1;
        }
        else
        {
            *slot  = mid;
            *found = true;
            return EOK;
        }
    }

    *slot  = lo;
    *found = false;
    return EOK;
}

static int ext4_xattr_table_insert_copy (struct ext4_xattr_table *table,
                                         uint8_t name_index,
                                         const char *name,
                                         size_t name_len, const void *value,
                                         size_t value_len)
{
    struct ext4_xattr_record record = { 0 };
    size_t                   slot;
    bool                     found;
    int                      rc;

    rc = ext4_xattr_table_find_slot (table, name_index, name, name_len, &slot,
                                     &found);
    if (rc != EOK)
        return rc;
    if (found)
        return EEXIST;

    rc = ext4_xattr_record_copy (&record, name_index, name, name_len, value,
                                 value_len);
    if (rc != EOK)
        return rc;

    rc = ext4_xattr_table_ensure_capacity (table, table->count + 1);
    if (rc != EOK)
    {
        ext4_xattr_record_fini (&record);
        return rc;
    }

    if (slot < table->count)
    {
        memmove (&table->records[slot + 1], &table->records[slot],
                 (table->count - slot) * sizeof (table->records[0]));
    }

    table->records[slot] = record;
    table->count++;
    return EOK;
}

static int ext4_xattr_table_upsert_copy (struct ext4_xattr_table *table,
                                         uint8_t name_index,
                                         const char *name,
                                         size_t name_len, const void *value,
                                         size_t value_len)
{
    struct ext4_xattr_record record = { 0 };
    size_t                   slot;
    bool                     found;
    int                      rc;

    rc = ext4_xattr_table_find_slot (table, name_index, name, name_len, &slot,
                                     &found);
    if (rc != EOK)
        return rc;

    if (found)
    {
        rc = ext4_xattr_record_copy (&record, name_index, name, name_len, value,
                                     value_len);
        if (rc != EOK)
            return rc;
        ext4_xattr_record_fini (&table->records[slot]);
        table->records[slot] = record;
        return EOK;
    }

    return ext4_xattr_table_insert_copy (table, name_index, name, name_len,
                                         value, value_len);
}

static int ext4_xattr_table_remove (struct ext4_xattr_table *table,
                                    uint8_t name_index,
                                    const char *name, size_t name_len)
{
    size_t slot;
    bool   found;
    int    rc;

    rc = ext4_xattr_table_find_slot (table, name_index, name, name_len, &slot,
                                     &found);
    if (rc != EOK)
        return rc;
    if (!found)
        return ENODATA;

    ext4_xattr_record_fini (&table->records[slot]);
    if (slot + 1 < table->count)
    {
        memmove (&table->records[slot], &table->records[slot + 1],
                 (table->count - slot - 1) * sizeof (table->records[0]));
    }
    table->count--;
    return EOK;
}

static struct ext4_xattr_record *
ext4_xattr_table_lookup (struct ext4_xattr_table *table, uint8_t name_index,
                         const char *name, size_t name_len)
{
    size_t slot;
    bool   found;

    if (ext4_xattr_table_find_slot (table, name_index, name, name_len, &slot,
                                    &found)
        != EOK)
    {
        return NULL;
    }

    return found ? &table->records[slot] : NULL;
}

static int ext4_xattr_table_merge_unique (struct ext4_xattr_table       *dst,
                                          const struct ext4_xattr_table *src)
{
    size_t i;
    int    rc;

    for (i = 0; i < src->count; ++i)
    {
        rc = ext4_xattr_table_insert_copy (
            dst, src->records[i].name_index, src->records[i].name,
            src->records[i].name_len, src->records[i].value,
            src->records[i].value_len);
        if (rc == EEXIST)
            continue;
        if (rc != EOK)
            return rc;
    }

    return EOK;
}

static uint32_t ext4_xattr_record_total_size (const struct ext4_xattr_record *record)
{
    return (uint32_t)(ext4_xattr_entry_size (record->name_len)
                      + ext4_xattr_value_size (record->value_len));
}

static uint32_t
ext4_xattr_table_usage (const struct ext4_xattr_table *table,
                        const uint8_t *in_ibody, bool want_ibody)
{
    uint32_t total = 0;
    size_t   i;

    for (i = 0; i < table->count; ++i)
    {
        bool record_in_ibody = (in_ibody != NULL) ? (in_ibody[i] != 0) : false;
        if (record_in_ibody == want_ibody)
            total += ext4_xattr_record_total_size (&table->records[i]);
    }

    return total;
}

static int ext4_xattr_get_ibody_region (struct ext4_inode_ref          *inode_ref,
                                        struct ext4_xattr_ibody_region *region)
{
    struct ext4_sblock *sb = &inode_ref->fs->sb;
    uint8_t            *inode_bytes;
    uint16_t            inode_size;
    uint16_t            extra_isize;
    uint8_t            *raw;
    uint8_t            *end;

    memset (region, 0, sizeof (*region));

    inode_size  = ext4_get16 (sb, inode_size);
    extra_isize = ext4_inode_get_extra_isize (sb, inode_ref->inode);
    if (inode_size <= (EXT4_REV0_INODE_SIZE + extra_isize
                       + sizeof (struct ext4_xattr_ibody_header)))
    {
        return EOK;
    }

    inode_bytes = (uint8_t *)inode_ref->inode;
    raw         = inode_bytes + EXT4_REV0_INODE_SIZE + extra_isize;
    end         = inode_bytes + inode_size;

    region->header        = (struct ext4_xattr_ibody_header *)raw;
    region->entries_start = raw + sizeof (*region->header);
    region->end           = end;
    region->capacity      = (size_t)(end - region->entries_start);
    region->present       = to_le32 (region->header->h_magic) == EXT4_XATTR_MAGIC;
    return EOK;
}

static uint32_t ext4_xattr_block_checksum (struct ext4_inode_ref     *inode_ref,
                                           ext4_fsblk_t               blocknr,
                                           struct ext4_xattr_header  *header,
                                           uint32_t                   block_size)
{
    struct ext4_sblock *sb = &inode_ref->fs->sb;
    uint32_t            checksum;
    uint64_t            blocknr_le = to_le64 (blocknr);
    uint32_t            original;

    if (!ext4_sb_feature_ro_com (sb, EXT4_FRO_COM_METADATA_CSUM))
        return 0;

    original            = header->h_checksum;
    header->h_checksum  = 0;
    checksum            = ext4_crc32c (EXT4_CRC32_INIT, sb->uuid,
                            sizeof (sb->uuid));
    checksum            = ext4_crc32c (checksum, &blocknr_le,
                            sizeof (blocknr_le));
    checksum            = ext4_crc32c (checksum, header, block_size);
    header->h_checksum  = original;
    return checksum;
}

static void ext4_xattr_set_block_checksum (struct ext4_inode_ref    *inode_ref,
                                           ext4_fsblk_t              blocknr,
                                           struct ext4_xattr_header *header,
                                           uint32_t                  block_size)
{
    if (!ext4_sb_feature_ro_com (&inode_ref->fs->sb, EXT4_FRO_COM_METADATA_CSUM))
        return;

    header->h_checksum
        = to_le32 (ext4_xattr_block_checksum (inode_ref, blocknr, header,
                                             block_size));
}

static uint32_t
ext4_xattr_hash_entry (const char *name, size_t name_len, const void *value,
                       size_t value_len)
{
    uint32_t       hash = 0;
    const uint8_t *name_bytes;
    size_t         i;
    size_t         words;

    name_bytes = (const uint8_t *)name;
    for (i = 0; i < name_len; ++i)
    {
        hash = (hash << EXT4_XATTR_NAME_HASH_SHIFT)
               ^ (hash >> (32u - EXT4_XATTR_NAME_HASH_SHIFT)) ^ name_bytes[i];
    }

    words = ext4_xattr_value_size (value_len) / sizeof (uint32_t);
    for (i = 0; i < words; ++i)
    {
        uint32_t word = 0;
        size_t   off  = i * sizeof (uint32_t);
        size_t   copy = value_len > off ? (value_len - off) : 0;

        if (copy > sizeof (word))
            copy = sizeof (word);
        if (copy > 0)
            memcpy (&word, (const uint8_t *)value + off, copy);

        hash = (hash << EXT4_XATTR_VALUE_HASH_SHIFT)
               ^ (hash >> (32u - EXT4_XATTR_VALUE_HASH_SHIFT))
               ^ to_le32 (word);
    }

    return hash;
}

static uint32_t ext4_xattr_block_hash (struct ext4_xattr_header *header)
{
    struct ext4_xattr_entry *entry;
    uint32_t                 hash = 0;

    entry = (struct ext4_xattr_entry *)(header + 1);
    while (!ext4_xattr_is_last_entry (entry))
    {
        if (to_le32 (entry->e_hash) == 0)
            return 0;

        hash = (hash << EXT4_XATTR_BLOCK_HASH_SHIFT)
               ^ (hash >> (32u - EXT4_XATTR_BLOCK_HASH_SHIFT))
               ^ to_le32 (entry->e_hash);
        entry = ext4_xattr_next_entry (entry);
    }

    return hash;
}

static int
ext4_xattr_validate_region (uint8_t *offset_base, uint8_t *entries_start,
                            uint8_t *end, bool sorted_entries,
                            bool require_zero_entry_hash,
                            bool require_hash_match,
                            struct ext4_xattr_header *block_header)
{
    struct ext4_xattr_entry *entry;
    const char              *prev_name = NULL;
    size_t                   prev_len  = 0;
    uint8_t                  prev_idx  = 0;
    size_t                   min_value_offset;

    if (entries_start >= end || (size_t)(end - entries_start) < sizeof (uint32_t))
        return EIO;

    entry            = (struct ext4_xattr_entry *)entries_start;
    min_value_offset = (size_t)(end - offset_base);

    while ((uint8_t *)entry + sizeof (uint32_t) <= end)
    {
        uint8_t *value_ptr;
        size_t   value_len;
        size_t   value_size;
        size_t   value_offs;
        size_t   entry_size;
        int      cmp;

        if (ext4_xattr_is_last_entry (entry))
            break;

        if (!ext4_xattr_name_index_known (entry->e_name_index))
            return EIO;
        if (entry->e_value_block != 0)
            return EIO;

        entry_size = ext4_xattr_entry_size (entry->e_name_len);
        if ((uint8_t *)entry + entry_size > end)
            return EIO;

        if (sorted_entries && prev_name != NULL)
        {
            cmp = ext4_xattr_compare_key (prev_idx, prev_name, prev_len,
                                          entry->e_name_index,
                                          ext4_xattr_entry_name (entry),
                                          entry->e_name_len);
            if (cmp >= 0)
                return EIO;
        }

        prev_idx  = entry->e_name_index;
        prev_name = ext4_xattr_entry_name (entry);
        prev_len  = entry->e_name_len;

        value_len  = to_le32 (entry->e_value_size);
        value_offs = to_le16 (entry->e_value_offs);
        value_size = ext4_xattr_value_size (value_len);

        if (require_zero_entry_hash && entry->e_hash != 0)
            return EIO;

        if (value_len > 0)
        {
            if (value_size < value_len)
                return EIO;
            if (value_offs > (size_t)(end - offset_base))
                return EIO;

            value_ptr = offset_base + value_offs;
            if (value_ptr < entries_start || value_ptr + value_size > end)
                return EIO;

            if (value_offs < min_value_offset)
                min_value_offset = value_offs;
        }
        else if (value_offs != 0)
        {
            return EIO;
        }

        entry = ext4_xattr_next_entry (entry);
    }

    if ((uint8_t *)entry + sizeof (uint32_t) > end)
        return EIO;

    if ((size_t)(((uint8_t *)entry + sizeof (uint32_t)) - offset_base)
        > min_value_offset)
    {
        return EIO;
    }

    if (require_hash_match && block_header != NULL)
    {
        if (to_le32 (block_header->h_hash) != ext4_xattr_block_hash (block_header))
            return EIO;
    }

    return EOK;
}

static int
ext4_xattr_load_region (struct ext4_xattr_table *table, uint8_t *offset_base,
                        uint8_t *entries_start, uint8_t *end)
{
    struct ext4_xattr_entry *entry;
    int                      rc;

    entry = (struct ext4_xattr_entry *)entries_start;
    while (!ext4_xattr_is_last_entry (entry))
    {
        const void *value = NULL;
        size_t      value_len;

        value_len = to_le32 (entry->e_value_size);
        if (value_len > 0)
            value = offset_base + to_le16 (entry->e_value_offs);

        rc = ext4_xattr_table_insert_copy (
            table, entry->e_name_index, ext4_xattr_entry_name (entry),
            entry->e_name_len, value, value_len);
        if (rc != EOK)
            return rc;

        entry = ext4_xattr_next_entry (entry);
    }

    return EOK;
}

static int ext4_xattr_load_ibody (struct ext4_inode_ref    *inode_ref,
                                  struct ext4_xattr_table *table)
{
    struct ext4_xattr_ibody_region region;
    int                            rc;

    rc = ext4_xattr_get_ibody_region (inode_ref, &region);
    if (rc != EOK)
        return rc;
    if (region.header == NULL)
        return EOK;
    if (!region.present)
    {
        if (region.header->h_magic == 0)
            return EOK;
        return EIO;
    }

    rc = ext4_xattr_validate_region (region.entries_start, region.entries_start,
                                     region.end, false, true, false, NULL);
    if (rc != EOK)
        return rc;

    return ext4_xattr_load_region (table, region.entries_start,
                                   region.entries_start, region.end);
}

static int ext4_xattr_block_ctx_release (struct ext4_xattr_block_ctx *ctx)
{
    int rc;

    if (!ctx->loaded)
        return EOK;

    rc = ext4_block_set (ctx->block.buf->bc->bdev, &ctx->block);
    memset (ctx, 0, sizeof (*ctx));
    return rc;
}

static int ext4_xattr_block_ctx_load (struct ext4_inode_ref *inode_ref,
                                      struct ext4_xattr_block_ctx *ctx)
{
    ext4_fsblk_t      blocknr;
    struct ext4_fs   *fs = inode_ref->fs;
    struct ext4_sblock *sb = &fs->sb;
    uint32_t          block_size;
    int               rc;

    memset (ctx, 0, sizeof (*ctx));

    blocknr = ext4_inode_get_file_acl (inode_ref->inode, sb);
    if (blocknr == 0)
        return EOK;

    rc = ext4_trans_block_get (fs->bdev, &ctx->block, blocknr);
    if (rc != EOK)
        return rc;

    ctx->header  = (struct ext4_xattr_header *)ctx->block.data;
    ctx->blocknr = blocknr;
    ctx->loaded  = true;

    block_size = ext4_sb_get_block_size (sb);
    if (to_le32 (ctx->header->h_magic) != EXT4_XATTR_MAGIC
        || to_le32 (ctx->header->h_blocks) != 1
        || to_le32 (ctx->header->h_refcount) == 0)
    {
        ext4_xattr_block_ctx_release (ctx);
        return EIO;
    }

    if (ext4_sb_feature_ro_com (sb, EXT4_FRO_COM_METADATA_CSUM))
    {
        if (ctx->header->h_checksum
            != to_le32 (ext4_xattr_block_checksum (inode_ref, blocknr,
                                                   ctx->header, block_size)))
        {
            ext4_xattr_block_ctx_release (ctx);
            return EIO;
        }
    }

    rc = ext4_xattr_validate_region (
        (uint8_t *)ctx->block.data, (uint8_t *)(ctx->header + 1),
        (uint8_t *)ctx->block.data + block_size, true, false, false,
        ctx->header);
    if (rc != EOK)
    {
        ext4_xattr_block_ctx_release (ctx);
        return rc;
    }

    return EOK;
}

static int ext4_xattr_load_block (struct ext4_inode_ref    *inode_ref,
                                  struct ext4_xattr_table *table)
{
    struct ext4_xattr_block_ctx ctx;
    uint32_t                    block_size;
    int                         rc;

    rc = ext4_xattr_block_ctx_load (inode_ref, &ctx);
    if (rc != EOK)
        return rc;
    if (!ctx.loaded)
        return EOK;

    block_size = ext4_sb_get_block_size (&inode_ref->fs->sb);
    rc         = ext4_xattr_load_region (table, (uint8_t *)ctx.block.data,
                                         (uint8_t *)(ctx.header + 1),
                                         (uint8_t *)ctx.block.data + block_size);
    rc = ext4_xattr_block_ctx_release (&ctx);
    return (rc == EOK) ? EOK : rc;
}

static int ext4_xattr_load_table (struct ext4_inode_ref    *inode_ref,
                                  struct ext4_xattr_table *table)
{
    struct ext4_xattr_table ibody_table = { 0 };
    struct ext4_xattr_table block_table = { 0 };
    int                     rc;

    memset (table, 0, sizeof (*table));

    rc = ext4_xattr_load_ibody (inode_ref, &ibody_table);
    if (rc != EOK)
        goto out;

    rc = ext4_xattr_load_block (inode_ref, &block_table);
    if (rc != EOK)
        goto out;

    rc = ext4_xattr_table_merge_unique (table, &ibody_table);
    if (rc != EOK)
        goto out;

    rc = ext4_xattr_table_merge_unique (table, &block_table);

out:
    ext4_xattr_table_fini (&ibody_table);
    ext4_xattr_table_fini (&block_table);
    if (rc != EOK)
        ext4_xattr_table_fini (table);
    return rc;
}

static int ext4_xattr_choose_ibody (const struct ext4_xattr_table *table,
                                    size_t ibody_capacity,
                                    uint8_t *in_ibody)
{
    uint8_t *reachable = NULL;
    int     *parent_item = NULL;
    int     *parent_prev = NULL;
    size_t   usable;
    size_t   i;
    size_t   best = 0;
    int      rc   = EOK;

    memset (in_ibody, 0, table->count);

    if (ibody_capacity < sizeof (uint32_t) || table->count == 0)
        return EOK;

    usable = ibody_capacity - sizeof (uint32_t);

    reachable = ext4_calloc (usable + 1, sizeof (*reachable));
    parent_item = ext4_malloc ((usable + 1) * sizeof (*parent_item));
    parent_prev = ext4_malloc ((usable + 1) * sizeof (*parent_prev));
    if (reachable == NULL || parent_item == NULL || parent_prev == NULL)
    {
        rc = ENOMEM;
        goto out;
    }

    for (i = 0; i <= usable; ++i)
    {
        parent_item[i] = -1;
        parent_prev[i] = -1;
    }

    reachable[0] = 1;
    for (i = 0; i < table->count; ++i)
    {
        int weight = (int)ext4_xattr_record_total_size (&table->records[i]);
        int cap;

        if ((size_t)weight > usable)
            continue;

        for (cap = (int)usable; cap >= weight; --cap)
        {
            if (!reachable[cap] && reachable[cap - weight])
            {
                reachable[cap]   = 1;
                parent_item[cap] = (int)i;
                parent_prev[cap] = cap - weight;
            }
        }
    }

    for (i = usable; i > 0; --i)
    {
        if (reachable[i])
        {
            best = i;
            break;
        }
    }

    while (best > 0 && parent_item[best] >= 0)
    {
        in_ibody[parent_item[best]] = 1;
        best = (size_t)parent_prev[best];
    }

out:
    if (reachable != NULL)
        ext4_free (reachable);
    if (parent_item != NULL)
        ext4_free (parent_item);
    if (parent_prev != NULL)
        ext4_free (parent_prev);
    return rc;
}

static int ext4_xattr_pack_region (const struct ext4_xattr_table *table,
                                   const uint8_t *in_ibody,
                                   bool want_ibody, uint8_t *offset_base,
                                   uint8_t *entries_start, uint8_t *end,
                                   bool is_block)
{
    uint8_t *entry_cursor = entries_start;
    uint8_t *value_cursor = end;
    size_t   i;

    for (i = 0; i < table->count; ++i)
    {
        const struct ext4_xattr_record *record = &table->records[i];
        struct ext4_xattr_entry        *entry;
        size_t                          entry_size;
        size_t                          value_size;

        if (((in_ibody[i] != 0) == want_ibody) == false)
            continue;

        entry_size = ext4_xattr_entry_size (record->name_len);
        value_size = ext4_xattr_value_size (record->value_len);

        if (entry_cursor + entry_size + sizeof (uint32_t) > value_cursor)
            return ENOSPC;

        if (value_size > 0)
        {
            value_cursor -= value_size;
            if (entry_cursor + entry_size + sizeof (uint32_t) > value_cursor)
                return ENOSPC;
        }

        entry = (struct ext4_xattr_entry *)entry_cursor;
        memset (entry, 0, entry_size);
        entry->e_name_len   = (uint8_t)record->name_len;
        entry->e_name_index = record->name_index;
        entry->e_value_size = to_le32 ((uint32_t)record->value_len);

        if (record->name_len > 0)
            memcpy (entry_cursor + sizeof (*entry), record->name,
                    record->name_len);

        if (value_size > 0)
        {
            memset (value_cursor, 0, value_size);
            memcpy (value_cursor, record->value, record->value_len);
            entry->e_value_offs
                = to_le16 ((uint16_t)(value_cursor - offset_base));
            if (is_block)
            {
                entry->e_hash = to_le32 (
                    ext4_xattr_hash_entry (record->name, record->name_len,
                                           record->value, record->value_len));
            }
        }

        entry_cursor += entry_size;
    }

    if (entry_cursor + sizeof (uint32_t) > value_cursor)
        return ENOSPC;

    memset (entry_cursor, 0, sizeof (uint32_t));
    return EOK;
}

static void ext4_xattr_inode_drop_block_accounting (
    struct ext4_inode_ref *inode_ref)
{
    uint64_t units = ext4_sb_get_block_size (&inode_ref->fs->sb)
                     / EXT4_INODE_BLOCK_SIZE;
    uint64_t blocks
        = ext4_inode_get_blocks_count (&inode_ref->fs->sb, inode_ref->inode);

    if (blocks >= units)
        ext4_inode_set_blocks_count (&inode_ref->fs->sb, inode_ref->inode,
                                     blocks - units);
    else
        ext4_inode_set_blocks_count (&inode_ref->fs->sb, inode_ref->inode, 0);

    inode_ref->dirty = true;
}

static int ext4_xattr_alloc_block_ctx (struct ext4_inode_ref      *inode_ref,
                                       struct ext4_xattr_block_ctx *ctx)
{
    ext4_fsblk_t blocknr;
    int          rc;

    memset (ctx, 0, sizeof (*ctx));

    rc = ext4_balloc_alloc_block (inode_ref, ext4_fs_inode_to_goal_block (inode_ref),
                                  &blocknr);
    if (rc != EOK)
        return rc;

    rc = ext4_trans_block_get_noread (inode_ref->fs->bdev, &ctx->block, blocknr);
    if (rc != EOK)
    {
        ext4_balloc_free_block (inode_ref, blocknr);
        return rc;
    }

    ctx->header  = (struct ext4_xattr_header *)ctx->block.data;
    ctx->blocknr = blocknr;
    ctx->loaded  = true;
    return EOK;
}

static int ext4_xattr_sync_block (struct ext4_inode_ref    *inode_ref,
                                  const struct ext4_xattr_table *table,
                                  const uint8_t            *in_ibody)
{
    struct ext4_xattr_block_ctx old_ctx = { 0 };
    struct ext4_xattr_block_ctx new_ctx = { 0 };
    struct ext4_xattr_block_ctx *target = NULL;
    struct ext4_sblock          *sb     = &inode_ref->fs->sb;
    uint32_t                     block_size;
    uint32_t                     block_usage;
    uint32_t                     refcount;
    ext4_fsblk_t                 old_blocknr;
    ext4_fsblk_t                 final_blocknr = 0;
    bool                         cow_from_shared = false;
    int                          rc;

    block_size  = ext4_sb_get_block_size (sb);
    block_usage = ext4_xattr_table_usage (table, in_ibody, false);
    old_blocknr = ext4_inode_get_file_acl (inode_ref->inode, sb);

    if (block_usage == 0)
    {
        if (old_blocknr == 0)
            return EOK;

        rc = ext4_xattr_block_ctx_load (inode_ref, &old_ctx);
        if (rc != EOK)
            return rc;

        refcount = to_le32 (old_ctx.header->h_refcount);
        if (refcount > 1)
        {
            old_ctx.header->h_refcount = to_le32 (refcount - 1);
            ext4_xattr_set_block_checksum (inode_ref, old_ctx.blocknr,
                                           old_ctx.header, block_size);
            ext4_trans_set_block_dirty (old_ctx.block.buf);
            ext4_xattr_inode_drop_block_accounting (inode_ref);
            ext4_inode_set_file_acl (inode_ref->inode, sb, 0);
            inode_ref->dirty = true;
            return ext4_xattr_block_ctx_release (&old_ctx);
        }

        rc = ext4_xattr_block_ctx_release (&old_ctx);
        if (rc != EOK)
            return rc;
        ext4_inode_set_file_acl (inode_ref->inode, sb, 0);
        inode_ref->dirty = true;
        return ext4_balloc_free_block (inode_ref, old_blocknr);
    }

    if (block_usage + sizeof (uint32_t) > block_size - sizeof (struct ext4_xattr_header))
        return ENOSPC;

    if (old_blocknr != 0)
    {
        rc = ext4_xattr_block_ctx_load (inode_ref, &old_ctx);
        if (rc != EOK)
            return rc;

        refcount = to_le32 (old_ctx.header->h_refcount);
        if (refcount > 1)
        {
            rc = ext4_xattr_alloc_block_ctx (inode_ref, &new_ctx);
            if (rc != EOK)
            {
                ext4_xattr_block_ctx_release (&old_ctx);
                return rc;
            }

            cow_from_shared = true;
            target = &new_ctx;
        }
        else
        {
            target = &old_ctx;
        }
    }
    else
    {
        rc = ext4_xattr_alloc_block_ctx (inode_ref, &new_ctx);
        if (rc != EOK)
            return rc;
        target = &new_ctx;
    }

    memset (target->block.data, 0, block_size);
    target->header->h_magic    = to_le32 (EXT4_XATTR_MAGIC);
    target->header->h_refcount = to_le32 (1);
    target->header->h_blocks   = to_le32 (1);

    rc = ext4_xattr_pack_region (
        table, in_ibody, false, (uint8_t *)target->block.data,
        (uint8_t *)(target->header + 1), (uint8_t *)target->block.data + block_size,
        true);
    if (rc != EOK)
        goto out;

    target->header->h_hash = to_le32 (ext4_xattr_block_hash (target->header));
    ext4_xattr_set_block_checksum (inode_ref, target->blocknr, target->header,
                                   block_size);
    ext4_trans_set_block_dirty (target->block.buf);
    final_blocknr = target->blocknr;

    rc = ext4_block_set (inode_ref->fs->bdev, &target->block);
    target->loaded = false;
    if (rc != EOK)
        goto out;

    if (cow_from_shared)
    {
        old_ctx.header->h_refcount = to_le32 (refcount - 1);
        ext4_xattr_set_block_checksum (inode_ref, old_ctx.blocknr,
                                       old_ctx.header, block_size);
        ext4_trans_set_block_dirty (old_ctx.block.buf);
        rc = ext4_xattr_block_ctx_release (&old_ctx);
        if (rc != EOK)
            goto out;
        ext4_xattr_inode_drop_block_accounting (inode_ref);
    }
    else if (old_ctx.loaded)
    {
        rc = ext4_xattr_block_ctx_release (&old_ctx);
        if (rc != EOK)
            goto out;
    }

    if (ext4_inode_get_file_acl (inode_ref->inode, sb) != final_blocknr)
    {
        ext4_inode_set_file_acl (inode_ref->inode, sb, final_blocknr);
        inode_ref->dirty = true;
    }

    return EOK;

out:
    if (new_ctx.loaded)
    {
        ext4_fsblk_t new_blocknr = new_ctx.blocknr;
        ext4_xattr_block_ctx_release (&new_ctx);
        ext4_balloc_free_block (inode_ref, new_blocknr);
    }
    if (old_ctx.loaded)
        ext4_xattr_block_ctx_release (&old_ctx);
    return rc;
}

static int ext4_xattr_sync_ibody (struct ext4_inode_ref    *inode_ref,
                                  const struct ext4_xattr_table *table,
                                  const uint8_t            *in_ibody)
{
    struct ext4_xattr_ibody_region region;
    uint32_t                       ibody_usage;
    int                            rc;

    rc = ext4_xattr_get_ibody_region (inode_ref, &region);
    if (rc != EOK)
        return rc;

    ibody_usage = ext4_xattr_table_usage (table, in_ibody, true);
    if (ibody_usage == 0)
    {
        if (region.header != NULL)
        {
            memset (region.header, 0, (size_t)(region.end - (uint8_t *)region.header));
            inode_ref->dirty = true;
        }
        return EOK;
    }

    if (region.header == NULL)
        return ENOSPC;
    if (ibody_usage + sizeof (uint32_t) > region.capacity)
        return ENOSPC;

    memset (region.header, 0, (size_t)(region.end - (uint8_t *)region.header));
    region.header->h_magic = to_le32 (EXT4_XATTR_MAGIC);

    rc = ext4_xattr_pack_region (table, in_ibody, true, region.entries_start,
                                 region.entries_start, region.end, false);
    if (rc != EOK)
        return rc;

    inode_ref->dirty = true;
    return EOK;
}

static int ext4_xattr_flush_table (struct ext4_inode_ref    *inode_ref,
                                   const struct ext4_xattr_table *table)
{
    struct ext4_xattr_ibody_region region;
    uint8_t                       *in_ibody = NULL;
    uint32_t                       block_usage;
    int                            rc;

    rc = ext4_xattr_get_ibody_region (inode_ref, &region);
    if (rc != EOK)
        return rc;

    if (table->count > 0)
    {
        in_ibody = ext4_calloc (table->count, sizeof (*in_ibody));
        if (in_ibody == NULL)
            return ENOMEM;
    }

    rc = ext4_xattr_choose_ibody (table, region.capacity, in_ibody);
    if (rc != EOK)
        goto out;

    block_usage = ext4_xattr_table_usage (table, in_ibody, false);
    if (block_usage + sizeof (uint32_t)
        > ext4_sb_get_block_size (&inode_ref->fs->sb)
              - sizeof (struct ext4_xattr_header))
    {
        rc = ENOSPC;
        goto out;
    }

    rc = ext4_xattr_sync_block (inode_ref, table, in_ibody);
    if (rc != EOK)
        goto out;

    rc = ext4_xattr_sync_ibody (inode_ref, table, in_ibody);

out:
    if (in_ibody != NULL)
        ext4_free (in_ibody);
    return rc;
}

const char *ext4_extract_xattr_name (const char *full_name,
                                     size_t      full_name_len,
                                     uint8_t    *name_index,
                                     size_t     *name_len, bool *found)
{
    size_t i;

    if (found != NULL)
        *found = false;
    if (name_index != NULL)
        *name_index = 0;
    if (name_len != NULL)
        *name_len = 0;
    if (full_name == NULL)
        return NULL;

    for (i = 0; i < sizeof (ext4_xattr_prefix_tbl) / sizeof (ext4_xattr_prefix_tbl[0]);
         ++i)
    {
        const struct ext4_xattr_prefix_desc *prefix = &ext4_xattr_prefix_tbl[i];

        if (full_name_len < prefix->prefix_len)
            continue;
        if (memcmp (full_name, prefix->prefix, prefix->prefix_len) != 0)
            continue;

        if (prefix->requires_short_name)
        {
            if (full_name_len == prefix->prefix_len)
                break;

            if (found != NULL)
                *found = true;
            if (name_index != NULL)
                *name_index = prefix->name_index;
            if (name_len != NULL)
                *name_len = full_name_len - prefix->prefix_len;
            return full_name + prefix->prefix_len;
        }

        if (full_name_len != prefix->prefix_len)
            continue;

        if (found != NULL)
            *found = true;
        if (name_index != NULL)
            *name_index = prefix->name_index;
        return NULL;
    }

    return NULL;
}

const char *ext4_get_xattr_name_prefix (uint8_t name_index,
                                        size_t *ret_prefix_len)
{
    size_t i;

    if (ret_prefix_len != NULL)
        *ret_prefix_len = 0;

    for (i = 0; i < sizeof (ext4_xattr_prefix_tbl) / sizeof (ext4_xattr_prefix_tbl[0]);
         ++i)
    {
        if (ext4_xattr_prefix_tbl[i].name_index != name_index)
            continue;
        if (ret_prefix_len != NULL)
            *ret_prefix_len = ext4_xattr_prefix_tbl[i].prefix_len;
        return ext4_xattr_prefix_tbl[i].prefix;
    }

    return NULL;
}

int ext4_xattr_list (struct ext4_inode_ref        *inode_ref,
                     struct ext4_xattr_list_entry *list, size_t *list_len)
{
    struct ext4_xattr_table       table = { 0 };
    struct ext4_xattr_list_entry *prev  = NULL;
    uint8_t                      *cursor;
    size_t                        total = 0;
    size_t                        i;
    int                           rc;

    if (inode_ref == NULL || list_len == NULL)
        return EINVAL;

    rc = ext4_xattr_load_table (inode_ref, &table);
    if (rc != EOK)
        return rc;

    for (i = 0; i < table.count; ++i)
        total += sizeof (*list) + table.records[i].name_len;

    *list_len = total;
    if (list == NULL)
    {
        ext4_xattr_table_fini (&table);
        return EOK;
    }

    cursor = (uint8_t *)list;
    for (i = 0; i < table.count; ++i)
    {
        struct ext4_xattr_list_entry *entry
            = (struct ext4_xattr_list_entry *)cursor;

        cursor += sizeof (*entry);
        entry->name_index = table.records[i].name_index;
        entry->name_len   = table.records[i].name_len;
        entry->name       = (char *)cursor;
        entry->next       = NULL;

        if (entry->name_len > 0)
            memcpy (entry->name, table.records[i].name, entry->name_len);
        cursor += entry->name_len;

        if (prev != NULL)
            prev->next = entry;
        prev = entry;
    }

    ext4_xattr_table_fini (&table);
    return EOK;
}

int ext4_xattr_get (struct ext4_inode_ref *inode_ref, uint8_t name_index,
                    const char *name, size_t name_len, void *buf,
                    size_t buf_len, size_t *data_len)
{
    struct ext4_xattr_table   table = { 0 };
    struct ext4_xattr_record *record;
    size_t                    copy_len;
    int                       rc;

    if (inode_ref == NULL)
        return EINVAL;
    if (!ext4_xattr_name_index_known (name_index))
        return EINVAL;
    if (name_len > UINT8_MAX)
        return EINVAL;
    if (name_len > 0 && name == NULL)
        return EINVAL;

    rc = ext4_xattr_load_table (inode_ref, &table);
    if (rc != EOK)
        return rc;

    record = ext4_xattr_table_lookup (&table, name_index, name, name_len);
    if (record == NULL)
    {
        ext4_xattr_table_fini (&table);
        return ENODATA;
    }

    if (data_len != NULL)
        *data_len = record->value_len;

    if (buf != NULL && buf_len > 0 && record->value_len > 0)
    {
        copy_len = (buf_len < record->value_len) ? buf_len : record->value_len;
        memcpy (buf, record->value, copy_len);
    }

    ext4_xattr_table_fini (&table);
    return EOK;
}

int ext4_xattr_remove (struct ext4_inode_ref *inode_ref, uint8_t name_index,
                       const char *name, size_t name_len)
{
    struct ext4_xattr_table table = { 0 };
    int                     rc;

    if (inode_ref == NULL)
        return EINVAL;
    if (!ext4_xattr_name_index_known (name_index))
        return EINVAL;
    if (name_len > UINT8_MAX)
        return EINVAL;
    if (name_len > 0 && name == NULL)
        return EINVAL;

    rc = ext4_xattr_load_table (inode_ref, &table);
    if (rc != EOK)
        return rc;

    rc = ext4_xattr_table_remove (&table, name_index, name, name_len);
    if (rc != EOK)
    {
        ext4_xattr_table_fini (&table);
        return rc;
    }

    rc = ext4_xattr_flush_table (inode_ref, &table);
    ext4_xattr_table_fini (&table);
    return rc;
}

int ext4_xattr_set (struct ext4_inode_ref *inode_ref, uint8_t name_index,
                    const char *name, size_t name_len, const void *value,
                    size_t value_len)
{
    struct ext4_xattr_table table = { 0 };
    int                     rc;

    if (inode_ref == NULL)
        return EINVAL;
    if (!ext4_xattr_name_index_known (name_index))
        return EINVAL;
    if (name_len > UINT8_MAX)
        return EINVAL;
    if (name_len > 0 && name == NULL)
        return EINVAL;
    if (value_len > 0 && value == NULL)
        return EINVAL;

    rc = ext4_xattr_load_table (inode_ref, &table);
    if (rc != EOK)
        return rc;

    rc = ext4_xattr_table_upsert_copy (&table, name_index, name, name_len, value,
                                       value_len);
    if (rc != EOK)
    {
        ext4_xattr_table_fini (&table);
        return rc;
    }

    rc = ext4_xattr_flush_table (inode_ref, &table);
    ext4_xattr_table_fini (&table);
    return rc;
}
