/* SPDX-License-Identifier: MPL-2.0 */
/* test_json.c - the JSON reader/writer (src/util/json.c). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/util/json.h"

static int fails, checks;

#define CHECK(cond)                                                       \
    do {                                                                  \
        checks++;                                                         \
        if (!(cond)) {                                                    \
            fails++;                                                      \
            fprintf(stderr, "%s:%d: FAILED: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                 \
    } while (0)

static json *P(const char *s)
{
    return json_parse(s, strlen(s), NULL, 0);
}

static int roundtrip(const char *in, const char *want)
{
    json *v = P(in);
    char *out;
    int ok;
    if (!v)
        return 0;
    out = json_dump(v, 0);
    ok = out && !strcmp(out, want);
    if (!ok)
        fprintf(stderr, "  roundtrip %s -> %s (want %s)\n", in, out ? out : "(null)", want);
    free(out);
    json_free(v);
    return ok;
}

static void test_valid(void)
{
    json *v;
    CHECK(roundtrip(" { \"a\" : 1 , \"b\":[true,false,null], \"c\":\"x\" } ", "{\"a\":1,\"b\":[true,false,null],\"c\":\"x\"}"));
    CHECK(roundtrip("[]", "[]"));
    CHECK(roundtrip("{}", "{}"));
    CHECK(roundtrip("-0", "0"));
    CHECK(roundtrip("-6", "-6"));
    CHECK(roundtrip("-0E10", "0"));         /* fuzz find: was "-0", unstable */
    CHECK(roundtrip("-0.0", "0"));
    CHECK(roundtrip("1.5", "1.5"));
    CHECK(roundtrip("1e3", "1000"));
    CHECK(roundtrip("123456789012345678", "123456789012345678"));
    CHECK(roundtrip("\"\\u00e9\\ud83d\\ude00\"", "\"\xC3\xA9\xF0\x9F\x98\x80\""));    /* é + emoji */
    CHECK(roundtrip("\"\\ud83d\"", "\"\xEF\xBF\xBD\""));         /* lone surrogate -> U+FFFD */
    CHECK(roundtrip("\"\\udc00x\"", "\"\xEF\xBF\xBDx\""));
    CHECK(roundtrip("\"\\ud83d\\u0041\"", "\"\xEF\xBF\xBD" "A\""));   /* high + not-low */
    CHECK(roundtrip("\"a\\\"b\\\\c\\/d\\n\"", "\"a\\\"b\\\\c/d\\n\""));
    CHECK(roundtrip("\"<script>&\"", "\"\\u003cscript\\u003e\\u0026\""));
    CHECK(roundtrip("{\"k\":1,\"k\":2}", "{\"k\":2}"));             /* last one wins */

    v = P("{\"s\":\"hi\",\"b\":true,\"i\":-6,\"f\":0.5,\"n\":null,\"big\":99999999999999999999}");
    CHECK(v != NULL);
    CHECK(!strcmp(json_get_str(v, "s", "?"), "hi"));
    CHECK(json_get_bool(v, "b", 0) == 1);
    CHECK(json_get_int(v, "i", 0) == -6);
    CHECK(json_get_int(v, "f", 7) == 7);          /* not an integer */
    CHECK(json_get_int(v, "big", 7) == 7);        /* too big for int64 */
    CHECK(json_get(v, "n")->type == JSON_NULL);
    CHECK(json_get(v, "missing") == NULL);
    CHECK(!strcmp(json_get_str(v, "i", "fb"), "fb"));
    json_free(v);

    /* \u0000 inside a string keeps its length */
    v = P("\"a\\u0000b\"");
    CHECK(v && v->type == JSON_STR && v->len == 3 && v->str[1] == 0);
    json_free(v);
}

static void test_invalid(void)
{
    static const char *const bad[] = {
        "", " ", "{", "[", "[1,]", "{\"a\":}", "{\"a\" 1}", "{a:1}", "[1 2]", "01", "1.", ".5", "-", "1e",
        "+1", "tru", "nul", "\"abc", "\"\\x\"", "\"\\u12\"", "\"\\u12G4\"", "\"a\nb\"", "[1]x", "1 2",
        "\"\xC3\"", "\"\xC0\xAF\"", "\"\xED\xA0\x80\"", "\"\xF4\x90\x80\x80\"", "\"\xFF\"", "NaN", "Infinity",
        "1e999", "{\"a\":1,}", "\x00",
    };
    size_t i;
    char err[100];
    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        json *v = json_parse(bad[i], strlen(bad[i]) + (bad[i][0] == 0 && i == sizeof bad / sizeof bad[0] - 1), err,
                             sizeof err);
        if (v)
            fprintf(stderr, "  accepted bad input #%lu\n", (unsigned long)i);
        CHECK(v == NULL);
        CHECK(err[0] != 0);
        json_free(v);
    }
}

static void test_depth(void)
{
    char deep[2 * (JSON_MAX_DEPTH + 10) + 1];
    size_t i, n = JSON_MAX_DEPTH + 10;
    json *v;
    for (i = 0; i < n; i++) {
        deep[i] = '[';
        deep[2 * n - 1 - i] = ']';
    }
    deep[2 * n] = 0;
    v = P(deep);
    CHECK(v == NULL);           /* too deep */
    n = JSON_MAX_DEPTH;
    for (i = 0; i < n; i++) {
        deep[i] = '[';
        deep[2 * n - 1 - i] = ']';
    }
    deep[2 * n] = 0;
    v = P(deep);
    CHECK(v != NULL);
    json_free(v);
}

static void test_build(void)
{
    json *o = json_new(JSON_OBJ), *a = json_new(JSON_ARR), *c;
    char *t;
    CHECK(json_set_str(o, "name", "Dream\"cast") == 0);
    CHECK(json_set_int(o, "gain", -6) == 0);
    CHECK(json_set_bool(o, "on", 1) == 0);
    CHECK(json_set_null(o, "ports") == 0);
    json_push(a, json_new_str("x"));
    json_push(a, json_new_int(2));
    CHECK(json_set(o, "list", a) == 0);
    CHECK(json_set_int(o, "gain", -3) == 0);     /* replace keeps the order */
    t = json_dump(o, 0);
    CHECK(t && !strcmp(t, "{\"name\":\"Dream\\\"cast\",\"gain\":-3,\"on\":true,\"ports\":null,\"list\":[\"x\",2]}"));
    free(t);
    c = json_copy(o);
    CHECK(json_remove(c, "on") == 1);
    CHECK(json_remove(c, "on") == 0);
    t = json_dump(c, 2);
    CHECK(t && !strcmp(t, "{\n  \"name\": \"Dream\\\"cast\",\n  \"gain\": -3,\n  \"ports\": null,\n"
                          "  \"list\": [\n    \"x\",\n    2\n  ]\n}"));
    free(t);
    json_free(c);
    /* invalid UTF-8 on the way out becomes U+FFFD, control characters are escaped */
    {
        jbuf b;
        jb_init(&b);
        jb_str(&b, "a\xFF" "b\x01", 4);
        CHECK(b.p && !strcmp(b.p, "\"a\xEF\xBF\xBD" "b\\u0001\""));
        jb_free(&b);
    }
    json_free(o);
    CHECK(json_set(NULL, "x", json_new_int(1)) == -1);    /* frees the value */
    CHECK(json_push(NULL, json_new_int(1)) == -1);
}

int main(void)
{
    test_valid();
    test_invalid();
    test_depth();
    test_build();
    printf("test_json: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
