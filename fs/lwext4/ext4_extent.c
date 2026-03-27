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

#include "ext4_extent_internal.h"

#include <ext4_balloc.h>
#include <ext4_bcache.h>
#include <ext4_errno.h>
#include <ext4_extent.h>

#include <string.h>

static void ext4_extent_root_init_header (struct ext4_inode_ref *inode_ref)
{
    struct ext4_extent_header *header;
    uint16_t                   max_entries;

    /* 内联根节点位于 inode->blocks 内，初始化时先整体清零。 */
    memset (inode_ref->inode->blocks, 0, sizeof (inode_ref->inode->blocks));
    header = ext4_inode_get_extent_header (inode_ref->inode);
    max_entries = (uint16_t)((sizeof (inode_ref->inode->blocks)
                              - sizeof (struct ext4_extent_header))
                             / sizeof (struct ext4_extent));
    header->magic             = to_le16 (EXT4_EXTENT_MAGIC);
    header->entries_count     = 0;
    header->max_entries_count = to_le16 (max_entries);
    header->depth             = 0;
    header->generation        = 0;
    inode_ref->dirty          = true;
}

static int ext4_extent_zero_blocks (struct ext4_inode_ref *inode_ref,
                                    ext4_fsblk_t           first,
                                    uint32_t               count)
{
    uint32_t block_size = ext4_sb_get_block_size (&inode_ref->fs->sb);
    void    *zero_block;
    uint32_t i;
    int      rc;

    zero_block = ext4_calloc (1, block_size);
    if (zero_block == NULL)
        return ENOMEM;

    for (i = 0; i < count; ++i)
    {
        rc = ext4_blocks_set_direct (inode_ref->fs->bdev, zero_block, first + i, 1);
        if (rc != EOK)
            goto out;
    }

    if (inode_ref->fs->bdev->bc != NULL)
        ext4_bcache_invalidate_lba (inode_ref->fs->bdev->bc, first, count);

out:
    ext4_extent_safe_free (zero_block);
    return rc;
}

static uint32_t ext4_extent_hole_blocks (struct ext4_extent_map *map,
                                         size_t                  insert_index,
                                         ext4_lblk_t             iblock,
                                         uint32_t                max_blocks)
{
    ext4_lblk_t next = EXT_MAX_BLOCKS;

    /* 只扩展到下一个已映射区间，保证本次只处理一个空洞段。 */
    if (insert_index < map->count)
        next = map->ranges[insert_index].lblk;
    if (next <= iblock)
        return 0;

    if ((next - iblock) > max_blocks)
        return max_blocks;
    return next - iblock;
}

static ext4_fsblk_t ext4_extent_pick_goal (struct ext4_inode_ref *inode_ref,
                                           struct ext4_extent_map *map,
                                           size_t                  index,
                                           ext4_lblk_t             iblock)
{
    /* 优先沿用左右邻接区间，再退回到 inode 的默认目标块。 */
    if (index > 0)
    {
        const struct ext4_extent_range *left = &map->ranges[index - 1];
        if (ext4_extent_range_stop (left) == iblock
            && !ext4_extent_range_is_prealloc (left))
            return left->pblk + left->len;
    }

    if (index < map->count)
    {
        const struct ext4_extent_range *right = &map->ranges[index];
        if (iblock < right->lblk && right->pblk > 0)
            return right->pblk - 1;
    }

    return ext4_fs_inode_to_goal_block (inode_ref);
}

static int ext4_extent_free_new_blocks (struct ext4_inode_ref *inode_ref,
                                        ext4_fsblk_t           first,
                                        uint32_t               count)
{
    uint32_t i;
    int      rc;

    for (i = 0; i < count; ++i)
    {
        rc = ext4_balloc_free_block (inode_ref, first + i);
        if (rc != EOK)
            return rc;
    }

    return EOK;
}

static int ext4_extent_allocate_run (struct ext4_inode_ref *inode_ref,
                                     ext4_fsblk_t           goal,
                                     uint32_t               max_blocks,
                                     ext4_fsblk_t          *first_pblk,
                                     uint32_t              *allocated)
{
    ext4_fsblk_t blocknr = 0;
    uint32_t     count   = 0;
    bool         free    = false;
    int          rc;

    rc = ext4_balloc_try_alloc_block (inode_ref, goal, &free);
    if (rc != EOK)
        return rc;
    if (free)
    {
        blocknr = goal;
    }
    else
    {
        rc = ext4_balloc_alloc_block (inode_ref, goal, &blocknr);
        if (rc != EOK)
            return rc;
    }

    /* 只要后续块仍然空闲，就继续扩展连续分配段。 */
    count = 1;
    while (count < max_blocks)
    {
        rc = ext4_balloc_try_alloc_block (inode_ref, blocknr + count, &free);
        if (rc != EOK)
        {
            ext4_extent_free_new_blocks (inode_ref, blocknr, count);
            return rc;
        }
        if (!free)
            break;
        count++;
    }

    rc = ext4_extent_zero_blocks (inode_ref, blocknr, count);
    if (rc != EOK)
    {
        ext4_extent_free_new_blocks (inode_ref, blocknr, count);
        return rc;
    }

    *first_pblk = blocknr;
    *allocated  = count;
    return EOK;
}

static int ext4_extent_mutate_and_flush (struct ext4_inode_ref        *inode_ref,
                                         struct ext4_extent_map       *map,
                                         struct ext4_extent_block_list *old_metadata)
{
    struct ext4_extent_layout_info layout;
    int                            rc;

    ext4_extent_get_layout_info (inode_ref, &layout);
    /* 先把重建后的树刷回磁盘，再丢弃旧元数据列表。 */
    rc = flush_extent_map_to_disk (inode_ref, map, old_metadata, &layout);
    ext4_extent_block_list_fini (old_metadata);
    return rc;
}

void ext4_extent_tree_init (struct ext4_inode_ref *inode_ref)
{
    ext4_extent_root_init_header (inode_ref);
}

int ext4_extent_get_blocks (struct ext4_inode_ref *inode_ref,
                            ext4_lblk_t iblock, uint32_t max_blocks,
                            ext4_fsblk_t *result, bool create,
                            uint32_t *blocks_count)
{
    struct ext4_extent_map        map;
    struct ext4_extent_lookup     lookup;
    struct ext4_extent_block_list old_metadata = { 0 };
    struct ext4_extent_layout_info layout;
    int                           rc;

    if (max_blocks == 0)
        return EINVAL;

    rc = ext4_extent_map_init (&map);
    if (rc != EOK)
        return rc;

    rc = load_extent_map_from_disk (inode_ref, &map, &old_metadata, &layout);
    if (rc != EOK)
        goto out;

    rc = lookup_extent_range (&map, iblock, &lookup);
    if (rc != EOK)
        goto out;

    if (lookup.found)
    {
        uint32_t delta = iblock - lookup.range.lblk;
        uint32_t count = lookup.range.len - delta;

        if (count > max_blocks)
            count = max_blocks;

        if (ext4_extent_range_is_prealloc (&lookup.range))
        {
            /* 只把当前请求覆盖的那一段从未写入区间转成已写入区间。 */
            if (!create)
            {
                *result = 0;
                if (blocks_count)
                    *blocks_count = count;
                rc = EOK;
                goto out;
            }

            rc = ext4_extent_zero_blocks (inode_ref, lookup.range.pblk + delta, count);
            if (rc != EOK)
                goto out;

            if (iblock > map.ranges[lookup.index].lblk)
            {
                size_t written_index;
                rc = split_extent_range (&map, lookup.index, iblock, &written_index);
                if (rc != EOK)
                    goto out;
                lookup.index = written_index;
            }
            if (count < map.ranges[lookup.index].len)
            {
                rc = split_extent_range (&map, lookup.index, iblock + count, NULL);
                if (rc != EOK)
                    goto out;
            }
            map.ranges[lookup.index].flags &= ~EXT4_EXTENT_RANGE_UNWRITTEN;
            rc = merge_adjacent_extents (&map);
            if (rc != EOK)
                goto out;
            rc = ext4_extent_mutate_and_flush (inode_ref, &map, &old_metadata);
            if (rc != EOK)
                goto out_nofree;

            *result = lookup.range.pblk + delta;
            if (blocks_count)
                *blocks_count = count;
            goto out_nofree;
        }

        *result = lookup.range.pblk + delta;
        if (blocks_count)
            *blocks_count = count;
        rc = EOK;
        goto out;
    }

    if (!create)
    {
        *result = 0;
        if (blocks_count)
            *blocks_count = ext4_extent_hole_blocks (&map, lookup.index, iblock,
                                                     max_blocks);
        rc = EOK;
        goto out;
    }
    else
    {
        struct ext4_extent_range new_range;
        ext4_fsblk_t             goal;
        uint32_t                 count = ext4_extent_hole_blocks (&map, lookup.index,
                                                 iblock, max_blocks);

        /* 新映射先按单段插入，随后再和相邻区间合并。 */
        if (count == 0)
            count = 1;
        if (count > EXT4_EXTENT_MAX_WRITTEN_BLOCKS)
            count = EXT4_EXTENT_MAX_WRITTEN_BLOCKS;

        goal = ext4_extent_pick_goal (inode_ref, &map, lookup.index, iblock);
        rc   = ext4_extent_allocate_run (inode_ref, goal, count, &new_range.pblk,
                                         &new_range.len);
        if (rc != EOK)
            goto out;

        new_range.lblk  = iblock;
        new_range.flags = 0;

        rc = insert_extent_range (&map, &new_range);
        if (rc != EOK)
        {
            ext4_extent_free_new_blocks (inode_ref, new_range.pblk, new_range.len);
            goto out;
        }

        rc = merge_adjacent_extents (&map);
        if (rc != EOK)
        {
            ext4_extent_free_new_blocks (inode_ref, new_range.pblk, new_range.len);
            goto out;
        }

        rc = ext4_extent_mutate_and_flush (inode_ref, &map, &old_metadata);
        if (rc != EOK)
        {
            ext4_extent_free_new_blocks (inode_ref, new_range.pblk, new_range.len);
            goto out_nofree;
        }

        *result = new_range.pblk;
        if (blocks_count)
            *blocks_count = new_range.len;
        goto out_nofree;
    }

out:
    ext4_extent_block_list_fini (&old_metadata);
out_nofree:
    ext4_extent_map_fini (&map);
    return rc;
}

int ext4_extent_remove_space (struct ext4_inode_ref *inode_ref,
                              ext4_lblk_t from, ext4_lblk_t to)
{
    struct ext4_extent_map        map;
    struct ext4_extent_map        removed;
    struct ext4_extent_block_list old_metadata = { 0 };
    struct ext4_extent_layout_info layout;
    size_t                        i;
    int                           rc;

    if (from > to)
        return EOK;

    rc = ext4_extent_map_init (&map);
    if (rc != EOK)
        return rc;
    rc = ext4_extent_map_init (&removed);
    if (rc != EOK)
    {
        ext4_extent_map_fini (&map);
        return rc;
    }

    rc = load_extent_map_from_disk (inode_ref, &map, &old_metadata, &layout);
    if (rc != EOK)
        goto out;

    rc = remove_extent_range (&map, from, to, &removed);
    if (rc != EOK)
        goto out;

    rc = merge_adjacent_extents (&map);
    if (rc != EOK)
        goto out;

    rc = ext4_extent_mutate_and_flush (inode_ref, &map, &old_metadata);
    if (rc != EOK)
        goto out_nofree;

    for (i = 0; i < removed.count; ++i)
    {
        rc = ext4_balloc_free_blocks (inode_ref, removed.ranges[i].pblk,
                                      removed.ranges[i].len);
        if (rc != EOK)
            goto out_nofree;
    }

    goto out_nofree;

out:
    ext4_extent_block_list_fini (&old_metadata);
out_nofree:
    ext4_extent_map_fini (&removed);
    ext4_extent_map_fini (&map);
    return rc;
}
