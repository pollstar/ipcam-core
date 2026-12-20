/*
 * json.c — запись JSON (ROADMAP_SD 5.46): объекты, массивы и пары «ключ-значение» в FILE, запятые расставляются
 * сами. Дерева в памяти нет — всё сразу печатается. Ключи — литералы из кода, не экранируются.
 *
 *   struct json j;
 *   json_open(&j, f);
 *   json_obj(&j, NULL);                 {
 *   json_int(&j, "count", n);             "count":5
 *   json_str_kv(&j, "last", path);        ,"last":"/mnt/..."
 *   json_obj(&j, "applied");              ,"applied":{
 *   json_end(&j);                         }
 *   json_end(&j);                       }
 *
 * В массиве ключ — NULL. Модуль, который ещё печатает свой объект сам (xxx_json(FILE *)), вставляется через
 * json_raw(): она ставит запятую и ключ и отдаёт FILE для значения.
 */
#include <math.h>
#include <stdio.h>

#include "core/ipcam.h"

/* Строка в кавычках: кавычка и обратная косая — с обратной косой, управляющие символы — \\u00XX. */
void json_str(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; s++) {
        if (*s == '"' || *s == '\\')
            fprintf(f, "\\%c", *s);
        else if ((unsigned char)*s < 0x20)
            fprintf(f, "\\u%04x", (unsigned char)*s);
        else
            fputc(*s, f);
    }
    fputc('"', f);
}

void json_open(struct json *j, FILE *f)
{
    j->f = f;
    j->depth = 0;
    j->over = 0;
    j->comma = 0;
}

/* Запятая перед не первым значением уровня и ключ. */
FILE *json_raw(struct json *j, const char *key)
{
    if (j->comma & (1u << j->depth))
        fputc(',', j->f);
    j->comma |= 1u << j->depth;
    if (key)
        fprintf(j->f, "\"%s\":", key);
    return j->f;
}

static void json_down(struct json *j, const char *key, int c)
{
    fputc(c, json_raw(j, key));
    if (j->depth >= JSON_DEPTH_MAX)     /* глубже не бывает; если будет — лишние уровни делят бит предельного: */
        j->over++;                      /* открытый уровень всегда пуст, а у закрытого родителя значение уже есть */
    else
        j->depth++;
    j->comma &= ~(1u << j->depth);
}

void json_obj(struct json *j, const char *key) { json_down(j, key, '{'); }
void json_arr(struct json *j, const char *key) { json_down(j, key, '['); }

static void json_up(struct json *j, int c)
{
    if (j->over) {
        j->over--;
        j->comma |= 1u << j->depth;     /* вернулись к родителю на том же бите: закрытый уровень — его значение */
    } else if (j->depth > 0) {
        j->depth--;
    }
    fputc(c, j->f);
}

void json_end(struct json *j) { json_up(j, '}'); }
void json_arr_end(struct json *j) { json_up(j, ']'); }

void json_int(struct json *j, const char *key, long long v) { fprintf(json_raw(j, key), "%lld", v); }
void json_uint(struct json *j, const char *key, unsigned long long v) { fprintf(json_raw(j, key), "%llu", v); }

void json_num(struct json *j, const char *key, double v, int prec)
{
    if (isfinite(v))
        fprintf(json_raw(j, key), "%.*f", prec, v);
    else
        fputs("null", json_raw(j, key));    /* nan и inf — не JSON: весь файл перестал бы разбираться */
}

void json_bool(struct json *j, const char *key, int v) { fputs(v ? "true" : "false", json_raw(j, key)); }
void json_null(struct json *j, const char *key) { fputs("null", json_raw(j, key)); }

void json_str_kv(struct json *j, const char *key, const char *s)
{
    if (s)
        json_str(json_raw(j, key), s);
    else
        fputs("null", json_raw(j, key));
}
