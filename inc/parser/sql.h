#ifndef SQL_H
#define SQL_H

#include "stmt.h"

/* SQL 子集 -> stmt_t（不碰文件）。
 * SELECT * FROM students [WHERE id = N]
 * INSERT INTO students VALUES (11 列 CSV 语义，括号内逗号分隔，文本可加单引号)
 * UPDATE students SET col = val WHERE id = N
 * DELETE FROM students WHERE id = N
 * SHOW DATABASES
 * SHOW TABLES
 * 成功 0，失败非 0（错误已打印）。 */
int sql_parse(const char *sql, stmt_t *out);

/* 最近一次 sql_parse 的详细错误信息（线程局部缓冲；空串表示无） */
const char *sql_last_error(void);

#endif
