#ifndef INDEX_H
#define INDEX_H

#include <stddef.h>
#include <stdint.h>

#define IDX_MAGIC "CSDBIDX1"
#define IDX_MAGIC_LEN 8

typedef struct
{
    int64_t id;
    int64_t offset;
} idx_entry_t;

typedef struct
{
    char magic[IDX_MAGIC_LEN];
    int64_t db_size;
    int64_t db_mtime;
    uint64_t count;
} idx_header_t;

void derive_dbi_path(const char *db_path, char *out, size_t cap);

int build_index(const char *db_path);

int idx_lookup(const char *db_path, int64_t qid, int64_t *offset_out);

/* 单条目删/插（调用前须已 lookup，索引新鲜） */
int idx_remove(const char *db_path, int64_t qid); /* 1 删掉；0 本无；-1 无索引；-2 损坏 */
int idx_insert(const char *db_path, int64_t qid, int64_t offset); /* 0 写入；1 已存在；-1 无索引；-2 损坏 */

int idx_refresh(const char *db_path);

#endif
