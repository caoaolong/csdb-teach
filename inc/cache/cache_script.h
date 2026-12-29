#ifndef CACHE_SCRIPT_H
#define CACHE_SCRIPT_H

#include "cache_server.h"

/* EVAL / EVALSHA / SCRIPT 命令实现入口（admin 命令表调用） */
void cache_script_cmd_eval(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv, int by_sha);
void cache_script_cmd_script(cache_server_t *s, cache_client_t *c, int argc, sds_t **argv);

#endif