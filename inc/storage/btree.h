#ifndef BTREE_H
#define BTREE_H

#include <stddef.h>
#include <stdint.h>

#include "pager.h"
#include "record.h"

/* 行定位：数据页 + 页内槽位 */
typedef struct
{
    uint32_t page;
    uint16_t slot;
} row_loc_t;

/* 查找：0 命中并填 loc；1 未找到；-1 树损坏 / IO 错误 */
int btree_lookup(pager_t *pg, const db_header_t *hdr, int64_t key, row_loc_t *loc);

/* 下界定位：0 定位到首个 >=key 的叶条目（idx 可==n_slots 表示下一叶首条）；
 * 1 无条目 >=key；-1 错误 */
int btree_seek(pager_t *pg, const db_header_t *hdr, int64_t key,
               uint32_t *leaf_page_out, uint32_t *idx_out);

/* 插入或改指向（key 已存在时更新 page/slot）。
 * hdr 的 index_root / index_height / free_page_head 会被就地更新并落盘。 */
int btree_insert(pager_t *pg, db_header_t *hdr, int64_t key, row_loc_t loc);

/* 删除键（下溢合并/借条，根可塌缩）。0 删除成功；1 未找到；-1 错误 */
int btree_delete(pager_t *pg, db_header_t *hdr, int64_t key);

/* 批量构建：entries 必须按 key 严格升序；n=0 时清空树。
 * 采用自底向上填页，1M 行只需 3938 个叶页 + 十几个内页。 */
int btree_build(pager_t *pg, db_header_t *hdr, const idx_rec_t *entries, size_t n);

/* 统计：树高与叶子页数（沿最左叶链数） */
int btree_stats(pager_t *pg, const db_header_t *hdr, uint32_t *height_out,
                uint32_t *leaf_pages_out);

#endif
