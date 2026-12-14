#ifndef IMPORT_H
#define IMPORT_H

/* 导入 CSV 到默认表 students（建库） */
int import_csv(const char *csv_path, const char *db_path);

/* 导入 CSV 到指定表；库不存在则新建 */
int import_csv_table(const char *csv_path, const char *db_path, const char *table_name);

#endif
