#ifndef VROW_H
#define VROW_H

#include <stddef.h>
#include <stdint.h>

#include "page.h"
#include "pager.h"
#include "record.h"
#include "schema.h"

/* 变长行存储（Phase 4）：
 *   数据页（PT_DATA）改用 slotted 布局：
 *     [page_hdr_t 40B][槽目录 n_slots * 4B 从 PAGE_BODY_OFF 向右][空闲区][行数据从页尾向左]
 *     槽条目 vrow_slot_t{uint16 off; uint16 len;}；len==0 表示空闲槽（可复用）。
 *     页头 free_off 记录已用行区起始偏移（初始 PAGE_SIZE）；frag_bytes 保留。
 *   行记录 v2：
 *     [alive 1B][flags 1B][ncols 1B][NULL 位图 ceil(ncols/8)B][每列 4B 描述符][列数据...]
 *     描述符 bit31=1 表示溢出：低 31 位为溢出首页页号；
 *     bit31=0 表示内联：bits[15:0]=行内偏移，bits[30:16]=字节长度。
 *     单列 > VROW_INLINE_MAX 或行记录超过 VROW_MAX_ROW_BYTES 时写溢出链。
 *   溢出页（PT_OVERFLOW）：页体全部可用（PAGE_BODY_SIZE 字节），next_page 串链；
 *     n_slots 存本页有效字节数，首页 reserved 存整列总字节数。
 */

#define VROW_SLOT_SIZE 4u
#define VROW_INLINE_MAX 1024u     /* 单列内联阈值（字节） */
#define VROW_MAX_ROW_BYTES 4000u  /* 行记录上限：保证一页至少能放一行 + 槽目录 */
#define VROW_MAX_COL_BYTES 65535u /* 单列溢出上限（与 Phase 5 64KB 兜底一致） */
#define VROW_HDR_FIXED 3u         /* alive + flags + ncols */

#define VROW_DESC_OVERFLOW 0x80000000u
#define VROW_DESC_PAGE_MASK 0x7fffffffu
#define VROW_DESC_OFF_MASK 0xffffu
#define VROW_DESC_LEN_SHIFT 16u
#define VROW_DESC_LEN_MASK 0x7fffu

typedef struct
{
    uint16_t off; /* 行记录在页内绝对偏移 */
    uint16_t len; /* 行记录字节数；0=空闲槽 */
} vrow_slot_t;

_Static_assert(sizeof(vrow_slot_t) == VROW_SLOT_SIZE, "vrow_slot_t must be 4 bytes");

/* 解码后的一行：内联列 data 指向行记录缓冲，溢出列 data 指向 owned 堆缓冲 */
typedef struct
{
    const unsigned char *data;
    uint32_t len;
    int is_null;
    unsigned char *owned;
} vrow_col_t;

typedef struct
{
    int ncols;
    vrow_col_t cols[GEN_MAX_COLS];
} vrow_row_t;

/* ---------- 溢出页（PT_OVERFLOW） ---------- */
/* 把 len 字节写成一条溢出链；页从表的空闲页链取，不足则 pg->grow 扩展。
 * 成功 0 且 *first_out 为首页页号；失败 -1。len 必须 1..VROW_MAX_COL_BYTES。 */
int ovf_write(pager_t *pg, db_header_t *hdr, const unsigned char *data, size_t len,
              uint32_t *first_out);

/* 读取溢出列总字节数（首页页头 reserved） */
int ovf_total_len(pager_t *pg, uint32_t first_page, uint32_t *len_out);

/* 把溢出链读入 out（out_len 至少为总长度） */
int ovf_read(pager_t *pg, uint32_t first_page, unsigned char *out, size_t out_len);

/* 回收溢出链：逐页挂回表头的空闲页链（db_free_page_push） */
int ovf_free(pager_t *pg, db_header_t *hdr, uint32_t first_page);

/* ---------- 行记录 v2 ---------- */
/* 校验并规范化列值，编码为行记录（溢出列会立即写溢出页）。
 * 成功 0 且 *row_out 由 malloc 分配（调用方 free），*row_len_out 为字节数；
 * 业务失败 1（err 写原因，此时未写溢出页）；IO 失败 -1。 */
int row_v2_encode(pager_t *pg, db_header_t *hdr, const table_schema_t *s,
                  const char *const *vals, uint32_t null_mask, int nvals,
                  unsigned char **row_out, uint32_t *row_len_out,
                  char *err, size_t errcap);

/* 解码行记录为各列视图（溢出列按需读取并分配 owned；用 row_v2_free 释放） */
int row_v2_decode(pager_t *pg, const table_schema_t *s, const unsigned char *row,
                  uint32_t row_len, vrow_row_t *out);
void row_v2_free(vrow_row_t *r);

/* 把解码行转成一行 CSV（动态分配，调用方 free）；NULL 列输出空字段 */
int row_v2_to_csv(const table_schema_t *s, const vrow_row_t *r, char **csv_out);

/* 收集一行中所有溢出列的首个溢出页页号（供 DROP TABLE 回收溢出链）
 * 返回收集到的数量（<= max_heads）；行记录损坏返回 -1。 */
int vrow_row_overflow_heads(const table_schema_t *s, const unsigned char *row,
                            uint32_t row_len, uint32_t *heads, int max_heads);

/* ---------- slotted 数据页 ---------- */
/* 把新建的 PT_DATA 页初始化为空 slotted 页（保留页头 prev/next 链指针） */
int vpage_init(pager_t *pg, uint32_t page_no);

/* 判断本页能否放下 need 字节行记录：1 能（必要时可压缩整理），0 不能，-1 错误 */
int vpage_find_free(pager_t *pg, uint32_t page_no, uint32_t need);

/* 向指定数据页插入行记录：成功 0 并回填槽位/是否复用空闲槽；
 * 1 表示页空间不足（未改页）；-1 IO/损坏。 */
int vpage_insert(pager_t *pg, uint32_t page_no, const unsigned char *row, uint32_t len,
                 uint16_t *slot_out, int *reused_out);

/* 删除一行（槽 len 置 0，空间待后续整理回收）：成功 0，-1 错误 */
int vpage_delete(pager_t *pg, uint32_t page_no, uint16_t slot);

/* 扫描迭代器：按数据页链 + 槽序输出存活行记录（指针仅在下次 next 前有效） */
typedef struct
{
    pager_t *pg;
    const db_header_t *hdr;
    const table_schema_t *s;
    uint32_t page;
    uint16_t slot;
    uint32_t pages_visited;
    int done;
} vrow_scan_t;

int vrow_scan_begin(vrow_scan_t *it, pager_t *pg, const db_header_t *hdr,
                    const table_schema_t *s);
/* 返回 0 取到一行，1 扫描结束，-1 错误 */
int vrow_scan_next(vrow_scan_t *it, const unsigned char **row_out, uint32_t *len_out,
                   uint32_t *page_out, uint16_t *slot_out);

#endif