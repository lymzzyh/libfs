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

#include <ext4_errno.h>

#include <stdlib.h>
#include <string.h>

static void ext4_extent_maple_free_node (struct ext4_extent_maple_node *node)
{
    uint16_t i;

    if (node == NULL)
        return;

    if (!node->leaf)
    {
        for (i = 0; i < node->nr; ++i)
            ext4_extent_maple_free_node (node->children[i]);
    }

    ext4_extent_safe_free (node);
}

static int ext4_extent_map_ensure_capacity (struct ext4_extent_map *map,
                                            size_t                  need)
{
    size_t new_capacity;
    void  *new_ranges;

    if (need <= map->capacity)
        return EOK;

    /* 通过倍增容量，控制插入和拆分时的均摊扩容成本。 */
    new_capacity = map->capacity ? map->capacity * 2 : 8;
    while (new_capacity < need)
        new_capacity *= 2;

    new_ranges = ext4_realloc (map->ranges,
                               new_capacity * sizeof (struct ext4_extent_range));
    if (new_ranges == NULL)
        return ENOMEM;

    map->ranges   = new_ranges;
    map->capacity = new_capacity;
    return EOK;
}

static int ext4_extent_map_insert_slot (struct ext4_extent_map         *map,
                                        size_t                          index,
                                        const struct ext4_extent_range *range)
{
    int rc = ext4_extent_map_ensure_capacity (map, map->count + 1);
    if (rc != EOK)
        return rc;

    if (index < map->count)
    {
        memmove (&map->ranges[index + 1], &map->ranges[index],
                 (map->count - index) * sizeof (struct ext4_extent_range));
    }

    map->ranges[index] = *range;
    map->count++;
    return EOK;
}

static void ext4_extent_map_remove_slot (struct ext4_extent_map *map,
                                         size_t                  index)
{
    if (index + 1 < map->count)
    {
        memmove (&map->ranges[index], &map->ranges[index + 1],
                 (map->count - index - 1) * sizeof (struct ext4_extent_range));
    }

    if (map->count)
        map->count--;
}

static int ext4_extent_map_rebuild_level (struct ext4_extent_maple_node **out,
                                          uint32_t                      *height,
                                          uint32_t                       first,
                                          uint32_t                       last)
{
    struct ext4_extent_maple_node *node;
    uint32_t                       child_first;
    uint32_t                       child_last;
    uint32_t                       width;
    uint16_t                       i;
    int                            rc;

    width = last - first;
    if (width == 0)
    {
        *out    = NULL;
        *height = 0;
        return EOK;
    }

    node = ext4_calloc (1, sizeof (*node));
    if (node == NULL)
        return ENOMEM;

    node->first_index = first;
    node->last_index  = last - 1;

    /* 叶子节点直接保存区间数组下标。 */
    if (width <= EXT4_EXTENT_MAPLE_FANOUT)
    {
        node->leaf = true;
        node->nr   = (uint16_t)width;
        for (i = 0; i < node->nr; ++i)
            node->pivot[i] = first + i;

        *out    = node;
        *height = 1;
        return EOK;
    }

    /* 内部节点把当前下标区间拆成尽量均匀的若干桶。 */
    node->leaf = false;
    child_first = first;
    for (i = 0; i < EXT4_EXTENT_MAPLE_FANOUT && child_first < last; ++i)
    {
        uint32_t remaining = last - child_first;
        uint32_t bucket = remaining / (EXT4_EXTENT_MAPLE_FANOUT - i);
        uint32_t rem    = remaining % (EXT4_EXTENT_MAPLE_FANOUT - i);
        uint32_t h      = 0;

        if (bucket == 0)
            bucket = 1;
        if (rem)
            bucket++;

        child_last = child_first + bucket;
        rc         = ext4_extent_map_rebuild_level (&node->children[i], &h,
                                                    child_first, child_last);
        if (rc != EOK)
        {
            ext4_extent_maple_free_node (node);
            return rc;
        }

        node->pivot[i] = child_last - 1;
        node->nr++;
        child_first = child_last;
        *height     = h + 1;
    }

    *out = node;
    return EOK;
}

static int ext4_extent_map_refresh_tree (struct ext4_extent_map *map)
{
    uint32_t height = 0;
    int      rc;

    ext4_extent_maple_free_node (map->root);
    map->root   = NULL;
    map->height = 0;

    /* 搜索树始终根据有序区间数组整体重建。 */
    rc = ext4_extent_map_rebuild_level (&map->root, &height, 0,
                                        (uint32_t)map->count);
    if (rc != EOK)
        return rc;

    map->height = height;
    return EOK;
}

int ext4_extent_map_init (struct ext4_extent_map *map)
{
    memset (map, 0, sizeof (*map));
    return EOK;
}

void ext4_extent_map_fini (struct ext4_extent_map *map)
{
    if (map == NULL)
        return;

    ext4_extent_maple_free_node (map->root);
    ext4_extent_safe_free (map->ranges);
    memset (map, 0, sizeof (*map));
}

int lookup_extent_range (struct ext4_extent_map    *map,
                         ext4_lblk_t                iblock,
                         struct ext4_extent_lookup *lookup)
{
    size_t lo = 0;
    size_t hi = map->count;

    lookup->found = false;
    lookup->index = map->count;
    memset (&lookup->range, 0, sizeof (lookup->range));

    /* 二分查找返回命中区间，或返回应插入的位置。 */
    while (lo < hi)
    {
        size_t                         mid   = lo + ((hi - lo) / 2);
        const struct ext4_extent_range *curr = &map->ranges[mid];
        ext4_lblk_t                     end  = ext4_extent_range_stop (curr);

        if (iblock < curr->lblk)
        {
            hi = mid;
        }
        else if (iblock >= end)
        {
            lo = mid + 1;
        }
        else
        {
            lookup->found = true;
            lookup->index = mid;
            lookup->range = *curr;
            return EOK;
        }
    }

    lookup->index = lo;
    return EOK;
}

int insert_extent_range (struct ext4_extent_map         *map,
                         const struct ext4_extent_range *range)
{
    struct ext4_extent_lookup lookup;
    size_t                    index;
    int                       rc;

    if (range->len == 0
        || range->len > ext4_extent_range_len_ceiling (range->flags))
        return EINVAL;

    rc = lookup_extent_range (map, range->lblk, &lookup);
    if (rc != EOK)
        return rc;
    if (lookup.found)
        return EINVAL;

    index = lookup.index;
    if (index > 0
        && ext4_extent_range_stop (&map->ranges[index - 1]) > range->lblk)
        return EINVAL;
    if (index < map->count
        && ext4_extent_range_stop (range) > map->ranges[index].lblk)
        return EINVAL;

    rc = ext4_extent_map_insert_slot (map, index, range);
    if (rc != EOK)
        return rc;

    return ext4_extent_map_refresh_tree (map);
}

int split_extent_range (struct ext4_extent_map *map, size_t index,
                        ext4_lblk_t split_at, size_t *right_index)
{
    struct ext4_extent_range right;
    struct ext4_extent_range *left;
    uint32_t                  left_len;
    int                       rc;

    if (index >= map->count)
        return EINVAL;

    left = &map->ranges[index];
    if (split_at <= left->lblk || split_at >= ext4_extent_range_stop (left))
        return EINVAL;

    left_len   = split_at - left->lblk;
    right.lblk = split_at;
    right.len  = left->len - left_len;
    right.pblk = left->pblk + left_len;
    right.flags = left->flags;

    left->len = left_len;

    rc = ext4_extent_map_insert_slot (map, index + 1, &right);
    if (rc != EOK)
    {
        left->len = left_len + right.len;
        return rc;
    }

    rc = ext4_extent_map_refresh_tree (map);
    if (rc != EOK)
        return rc;

    if (right_index)
        *right_index = index + 1;
    return EOK;
}

int remove_extent_range (struct ext4_extent_map *map, ext4_lblk_t from,
                         ext4_lblk_t to, struct ext4_extent_map *removed)
{
    size_t i = 0;

    if (from > to)
        return EOK;

    /* 被删掉的片段单独拷出，供调用方稍后释放对应数据块。 */
    while (i < map->count)
    {
        struct ext4_extent_range curr = map->ranges[i];
        ext4_lblk_t              curr_end;
        ext4_lblk_t              cut_from;
        ext4_lblk_t              cut_to;
        struct ext4_extent_range removed_part;
        int                      rc;

        curr_end = ext4_extent_range_stop (&curr);
        if (curr_end <= from)
        {
            ++i;
            continue;
        }
        if (curr.lblk > to)
            break;

        cut_from = curr.lblk > from ? curr.lblk : from;
        cut_to   = (curr_end - 1) < to ? (curr_end - 1) : to;
        if (cut_from > cut_to)
        {
            ++i;
            continue;
        }

        removed_part.lblk  = cut_from;
        removed_part.len   = cut_to - cut_from + 1;
        removed_part.pblk  = curr.pblk + (cut_from - curr.lblk);
        removed_part.flags = curr.flags;
        rc = ext4_extent_map_insert_slot (removed, removed->count, &removed_part);
        if (rc != EOK)
            return rc;

        if (cut_from == curr.lblk && cut_to == curr_end - 1)
        {
            ext4_extent_map_remove_slot (map, i);
            continue;
        }

        if (cut_from == curr.lblk)
        {
            map->ranges[i].lblk = cut_to + 1;
            map->ranges[i].pblk = removed_part.pblk + removed_part.len;
            map->ranges[i].len  = curr_end - (cut_to + 1);
            ++i;
            continue;
        }

        if (cut_to == curr_end - 1)
        {
            map->ranges[i].len = cut_from - curr.lblk;
            ++i;
            continue;
        }

        map->ranges[i].len = cut_from - curr.lblk;
        curr.lblk          = cut_to + 1;
        curr.pblk          = removed_part.pblk + removed_part.len;
        curr.len           = curr_end - curr.lblk;
        rc = ext4_extent_map_insert_slot (map, i + 1, &curr);
        if (rc != EOK)
            return rc;
        i += 2;
    }

    if (removed->count)
    {
        int rc = ext4_extent_map_refresh_tree (removed);
        if (rc != EOK)
            return rc;
    }

    return ext4_extent_map_refresh_tree (map);
}

int merge_adjacent_extents (struct ext4_extent_map *map)
{
    size_t i = 0;

    /* 只有逻辑连续且物理连续时才允许合并。 */
    while (i + 1 < map->count)
    {
        struct ext4_extent_range *left  = &map->ranges[i];
        struct ext4_extent_range *right = &map->ranges[i + 1];
        uint32_t                  max_len;

        max_len = ext4_extent_range_len_ceiling (left->flags);
        if (left->flags == right->flags
            && ext4_extent_range_stop (left) == right->lblk
            && (left->pblk + left->len) == right->pblk
            && (left->len + right->len) <= max_len)
        {
            left->len += right->len;
            ext4_extent_map_remove_slot (map, i + 1);
            continue;
        }

        ++i;
    }

    return ext4_extent_map_refresh_tree (map);
}
