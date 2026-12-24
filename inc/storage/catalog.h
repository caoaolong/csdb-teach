#ifndef CATALOG_H
#define CATALOG_H

#include <stddef.h>
#include <stdint.h>

#include "record.h"
#include "schema.h"

/* 多表目录（v4）：元数据页只留库级信息，每个表一份表元数据块，
 * 块里再挂该表的页链、索引根与空闲链。 */

#define DB_MAGIC_V4 "CSDBD004"
#define DB_TABLE_MAX 96
#define DB_TABLE_NAME_LEN 32

/* 库头（page 0 页体偏移 0 起，40 字节） */
typedef struct
{
    char magic[8];            /* "CSDBD004" */
    uint32_t version;         /* 4 */
    uint32_t row_size;        /* 12 */
    uint32_t table_count;
    uint32_t catalog_page;    /* 表目录页号，0 表示空目录 */
    uint64_t free_page_head;  /* 库级空闲页链 */
    uint32_t reserved;
} db_lib_t;

_Static_assert(sizeof(db_lib_t) == 40, "lib header must be 40 bytes");

/* 单表元数据块：页体 = db_header_t(56B) + 表名(32B)，共 88 字节。
 * 写表头只覆盖前 56 字节，表名不丢。 */
typedef struct
{
    db_header_t hdr;              /* 0   表头（meta_page 指向本页） */
    char name[DB_TABLE_NAME_LEN]; /* 56  表名 */
} db_table_t;

_Static_assert(sizeof(db_table_t) == 88, "table block must be 88 bytes");

/* 表目录槽位：表名 + 表元数据页号 */
typedef struct
{
    char name[DB_TABLE_NAME_LEN];
    uint32_t meta_page; /* 0 表示空槽 */
    uint32_t reserved;
} db_catalog_slot_t;

_Static_assert(sizeof(db_catalog_slot_t) == 40, "catalog slot must be 40 bytes");

/* 校验表名：字母数字下划线，1..31 字符 */
int db_table_name_ok(const char *name);

/* 库头读写（page 0 页体） */
int db_lib_load(pager_t *pg, db_lib_t *out);
int db_lib_store(pager_t *pg, const db_lib_t *lib);

/* 建库：初始化库头（无表） */
int db_lib_init(pager_t *pg);

/* 表目录：按名查表（0 找到；1 无此表；-1 损坏） */
int db_table_lookup(pager_t *pg, db_lib_t *lib, const char *name, db_table_t *out);

/* 建表：分配表元数据页并登记目录（同名已存在返回 1） */
int db_table_create(pager_t *pg, db_lib_t *lib, const char *name, db_table_t *out);

/* 通用表建表（v4.7）：带列定义，hdr.version=2、row_size=schema->row_size，
 * 并把 schema 存到该表 meta 页页体 TABLE_SCHEMA_OFF 处。
 * 0 成功；1 同名已存在；-1 错误（含 schema 落盘失败）。 */
int db_table_create_schema(pager_t *pg, db_lib_t *lib, const char *name,
                           const table_schema_t *schema, db_table_t *out);

/* 删表：表的数据页/索引页/元数据页全部进空闲页链，目录槽清空。
 * 0 成功；1 无此表；-1 错误 */
int db_table_drop(pager_t *pg, db_lib_t *lib, const char *name);

/* 读回/写回某表的元数据块 */
int db_table_load(pager_t *pg, const db_table_t *tbl_in, db_table_t *out);
int db_table_store(pager_t *pg, const db_table_t *tbl);

/* 列出全部表名（最多 max 个），返回实际个数；-1 表示目录损坏 */
int db_table_list(pager_t *pg, db_lib_t *lib, char names[][DB_TABLE_NAME_LEN], int max);

/* 表重命名：0 成功；1 旧表不存在或新名已存在；-1 错误 */
int db_table_rename(pager_t *pg, db_lib_t *lib, const char *old_name, const char *new_name);

#endif
