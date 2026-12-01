/* Cygwin 精简环境缺 alloca.h：直接声明 builtin。仅供 mongoose 编译。 */
#ifndef CSDB_ALLOCA_SHIM_H
#define CSDB_ALLOCA_SHIM_H

void *alloca(unsigned long size);

#endif
