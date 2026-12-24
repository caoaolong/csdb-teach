#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "btree.h"
#include "page.h"
#include "pager.h"
#include "record.h"

/* 树高上限（1M 行约 3 层，留足余量） */
#define MAX_HEIGHT 8

/* 非根页最小填充：满页一半，删除下溢低于此值触发再平衡 */
#define BTREE_MIN_FILL (IDX_REC_CAP / 2)

/* 取页并校验页号/类型。
 * 注意：pager_get 返回的是缓存帧指针，下一次 pager_get 可能驱逐并使其失效，
 * 因此本文件每次取页后立即用完，绝不跨取页持有指针。 */
static int page_fetch(pager_t *pg, uint32_t page_no, uint16_t want_type,
                      unsigned char **p_out, page_hdr_t **h_out)
{
    unsigned char *p = NULL;
    if (pg->get(pg, page_no, &p) != 0)
    {
        return -1;
    }
    page_hdr_t *h = page_hdr(p);
    if (h->page_no != page_no)
    {
        fprintf(stderr, "页号校验失败: 期望 %u，页头写的是 %u\n", page_no, h->page_no);
        return -1;
    }
    if (want_type != 0xFFFFu && h->page_type != want_type)
    {
        fprintf(stderr, "页类型不符: 页 %u 是 %s，期望 %s\n", page_no,
                page_type_name(h->page_type), page_type_name(want_type));
        return -1;
    }
    *p_out = p;
    *h_out = h;
    return 0;
}

/* 修改页前先拿 X 锁，再取页（避免与其它事务的读写冲突或先改后锁） */
static int page_fetch_x(pager_t *pg, uint32_t page_no, uint16_t want_type,
                        unsigned char **p_out, page_hdr_t **h_out)
{
    if (pg->lock_x(pg, page_no) != 0)
    {
        return -1;
    }
    return page_fetch(pg, page_no, want_type, p_out, h_out);
}

/* 返回 key <= target 的条目个数（即第一条 > target 的下标） */
static uint32_t keys_le(const unsigned char *p, uint32_t n, int64_t key)
{
    uint32_t lo = 0, hi = n;
    while (lo < hi)
    {
        uint32_t mid = lo + (hi - lo) / 2;
        const idx_rec_t *r = (const idx_rec_t *)(const void *)(p + PAGE_BODY_OFF +
                                                              (size_t)mid * IDX_REC_SIZE);
        if (r->key <= key)
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }
    return lo;
}

static int page_alloc(pager_t *pg, db_header_t *hdr, uint32_t *out)
{
    uint32_t page = 0;
    int rc = db_free_page_pop(pg, hdr, &page);
    if (rc < 0)
    {
        return -1;
    }
    if (rc == 1 && pg->grow(pg, &page) != 0)
    {
        return -1;
    }
    *out = page;
    return 0;
}

int btree_lookup(pager_t *pg, const db_header_t *hdr, int64_t key, row_loc_t *loc)
{
    if (hdr->index_root == 0 || hdr->index_height == 0)
    {
        return 1;
    }
    uint32_t page = hdr->index_root;
    for (int lvl = (int)hdr->index_height - 1; lvl > 0; lvl--)
    {
        unsigned char *p = NULL;
        page_hdr_t *h = NULL;
        if (page_fetch(pg, page, PT_IDX_INNER, &p, &h) != 0)
        {
            return -1;
        }
        uint32_t n = h->n_slots;
        if (n == 0)
        {
            return -1;
        }
        uint32_t u = keys_le(p, n, key);
        uint32_t c = (u == 0) ? 0 : u - 1;
        page = page_rec(p, c)->page;
    }

    unsigned char *p = NULL;
    page_hdr_t *h = NULL;
    if (page_fetch(pg, page, PT_IDX_LEAF, &p, &h) != 0)
    {
        return -1;
    }
    uint32_t n = h->n_slots;
    uint32_t u = keys_le(p, n, key);
    if (u == 0)
    {
        return 1;
    }
    const idx_rec_t *r = (const idx_rec_t *)(const void *)(p + PAGE_BODY_OFF +
                                                          (size_t)(u - 1) * IDX_REC_SIZE);
    if (r->key != key)
    {
        return 1;
    }
    loc->page = r->page;
    loc->slot = r->slot;
    return 0;
}

int btree_seek(pager_t *pg, const db_header_t *hdr, int64_t key,
               uint32_t *leaf_page_out, uint32_t *idx_out)
{
    if (hdr->index_root == 0 || hdr->index_height == 0)
    {
        return 1;
    }
    uint32_t page = hdr->index_root;
    for (int lvl = (int)hdr->index_height - 1; lvl > 0; lvl--)
    {
        unsigned char *p = NULL;
        page_hdr_t *h = NULL;
        if (page_fetch(pg, page, PT_IDX_INNER, &p, &h) != 0)
        {
            return -1;
        }
        uint32_t n = h->n_slots;
        if (n == 0)
        {
            return -1;
        }
        uint32_t u = keys_le(p, n, key);
        uint32_t c = (u == 0) ? 0 : u - 1;
        page = page_rec(p, c)->page;
    }
    unsigned char *p = NULL;
    page_hdr_t *h = NULL;
    if (page_fetch(pg, page, PT_IDX_LEAF, &p, &h) != 0)
    {
        return -1;
    }
    uint32_t n = h->n_slots;
    if (n == 0)
    {
        /* 空叶：位置为下一叶首条（调用方顺链推进） */
        *leaf_page_out = page;
        *idx_out = 0;
        return 0;
    }
    uint32_t u = keys_le(p, n, key);
    uint32_t idx = u;
    if (u > 0)
    {
        const idx_rec_t *r = page_rec(p, u - 1);
        if (r->key == key)
        {
            idx = u - 1;
        }
    }
    *leaf_page_out = page;
    *idx_out = idx;
    return 0;
}

/* 叶子页写入 left/right 两段；调用方保证 newpage 已初始化 */
static int leaf_split(pager_t *pg, uint32_t page, uint32_t newpage,
                      const idx_rec_t *tmp, uint32_t left, uint32_t right)
{
    unsigned char *lp = NULL;
    page_hdr_t *lh = NULL;
    if (page_fetch_x(pg, page, PT_IDX_LEAF, &lp, &lh) != 0)
    {
        return -1;
    }
    memcpy(lp + PAGE_BODY_OFF, tmp, (size_t)left * IDX_REC_SIZE);
    lh->n_slots = (uint16_t)left;
    uint32_t next = lh->next_page;
    lh->next_page = newpage;
    if (pg->mark_dirty(pg, page) != 0)
    {
        return -1;
    }

    unsigned char *np = NULL;
    page_hdr_t *nh = NULL;
    if (page_fetch_x(pg, newpage, PT_IDX_LEAF, &np, &nh) != 0)
    {
        return -1;
    }
    memcpy(np + PAGE_BODY_OFF, tmp + left, (size_t)right * IDX_REC_SIZE);
    nh->n_slots = (uint16_t)right;
    nh->prev_page = page;
    nh->next_page = next;
    if (pg->mark_dirty(pg, newpage) != 0)
    {
        return -1;
    }
    if (next != 0)
    {
        unsigned char *xp = NULL;
        page_hdr_t *xh = NULL;
        if (page_fetch_x(pg, next, PT_IDX_LEAF, &xp, &xh) != 0)
        {
            return -1;
        }
        xh->prev_page = newpage;
        if (pg->mark_dirty(pg, next) != 0)
        {
            return -1;
        }
    }
    return 0;
}

int btree_insert(pager_t *pg, db_header_t *hdr, int64_t key, row_loc_t loc)
{
    /* 空树：建第一个叶子页 */
    if (hdr->index_root == 0 || hdr->index_height == 0)
    {
        uint32_t page = 0;
        if (page_alloc(pg, hdr, &page) != 0 ||
            pg->init_page(pg, page, PT_IDX_LEAF, 0) != 0)
        {
            return -1;
        }
        unsigned char *p = NULL;
        page_hdr_t *h = NULL;
        if (page_fetch_x(pg, page, PT_IDX_LEAF, &p, &h) != 0)
        {
            return -1;
        }
        idx_rec_t *r = page_rec(p, 0);
        r->key = key;
        r->page = loc.page;
        r->slot = loc.slot;
        r->pad = 0;
        h->n_slots = 1;
        if (pg->mark_dirty(pg, page) != 0)
        {
            return -1;
        }
        hdr->index_root = page;
        hdr->index_height = 1;
        return db_header_store(pg, hdr);
    }

    /* 下探到叶子，记下路径（父页 + 选中的子下标） */
    uint32_t path[MAX_HEIGHT];
    uint16_t path_pos[MAX_HEIGHT];
    int depth = 0;
    uint32_t page = hdr->index_root;
    for (int lvl = (int)hdr->index_height - 1; lvl > 0; lvl--)
    {
        unsigned char *p = NULL;
        page_hdr_t *h = NULL;
        if (page_fetch(pg, page, PT_IDX_INNER, &p, &h) != 0)
        {
            return -1;
        }
        uint32_t n = h->n_slots;
        if (n == 0 || depth >= MAX_HEIGHT)
        {
            return -1;
        }
        uint32_t u = keys_le(p, n, key);
        uint32_t c = (u == 0) ? 0 : u - 1;
        path[depth] = page;
        path_pos[depth] = (uint16_t)c;
        depth++;
        page = page_rec(p, c)->page;
    }

    unsigned char *lp = NULL;
    page_hdr_t *lh = NULL;
    if (page_fetch_x(pg, page, PT_IDX_LEAF, &lp, &lh) != 0)
    {
        return -1;
    }
    uint32_t n = lh->n_slots;
    uint32_t u = keys_le(lp, n, key);

    /* 已存在：只改指向（插入复用空闲槽时 offset 变了） */
    if (u > 0)
    {
        const idx_rec_t *probe = (const idx_rec_t *)(const void *)(lp + PAGE_BODY_OFF +
                                                                  (size_t)(u - 1) * IDX_REC_SIZE);
        if (probe->key == key)
        {
            idx_rec_t *r = page_rec(lp, u - 1);
            r->page = loc.page;
            r->slot = loc.slot;
            return pg->mark_dirty(pg, page);
        }
    }

    /* 叶子还有空位：直接插入 */
    if (n < IDX_REC_CAP)
    {
        memmove(page_rec(lp, u + 1), page_rec(lp, u), (size_t)(n - u) * IDX_REC_SIZE);
        idx_rec_t *r = page_rec(lp, u);
        r->key = key;
        r->page = loc.page;
        r->slot = loc.slot;
        r->pad = 0;
        lh->n_slots = (uint16_t)(n + 1);
        return pg->mark_dirty(pg, page);
    }

    /* 叶子满：带上新条目一起分裂 */
    idx_rec_t tmp[IDX_REC_CAP + 1];
    memcpy(tmp, lp + PAGE_BODY_OFF, (size_t)n * IDX_REC_SIZE);
    memmove(tmp + u + 1, tmp + u, (size_t)(n - u) * IDX_REC_SIZE);
    tmp[u].key = key;
    tmp[u].page = loc.page;
    tmp[u].slot = loc.slot;
    tmp[u].pad = 0;

    uint32_t total = n + 1;
    uint32_t left = total / 2;
    uint32_t right = total - left;
    uint32_t newpage = 0;
    if (page_alloc(pg, hdr, &newpage) != 0 ||
        pg->init_page(pg, newpage, PT_IDX_LEAF, 0) != 0)
    {
        return -1;
    }
    if (leaf_split(pg, page, newpage, tmp, left, right) != 0)
    {
        return -1;
    }
    int64_t upkey = tmp[left].key;
    uint32_t upchild = newpage;

    /* 向上传播分裂，父页满则继续分裂 */
    while (depth > 0)
    {
        depth--;
        uint32_t par = path[depth];
        uint32_t at_hint = (uint32_t)path_pos[depth] + 1;
        unsigned char *pp = NULL;
        page_hdr_t *ph = NULL;
        if (page_fetch_x(pg, par, PT_IDX_INNER, &pp, &ph) != 0)
        {
            return -1;
        }
        uint32_t pn = ph->n_slots;
        if (at_hint > pn)
        {
            at_hint = pn;
        }
        if (pn < IDX_REC_CAP)
        {
            memmove(page_rec(pp, at_hint + 1), page_rec(pp, at_hint),
                    (size_t)(pn - at_hint) * IDX_REC_SIZE);
            idx_rec_t *r = page_rec(pp, at_hint);
            r->key = upkey;
            r->page = upchild;
            r->slot = 0;
            r->pad = 0;
            ph->n_slots = (uint16_t)(pn + 1);
            if (pg->mark_dirty(pg, par) != 0)
            {
                return -1;
            }
            return db_header_store(pg, hdr);
        }

        uint16_t plevel = ph->level;
        idx_rec_t itmp[IDX_REC_CAP + 1];
        memcpy(itmp, pp + PAGE_BODY_OFF, (size_t)pn * IDX_REC_SIZE);
        memmove(itmp + at_hint + 1, itmp + at_hint, (size_t)(pn - at_hint) * IDX_REC_SIZE);
        itmp[at_hint].key = upkey;
        itmp[at_hint].page = upchild;
        itmp[at_hint].slot = 0;
        itmp[at_hint].pad = 0;

        uint32_t itotal = pn + 1;
        uint32_t ileft = itotal / 2;
        uint32_t iright = itotal - ileft;
        uint32_t npar = 0;
        if (page_alloc(pg, hdr, &npar) != 0 ||
            pg->init_page(pg, npar, PT_IDX_INNER, plevel) != 0)
        {
            return -1;
        }

        unsigned char *lp2 = NULL;
        page_hdr_t *lh2 = NULL;
        if (page_fetch_x(pg, par, PT_IDX_INNER, &lp2, &lh2) != 0)
        {
            return -1;
        }
        memcpy(lp2 + PAGE_BODY_OFF, itmp, (size_t)ileft * IDX_REC_SIZE);
        lh2->n_slots = (uint16_t)ileft;
        uint32_t next = lh2->next_page;
        lh2->next_page = npar;
        if (pg->mark_dirty(pg, par) != 0)
        {
            return -1;
        }

        unsigned char *np2 = NULL;
        page_hdr_t *nh2 = NULL;
        if (page_fetch_x(pg, npar, PT_IDX_INNER, &np2, &nh2) != 0)
        {
            return -1;
        }
        memcpy(np2 + PAGE_BODY_OFF, itmp + ileft, (size_t)iright * IDX_REC_SIZE);
        nh2->n_slots = (uint16_t)iright;
        nh2->prev_page = par;
        nh2->next_page = next;
        nh2->level = plevel;
        if (pg->mark_dirty(pg, npar) != 0)
        {
            return -1;
        }
        if (next != 0)
        {
            unsigned char *xp = NULL;
            page_hdr_t *xh = NULL;
            if (page_fetch_x(pg, next, PT_IDX_INNER, &xp, &xh) != 0)
            {
                return -1;
            }
            xh->prev_page = npar;
            if (pg->mark_dirty(pg, next) != 0)
            {
                return -1;
            }
        }
        upkey = itmp[ileft].key;
        upchild = npar;
    }

    /* 根也满了：抬高一层，新建根。
     * 树高 1 时旧根就是叶子：本次叶子分裂得到 page（左，最小键 tmp[0].key）与
     * upchild（右）；不能按内部页去读旧根。树高 >1 时旧根是内部页。 */
    {
        uint32_t oldroot = hdr->index_root;
        int64_t oldmin = 0;
        uint16_t oldlevel = 0;
        if (hdr->index_height == 1)
        {
            oldmin = tmp[0].key;
            oldlevel = 0;
        }
        else
        {
            unsigned char *op = NULL;
            page_hdr_t *oh = NULL;
            if (page_fetch(pg, oldroot, PT_IDX_INNER, &op, &oh) != 0)
            {
                return -1;
            }
            oldmin = page_rec(op, 0)->key;
            oldlevel = oh->level;
        }

        uint32_t root = 0;
        if (page_alloc(pg, hdr, &root) != 0 ||
            pg->init_page(pg, root, PT_IDX_INNER, (uint16_t)(oldlevel + 1)) != 0)
        {
            return -1;
        }
        unsigned char *rp = NULL;
        page_hdr_t *rh = NULL;
        if (page_fetch_x(pg, root, PT_IDX_INNER, &rp, &rh) != 0)
        {
            return -1;
        }
        idx_rec_t *r0 = page_rec(rp, 0);
        r0->key = oldmin;
        r0->page = oldroot;
        r0->slot = 0;
        r0->pad = 0;
        idx_rec_t *r1 = page_rec(rp, 1);
        r1->key = upkey;
        r1->page = upchild;
        r1->slot = 0;
        r1->pad = 0;
        rh->n_slots = 2;
        if (pg->mark_dirty(pg, root) != 0)
        {
            return -1;
        }
        hdr->index_root = root;
        hdr->index_height = (uint32_t)(oldlevel + 2);
        return db_header_store(pg, hdr);
    }
}

int btree_delete(pager_t *pg, db_header_t *hdr, int64_t key)
{
    if (hdr->index_root == 0 || hdr->index_height == 0)
    {
        return 1;
    }
    /* 下探并记路径（父页 + 子下标），供向上再平衡 */
    uint32_t path[MAX_HEIGHT];
    uint16_t path_pos[MAX_HEIGHT];
    int depth = 0;
    uint32_t page = hdr->index_root;
    for (int lvl = (int)hdr->index_height - 1; lvl > 0; lvl--)
    {
        unsigned char *p = NULL;
        page_hdr_t *h = NULL;
        if (page_fetch(pg, page, PT_IDX_INNER, &p, &h) != 0)
        {
            return -1;
        }
        uint32_t n = h->n_slots;
        if (n == 0 || depth >= MAX_HEIGHT)
        {
            return -1;
        }
        uint32_t u = keys_le(p, n, key);
        uint32_t c = (u == 0) ? 0 : u - 1;
        path[depth] = page;
        path_pos[depth] = (uint16_t)c;
        depth++;
        page = page_rec(p, c)->page;
    }

    unsigned char *lp = NULL;
    page_hdr_t *lh = NULL;
    if (page_fetch_x(pg, page, PT_IDX_LEAF, &lp, &lh) != 0)
    {
        return -1;
    }
    uint32_t n = lh->n_slots;
    uint32_t u = keys_le(lp, n, key);
    if (u == 0)
    {
        return 1;
    }
    const idx_rec_t *probe = (const idx_rec_t *)(const void *)(lp + PAGE_BODY_OFF +
                                                              (size_t)(u - 1) * IDX_REC_SIZE);
    if (probe->key != key)
    {
        return 1;
    }
    memmove(page_rec(lp, u - 1), page_rec(lp, u), (size_t)(n - u) * IDX_REC_SIZE);
    lh->n_slots = (uint16_t)(n - 1);
    if (pg->mark_dirty(pg, page) != 0)
    {
        return -1;
    }

    /* 向上再平衡：下溢时能合则合，合不了借一条 */
    uint32_t cur = page;
    while (depth > 0)
    {
        unsigned char *cp = NULL;
        page_hdr_t *ch = NULL;
        if (page_fetch(pg, cur, 0xFFFF, &cp, &ch) != 0)
        {
            return -1;
        }
        uint16_t ctype = ch->page_type;
        uint32_t cn = ch->n_slots;
        if (cur == hdr->index_root || cn >= BTREE_MIN_FILL)
        {
            break;
        }
        uint32_t par = path[depth - 1];
        uint32_t cidx = path_pos[depth - 1];
        unsigned char *pp = NULL;
        page_hdr_t *ph = NULL;
        if (page_fetch(pg, par, PT_IDX_INNER, &pp, &ph) != 0)
        {
            return -1;
        }
        uint32_t pn = ph->n_slots;
        if (pn == 0 || cidx >= pn)
        {
            return -1;
        }
        idx_rec_t precs[IDX_REC_CAP];
        if (pn > IDX_REC_CAP)
        {
            return -1;
        }
        memcpy(precs, pp + PAGE_BODY_OFF, (size_t)pn * IDX_REC_SIZE);
        int sib_left = 0;
        uint32_t sib_idx = 0;
        if (cidx > 0)
        {
            sib_idx = cidx - 1;
            sib_left = 1;
        }
        else if (pn > 1)
        {
            sib_idx = cidx + 1;
        }
        else
        {
            break; /* 父页仅一子：根塌缩在循环外处理 */
        }
        uint32_t sib_page = precs[sib_idx].page;
        idx_rec_t crecs[IDX_REC_CAP];
        idx_rec_t srecs[IDX_REC_CAP];
        uint32_t cprev = 0, cnext = 0, sprev = 0, snext = 0;
        {
            unsigned char *xp = NULL;
            page_hdr_t *xh = NULL;
            if (page_fetch(pg, cur, ctype, &xp, &xh) != 0 || xh->n_slots > IDX_REC_CAP)
            {
                return -1;
            }
            cn = xh->n_slots;
            cprev = xh->prev_page;
            cnext = xh->next_page;
            if (cn > 0)
            {
                memcpy(crecs, xp + PAGE_BODY_OFF, (size_t)cn * IDX_REC_SIZE);
            }
        }
        uint32_t sn = 0;
        {
            unsigned char *xp = NULL;
            page_hdr_t *xh = NULL;
            if (page_fetch(pg, sib_page, ctype, &xp, &xh) != 0 || xh->n_slots > IDX_REC_CAP)
            {
                return -1;
            }
            sn = xh->n_slots;
            sprev = xh->prev_page;
            snext = xh->next_page;
            if (sn > 0)
            {
                memcpy(srecs, xp + PAGE_BODY_OFF, (size_t)sn * IDX_REC_SIZE);
            }
        }
        (void)cprev;
        (void)sprev;
        if (cn + sn <= IDX_REC_CAP)
        {
            /* 合并：左页存活，右页摘链进空闲页链 */
            uint32_t left_page = sib_left ? sib_page : cur;
            uint32_t right_page = sib_left ? cur : sib_page;
            idx_rec_t *lrecs = sib_left ? srecs : crecs;
            idx_rec_t *rrecs = sib_left ? crecs : srecs;
            uint32_t ln = sib_left ? sn : cn;
            uint32_t rn = sib_left ? cn : sn;
            uint32_t rnext = sib_left ? cnext : snext;
            unsigned char *lp2 = NULL;
            page_hdr_t *lh2 = NULL;
            if (page_fetch_x(pg, left_page, ctype, &lp2, &lh2) != 0)
            {
                return -1;
            }
            if (ln > 0)
            {
                memcpy(lp2 + PAGE_BODY_OFF, lrecs, (size_t)ln * IDX_REC_SIZE);
            }
            if (rn > 0)
            {
                memcpy(lp2 + PAGE_BODY_OFF + (size_t)ln * IDX_REC_SIZE, rrecs,
                       (size_t)rn * IDX_REC_SIZE);
            }
            lh2->n_slots = (uint16_t)(ln + rn);
            lh2->next_page = rnext;
            if (pg->mark_dirty(pg, left_page) != 0)
            {
                return -1;
            }
            if (rnext != 0)
            {
                unsigned char *xp = NULL;
                page_hdr_t *xh = NULL;
                if (page_fetch_x(pg, rnext, ctype, &xp, &xh) != 0)
                {
                    return -1;
                }
                xh->prev_page = left_page;
                if (pg->mark_dirty(pg, rnext) != 0)
                {
                    return -1;
                }
            }
            uint32_t freed_idx = sib_left ? cidx : sib_idx;
            memmove(precs + freed_idx, precs + freed_idx + 1,
                    (size_t)(pn - freed_idx - 1) * IDX_REC_SIZE);
            pn--;
            unsigned char *pp2 = NULL;
            page_hdr_t *ph2 = NULL;
            if (page_fetch_x(pg, par, PT_IDX_INNER, &pp2, &ph2) != 0)
            {
                return -1;
            }
            if (pn > 0)
            {
                memcpy(pp2 + PAGE_BODY_OFF, precs, (size_t)pn * IDX_REC_SIZE);
            }
            ph2->n_slots = (uint16_t)pn;
            if (pg->mark_dirty(pg, par) != 0)
            {
                return -1;
            }
            if (db_free_page_push(pg, hdr, right_page) != 0)
            {
                return -1;
            }
            cur = par;
            depth--;
            continue;
        }
        /* 借一条：下溢页回到半满即停 */
        if (sib_left)
        {
            idx_rec_t moved = srecs[sn - 1];
            unsigned char *xp = NULL;
            page_hdr_t *xh = NULL;
            if (page_fetch_x(pg, sib_page, ctype, &xp, &xh) != 0)
            {
                return -1;
            }
            xh->n_slots = (uint16_t)(sn - 1);
            if (pg->mark_dirty(pg, sib_page) != 0)
            {
                return -1;
            }
            if (page_fetch_x(pg, cur, ctype, &xp, &xh) != 0)
            {
                return -1;
            }
            if (cn > 0)
            {
                memmove(page_rec(xp, 1), page_rec(xp, 0), (size_t)cn * IDX_REC_SIZE);
            }
            *page_rec(xp, 0) = moved;
            xh->n_slots = (uint16_t)(cn + 1);
            if (pg->mark_dirty(pg, cur) != 0)
            {
                return -1;
            }
            precs[cidx].key = moved.key;
        }
        else
        {
            idx_rec_t moved = srecs[0];
            unsigned char *xp = NULL;
            page_hdr_t *xh = NULL;
            if (page_fetch_x(pg, sib_page, ctype, &xp, &xh) != 0)
            {
                return -1;
            }
            if (sn > 1)
            {
                memmove(page_rec(xp, 0), page_rec(xp, 1), (size_t)(sn - 1) * IDX_REC_SIZE);
            }
            xh->n_slots = (uint16_t)(sn - 1);
            if (pg->mark_dirty(pg, sib_page) != 0)
            {
                return -1;
            }
            if (page_fetch_x(pg, cur, ctype, &xp, &xh) != 0)
            {
                return -1;
            }
            *page_rec(xp, cn) = moved;
            xh->n_slots = (uint16_t)(cn + 1);
            if (pg->mark_dirty(pg, cur) != 0)
            {
                return -1;
            }
            precs[sib_idx].key = srecs[1].key;
        }
        {
            unsigned char *pp2 = NULL;
            page_hdr_t *ph2 = NULL;
            if (page_fetch_x(pg, par, PT_IDX_INNER, &pp2, &ph2) != 0)
            {
                return -1;
            }
            memcpy(pp2 + PAGE_BODY_OFF, precs, (size_t)pn * IDX_REC_SIZE);
            ph2->n_slots = (uint16_t)pn;
            if (pg->mark_dirty(pg, par) != 0)
            {
                return -1;
            }
        }
        break;
    }

    /* 根收尾：空叶清空树，单子内页根塌缩一层 */
    {
        unsigned char *rp = NULL;
        page_hdr_t *rh = NULL;
        if (page_fetch(pg, hdr->index_root, 0xFFFF, &rp, &rh) != 0)
        {
            return -1;
        }
        if (rh->page_type == PT_IDX_LEAF && rh->n_slots == 0)
        {
            uint32_t oldroot = hdr->index_root;
            if (db_free_page_push(pg, hdr, oldroot) != 0)
            {
                return -1;
            }
            hdr->index_root = 0;
            hdr->index_height = 0;
            return db_header_store(pg, hdr);
        }
        if (rh->page_type == PT_IDX_INNER && rh->n_slots == 1)
        {
            uint32_t child = page_rec(rp, 0)->page;
            uint32_t oldroot = hdr->index_root;
            if (db_free_page_push(pg, hdr, oldroot) != 0)
            {
                return -1;
            }
            hdr->index_root = child;
            hdr->index_height--;
            return db_header_store(pg, hdr);
        }
        if (rh->page_type == PT_IDX_INNER && rh->n_slots == 0)
        {
            return -1;
        }
    }
    return 0;
}

static int build_level(pager_t *pg, db_header_t *hdr, const idx_rec_t *src, size_t n,
                       uint16_t level, idx_rec_t **next_out, size_t *next_n_out)
{
    size_t pages = (n + IDX_REC_CAP - 1) / IDX_REC_CAP;
    idx_rec_t *upper = (idx_rec_t *)calloc(pages, sizeof(idx_rec_t));
    if (upper == NULL)
    {
        return -1;
    }
    uint16_t type = (level == 0) ? PT_IDX_LEAF : PT_IDX_INNER;
    uint32_t prev = 0;
    size_t k = 0;
    for (size_t i = 0; i < n; i += IDX_REC_CAP, k++)
    {
        uint32_t page = 0;
        if (page_alloc(pg, hdr, &page) != 0 ||
            pg->init_page(pg, page, type, level) != 0)
        {
            free(upper);
            return -1;
        }
        uint32_t cnt = (uint32_t)((n - i < IDX_REC_CAP) ? (n - i) : IDX_REC_CAP);
        unsigned char *p = NULL;
        page_hdr_t *h = NULL;
        if (page_fetch_x(pg, page, type, &p, &h) != 0)
        {
            free(upper);
            return -1;
        }
        memcpy(p + PAGE_BODY_OFF, src + i, (size_t)cnt * IDX_REC_SIZE);
        h->n_slots = (uint16_t)cnt;
        h->prev_page = prev;
        h->next_page = 0;
        if (pg->mark_dirty(pg, page) != 0)
        {
            free(upper);
            return -1;
        }
        if (prev != 0)
        {
            unsigned char *pp = NULL;
            page_hdr_t *ph = NULL;
            if (page_fetch_x(pg, prev, type, &pp, &ph) != 0)
            {
                free(upper);
                return -1;
            }
            ph->next_page = page;
            if (pg->mark_dirty(pg, prev) != 0)
            {
                free(upper);
                return -1;
            }
        }
        upper[k].key = src[i].key;
        upper[k].page = page;
        upper[k].slot = 0;
        upper[k].pad = 0;
        prev = page;
    }
    *next_out = upper;
    *next_n_out = k;
    return 0;
}

int btree_build(pager_t *pg, db_header_t *hdr, const idx_rec_t *entries, size_t n)
{
    if (n == 0)
    {
        hdr->index_root = 0;
        hdr->index_height = 0;
        return db_header_store(pg, hdr);
    }

    idx_rec_t *cur = (idx_rec_t *)malloc(n * sizeof(idx_rec_t));
    if (cur == NULL)
    {
        return -1;
    }
    memcpy(cur, entries, n * sizeof(idx_rec_t));
    size_t cnt = n;
    uint16_t level = 0;

    for (;;)
    {
        idx_rec_t *upper = NULL;
        size_t upper_n = 0;
        if (build_level(pg, hdr, cur, cnt, level, &upper, &upper_n) != 0)
        {
            free(cur);
            return -1;
        }
        free(cur);
        cur = upper;
        cnt = upper_n;
        if (cnt == 1)
        {
            hdr->index_root = cur[0].page;
            hdr->index_height = (uint32_t)(level + 1);
            free(cur);
            return db_header_store(pg, hdr);
        }
        level++;
        if (level > MAX_HEIGHT)
        {
            free(cur);
            return -1;
        }
    }
}

int btree_stats(pager_t *pg, const db_header_t *hdr, uint32_t *height_out,
                uint32_t *leaf_pages_out)
{
    if (height_out != NULL)
    {
        *height_out = hdr->index_height;
    }
    if (leaf_pages_out != NULL)
    {
        *leaf_pages_out = 0;
    }
    if (hdr->index_root == 0 || hdr->index_height == 0)
    {
        return 0;
    }
    uint32_t page = hdr->index_root;
    for (int lvl = (int)hdr->index_height - 1; lvl > 0; lvl--)
    {
        unsigned char *p = NULL;
        page_hdr_t *h = NULL;
        if (page_fetch(pg, page, PT_IDX_INNER, &p, &h) != 0 || h->n_slots == 0)
        {
            return -1;
        }
        page = page_rec(p, 0)->page;
    }
    uint32_t count = 0;
    uint32_t guard = 0;
    while (page != 0 && guard < 10000000u)
    {
        unsigned char *p = NULL;
        page_hdr_t *h = NULL;
        if (page_fetch(pg, page, PT_IDX_LEAF, &p, &h) != 0)
        {
            return -1;
        }
        count++;
        page = h->next_page;
        guard++;
    }
    if (leaf_pages_out != NULL)
    {
        *leaf_pages_out = count;
    }
    return 0;
}
