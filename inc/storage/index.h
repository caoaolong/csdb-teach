#ifndef INDEX_H
#define INDEX_H

#include <stddef.h>
#include <stdint.h>

/* v3 起索引内嵌在 .csdb 的索引页里（见 btree.h），不再有独立索引文件。
 * 本模块只保留两件事：WAL 路径推导辅助、从数据页全量重建 B+ 树。
 * derive_dbi_path 名字沿用旧称，作用是去掉主文件后缀后换成 ".dbi"。 */
void derive_dbi_path(const char *db_path, char *out, size_t cap);

/* 扫描所有数据页重建索引；成功 0，失败 -1 */
int build_index(const char *db_path);
/* 指定表重建索引 */
int build_index_table(const char *db_path, const char *table);

#endif
