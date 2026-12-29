/*
 * json.c — JSON writing (ROADMAP_SD 5.46): objects, arrays and key-value pairs into a FILE, commas are placed
 * automatically. There is no tree in memory — everything is printed at once. Keys are literals from the code, not escaped.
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
 * In an array the key is NULL. A module that still prints its own object itself (xxx_json(FILE *)) is inserted via
 * json_raw(): it puts the comma and key and returns the FILE for the value.
 */
#include <math.h>
#include <stdio.h>

#include "core/ipcam.h"

/* Quoted string: quote and backslash get a backslash, control characters become \\u00XX. */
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

/* Comma before a non-first value of a level, and the key. */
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
    if (j->depth >= JSON_DEPTH_MAX)     /* never happens deeper; if it does, the extra levels share the bit of the last one: */
        j->over++;                      /* an open level is always empty, and a closed parent already has a value */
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
        j->comma |= 1u << j->depth;     /* back to the parent on the same bit: the closed level is its value */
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
        fputs("null", json_raw(j, key));    /* nan and inf are not JSON: the whole file would stop parsing */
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
