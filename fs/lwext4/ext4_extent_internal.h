#ifndef EXT4_EXTENT_INTERNAL_H_
#define EXT4_EXTENT_INTERNAL_H_

#include <stddef.h>
#include <stdlib.h>

#include <ext4_blockdev.h>
#include <ext4_fs.h>
#include <ext4_inode.h>
#include <ext4_misc.h>
#include <ext4_super.h>
#include <ext4_trans.h>
#include <ext4_types.h>

/*
 * 私有 extent 树辅助定义，供内存视图和磁盘编码路径共享。
 * 这些声明刻意不暴露到公共头文件中。
 */

#define EXT4_EXTENT_UNWRITTEN_BIT        (1u << 15)
#define EXT4_EXTENT_MAX_WRITTEN_BLOCKS   (1u << 15)
#define EXT4_EXTENT_MAX_UNWRITTEN_BLOCKS (EXT4_EXTENT_MAX_WRITTEN_BLOCKS - 1u)

/* 磁盘上的长度字段使用最高位标记未写入区间。 */
#define EXT4_EXTENT_RAW_LEN(ex) to_le16 ((ex)->block_count)
#define EXT4_EXTENT_DATA_LEN(ex)                                               \
    (EXT4_EXTENT_RAW_LEN (ex) & ~(EXT4_EXTENT_UNWRITTEN_BIT))
#define EXT4_EXTENT_HAS_UNWRITTEN_BIT(ex)                                      \
    (EXT4_EXTENT_RAW_LEN (ex) > EXT4_EXTENT_MAX_WRITTEN_BLOCKS)

#pragma pack(push, 1)

struct ext4_extent_tail
{
    uint32_t et_checksum;
};

struct ext4_extent
{
    uint32_t first_block;
    uint16_t block_count;
    uint16_t start_hi;
    uint32_t start_lo;
};

struct ext4_extent_index
{
    uint32_t first_block;
    uint32_t leaf_lo;
    uint16_t leaf_hi;
    uint16_t padding;
};

struct ext4_extent_header
{
    uint16_t magic;
    uint16_t entries_count;
    uint16_t max_entries_count;
    uint16_t depth;
    uint32_t generation;
};

#pragma pack(pop)

#define EXT4_EXTENT_MAGIC 0xF30A

#define EXT4_EXTENT_LEAF_ENTRIES(header)                                       \
    ((struct ext4_extent *)(((char *)(header))                                 \
                            + sizeof (struct ext4_extent_header)))

#define EXT4_EXTENT_INDEX_ENTRIES(header)                                      \
    ((struct ext4_extent_index *)(((char *)(header))                           \
                                  + sizeof (struct ext4_extent_header)))

#define EXT4_EXTENT_NODE_TAIL_OFFSET(hdr)                                      \
    (sizeof (struct ext4_extent_header)                                        \
     + (sizeof (struct ext4_extent) * to_le16 ((hdr)->max_entries_count)))

/*
 * 内存视图由有序区间数组和紧凑搜索树组成。
 * 每次修改后重建搜索树，而不是做原地更新。
 */
#define EXT4_EXTENT_MAPLE_FANOUT 8
#define EXT4_EXTENT_RANGE_UNWRITTEN 0x0001u

struct ext4_extent_range
{
    ext4_lblk_t  lblk;
    uint32_t     len;
    ext4_fsblk_t pblk;
    uint16_t     flags;
};

struct ext4_extent_lookup
{
    bool                     found;
    size_t                   index;
    struct ext4_extent_range range;
};

struct ext4_extent_maple_node
{
    bool     leaf;
    uint16_t nr;
    uint32_t first_index;
    uint32_t last_index;
    ext4_lblk_t pivot[EXT4_EXTENT_MAPLE_FANOUT];
    struct ext4_extent_maple_node *children[EXT4_EXTENT_MAPLE_FANOUT];
};

struct ext4_extent_map
{
    struct ext4_extent_range     *ranges;
    size_t                        count;
    size_t                        capacity;
    struct ext4_extent_maple_node *root;
    uint32_t                      height;
};

struct ext4_extent_block_list
{
    ext4_fsblk_t *blocks;
    size_t        count;
    size_t        capacity;
};

struct ext4_extent_layout_info
{
    uint16_t root_leaf_capacity;
    uint16_t root_index_capacity;
    uint16_t leaf_capacity;
    uint16_t index_capacity;
    uint32_t generation;
};

static inline uint32_t
ext4_extent_decoded_len (const struct ext4_extent *record)
{
    return EXT4_EXTENT_HAS_UNWRITTEN_BIT (record)
               ? EXT4_EXTENT_DATA_LEN (record)
               : EXT4_EXTENT_RAW_LEN (record);
}

static inline void
ext4_extent_encode_len (struct ext4_extent *record, uint32_t len, bool unwritten)
{
    record->block_count = to_le16 ((uint16_t)len);
    if (unwritten)
        record->block_count |= to_le16 ((uint16_t)EXT4_EXTENT_UNWRITTEN_BIT);
}

static inline ext4_fsblk_t
ext4_extent_decode_pblock (const struct ext4_extent *record)
{
    return ((ext4_fsblk_t)to_le16 (record->start_hi) << 32)
           | to_le32 (record->start_lo);
}

static inline void
ext4_extent_encode_pblock (struct ext4_extent *record, ext4_fsblk_t pblk)
{
    record->start_hi = to_le16 ((uint16_t)(pblk >> 32));
    record->start_lo = to_le32 ((uint32_t)pblk);
}

static inline bool
ext4_extent_range_is_prealloc (const struct ext4_extent_range *range)
{
    return (range->flags & EXT4_EXTENT_RANGE_UNWRITTEN) != 0;
}

static inline ext4_lblk_t
ext4_extent_range_stop (const struct ext4_extent_range *range)
{
    return range->lblk + range->len;
}

static inline uint32_t ext4_extent_range_len_ceiling (uint16_t flags)
{
    return (flags & EXT4_EXTENT_RANGE_UNWRITTEN)
               ? EXT4_EXTENT_MAX_UNWRITTEN_BLOCKS
               : EXT4_EXTENT_MAX_WRITTEN_BLOCKS;
}

static inline void ext4_extent_safe_free (void *ptr)
{
    if (ptr != NULL)
        ext4_free (ptr);
}

void ext4_extent_get_layout_info (struct ext4_inode_ref          *inode_ref,
                                  struct ext4_extent_layout_info *layout);

int ext4_extent_block_list_push (struct ext4_extent_block_list *list,
                                 ext4_fsblk_t                  block);
void ext4_extent_block_list_fini (struct ext4_extent_block_list *list);

int load_extent_map_from_disk (struct ext4_inode_ref          *inode_ref,
                               struct ext4_extent_map         *map,
                               struct ext4_extent_block_list  *old_metadata,
                               struct ext4_extent_layout_info *layout);
int flush_extent_map_to_disk (struct ext4_inode_ref                 *inode_ref,
                              struct ext4_extent_map                *map,
                              const struct ext4_extent_block_list   *old_metadata,
                              const struct ext4_extent_layout_info  *layout);
int rebuild_extent_root_and_index_blocks (
    struct ext4_inode_ref                *inode_ref,
    struct ext4_extent_map               *map,
    const struct ext4_extent_block_list  *old_metadata,
    const struct ext4_extent_layout_info *layout);

int ext4_extent_map_init (struct ext4_extent_map *map);
void ext4_extent_map_fini (struct ext4_extent_map *map);
int lookup_extent_range (struct ext4_extent_map    *map,
                         ext4_lblk_t                iblock,
                         struct ext4_extent_lookup *lookup);
int insert_extent_range (struct ext4_extent_map               *map,
                         const struct ext4_extent_range       *range);
int split_extent_range (struct ext4_extent_map *map, size_t index,
                        ext4_lblk_t split_at, size_t *right_index);
int remove_extent_range (struct ext4_extent_map *map, ext4_lblk_t from,
                         ext4_lblk_t to, struct ext4_extent_map *removed);
int merge_adjacent_extents (struct ext4_extent_map *map);

#endif /* EXT4_EXTENT_INTERNAL_H_ */
