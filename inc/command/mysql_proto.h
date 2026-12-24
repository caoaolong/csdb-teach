#ifndef MYSQL_PROTO_H
#define MYSQL_PROTO_H

/* 启动 MySQL 线协议监听（阻塞 accept 在独立线程中运行）。
 * db_path 可以是单文件 .csdb 或目录多库目录；is_dir 由调用方按路径类型传入。
 * 成功返回 0；端口监听失败返回 1。 */
int serve_mysql_start(const char *db_path, int port, int is_dir);

#endif