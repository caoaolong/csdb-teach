#ifndef MIGRATE_H
#define MIGRATE_H

#include <stddef.h>

/* 识别数据文件格式：
 * 0 = 当前格式（40B 页头，CSDBD004 在页体偏移 40）
 * 1 = v3 旧格式（32B 页头，CSDBD003 在页体偏移 32，固定学生表）
 * 2 = 早期 v4 格式（32B 页头，CSDBD004 在页体偏移 32）
 * -1 = 非 .csdb 文件或无法读取 */
int csdb_file_kind(const char *path);

/* 把 v3 文件解码成 CSV 再导入为当前格式 v4 库文件（表名 students）。
 * dst 必须不存在。成功返回 0；失败返回非 0 并写 err。 */
int migrate_v3_to_v4(const char *src, const char *dst, char *err, size_t errcap);

/* 自动迁移：v3 直接二进制解码迁移；早期 32B 页头 v4 尝试用同名 CSV 重新 import。
 * dst 必须不存在。成功返回 0；失败返回非 0 并写 err。 */
int migrate_file_auto(const char *src, const char *dst, char *err, size_t errcap);

/* 生成备份路径：<src>.v3.bak，若已存在则追加 .1/.2...；成功返回 0 */
int migrate_make_backup_path(const char *src, char *out, size_t cap);

#endif