#ifndef INDEX_H
#define INDEX_H

#include <stddef.h>
#include <stdint.h>

/* 内嵌索引条目：按 id 升序连续存放于 .csdb 数据页之后 */
typedef struct
{
    int64_t id;
    int64_t offset;
} idx_entry_t;

/* 索引条目每页数量 */
uint32_t idx_entries_per_page(void);

/* 容纳 count 个索引条目所需页数 */
uint32_t idx_page_count(uint64_t count);

int build_index(const char *db_path);

int idx_lookup(const char *db_path, int64_t qid, int64_t *offset_out);

/* 单条目删/插（调用前须已 lookup，索引新鲜） */
int idx_remove(const char *db_path, int64_t qid); /* 1 删掉；0 本无；-1 无索引；-2 损坏 */
int idx_insert(const char *db_path, int64_t qid, int64_t offset); /* 0 写入；1 已存在；-1 无索引；-2 损坏 */

int idx_refresh(const char *db_path);

#endif
