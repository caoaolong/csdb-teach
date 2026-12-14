#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "engine.h"
#include "record.h"
#include "stmt.h"

typedef enum
{
    COL_TEXT,
    COL_INT32,
} col_type_t;

typedef struct
{
    const char *name;
    size_t off;
    size_t size;
    col_type_t type;
} col_info_t;

static const col_info_t COLS[] = {
    {"id", offsetof(student_t, id), sizeof(((student_t *)0)->id), COL_INT32},
    {"student_no", offsetof(student_t, student_no), sizeof(((student_t *)0)->student_no), COL_TEXT},
    {"name", offsetof(student_t, name), sizeof(((student_t *)0)->name), COL_TEXT},
    {"gender", offsetof(student_t, gender), sizeof(((student_t *)0)->gender), COL_TEXT},
    {"age", offsetof(student_t, age), sizeof(((student_t *)0)->age), COL_INT32},
    {"major", offsetof(student_t, major), sizeof(((student_t *)0)->major), COL_TEXT},
    {"grade", offsetof(student_t, grade), sizeof(((student_t *)0)->grade), COL_TEXT},
    {"course", offsetof(student_t, course), sizeof(((student_t *)0)->course), COL_TEXT},
    {"score", offsetof(student_t, score), sizeof(((student_t *)0)->score), COL_INT32},
    {"email", offsetof(student_t, email), sizeof(((student_t *)0)->email), COL_TEXT},
    {"phone", offsetof(student_t, phone), sizeof(((student_t *)0)->phone), COL_TEXT},
};
#define NCOL (sizeof(COLS) / sizeof(COLS[0]))

static const col_info_t *find_col(const char *name)
{
    for (size_t i = 0; i < NCOL; i++)
    {
        if (strcmp(name, COLS[i].name) == 0)
        {
            return &COLS[i];
        }
    }
    return NULL;
}

void stmt_usage_cols(void)
{
    fprintf(stderr, "可用列: id(禁改), student_no, name, gender, age, major, grade, course, score, email, phone\n");
}

int stmt_col_index(const char *name)
{
    for (size_t i = 0; i < NCOL; i++)
    {
        if (strcmp(name, COLS[i].name) == 0)
        {
            return (int)i;
        }
    }
    return -1;
}

const char *stmt_col_name(int idx)
{
    if (idx < 0 || (size_t)idx >= NCOL)
    {
        return NULL;
    }
    return COLS[idx].name;
}

int stmt_col_is_int(int idx)
{
    if (idx < 0 || (size_t)idx >= NCOL)
    {
        return 0;
    }
    return COLS[idx].type == COL_INT32;
}

/* id 字符串校验（delete/insert 要求 id > 0） */
static int check_qid(const char *id_str, int positive, int64_t *out)
{
    int64_t qid = 0;
    if (!parse_id(id_str, &qid) || (positive && qid <= 0))
    {
        fprintf(stderr, "ID 非法: %s\n", id_str);
        return 1;
    }
    *out = qid;
    return 0;
}

int stmt_parse_query(const char *id_str, stmt_t *out)
{
    memset(out, 0, sizeof(*out));
    out->type = STMT_QUERY;
    out->has_where = 1;
    return check_qid(id_str, 0, &out->qid);
}

int stmt_parse_query_all(stmt_t *out)
{
    memset(out, 0, sizeof(*out));
    out->type = STMT_QUERY;
    out->has_where = 0;
    out->qid = 0;
    return 0;
}

int stmt_parse_range(int64_t lo, int has_hi, int64_t hi, int limit, stmt_t *out)
{
    if (limit < 0)
    {
        fprintf(stderr, "LIMIT 非法: %d\n", limit);
        return 1;
    }
    memset(out, 0, sizeof(*out));
    out->type = STMT_QUERY;
    out->has_where = 1;
    out->is_range = 1;
    out->qid = lo;
    out->has_hi = has_hi;
    out->qid_hi = hi;
    out->limit = limit;
    return 0;
}

int stmt_parse_delete(const char *id_str, stmt_t *out)
{
    memset(out, 0, sizeof(*out));
    out->type = STMT_DELETE;
    return check_qid(id_str, 1, &out->qid);
}

int stmt_parse_update(const char *id_str, const char *column,
                      const char *value, stmt_t *out)
{
    memset(out, 0, sizeof(*out));
    out->type = STMT_UPDATE;
    if (check_qid(id_str, 1, &out->qid) != 0)
    {
        return 1;
    }
    const col_info_t *col = find_col(column);
    if (col == NULL)
    {
        fprintf(stderr, "未知列: %s\n", column);
        stmt_usage_cols();
        return 1;
    }
    if (strcmp(column, "id") == 0)
    {
        fprintf(stderr, "id 列禁止修改（会破坏索引顺序）\n");
        return 1;
    }
    if (col->size > sizeof(out->assign.val))
    {
        fprintf(stderr, "内部错误：列宽超出缓冲\n");
        return 1;
    }
    out->assign.off = col->off;
    out->assign.size = col->size;
    if (col->type == COL_INT32)
    {
        char *end = NULL;
        long v = strtol(value, &end, 10);
        if (end == value || *end != '\0')
        {
            fprintf(stderr, "列 %s 需要整数，当前: %s\n", column, value);
            return 1;
        }
        if (v > INT32_MAX || v < INT32_MIN)
        {
            fprintf(stderr, "列 %s 数值越界: %s\n", column, value);
            return 1;
        }
        int32_t i32 = (int32_t)v;
        memset(out->assign.val, 0, col->size);
        memcpy(out->assign.val, &i32, col->size);
    }
    else
    {
        memset(out->assign.val, 0, col->size);
        strncpy((char *)out->assign.val, value, col->size - 1);
    }
    return 0;
}

/* 列序与 import.c 的表头一致 */
enum
{
    C_ID = 0,
    C_STUDENT_NO = 1,
    C_NAME = 2,
    C_GENDER = 3,
    C_AGE = 4,
    C_MAJOR = 5,
    C_GRADE = 6,
    C_COURSE = 7,
    C_SCORE = 8,
    C_EMAIL = 9,
    C_PHONE = 10,
    C_NCOL = 11
};

static void set_text(char *dst, size_t cap, const char *v)
{
    strncpy(dst, v, cap - 1);
    dst[cap - 1] = '\0';
}

static int strict_i32(const char *v, const char *col, int32_t *out)
{
    char *end = NULL;
    long x = strtol(v, &end, 10);
    if (end == v || *end != '\0')
    {
        fprintf(stderr, "列 %s 需要整数，当前: %s\n", col, v);
        return 0;
    }
    if (x > INT32_MAX || x < INT32_MIN)
    {
        fprintf(stderr, "列 %s 数值越界: %s\n", col, v);
        return 0;
    }
    *out = (int32_t)x;
    return 1;
}

int stmt_parse_insert(const char *csv_line, stmt_t *out)
{
    memset(out, 0, sizeof(*out));
    out->type = STMT_INSERT;
    size_t len = strlen(csv_line);
    char v[256];
    student_t *nr = (student_t *)out->row;

    int64_t qid = 0;
    if (!csv_value(csv_line, len, C_ID, v, sizeof(v)) ||
        !parse_id(v, &qid) || qid <= 0)
    {
        fprintf(stderr, "ID 非法: %s\n", v);
        return 1;
    }
    memset(nr, 0, sizeof(*nr));
    nr->id = qid;
    out->qid = qid;
    if (!csv_value(csv_line, len, C_STUDENT_NO, v, sizeof(v)))
    {
        goto missing;
    }
    set_text(nr->student_no, sizeof(nr->student_no), v);
    if (!csv_value(csv_line, len, C_NAME, v, sizeof(v)))
    {
        goto missing;
    }
    set_text(nr->name, sizeof(nr->name), v);
    if (!csv_value(csv_line, len, C_GENDER, v, sizeof(v)))
    {
        goto missing;
    }
    set_text(nr->gender, sizeof(nr->gender), v);
    if (!csv_value(csv_line, len, C_AGE, v, sizeof(v)))
    {
        goto missing;
    }
    if (!strict_i32(v, "age", &nr->age))
    {
        return 1;
    }
    if (!csv_value(csv_line, len, C_MAJOR, v, sizeof(v)))
    {
        goto missing;
    }
    set_text(nr->major, sizeof(nr->major), v);
    if (!csv_value(csv_line, len, C_GRADE, v, sizeof(v)))
    {
        goto missing;
    }
    set_text(nr->grade, sizeof(nr->grade), v);
    if (!csv_value(csv_line, len, C_COURSE, v, sizeof(v)))
    {
        goto missing;
    }
    set_text(nr->course, sizeof(nr->course), v);
    if (!csv_value(csv_line, len, C_SCORE, v, sizeof(v)))
    {
        goto missing;
    }
    if (!strict_i32(v, "score", &nr->score))
    {
        return 1;
    }
    if (!csv_value(csv_line, len, C_EMAIL, v, sizeof(v)))
    {
        goto missing;
    }
    set_text(nr->email, sizeof(nr->email), v);
    if (!csv_value(csv_line, len, C_PHONE, v, sizeof(v)))
    {
        goto missing;
    }
    set_text(nr->phone, sizeof(nr->phone), v);
    out->has_row = 1;
    return 0;

missing:
    fprintf(stderr, "CSV 行缺少列（需要 %d 列：id,student_no,name,gender,age,major,grade,course,score,email,phone）\n", C_NCOL);
    return 1;
}
