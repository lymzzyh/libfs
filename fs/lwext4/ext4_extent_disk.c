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
#include <ext4_crc32.h>
#include <ext4_errno.h>

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

struct ext4_extent_node_ref
{
    ext4_lblk_t  first_block;
    ext4_fsblk_t block;
};

struct ext4_extent_free_plan
{
    struct ext4_extent_block_list blocks;
    bool                          active;
};

static int
ext4_extent_validate_node_layout (struct ext4_extent_header *eh,
                                  size_t                     block_size,
                                  uint16_t                   expected_depth,
                                  bool                       has_tail,
                                  const char               **error_msg)
{
    size_t entries_bytes;

    if (error_msg)
        *error_msg = NULL;

    if (eh == NULL)
    {
        if (error_msg)
            *error_msg = "missing extent header";
        return EINVAL;
    }

    if (to_le16 (eh->magic) != EXT4_EXTENT_MAGIC)
    {
        if (error_msg)
            *error_msg = "invalid magic";
        return EIO;
    }

    if (to_le16 (eh->depth) != expected_depth)
    {
        if (error_msg)
            *error_msg = "unexpected eh_depth";
        return EIO;
    }

    if (to_le16 (eh->max_entries_count) == 0)
    {
        if (error_msg)
            *error_msg = "invalid eh_max";
        return EIO;
    }

    if (to_le16 (eh->entries_count) > to_le16 (eh->max_entries_count))
    {
        if (error_msg)
            *error_msg = "invalid eh_entries";
        return EIO;
    }

    /* 先约束头部声明的有效载荷范围，再去信任条目指针。 */
    entries_bytes = sizeof (struct ext4_extent_header)
                    + (size_t)to_le16 (eh->max_entries_count)
                          * ((expected_depth == 0) ? sizeof (struct ext4_extent)
                                                   : sizeof (struct ext4_extent_index));
    if (entries_bytes > block_size)
    {
        if (error_msg)
            *error_msg = "extent node exceeds block size";
        return EIO;
    }

    if (has_tail)
    {
        size_t tail_offset = EXT4_EXTENT_NODE_TAIL_OFFSET (eh);

        if (tail_offset + sizeof (struct ext4_extent_tail) > block_size)
        {
            if (error_msg)
                *error_msg = "extent tail exceeds block size";
            return EIO;
        }
    }

    return EOK;
}

static uint32_t
ext4_extent_block_checksum (struct ext4_inode_ref      *inode_ref,
                            ext4_fsblk_t                blocknr __unused,
                            struct ext4_extent_header  *header,
                            uint32_t                    block_size)
{
    struct ext4_sblock      *sb = &inode_ref->fs->sb;
    struct ext4_extent_tail *tail;
    uint32_t                 checksum;
    uint32_t                 ino_index;
    uint32_t                 ino_gen;
    uint32_t                 orig;

    if (!ext4_sb_feature_ro_com (sb, EXT4_FRO_COM_METADATA_CSUM))
        return 0;

    /* 校验和字段本身不参与 CRC 计算输入。 */
    tail = (struct ext4_extent_tail *)((char *)header
                                       + EXT4_EXTENT_NODE_TAIL_OFFSET (header));
    orig = tail->et_checksum;
    tail->et_checksum = 0;

    checksum  = ext4_crc32c (EXT4_CRC32_INIT, sb->uuid, sizeof (sb->uuid));
    ino_index = to_le32 (inode_ref->index);
    ino_gen   = to_le32 (ext4_inode_get_generation (inode_ref->inode));
    checksum  = ext4_crc32c (checksum, &ino_index, sizeof (ino_index));
    checksum  = ext4_crc32c (checksum, &ino_gen, sizeof (ino_gen));
    checksum = ext4_crc32c (checksum, header, block_size);

    tail->et_checksum = orig;
    return checksum;
}

static int ext4_extent_validate_entries (struct ext4_extent_header *header,
                                         uint16_t                   expected_depth)
{
    uint16_t i;
    uint16_t entries = to_le16 (header->entries_count);

    /* 叶子节点中的区间必须非空且严格有序。 */
    if (expected_depth == 0)
    {
        struct ext4_extent *extent = EXT4_EXTENT_LEAF_ENTRIES (header);

        for (i = 0; i < entries; ++i)
        {
            uint32_t len = ext4_extent_decoded_len (&extent[i]);

            if (len == 0)
                return EIO;
            if (i > 0)
            {
                uint32_t prev_end
                    = extent[i - 1].first_block
                      + ext4_extent_decoded_len (&extent[i - 1]);
                if (to_le32 (extent[i].first_block) < prev_end)
                    return EIO;
            }
        }
    }
    else
    {
        /* 索引节点必须按升序指向有效子节点。 */
        struct ext4_extent_index *index = EXT4_EXTENT_INDEX_ENTRIES (header);

        for (i = 0; i < entries; ++i)
        {
            ext4_fsblk_t child = ((ext4_fsblk_t)to_le16 (index[i].leaf_hi) << 32)
                                 | to_le32 (index[i].leaf_lo);
            if (child == 0)
                return EIO;
            if (i > 0
                && to_le32 (index[i].first_block)
                       <= to_le32 (index[i - 1].first_block))
                return EIO;
        }
    }

    return EOK;
}

static int ext4_extent_block_list_free_all (struct ext4_inode_ref *inode_ref,
                                            struct ext4_extent_block_list *list)
{
    size_t i;
    int    rc;

    for (i = 0; i < list->count; ++i)
    {
        rc = ext4_balloc_free_block (inode_ref, list->blocks[i]);
        if (rc != EOK)
            return rc;
    }

    return EOK;
}

static int ext4_extent_node_ref_push (struct ext4_extent_node_ref **refs,
                                      size_t                       *count,
                                      size_t                       *capacity,
                                      ext4_lblk_t                   first,
                                      ext4_fsblk_t                  block)
{
    size_t                     new_capacity;
    void                      *new_refs;
    struct ext4_extent_node_ref *items;

    if (*count == *capacity)
    {
        new_capacity = *capacity ? (*capacity * 2) : 8;
        new_refs = ext4_realloc (*refs,
                                 new_capacity * sizeof (struct ext4_extent_node_ref));
        if (new_refs == NULL)
            return ENOMEM;

        *refs     = new_refs;
        *capacity = new_capacity;
    }

    items = *refs;
    items[*count].first_block = first;
    items[*count].block       = block;
    (*count)++;
    return EOK;
}

static uint16_t ext4_extent_root_capacity (void)
{
    return (uint16_t)((sizeof (((struct ext4_inode *)0)->blocks)
                       - sizeof (struct ext4_extent_header))
                      / sizeof (struct ext4_extent));
}

static uint16_t ext4_extent_block_capacity (uint32_t block_size)
{
    return (uint16_t)((block_size - sizeof (struct ext4_extent_header)
                       - sizeof (struct ext4_extent_tail))
                      / sizeof (struct ext4_extent));
}

void ext4_extent_get_layout_info (struct ext4_inode_ref          *inode_ref,
                                  struct ext4_extent_layout_info *layout)
{
    uint32_t block_size = ext4_sb_get_block_size (&inode_ref->fs->sb);

    layout->root_leaf_capacity  = ext4_extent_root_capacity ();
    layout->root_index_capacity = ext4_extent_root_capacity ();
    layout->leaf_capacity       = ext4_extent_block_capacity (block_size);
    layout->index_capacity      = ext4_extent_block_capacity (block_size);
    layout->generation
        = to_le32 (ext4_inode_get_extent_header (inode_ref->inode)->generation);
}

int ext4_extent_block_list_push (struct ext4_extent_block_list *list,
                                 ext4_fsblk_t                  block)
{
    size_t new_capacity;
    void  *new_blocks;

    if (list->count == list->capacity)
    {
        new_capacity = list->capacity ? (list->capacity * 2) : 8;
        new_blocks   = ext4_realloc (list->blocks,
                                   new_capacity * sizeof (ext4_fsblk_t));
        if (new_blocks == NULL)
            return ENOMEM;

        list->blocks    = new_blocks;
        list->capacity  = new_capacity;
    }

    list->blocks[list->count++] = block;
    return EOK;
}

void ext4_extent_block_list_fini (struct ext4_extent_block_list *list)
{
    if (list == NULL)
        return;

    ext4_extent_safe_free (list->blocks);
    memset (list, 0, sizeof (*list));
}

static int ext4_extent_load_node (struct ext4_inode_ref          *inode_ref,
                                  struct ext4_extent_map         *map,
                                  struct ext4_extent_block_list  *old_metadata,
                                  struct ext4_extent_layout_info *layout,
                                  struct ext4_extent_header      *header,
                                  uint16_t                        expected_depth,
                                  ext4_fsblk_t                    blocknr,
                                  bool                            external)
{
    uint16_t entries;
    int      rc;
    const char *error_msg = NULL;

    rc = ext4_extent_validate_node_layout (header,
                                           external
                                               ? ext4_sb_get_block_size (&inode_ref->fs->sb)
                                               : sizeof (inode_ref->inode->blocks),
                                           expected_depth, external, &error_msg);
    if (rc != EOK)
        return rc;

    if (external)
    {
        uint16_t max_entries = to_le16 (header->max_entries_count);
        uint16_t expected_max
            = (expected_depth == 0) ? layout->leaf_capacity : layout->index_capacity;
        struct ext4_extent_tail *tail;
        uint32_t                 checksum;

        if (max_entries > expected_max)
            return EIO;

        /* 记录旧的元数据块，待重写完成后统一释放。 */
        if (old_metadata)
        {
            rc = ext4_extent_block_list_push (old_metadata, blocknr);
            if (rc != EOK)
                return rc;
        }

        if (ext4_sb_feature_ro_com (&inode_ref->fs->sb, EXT4_FRO_COM_METADATA_CSUM))
        {
            tail = (struct ext4_extent_tail *)((char *)header
                                               + EXT4_EXTENT_NODE_TAIL_OFFSET (header));
            checksum = ext4_extent_block_checksum (
                inode_ref, blocknr, header,
                ext4_sb_get_block_size (&inode_ref->fs->sb));
            if (tail->et_checksum != to_le32 (checksum))
                return EIO;
        }
    }
    else if (to_le16 (header->max_entries_count) > layout->root_leaf_capacity)
    {
        return EIO;
    }

    rc = ext4_extent_validate_entries (header, expected_depth);
    if (rc != EOK)
        return rc;

    entries = to_le16 (header->entries_count);
    if (expected_depth == 0)
    {
        struct ext4_extent *extent = EXT4_EXTENT_LEAF_ENTRIES (header);
        uint16_t            i;

        /* 叶子条目会展开成规范的内存区间数组。 */
        for (i = 0; i < entries; ++i)
        {
            struct ext4_extent_range range;

            range.lblk  = to_le32 (extent[i].first_block);
            range.len   = ext4_extent_decoded_len (&extent[i]);
            range.pblk  = ext4_extent_decode_pblock (&extent[i]);
            range.flags = EXT4_EXTENT_HAS_UNWRITTEN_BIT (&extent[i])
                              ? EXT4_EXTENT_RANGE_UNWRITTEN
                              : 0;

            rc = insert_extent_range (map, &range);
            if (rc != EOK)
                return rc;
        }

        return EOK;
    }
    else
    {
        struct ext4_extent_index *index = EXT4_EXTENT_INDEX_ENTRIES (header);
        uint16_t                  i;

        /* 内部节点递归装载，最终压平成 map->ranges。 */
        for (i = 0; i < entries; ++i)
        {
            struct ext4_block         block;
            struct ext4_extent_header *child;
            ext4_fsblk_t               child_block;

            child_block = ((ext4_fsblk_t)to_le16 (index[i].leaf_hi) << 32)
                          | to_le32 (index[i].leaf_lo);
            if (child_block == 0
                || child_block >= ext4_sb_get_blocks_cnt (&inode_ref->fs->sb))
                return EIO;

            rc = ext4_trans_block_get (inode_ref->fs->bdev, &block, child_block);
            if (rc != EOK)
                return rc;

            child = (struct ext4_extent_header *)block.data;
            rc = ext4_extent_load_node (inode_ref, map, old_metadata, layout,
                                        child, expected_depth - 1, child_block,
                                        true);
            {
                int rc2 = ext4_block_set (inode_ref->fs->bdev, &block);
                if (rc == EOK && rc2 != EOK)
                    rc = rc2;
            }
            if (rc != EOK)
                return rc;
        }

        return EOK;
    }
}

int load_extent_map_from_disk (struct ext4_inode_ref          *inode_ref,
                               struct ext4_extent_map         *map,
                               struct ext4_extent_block_list  *old_metadata,
                               struct ext4_extent_layout_info *layout)
{
    struct ext4_extent_header *root;

    ext4_extent_get_layout_info (inode_ref, layout);
    root = ext4_inode_get_extent_header (inode_ref->inode);

    return ext4_extent_load_node (inode_ref, map, old_metadata, layout, root,
                                  to_le16 (root->depth), 0, false);
}

static void ext4_extent_fill_header (struct ext4_extent_header *header,
                                     uint16_t                   entries,
                                     uint16_t                   max_entries,
                                     uint16_t                   depth,
                                     uint32_t                   generation)
{
    header->magic             = to_le16 (EXT4_EXTENT_MAGIC);
    header->entries_count     = to_le16 (entries);
    header->max_entries_count = to_le16 (max_entries);
    header->depth             = to_le16 (depth);
    header->generation        = to_le32 (generation);
}

static int ext4_extent_write_node (struct ext4_inode_ref         *inode_ref,
                                   ext4_fsblk_t                   blocknr,
                                   void                          *payload,
                                   uint32_t                       block_size)
{
    struct ext4_block         block;
    struct ext4_extent_header *header;
    int                        rc;

    rc = ext4_trans_block_get_noread (inode_ref->fs->bdev, &block, blocknr);
    if (rc != EOK)
        return rc;

    /* 先在外部准备好完整内容，再写入新的事务块。 */
    memcpy (block.data, payload, block_size);
    header = (struct ext4_extent_header *)block.data;
    if (ext4_sb_feature_ro_com (&inode_ref->fs->sb, EXT4_FRO_COM_METADATA_CSUM))
    {
        struct ext4_extent_tail *tail
            = (struct ext4_extent_tail *)((char *)header
                                          + EXT4_EXTENT_NODE_TAIL_OFFSET (header));
        tail->et_checksum
            = to_le32 (ext4_extent_block_checksum (inode_ref, blocknr, header,
                                                   block_size));
    }

    ext4_trans_set_block_dirty (block.buf);
    return ext4_block_set (inode_ref->fs->bdev, &block);
}

static int ext4_extent_build_leaf_nodes (
    struct ext4_inode_ref               *inode_ref,
    struct ext4_extent_map              *map,
    const struct ext4_extent_layout_info *layout,
    ext4_fsblk_t                       **allocated_blocks,
    size_t                               allocated_count,
    size_t                              *allocated_index,
    struct ext4_extent_node_ref       **out_refs,
    size_t                              *out_count)
{
    uint32_t block_size = ext4_sb_get_block_size (&inode_ref->fs->sb);
    size_t   leaf_count = (map->count + layout->leaf_capacity - 1)
                        / layout->leaf_capacity;
    size_t   leaf_idx;
    size_t   ref_capacity = 0;
    struct ext4_extent_node_ref *refs = NULL;

    /* 先生成承载数据的叶子块，供上层索引节点回指。 */
    for (leaf_idx = 0; leaf_idx < leaf_count; ++leaf_idx)
    {
        size_t start = leaf_idx * layout->leaf_capacity;
        size_t entries = map->count - start;
        struct ext4_extent_header *header;
        struct ext4_extent        *extent;
        uint16_t                   i;
        uint8_t                   *buf;
        ext4_fsblk_t               blocknr;
        int                        rc;

        if (entries > layout->leaf_capacity)
            entries = layout->leaf_capacity;
        if (*allocated_index >= allocated_count)
            return EIO;

        blocknr = (*allocated_blocks)[(*allocated_index)++];
        buf     = ext4_calloc (1, block_size);
        if (buf == NULL)
            return ENOMEM;

        header = (struct ext4_extent_header *)buf;
        ext4_extent_fill_header (header, (uint16_t)entries, layout->leaf_capacity,
                                 0, layout->generation);
        extent = EXT4_EXTENT_LEAF_ENTRIES (header);
        for (i = 0; i < entries; ++i)
        {
            const struct ext4_extent_range *range = &map->ranges[start + i];
            extent[i].first_block = to_le32 (range->lblk);
            ext4_extent_encode_len (&extent[i], range->len,
                                    ext4_extent_range_is_prealloc (range));
            ext4_extent_encode_pblock (&extent[i], range->pblk);
        }

        rc = ext4_extent_write_node (inode_ref, blocknr, buf, block_size);
        ext4_extent_safe_free (buf);
        if (rc != EOK)
            return rc;

        rc = ext4_extent_node_ref_push (&refs, out_count, &ref_capacity,
                                        map->ranges[start].lblk, blocknr);
        if (rc != EOK)
        {
            ext4_extent_safe_free (refs);
            return rc;
        }
    }

    *out_refs = refs;
    return EOK;
}

static int ext4_extent_build_index_nodes (
    struct ext4_inode_ref                *inode_ref,
    const struct ext4_extent_layout_info *layout,
    struct ext4_extent_node_ref          *child_refs,
    size_t                                child_count,
    uint16_t                              depth,
    ext4_fsblk_t                        **allocated_blocks,
    size_t                                allocated_count,
    size_t                               *allocated_index,
    struct ext4_extent_node_ref        **out_refs,
    size_t                               *out_count)
{
    uint32_t block_size = ext4_sb_get_block_size (&inode_ref->fs->sb);
    size_t   parent_count = (child_count + layout->index_capacity - 1)
                          / layout->index_capacity;
    size_t   parent_idx;
    size_t   ref_capacity = 0;
    struct ext4_extent_node_ref *refs = NULL;

    *out_count = 0;
    /* 每一轮消耗当前层，并产出上一层父节点。 */
    for (parent_idx = 0; parent_idx < parent_count; ++parent_idx)
    {
        size_t start = parent_idx * layout->index_capacity;
        size_t entries = child_count - start;
        struct ext4_extent_header *header;
        struct ext4_extent_index  *index;
        uint16_t                   i;
        uint8_t                   *buf;
        ext4_fsblk_t               blocknr;
        int                        rc;

        if (entries > layout->index_capacity)
            entries = layout->index_capacity;
        if (*allocated_index >= allocated_count)
        {
            ext4_extent_safe_free (refs);
            return EIO;
        }

        blocknr = (*allocated_blocks)[(*allocated_index)++];
        buf     = ext4_calloc (1, block_size);
        if (buf == NULL)
        {
            ext4_extent_safe_free (refs);
            return ENOMEM;
        }

        header = (struct ext4_extent_header *)buf;
        ext4_extent_fill_header (header, (uint16_t)entries, layout->index_capacity,
                                 depth, layout->generation);
        index = EXT4_EXTENT_INDEX_ENTRIES (header);
        for (i = 0; i < entries; ++i)
        {
            const struct ext4_extent_node_ref *child = &child_refs[start + i];
            index[i].first_block = to_le32 (child->first_block);
            index[i].leaf_hi     = to_le16 ((uint16_t)(child->block >> 32));
            index[i].leaf_lo     = to_le32 ((uint32_t)child->block);
            index[i].padding     = 0;
        }

        rc = ext4_extent_write_node (inode_ref, blocknr, buf, block_size);
        ext4_extent_safe_free (buf);
        if (rc != EOK)
        {
            ext4_extent_safe_free (refs);
            return rc;
        }

        rc = ext4_extent_node_ref_push (&refs, out_count, &ref_capacity,
                                        child_refs[start].first_block, blocknr);
        if (rc != EOK)
        {
            ext4_extent_safe_free (refs);
            return rc;
        }
    }

    *out_refs = refs;
    return EOK;
}

static uint16_t ext4_extent_required_depth (size_t count,
                                            const struct ext4_extent_layout_info *layout)
{
    size_t   blocks;
    uint16_t depth = 0;

    if (count <= layout->root_leaf_capacity)
        return 0;

    /* depth 只统计内联根节点之下的外部索引层数。 */
    blocks = (count + layout->leaf_capacity - 1) / layout->leaf_capacity;
    depth  = 1;
    while (blocks > layout->root_index_capacity)
    {
        blocks = (blocks + layout->index_capacity - 1) / layout->index_capacity;
        depth++;
    }

    return depth;
}

static size_t ext4_extent_metadata_block_count (
    size_t count, const struct ext4_extent_layout_info *layout, uint16_t depth)
{
    size_t level_blocks;
    size_t total = 0;
    uint16_t level;

    if (depth == 0)
        return 0;

    /* 统计构造目标深度所需的全部外部元数据节点。 */
    level_blocks = (count + layout->leaf_capacity - 1) / layout->leaf_capacity;
    total += level_blocks;
    for (level = 1; level < depth; ++level)
    {
        level_blocks = (level_blocks + layout->index_capacity - 1)
                     / layout->index_capacity;
        total += level_blocks;
    }

    return total;
}

static int ext4_extent_root_write_inline (struct ext4_inode_ref                *inode_ref,
                                          struct ext4_extent_map               *map,
                                          const struct ext4_extent_layout_info *layout)
{
    struct ext4_extent_header *header;
    struct ext4_extent        *extent;
    size_t                     i;

    memset (inode_ref->inode->blocks, 0, sizeof (inode_ref->inode->blocks));
    header = ext4_inode_get_extent_header (inode_ref->inode);
    ext4_extent_fill_header (header, (uint16_t)map->count,
                             layout->root_leaf_capacity, 0, layout->generation);
    extent = EXT4_EXTENT_LEAF_ENTRIES (header);
    /* 小树完全保存在 inode->blocks 内。 */
    for (i = 0; i < map->count; ++i)
    {
        extent[i].first_block = to_le32 (map->ranges[i].lblk);
        ext4_extent_encode_len (&extent[i], map->ranges[i].len,
                                ext4_extent_range_is_prealloc (&map->ranges[i]));
        ext4_extent_encode_pblock (&extent[i], map->ranges[i].pblk);
    }

    inode_ref->dirty = true;
    return EOK;
}

int rebuild_extent_root_and_index_blocks (
    struct ext4_inode_ref                *inode_ref,
    struct ext4_extent_map               *map,
    const struct ext4_extent_block_list  *old_metadata,
    const struct ext4_extent_layout_info *layout)
{
    uint16_t                    depth;
    size_t                      new_block_count;
    struct ext4_extent_block_list allocated = { 0 };
    struct ext4_extent_node_ref *child_refs = NULL;
    size_t                       child_count = 0;
    size_t                       alloc_index = 0;
    int                          rc          = EOK;

    (void)old_metadata;

    depth           = ext4_extent_required_depth (map->count, layout);
    new_block_count = ext4_extent_metadata_block_count (map->count, layout, depth);

    /* 在写新树前，先把全部元数据块一次性分配出来。 */
    while (allocated.count < new_block_count)
    {
        ext4_fsblk_t goal;
        ext4_fsblk_t blocknr;

        goal = ext4_fs_inode_to_goal_block (inode_ref);
        rc   = ext4_balloc_alloc_block (inode_ref, goal, &blocknr);
        if (rc != EOK)
            goto fail;

        rc = ext4_extent_block_list_push (&allocated, blocknr);
        if (rc != EOK)
            goto fail;
    }

    if (depth == 0)
    {
        rc = ext4_extent_root_write_inline (inode_ref, map, layout);
        if (rc != EOK)
            goto fail;
    }
    else
    {
        struct ext4_extent_header *root;
        struct ext4_extent_index  *root_index;
        uint16_t                   current_depth = 0;

        rc = ext4_extent_build_leaf_nodes (inode_ref, map, layout, &allocated.blocks,
                                           allocated.count, &alloc_index,
                                           &child_refs, &child_count);
        if (rc != EOK)
            goto fail;

        /* child_refs 始终表示当前正在向上拼装的那一层。 */
        current_depth = 1;
        while (current_depth < depth)
        {
            struct ext4_extent_node_ref *parent_refs = NULL;
            size_t                       parent_count = 0;

            rc = ext4_extent_build_index_nodes (
                inode_ref, layout, child_refs, child_count, current_depth,
                &allocated.blocks, allocated.count, &alloc_index, &parent_refs,
                &parent_count);
            ext4_extent_safe_free (child_refs);
            child_refs  = parent_refs;
            child_count = parent_count;
            if (rc != EOK)
                goto fail;
            current_depth++;
        }

        memset (inode_ref->inode->blocks, 0, sizeof (inode_ref->inode->blocks));
        root = ext4_inode_get_extent_header (inode_ref->inode);
        ext4_extent_fill_header (root, (uint16_t)child_count,
                                 layout->root_index_capacity, depth,
                                 layout->generation);
        root_index = EXT4_EXTENT_INDEX_ENTRIES (root);
        for (size_t i = 0; i < child_count; ++i)
        {
            root_index[i].first_block = to_le32 (child_refs[i].first_block);
            root_index[i].leaf_hi     = to_le16 ((uint16_t)(child_refs[i].block >> 32));
            root_index[i].leaf_lo     = to_le32 ((uint32_t)child_refs[i].block);
            root_index[i].padding     = 0;
        }
        inode_ref->dirty = true;
    }

    /* 旧元数据由调用方在新树写稳后再释放。 */
    ext4_extent_safe_free (child_refs);
    ext4_extent_block_list_fini (&allocated);
    return EOK;

fail:
    ext4_extent_safe_free (child_refs);
    ext4_extent_block_list_free_all (inode_ref, &allocated);
    ext4_extent_block_list_fini (&allocated);
    return rc;
}

int flush_extent_map_to_disk (struct ext4_inode_ref                *inode_ref,
                              struct ext4_extent_map               *map,
                              const struct ext4_extent_block_list  *old_metadata,
                              const struct ext4_extent_layout_info *layout)
{
    int rc;

    rc = rebuild_extent_root_and_index_blocks (inode_ref, map, old_metadata, layout);
    if (rc != EOK)
        return rc;

    if (old_metadata && old_metadata->count)
        return ext4_extent_block_list_free_all (inode_ref,
                                                (struct ext4_extent_block_list *)old_metadata);

    return EOK;
}
