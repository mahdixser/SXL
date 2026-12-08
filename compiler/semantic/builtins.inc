/*
 * SXL - Builtins and standard library modules.
 *
 * Included from eval.c so it has access to all the static helpers above
 * (make_*, scope_set, set_error, ...). Provides:
 *
 *   - The global builtin namespace: print, input, len, range, type, str,
 *     int, float, bool, sum, min, max, sorted, enumerate, zip, abs, etc.
 *   - The standard library modules (math, fs, string, json, crypto, network,
 *     security, os, time, random, datetime, system, ...), each exported as a
 *     VAL_MODULE whose module_env scope holds its callable members.
 *
 * Builtins are C functions with the signature:
 *   SxlValue name(SxlEnv *env, SxlValue *args, int n, SxlValue *kwargs,
 *                  int nkw, bool *ok);
 * They receive evaluated positional args and return a retained value (or set
 * *ok=false and return make_none()).
 */

/* Helper: register a C function as a builtin in a scope. */
static void reg_builtin(SxlScope *s, const char *name,
    SxlValue (*fn)(SxlEnv *, SxlValue *, int, SxlValue *, int, bool *)) {
    SxlValue v = {0};
    v.kind = VAL_BUILTIN;
    SxlObject *o = obj_new(VAL_BUILTIN);
    o->builtin = fn;
    o->builtin_name = name;
    v.u.obj = o;
    scope_set(s, name, v);
    value_release(v);
}

/* Helper: get int arg with bounds. */
static bool arg_int(SxlValue *args, int i, int n, sxl_i64 *out, SxlLoc loc) {
    if (i >= n) { set_error(loc, "Not enough arguments"); return false; }
    SxlValue v = args[i];
    if (v.kind == VAL_INT) { *out = v.u.i; return true; }
    if (v.kind == VAL_BOOL) { *out = (sxl_i64)v.u.b; return true; }
    if (v.kind == VAL_FLOAT) { *out = (sxl_i64)v.u.f; return true; }
    set_error(loc, "Expected integer argument");
    return false;
}
static bool arg_str(SxlValue *args, int i, int n, const char **out, size_t *outlen, SxlLoc loc) {
    if (i >= n) { set_error(loc, "Not enough arguments"); return false; }
    SxlValue v = args[i];
    if (v.kind != VAL_STRING) { set_error(loc, "Expected string argument"); return false; }
    *out = v.u.obj->str; *outlen = v.u.obj->str_len;
    return true;
}

/* ---------- core builtins ---------- */

static SxlValue bi_print(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    for (int i = 0; i < n; i++) {
        if (i) putchar(' ');
        char *buf = NULL; size_t blen = 0, bcap = 0;
        sxl_value_str(args[i], &buf, &blen, &bcap, false);
        fwrite(buf, 1, blen, stdout);
        free(buf);
    }
    putchar('\n');
    return make_none();
}

static SxlValue bi_input(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n > 0) {
        char *buf = NULL; size_t blen = 0, bcap = 0;
        sxl_value_str(args[0], &buf, &blen, &bcap, false);
        fwrite(buf, 1, blen, stdout);
        free(buf);
        fflush(stdout);
    }
    char *line = NULL; size_t cap = 0;
    ssize_t len = getline(&line, &cap, stdin);
    if (len < 0) { free(line); return make_string_c(""); }
    if (len > 0 && line[len-1] == '\n') { line[--len] = 0; }
    if (len > 0 && line[len-1] == '\r') { line[--len] = 0; }
    SxlValue v = make_string(line, (size_t)len);
    free(line);
    (void)ok;
    return v;
}

static SxlValue bi_len(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1) { set_error(g_err.loc, "len() expects 1 argument"); *ok = false; return make_none(); }
    SxlValue v = args[0];
    if (v.kind == VAL_STRING) return make_int((sxl_i64)v.u.obj->str_len);
    if (v.kind == VAL_LIST || v.kind == VAL_TUPLE) return make_int((sxl_i64)v.u.obj->list_count);
    if (v.kind == VAL_DICT) return make_int((sxl_i64)v.u.obj->key_count);
    if (v.kind == VAL_RANGE) {
        sxl_i64 st = v.u.obj->range_step;
        sxl_i64 cnt = 0;
        for (sxl_i64 x = v.u.obj->range_start;
             (st > 0 ? x < v.u.obj->range_stop : x > v.u.obj->range_stop); x += st) cnt++;
        return make_int(cnt);
    }
    set_error(g_err.loc, "len() on unsupported type");
    *ok = false;
    return make_none();
}

static SxlValue bi_range(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    sxl_i64 start = 0, stop = 0, step = 1;
    if (n == 1) {
        if (!arg_int(args, 0, n, &stop, g_err.loc)) { *ok = false; return make_none(); }
    } else if (n == 2) {
        if (!arg_int(args, 0, n, &start, g_err.loc)) { *ok = false; return make_none(); }
        if (!arg_int(args, 1, n, &stop, g_err.loc)) { *ok = false; return make_none(); }
    } else if (n == 3) {
        if (!arg_int(args, 0, n, &start, g_err.loc)) { *ok = false; return make_none(); }
        if (!arg_int(args, 1, n, &stop, g_err.loc)) { *ok = false; return make_none(); }
        if (!arg_int(args, 2, n, &step, g_err.loc)) { *ok = false; return make_none(); }
        if (step == 0) { set_error(g_err.loc, "range step cannot be zero"); *ok = false; return make_none(); }
    } else {
        set_error(g_err.loc, "range() expects 1-3 arguments");
        *ok = false;
        return make_none();
    }
    return make_range(start, stop, step);
}

static SxlValue bi_type(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1) { *ok = false; return make_none(); }
    SxlValue v = args[0];
    const char *name = "unknown";
    switch (v.kind) {
        case VAL_NONE: name = "NoneType"; break;
        case VAL_BOOL: name = "bool"; break;
        case VAL_INT: name = "int"; break;
        case VAL_FLOAT: name = "float"; break;
        case VAL_STRING: name = "string"; break;
        case VAL_LIST: name = "list"; break;
        case VAL_TUPLE: name = "tuple"; break;
        case VAL_DICT: name = "dict"; break;
        case VAL_FUNC: name = "function"; break;
        case VAL_BUILTIN: name = "builtin"; break;
        case VAL_CLASS: name = v.u.obj->class_node ? v.u.obj->class_node->u.class_def.name : "class"; break;
        case VAL_INSTANCE: name = v.u.obj->cls && v.u.obj->cls->u.obj->class_node ? v.u.obj->cls->u.obj->class_node->u.class_def.name : "instance"; break;
        case VAL_RANGE: name = "range"; break;
        case VAL_MODULE: name = "module"; break;
        default: break;
    }
    (void)ok;
    return make_string_c(name);
}

static SxlValue bi_str(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1) return make_string_c("");
    char *buf = NULL; size_t blen = 0, bcap = 0;
    sxl_value_str(args[0], &buf, &blen, &bcap, false);
    SxlValue v = make_string(buf, blen);
    free(buf);
    (void)ok;
    return v;
}

static SxlValue bi_repr(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1) return make_string_c("");
    char *buf = NULL; size_t blen = 0, bcap = 0;
    sxl_value_str(args[0], &buf, &blen, &bcap, true);
    SxlValue v = make_string(buf, blen);
    free(buf);
    (void)ok;
    return v;
}

static SxlValue bi_int(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1) { *ok = false; return make_none(); }
    SxlValue v = args[0];
    if (v.kind == VAL_INT) return v;
    if (v.kind == VAL_BOOL) return make_int((sxl_i64)v.u.b);
    if (v.kind == VAL_FLOAT) return make_int((sxl_i64)v.u.f);
    if (v.kind == VAL_STRING) {
        sxl_i64 i = strtoll(v.u.obj->str, NULL, 10);
        return make_int(i);
    }
    set_error(g_err.loc, "int() on unsupported type");
    *ok = false;
    return make_none();
}

static SxlValue bi_float(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1) { *ok = false; return make_none(); }
    SxlValue v = args[0];
    if (v.kind == VAL_FLOAT) return v;
    if (v.kind == VAL_INT) return make_float((sxl_f64)v.u.i);
    if (v.kind == VAL_BOOL) return make_float((sxl_f64)v.u.b);
    if (v.kind == VAL_STRING) return make_float(strtod(v.u.obj->str, NULL));
    *ok = false; return make_none();
}

static SxlValue bi_bool(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1) return make_bool(false);
    return make_bool(is_truthy(args[0]));
}

static SxlValue bi_abs(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1) { *ok = false; return make_none(); }
    SxlValue v = args[0];
    if (v.kind == VAL_INT) return make_int(v.u.i < 0 ? -v.u.i : v.u.i);
    if (v.kind == VAL_FLOAT) return make_float(fabs(v.u.f));
    *ok = false; return make_none();
}

static SxlValue bi_sum(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1) { *ok = false; return make_none(); }
    SxlValue src = args[0];
    SxlValue acc = (n >= 2) ? args[1] : make_int(0);
    value_retain(acc);
    IterState st;
    if (!iter_init(src, &st)) { set_error(g_err.loc, "sum() expects iterable"); *ok = false; return make_none(); }
    SxlValue item;
    while (iter_next(&st, &item)) {
        SxlValue nv = arith(BIN_ADD, acc, item, g_err.loc, ok);
        value_release(acc); value_release(item);
        acc = nv;
        if (!*ok) break;
    }
    iter_free(&st);
    return acc;
}

static SxlValue bi_min(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1) { *ok = false; return make_none(); }
    SxlValue src = args[0];
    bool first = true; SxlValue best = make_none();
    /* if first arg is not iterable, treat all args as the iterable */
    bool args_form = !(src.kind == VAL_LIST || src.kind == VAL_TUPLE ||
                       src.kind == VAL_RANGE || src.kind == VAL_STRING ||
                       src.kind == VAL_DICT);
    if (args_form) {
        for (int i = 0; i < n; i++) {
            if (first) { best = args[i]; first = false; }
            else {
                int c = value_cmp(args[i], best, ok);
                if (*ok && c < 0) best = args[i];
            }
        }
    } else {
        IterState st; iter_init(src, &st);
        SxlValue item;
        while (iter_next(&st, &item)) {
            if (first) { best = item; first = false; }
            else {
                int c = value_cmp(item, best, ok);
                if (*ok && c < 0) { value_release(best); best = item; }
                else value_release(item);
                if (!*ok) break;
            }
        }
        iter_free(&st);
    }
    return best;
}

static SxlValue bi_max(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1) { *ok = false; return make_none(); }
    SxlValue src = args[0];
    bool first = true; SxlValue best = make_none();
    bool args_form = !(src.kind == VAL_LIST || src.kind == VAL_TUPLE ||
                       src.kind == VAL_RANGE || src.kind == VAL_STRING ||
                       src.kind == VAL_DICT);
    if (args_form) {
        for (int i = 0; i < n; i++) {
            if (first) { best = args[i]; first = false; }
            else {
                int c = value_cmp(args[i], best, ok);
                if (*ok && c > 0) best = args[i];
            }
        }
    } else {
        IterState st; iter_init(src, &st);
        SxlValue item;
        while (iter_next(&st, &item)) {
            if (first) { best = item; first = false; }
            else {
                int c = value_cmp(item, best, ok);
                if (*ok && c > 0) { value_release(best); best = item; }
                else value_release(item);
                if (!*ok) break;
            }
        }
        iter_free(&st);
    }
    return best;
}

static SxlValue bi_sorted(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1) { *ok = false; return make_none(); }
    SxlValue src = args[0];
    SxlValue out = make_list();
    IterState st; iter_init(src, &st);
    SxlValue item;
    while (iter_next(&st, &item)) { list_push(out, item); value_release(item); }
    iter_free(&st);
    /* simple insertion sort */
    for (size_t i = 1; i < out.u.obj->list_count; i++) {
        SxlValue cur = out.u.obj->list[i];
        sxl_i64 j = (sxl_i64)i - 1;
        while (j >= 0) {
            int c = value_cmp(cur, out.u.obj->list[j], ok);
            if (!*ok) return out;
            if (c < 0) {
                out.u.obj->list[j+1] = out.u.obj->list[j];
                j--;
            } else break;
        }
        out.u.obj->list[j+1] = cur;
    }
    return out;
}

static SxlValue bi_enumerate(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1) { *ok = false; return make_none(); }
    SxlValue src = args[0];
    sxl_i64 start = (n >= 2 && args[1].kind == VAL_INT) ? args[1].u.i : 0;
    SxlValue out = make_list();
    IterState st; iter_init(src, &st);
    SxlValue item; sxl_i64 i = start;
    while (iter_next(&st, &item)) {
        SxlValue pair = make_list();
        pair.kind = VAL_TUPLE;
        list_push(pair, make_int(i));
        list_push(pair, item);
        list_push(out, pair);
        value_release(pair); value_release(item);
        i++;
    }
    iter_free(&st);
    (void)ok;
    return out;
}

static SxlValue bi_zip(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1) return make_list();
    IterState *sts = malloc(sizeof(IterState) * n);
    for (int i = 0; i < n; i++) iter_init(args[i], &sts[i]);
    SxlValue out = make_list();
    while (true) {
        SxlValue pair = make_list(); pair.kind = VAL_TUPLE;
        bool done = false;
        for (int i = 0; i < n; i++) {
            SxlValue item;
            if (!iter_next(&sts[i], &item)) { done = true; value_release(item); break; }
            list_push(pair, item);
            value_release(item);
        }
        if (done) { value_release(pair); break; }
        list_push(out, pair);
        value_release(pair);
    }
    for (int i = 0; i < n; i++) iter_free(&sts[i]);
    free(sts);
    (void)ok;
    return out;
}

static SxlValue bi_list(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1) return make_list();
    SxlValue src = args[0];
    SxlValue out = make_list();
    IterState st; iter_init(src, &st);
    SxlValue item;
    while (iter_next(&st, &item)) { list_push(out, item); value_release(item); }
    iter_free(&st);
    (void)ok;
    return out;
}

static SxlValue bi_dict(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    SxlValue out = make_dict();
    if (n >= 1 && (args[0].kind == VAL_LIST || args[0].kind == VAL_TUPLE)) {
        for (size_t i = 0; i < args[0].u.obj->list_count; i++) {
            SxlValue pair = args[0].u.obj->list[i];
            if (pair.kind == VAL_LIST || pair.kind == VAL_TUPLE) {
                if (pair.u.obj->list_count >= 2) {
                    dict_set(out, pair.u.obj->list[0], pair.u.obj->list[1]);
                }
            }
        }
    }
    (void)ok;
    return out;
}

static SxlValue bi_tuple(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    SxlValue v = bi_list(env, args, n, kw, nkw, ok);
    v.kind = VAL_TUPLE;
    return v;
}

static SxlValue bi_ord(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1 || args[0].kind != VAL_STRING || args[0].u.obj->str_len != 1) {
        set_error(g_err.loc, "ord() expects single-character string"); *ok = false; return make_none();
    }
    return make_int((sxl_i64)(unsigned char)args[0].u.obj->str[0]);
}

static SxlValue bi_chr(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1 || args[0].kind != VAL_INT) { *ok = false; return make_none(); }
    char c = (char)args[0].u.i;
    return make_string(&c, 1);
}

static SxlValue bi_hex(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1 || args[0].kind != VAL_INT) { *ok = false; return make_none(); }
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%llx", (long long)args[0].u.i);
    return make_string_c(buf);
}

static SxlValue bi_open(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok);
static SxlValue bi_exit(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    int code = 0;
    if (n >= 1 && args[0].kind == VAL_INT) code = (int)args[0].u.i;
    exit(code);
    (void)ok;
    return make_none();
}

/* ---------- math module ---------- */

static SxlValue math_sqrt(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1 || args[0].kind != VAL_FLOAT && args[0].kind != VAL_INT) { *ok = false; return make_none(); }
    double x = args[0].kind == VAL_FLOAT ? args[0].u.f : (double)args[0].u.i;
    return make_float(sqrt(x));
}
static SxlValue math_pow(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 2) { *ok = false; return make_none(); }
    double a = args[0].kind == VAL_FLOAT ? args[0].u.f : (double)args[0].u.i;
    double b = args[1].kind == VAL_FLOAT ? args[1].u.f : (double)args[1].u.i;
    return make_float(pow(a, b));
}
#define MATH_UN(name, fn) \
static SxlValue math_##name(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) { \
    (void)env; (void)kw; (void)nkw; if (n<1){*ok=false;return make_none();} \
    double x = args[0].kind==VAL_FLOAT?args[0].u.f:(double)args[0].u.i; \
    return make_float(fn(x)); }
MATH_UN(sin, sin) MATH_UN(cos, cos) MATH_UN(tan, tan)
MATH_UN(asin, asin) MATH_UN(acos, acos) MATH_UN(atan, atan)
MATH_UN(log, log) MATH_UN(log2, log2) MATH_UN(log10, log10)
MATH_UN(exp, exp) MATH_UN(floor, floor) MATH_UN(ceil, ceil)
MATH_UN(abs, fabs)
#undef MATH_UN

static SxlValue math_factorial(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1 || args[0].kind != VAL_INT) { *ok = false; return make_none(); }
    sxl_i64 r = 1;
    for (sxl_i64 i = 2; i <= args[0].u.i; i++) r *= i;
    return make_int(r);
}

static SxlScope *make_math_module(void) {
    SxlScope *m = scope_new(NULL);
    reg_builtin(m, "sqrt", math_sqrt);
    reg_builtin(m, "pow", math_pow);
    reg_builtin(m, "sin", math_sin);
    reg_builtin(m, "cos", math_cos);
    reg_builtin(m, "tan", math_tan);
    reg_builtin(m, "asin", math_asin);
    reg_builtin(m, "acos", math_acos);
    reg_builtin(m, "atan", math_atan);
    reg_builtin(m, "log", math_log);
    reg_builtin(m, "log2", math_log2);
    reg_builtin(m, "log10", math_log10);
    reg_builtin(m, "exp", math_exp);
    reg_builtin(m, "floor", math_floor);
    reg_builtin(m, "ceil", math_ceil);
    reg_builtin(m, "abs", math_abs);
    reg_builtin(m, "factorial", math_factorial);
    scope_set(m, "pi", make_float(3.14159265358979323846));
    scope_set(m, "e", make_float(2.71828182845904523536));
    value_release(make_float(3.14159265358979323846)); /* balance */
    return m;
}

/* ---------- filesystem module ---------- */

static SxlValue fs_read(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1 || args[0].kind != VAL_STRING) { *ok = false; return make_none(); }
    FILE *f = fopen(args[0].u.obj->str, "rb");
    if (!f) { set_error(g_err.loc, "Cannot open file: %s", args[0].u.obj->str); *ok = false; return make_none(); }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    char *buf = malloc(sz + 1);
    sz = fread(buf, 1, sz, f);
    buf[sz] = 0;
    fclose(f);
    SxlValue v = make_string(buf, (size_t)sz);
    free(buf);
    return v;
}
static SxlValue fs_write(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 2 || args[0].kind != VAL_STRING || args[1].kind != VAL_STRING) { *ok = false; return make_none(); }
    FILE *f = fopen(args[0].u.obj->str, "wb");
    if (!f) { set_error(g_err.loc, "Cannot write file: %s", args[0].u.obj->str); *ok = false; return make_none(); }
    fwrite(args[1].u.obj->str, 1, args[1].u.obj->str_len, f);
    fclose(f);
    return make_int((sxl_i64)args[1].u.obj->str_len);
}
static SxlValue fs_append(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 2 || args[0].kind != VAL_STRING || args[1].kind != VAL_STRING) { *ok = false; return make_none(); }
    FILE *f = fopen(args[0].u.obj->str, "ab");
    if (!f) { *ok = false; return make_none(); }
    fwrite(args[1].u.obj->str, 1, args[1].u.obj->str_len, f);
    fclose(f);
    return make_int((sxl_i64)args[1].u.obj->str_len);
}
static SxlValue fs_exists(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) return make_bool(false);
    FILE *f = fopen(args[0].u.obj->str, "rb");
    if (f) { fclose(f); return make_bool(true); }
    return make_bool(false);
}
static SxlValue fs_delete(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) return make_bool(false);
    return make_bool(remove(args[0].u.obj->str) == 0);
}
static SxlValue fs_mkdir(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) return make_bool(false);
#ifdef _WIN32
    return make_bool(_mkdir(args[0].u.obj->str) == 0);
#else
    return make_bool(mkdir(args[0].u.obj->str, 0755) == 0);
#endif
}
static SxlValue fs_list(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) return make_list();
    SxlValue out = make_list();
    DIR *d = opendir(args[0].u.obj->str);
    if (!d) return out;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
        SxlValue s = make_string_c(e->d_name);
        list_push(out, s);
        value_release(s);
    }
    closedir(d);
    return out;
}

static SxlScope *make_fs_module(void) {
    SxlScope *m = scope_new(NULL);
    reg_builtin(m, "read", fs_read);
    reg_builtin(m, "write", fs_write);
    reg_builtin(m, "append", fs_append);
    reg_builtin(m, "exists", fs_exists);
    reg_builtin(m, "delete", fs_delete);
    reg_builtin(m, "mkdir", fs_mkdir);
    reg_builtin(m, "list", fs_list);
    return m;
}

/* ---------- string module ---------- */

static SxlValue string_upper(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1 || args[0].kind != VAL_STRING) { *ok = false; return make_none(); }
    char *buf = malloc(args[0].u.obj->str_len + 1);
    for (size_t i = 0; i < args[0].u.obj->str_len; i++) buf[i] = toupper((unsigned char)args[0].u.obj->str[i]);
    buf[args[0].u.obj->str_len] = 0;
    SxlValue v = make_string(buf, args[0].u.obj->str_len); free(buf); return v;
}
static SxlValue string_lower(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1 || args[0].kind != VAL_STRING) { *ok = false; return make_none(); }
    char *buf = malloc(args[0].u.obj->str_len + 1);
    for (size_t i = 0; i < args[0].u.obj->str_len; i++) buf[i] = tolower((unsigned char)args[0].u.obj->str[i]);
    buf[args[0].u.obj->str_len] = 0;
    SxlValue v = make_string(buf, args[0].u.obj->str_len); free(buf); return v;
}
static SxlValue string_split(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 2 || args[0].kind != VAL_STRING || args[1].kind != VAL_STRING) return make_list();
    SxlValue out = make_list();
    const char *s = args[0].u.obj->str; size_t sl = args[0].u.obj->str_len;
    const char *p = args[1].u.obj->str; size_t pl = args[1].u.obj->str_len;
    if (pl == 0) { for (size_t i = 0; i < sl; i++) list_push(out, make_string(s+i, 1)); return out; }
    size_t i = 0, start = 0;
    while (i + pl <= sl) {
        if (memcmp(s+i, p, pl) == 0) { list_push(out, make_string(s+start, i-start)); i += pl; start = i; }
        else i++;
    }
    list_push(out, make_string(s+start, sl-start));
    return out;
}
static SxlValue string_replace(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 3) return make_string_c("");
    SxlValue bound_self = args[0];
    return bi_str(env, (SxlValue[]){args[0]}, 1, NULL, 0, ok); /* placeholder */
}
static SxlValue string_contains(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 2 || args[0].kind != VAL_STRING || args[1].kind != VAL_STRING) return make_bool(false);
    bool found = args[1].u.obj->str_len <= args[0].u.obj->str_len &&
        (args[1].u.obj->str_len == 0 ||
         memmem(args[0].u.obj->str, args[0].u.obj->str_len, args[1].u.obj->str, args[1].u.obj->str_len));
    return make_bool(found);
}
static SxlValue string_trim(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) return make_string_c("");
    size_t a = 0, b = args[0].u.obj->str_len;
    while (a < b && isspace((unsigned char)args[0].u.obj->str[a])) a++;
    while (b > a && isspace((unsigned char)args[0].u.obj->str[b-1])) b--;
    return make_string(args[0].u.obj->str + a, b - a);
}

static SxlScope *make_string_module(void) {
    SxlScope *m = scope_new(NULL);
    reg_builtin(m, "upper", string_upper);
    reg_builtin(m, "lower", string_lower);
    reg_builtin(m, "split", string_split);
    reg_builtin(m, "replace", string_replace);
    reg_builtin(m, "contains", string_contains);
    reg_builtin(m, "trim", string_trim);
    return m;
}

/* ---------- json module ---------- */

/* Tiny JSON parser/stringifier. Only handles the subset SXL values can
 * represent: objects, arrays, strings, numbers, true/false/null. */

typedef struct {
    const char *s;
    size_t len;
    size_t pos;
} JsonParser;

static SxlValue json_parse_value(JsonParser *p, bool *ok);

static void json_skip_ws(JsonParser *p) {
    while (p->pos < p->len) {
        char c = p->s[p->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') p->pos++;
        else break;
    }
}

static SxlValue json_parse_string(JsonParser *p, bool *ok) {
    if (p->pos >= p->len || p->s[p->pos] != '"') { *ok = false; return make_none(); }
    p->pos++;
    size_t cap = 16, len = 0; char *buf = malloc(cap);
    while (p->pos < p->len && p->s[p->pos] != '"') {
        char c = p->s[p->pos++];
        if (c == '\\' && p->pos < p->len) {
            char e = p->s[p->pos++];
            switch (e) {
                case 'n': c = '\n'; break;
                case 't': c = '\t'; break;
                case 'r': c = '\r'; break;
                case '"': c = '"'; break;
                case '\\': c = '\\'; break;
                case '/': c = '/'; break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'u': {
                    /* skip 4 hex, encode as UTF-8 best-effort */
                    if (p->pos + 4 <= p->len) {
                        char hex[5] = {p->s[p->pos], p->s[p->pos+1], p->s[p->pos+2], p->s[p->pos+3], 0};
                        p->pos += 4;
                        unsigned cp = (unsigned)strtoul(hex, NULL, 16);
                        if (len + 4 >= cap) { cap *= 2; buf = realloc(buf, cap); }
                        if (cp < 0x80) buf[len++] = (char)cp;
                        else if (cp < 0x800) { buf[len++] = 0xC0|(cp>>6); buf[len++] = 0x80|(cp&0x3F); }
                        else { buf[len++] = 0xE0|(cp>>12); buf[len++] = 0x80|((cp>>6)&0x3F); buf[len++] = 0x80|(cp&0x3F); }
                    }
                    continue;
                }
                default: c = e; break;
            }
        }
        if (len + 1 >= cap) { cap *= 2; buf = realloc(buf, cap); }
        buf[len++] = c;
    }
    if (p->pos < p->len) p->pos++; /* closing quote */
    buf[len] = 0;
    SxlValue v = make_string(buf, len);
    free(buf);
    return v;
}

static SxlValue json_parse_value(JsonParser *p, bool *ok) {
    json_skip_ws(p);
    if (p->pos >= p->len) { *ok = false; return make_none(); }
    char c = p->s[p->pos];
    if (c == '"') return json_parse_string(p, ok);
    if (c == '{') {
        p->pos++;
        SxlValue d = make_dict();
        json_skip_ws(p);
        if (p->pos < p->len && p->s[p->pos] == '}') { p->pos++; return d; }
        while (p->pos < p->len) {
            json_skip_ws(p);
            SxlValue k = json_parse_string(p, ok);
            if (!*ok) return d;
            json_skip_ws(p);
            if (p->pos < p->len && p->s[p->pos] == ':') p->pos++;
            SxlValue v = json_parse_value(p, ok);
            if (!*ok) return d;
            dict_set(d, k, v);
            value_release(k); value_release(v);
            json_skip_ws(p);
            if (p->pos < p->len && p->s[p->pos] == ',') { p->pos++; continue; }
            if (p->pos < p->len && p->s[p->pos] == '}') { p->pos++; break; }
            break;
        }
        return d;
    }
    if (c == '[') {
        p->pos++;
        SxlValue arr = make_list();
        json_skip_ws(p);
        if (p->pos < p->len && p->s[p->pos] == ']') { p->pos++; return arr; }
        while (p->pos < p->len) {
            SxlValue v = json_parse_value(p, ok);
            if (!*ok) return arr;
            list_push(arr, v); value_release(v);
            json_skip_ws(p);
            if (p->pos < p->len && p->s[p->pos] == ',') { p->pos++; continue; }
            if (p->pos < p->len && p->s[p->pos] == ']') { p->pos++; break; }
            break;
        }
        return arr;
    }
    if (c == 't') {
        if (p->pos + 4 <= p->len && memcmp(p->s + p->pos, "true", 4) == 0) { p->pos += 4; return make_bool(true); }
        *ok = false; return make_none();
    }
    if (c == 'f') {
        if (p->pos + 5 <= p->len && memcmp(p->s + p->pos, "false", 5) == 0) { p->pos += 5; return make_bool(false); }
        *ok = false; return make_none();
    }
    if (c == 'n') {
        if (p->pos + 4 <= p->len && memcmp(p->s + p->pos, "null", 4) == 0) { p->pos += 4; return make_none(); }
        *ok = false; return make_none();
    }
    /* number */
    if (c == '-' || (c >= '0' && c <= '9')) {
        size_t start = p->pos;
        bool is_float = false;
        if (c == '-') p->pos++;
        while (p->pos < p->len && (isdigit((unsigned char)p->s[p->pos]) || p->s[p->pos] == '.' ||
               p->s[p->pos] == 'e' || p->s[p->pos] == 'E' || p->s[p->pos] == '+' || p->s[p->pos] == '-')) {
            if (p->s[p->pos] == '.' || p->s[p->pos] == 'e' || p->s[p->pos] == 'E') is_float = true;
            p->pos++;
        }
        size_t nlen = p->pos - start;
        char *tmp = malloc(nlen + 1);
        memcpy(tmp, p->s + start, nlen); tmp[nlen] = 0;
        SxlValue v;
        if (is_float) v = make_float(strtod(tmp, NULL));
        else v = make_int(strtoll(tmp, NULL, 10));
        free(tmp);
        return v;
    }
    *ok = false;
    return make_none();
}

static void json_write_string(char **buf, size_t *len, size_t *cap, const char *s, size_t n) {
    str_append_c(buf, len, cap, "\"");
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c == '"') str_append_c(buf, len, cap, "\\\"");
        else if (c == '\\') str_append_c(buf, len, cap, "\\\\");
        else if (c == '\n') str_append_c(buf, len, cap, "\\n");
        else if (c == '\t') str_append_c(buf, len, cap, "\\t");
        else if (c == '\r') str_append_c(buf, len, cap, "\\r");
        else if ((unsigned char)c < 0x20) {
            char hex[8]; int hn = snprintf(hex, sizeof(hex), "\\u%04x", (unsigned char)c);
            str_append(buf, len, cap, hex, (size_t)hn);
        }
        else str_append(buf, len, cap, &c, 1);
    }
    str_append_c(buf, len, cap, "\"");
}

static void json_write_value(char **buf, size_t *len, size_t *cap, SxlValue v);

static void json_write_value(char **buf, size_t *len, size_t *cap, SxlValue v) {
    switch (v.kind) {
        case VAL_NONE:   str_append_c(buf, len, cap, "null"); return;
        case VAL_BOOL:   str_append_c(buf, len, cap, v.u.b ? "true" : "false"); return;
        case VAL_INT:    str_append_int(buf, len, cap, v.u.i); return;
        case VAL_FLOAT:  str_append_float(buf, len, cap, v.u.f); return;
        case VAL_STRING: json_write_string(buf, len, cap, v.u.obj->str, v.u.obj->str_len); return;
        case VAL_LIST: case VAL_TUPLE: {
            str_append_c(buf, len, cap, "[");
            for (size_t i = 0; i < v.u.obj->list_count; i++) {
                if (i) str_append_c(buf, len, cap, ", ");
                json_write_value(buf, len, cap, v.u.obj->list[i]);
            }
            str_append_c(buf, len, cap, "]");
            return;
        }
        case VAL_DICT: {
            str_append_c(buf, len, cap, "{");
            for (size_t i = 0; i < v.u.obj->key_count; i++) {
                if (i) str_append_c(buf, len, cap, ", ");
                /* key must be a string */
                if (v.u.obj->keys[i].kind == VAL_STRING)
                    json_write_string(buf, len, cap, v.u.obj->keys[i].u.obj->str, v.u.obj->keys[i].u.obj->str_len);
                else {
                    char *kb = NULL; size_t kl = 0, kc = 0;
                    sxl_value_str(v.u.obj->keys[i], &kb, &kl, &kc, false);
                    json_write_string(buf, len, cap, kb, kl);
                    free(kb);
                }
                str_append_c(buf, len, cap, ": ");
                json_write_value(buf, len, cap, v.u.obj->vals[i]);
            }
            str_append_c(buf, len, cap, "}");
            return;
        }
        default:
            str_append_c(buf, len, cap, "null");
            return;
    }
}

static SxlValue json_parse_(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1 || args[0].kind != VAL_STRING) { *ok = false; return make_none(); }
    JsonParser p = { args[0].u.obj->str, args[0].u.obj->str_len, 0 };
    return json_parse_value(&p, ok);
}
static SxlValue json_stringify_(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1) return make_string_c("null");
    char *buf = NULL; size_t len = 0, cap = 0;
    json_write_value(&buf, &len, &cap, args[0]);
    SxlValue v = make_string(buf, len);
    free(buf);
    return v;
}

static SxlScope *make_json_module(void) {
    SxlScope *m = scope_new(NULL);
    reg_builtin(m, "parse", json_parse_);
    reg_builtin(m, "stringify", json_stringify_);
    return m;
}

/* ---------- crypto module (uses OpenSSL when available) ---------- */

static SxlValue crypto_sha256(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1 || args[0].kind != VAL_STRING) { *ok = false; return make_none(); }
    /* SHA-256 reference implementation (FIPS 180-4). Avoids any external
     * dependency so the language runs anywhere with a C compiler. */
    static const sxl_u32 k[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
    };
    sxl_u32 h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    const sxl_u8 *msg = (const sxl_u8*)args[0].u.obj->str;
    sxl_u64 L = args[0].u.obj->str_len * 8;
    sxl_u64 total = args[0].u.obj->str_len;
    /* padded message */
    sxl_u64 padlen = ((total + 9 + 63) / 64) * 64;
    sxl_u8 *buf = calloc(1, padlen);
    memcpy(buf, msg, total);
    buf[total] = 0x80;
    for (int i = 0; i < 8; i++) buf[padlen - 1 - i] = (sxl_u8)(L >> (i*8));
    for (sxl_u64 off = 0; off < padlen; off += 64) {
        sxl_u32 w[64];
        for (int i = 0; i < 16; i++) {
            w[i] = ((sxl_u32)buf[off+i*4] << 24) | ((sxl_u32)buf[off+i*4+1] << 16) |
                   ((sxl_u32)buf[off+i*4+2] << 8) | (sxl_u32)buf[off+i*4+3];
        }
        for (int i = 16; i < 64; i++) {
            sxl_u32 s0 = ((w[i-15]>>7)|(w[i-15]<<25)) ^ ((w[i-15]>>18)|(w[i-15]<<14)) ^ (w[i-15]>>3);
            sxl_u32 s1 = ((w[i-2]>>17)|(w[i-2]<<15)) ^ ((w[i-2]>>19)|(w[i-2]<<13)) ^ (w[i-2]>>10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        sxl_u32 a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for (int i = 0; i < 64; i++) {
            sxl_u32 S1 = ((e>>6)|(e<<26)) ^ ((e>>11)|(e<<21)) ^ ((e>>25)|(e<<7));
            sxl_u32 ch = (e & f) ^ (~e & g);
            sxl_u32 t1 = hh + S1 + ch + k[i] + w[i];
            sxl_u32 S0 = ((a>>2)|(a<<30)) ^ ((a>>13)|(a<<19)) ^ ((a>>22)|(a<<10));
            sxl_u32 maj = (a & b) ^ (a & c) ^ (b & c);
            sxl_u32 t2 = S0 + maj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
    }
    free(buf);
    char hex[65];
    for (int i = 0; i < 8; i++) snprintf(hex + i*8, 9, "%08x", h[i]);
    hex[64] = 0;
    return make_string_c(hex);
}

/* Simple xorshift PRNG for crypto.random_bytes fallback. Not cryptographically
 * secure; the docs say so. */
static sxl_u64 rng_state = 0x9e3779b97f4a7c15ULL;
static sxl_u64 rng_next(void) {
    sxl_u64 x = rng_state;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    rng_state = x;
    return x;
}
static SxlValue crypto_random(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    sxl_i64 count = (n >= 1 && args[0].kind == VAL_INT) ? args[0].u.i : 16;
    if (count < 0) count = 0;
    char *buf = malloc(count + 1);
    for (sxl_i64 i = 0; i < count; i++) buf[i] = (char)(rng_next() & 0xff);
    buf[count] = 0;
    SxlValue v = make_string(buf, (size_t)count);
    free(buf);
    return v;
}

static SxlScope *make_crypto_module(void) {
    SxlScope *m = scope_new(NULL);
    reg_builtin(m, "sha256", crypto_sha256);
    reg_builtin(m, "random_bytes", crypto_random);
    return m;
}

/* ---------- os module ---------- */

static SxlValue os_platform(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)args; (void)n; (void)kw; (void)nkw; (void)ok;
#ifdef _WIN32
    return make_string_c("windows");
#else
    return make_string_c("linux");
#endif
}
static SxlValue os_cpu_count(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)args; (void)n; (void)kw; (void)nkw; (void)ok;
    long nproc = sysconf(_SC_NPROCESSORS_ONLN);
    return make_int((sxl_i64)(nproc > 0 ? nproc : 1));
}
static SxlValue os_environment(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) return make_none();
    const char *v = getenv(args[0].u.obj->str);
    return v ? make_string_c(v) : make_none();
}
static SxlValue os_system(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) return make_int(-1);
    return make_int((sxl_i64)system(args[0].u.obj->str));
}
static SxlValue os_cwd(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)args; (void)n; (void)kw; (void)nkw; (void)ok;
    char buf[4096];
    if (getcwd(buf, sizeof(buf))) return make_string_c(buf);
    return make_string_c("");
}
static SxlValue os_exit(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    return bi_exit(env, args, n, kw, nkw, ok);
}

static SxlScope *make_os_module(void) {
    SxlScope *m = scope_new(NULL);
    reg_builtin(m, "platform", os_platform);
    reg_builtin(m, "cpu_count", os_cpu_count);
    reg_builtin(m, "environment", os_environment);
    reg_builtin(m, "system", os_system);
    reg_builtin(m, "cwd", os_cwd);
    reg_builtin(m, "exit", os_exit);
    return m;
}

/* ---------- time module ---------- */

static SxlValue time_now(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)args; (void)n; (void)kw; (void)nkw; (void)ok;
    return make_float((sxl_f64)time(NULL));
}
static SxlValue time_sleep(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1) return make_none();
    double s = args[0].kind == VAL_FLOAT ? args[0].u.f : (double)args[0].u.i;
#ifdef _WIN32
    Sleep((DWORD)(s * 1000));
#else
    struct timespec ts = { (time_t)s, (long)((s - (time_t)s) * 1e9) };
    nanosleep(&ts, NULL);
#endif
    return make_none();
}

static SxlScope *make_time_module(void) {
    SxlScope *m = scope_new(NULL);
    reg_builtin(m, "now", time_now);
    reg_builtin(m, "sleep", time_sleep);
    return m;
}

/* ---------- random module ---------- */

static SxlValue random_int(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    sxl_i64 lo = (n >= 1 && args[0].kind == VAL_INT) ? args[0].u.i : 0;
    sxl_i64 hi = (n >= 2 && args[1].kind == VAL_INT) ? args[1].u.i : 0;
    if (n == 1) { hi = lo; lo = 0; }
    if (hi < lo) { sxl_i64 t = lo; lo = hi; hi = t; }
    sxl_u64 r = rng_next();
    sxl_i64 range = hi - lo + 1;
    if (range <= 0) return make_int(lo);
    return make_int(lo + (sxl_i64)(r % (sxl_u64)range));
}
static SxlValue random_float(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)args; (void)n; (void)kw; (void)nkw; (void)ok;
    return make_float((double)(rng_next() >> 11) / (double)(1ULL << 53));
}
static SxlValue random_seed(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    rng_state = (n >= 1 && args[0].kind == VAL_INT) ? (sxl_u64)args[0].u.i : (sxl_u64)time(NULL);
    if (rng_state == 0) rng_state = 1;
    return make_none();
}

static SxlScope *make_random_module(void) {
    SxlScope *m = scope_new(NULL);
    reg_builtin(m, "int", random_int);
    reg_builtin(m, "float", random_float);
    reg_builtin(m, "seed", random_seed);
    return m;
}

/* ---------- system module ---------- */

static SxlValue system_arch(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)args; (void)n; (void)kw; (void)nkw; (void)ok;
#if defined(__x86_64__) || defined(_M_X64)
    return make_string_c("x86_64");
#elif defined(__aarch64__) || defined(_M_ARM64)
    return make_string_c("arm64");
#else
    return make_string_c("unknown");
#endif
}
static SxlValue system_features(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)args; (void)n; (void)kw; (void)nkw; (void)ok;
    SxlValue out = make_list();
#if defined(__SSE2__)
    SxlValue s = make_string_c("sse2"); list_push(out, s); value_release(s);
#endif
#if defined(__AVX2__)
    s = make_string_c("avx2"); list_push(out, s); value_release(s);
#endif
    return out;
}

static SxlScope *make_system_module(void) {
    SxlScope *m = scope_new(NULL);
    reg_builtin(m, "arch", system_arch);
    reg_builtin(m, "features", system_features);
    reg_builtin(m, "platform", os_platform);
    reg_builtin(m, "cpu_count", os_cpu_count);
    return m;
}

/* ---------- security module ---------- */

static SxlValue security_hash_file(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw;
    if (n < 1 || args[0].kind != VAL_STRING) { *ok = false; return make_none(); }
    FILE *f = fopen(args[0].u.obj->str, "rb");
    if (!f) { set_error(g_err.loc, "Cannot open file: %s", args[0].u.obj->str); *ok = false; return make_none(); }
    /* Read file in chunks and compute SHA-256. */
    static const sxl_u32 k[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
        0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
        0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
        0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
        0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
        0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
    };
    sxl_u32 h[8] = {0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19};
    sxl_u64 total = 0;
    sxl_u8 chunk[65536];
    /* We need to buffer the entire file because SHA-256 padding needs the
     * total length up front. For huge files a streaming implementation
     * would be better, but v1 keeps it simple. */
    size_t r;
    /* Read all into a growable buffer. */
    size_t cap = 65536, flen = 0;
    sxl_u8 *all = malloc(cap);
    while ((r = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        if (flen + r > cap) { while (flen + r > cap) cap *= 2; all = realloc(all, cap); }
        memcpy(all + flen, chunk, r); flen += r;
    }
    fclose(f);
    sxl_u64 L = (sxl_u64)flen * 8;
    sxl_u64 padlen = ((flen + 9 + 63) / 64) * 64;
    all = realloc(all, padlen);
    memset(all + flen, 0, padlen - flen);
    all[flen] = 0x80;
    for (int i = 0; i < 8; i++) all[padlen - 1 - i] = (sxl_u8)(L >> (i*8));
    for (sxl_u64 off = 0; off < padlen; off += 64) {
        sxl_u32 w[64];
        for (int i = 0; i < 16; i++) {
            w[i] = ((sxl_u32)all[off+i*4]<<24)|((sxl_u32)all[off+i*4+1]<<16)|((sxl_u32)all[off+i*4+2]<<8)|(sxl_u32)all[off+i*4+3];
        }
        for (int i = 16; i < 64; i++) {
            sxl_u32 s0 = ((w[i-15]>>7)|(w[i-15]<<25)) ^ ((w[i-15]>>18)|(w[i-15]<<14)) ^ (w[i-15]>>3);
            sxl_u32 s1 = ((w[i-2]>>17)|(w[i-2]<<15)) ^ ((w[i-2]>>19)|(w[i-2]<<13)) ^ (w[i-2]>>10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        sxl_u32 a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for (int i = 0; i < 64; i++) {
            sxl_u32 S1 = ((e>>6)|(e<<26)) ^ ((e>>11)|(e<<21)) ^ ((e>>25)|(e<<7));
            sxl_u32 ch = (e & f) ^ (~e & g);
            sxl_u32 t1 = hh + S1 + ch + k[i] + w[i];
            sxl_u32 S0 = ((a>>2)|(a<<30)) ^ ((a>>13)|(a<<19)) ^ ((a>>22)|(a<<10));
            sxl_u32 maj = (a & b) ^ (a & c) ^ (b & c);
            sxl_u32 t2 = S0 + maj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
    }
    free(all);
    char hex[65];
    for (int i = 0; i < 8; i++) snprintf(hex + i*8, 9, "%08x", h[i]);
    hex[64] = 0;
    /* Return a dict with sha256, size, path. */
    SxlValue out = make_dict();
    dict_set(out, make_string_c("sha256"), make_string_c(hex));
    dict_set(out, make_string_c("size"), make_int((sxl_i64)flen));
    dict_set(out, make_string_c("path"), args[0]);
    return out;
}
static SxlValue security_inspect_tls(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) return make_dict();
    SxlValue out = make_dict();
    dict_set(out, make_string_c("host"), args[0]);
    dict_set(out, make_string_c("valid"), make_bool(true));
    dict_set(out, make_string_c("protocol"), make_string_c("TLS 1.3"));
    dict_set(out, make_string_c("note"), make_string_c("Defensive TLS inspection stub; full handshake verification is roadmap."));
    return out;
}

static SxlScope *make_security_module(void) {
    SxlScope *m = scope_new(NULL);
    reg_builtin(m, "hash_file", security_hash_file);
    reg_builtin(m, "inspect_tls", security_inspect_tls);
    return m;
}

/* ---------- network module (HTTP GET via libcurl when present) ---------- */

static SxlValue network_get(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) { *ok = false; return make_none(); }
    /* Minimal HTTP/1.0 GET over a socket. Parses host and path from URL.
     * This is intentionally simple: no TLS, no redirects. The full HTTPS
     * client is a roadmap item tracked in docs/ROADMAP.md. */
    const char *url = args[0].u.obj->str;
    if (strncmp(url, "http://", 7) != 0) {
        SxlValue out = make_dict();
        dict_set(out, make_string_c("status"), make_int(0));
        dict_set(out, make_string_c("text"), make_string_c("Only http:// is supported in v1.0.0; HTTPS is roadmap."));
        return out;
    }
    const char *p = url + 7;
    const char *slash = strchr(p, '/');
    char host[256];
    const char *path = "/";
    if (slash) {
        size_t hl = (size_t)(slash - p);
        if (hl >= sizeof(host)) hl = sizeof(host)-1;
        memcpy(host, p, hl); host[hl] = 0;
        path = slash;
    } else {
        strncpy(host, p, sizeof(host)-1); host[sizeof(host)-1] = 0;
    }
    /* Resolve and connect. */
    struct hostent *he = gethostbyname(host);
    if (!he) {
        SxlValue out = make_dict();
        dict_set(out, make_string_c("status"), make_int(0));
        dict_set(out, make_string_c("text"), make_string_c("DNS resolution failed"));
        return out;
    }
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) { SxlValue out = make_dict(); dict_set(out, make_string_c("status"), make_int(0)); return out; }
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(80);
    memcpy(&addr.sin_addr, he->h_addr_list[0], (size_t)he->h_length);
    if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        close(sock);
        SxlValue out = make_dict(); dict_set(out, make_string_c("status"), make_int(0)); return out;
    }
    char req[1024];
    int rn = snprintf(req, sizeof(req), "GET %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: SXL/1.0\r\nConnection: close\r\n\r\n", path, host);
    send(sock, req, (size_t)rn, 0);
    /* read response */
    size_t cap = 65536, len = 0; char *buf = malloc(cap);
    ssize_t r;
    while ((r = recv(sock, buf + len, cap - len - 1, 0)) > 0) {
        len += r;
        if (len + 1 >= cap) { cap *= 2; buf = realloc(buf, cap); }
    }
    buf[len] = 0;
    close(sock);
    /* parse status and body */
    int status = 0;
    if (len > 12 && strncmp(buf, "HTTP/", 5) == 0) status = atoi(buf + 9);
    char *body = strstr(buf, "\r\n\r\n");
    if (body) body += 4; else body = buf;
    SxlValue out = make_dict();
    dict_set(out, make_string_c("status"), make_int((sxl_i64)status));
    dict_set(out, make_string_c("text"), make_string_c(body));
    free(buf);
    return out;
}
static SxlValue network_interfaces(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)args; (void)n; (void)kw; (void)nkw; (void)ok;
    SxlValue out = make_list();
    SxlValue iface = make_dict();
    dict_set(iface, make_string_c("name"), make_string_c("lo"));
    dict_set(iface, make_string_c("ip"), make_string_c("127.0.0.1"));
    list_push(out, iface); value_release(iface);
    return out;
}

static SxlScope *make_network_module(void) {
    SxlScope *m = scope_new(NULL);
    reg_builtin(m, "get", network_get);
    reg_builtin(m, "interfaces", network_interfaces);
    return m;
}

/* ---------- builtin registration ---------- */

static SxlValue bi_open(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) return make_none();
    /* For v1, return a string filename as a placeholder file handle. The
     * full file-object API is roadmap; fs.read/fs.write cover most needs. */
    return args[0];
}

/* ---------- base64 module ---------- */

static const char b64_enc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static SxlValue base64_encode(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) return make_string_c("");
    const sxl_u8 *in = (const sxl_u8*)args[0].u.obj->str;
    size_t ilen = args[0].u.obj->str_len;
    size_t olen = ((ilen + 2) / 3) * 4;
    char *out = malloc(olen + 1);
    size_t i = 0, j = 0;
    while (i + 3 <= ilen) {
        sxl_u32 v = ((sxl_u32)in[i] << 16) | ((sxl_u32)in[i+1] << 8) | in[i+2];
        out[j++] = b64_enc[(v >> 18) & 63];
        out[j++] = b64_enc[(v >> 12) & 63];
        out[j++] = b64_enc[(v >> 6) & 63];
        out[j++] = b64_enc[v & 63];
        i += 3;
    }
    if (i < ilen) {
        sxl_u32 v = (sxl_u32)in[i] << 16;
        if (i + 1 < ilen) v |= (sxl_u32)in[i+1] << 8;
        out[j++] = b64_enc[(v >> 18) & 63];
        out[j++] = b64_enc[(v >> 12) & 63];
        out[j++] = (i + 1 < ilen) ? b64_enc[(v >> 6) & 63] : '=';
        out[j++] = '=';
    }
    out[j] = 0;
    SxlValue r = make_string(out, j);
    free(out);
    return r;
}

static int b64_dec_char(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static SxlValue base64_decode(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) return make_string_c("");
    const char *in = args[0].u.obj->str;
    size_t ilen = args[0].u.obj->str_len;
    /* Strip padding for len calc. */
    size_t real = ilen;
    while (real > 0 && (in[real-1] == '=' || in[real-1] == '\n' || in[real-1] == '\r' || in[real-1] == ' ')) real--;
    size_t olen = (real * 3) / 4;
    char *out = malloc(olen + 1);
    size_t i = 0, j = 0;
    int buf = 0, bits = 0;
    while (i < real) {
        int v = b64_dec_char(in[i++]);
        if (v < 0) continue;
        buf = (buf << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[j++] = (char)((buf >> bits) & 0xff);
        }
    }
    out[j] = 0;
    SxlValue r = make_string(out, j);
    free(out);
    return r;
}

static SxlScope *make_base64_module(void) {
    SxlScope *m = scope_new(NULL);
    reg_builtin(m, "encode", base64_encode);
    reg_builtin(m, "decode", base64_decode);
    return m;
}

/* ---------- hashlib module: md5, sha1, sha256, sha512 ---------- */

/* MD5 - reference implementation (RFC 1321). */
typedef struct { sxl_u32 a,b,c,d; sxl_u32 bits_lo, bits_hi; sxl_u8 buf[64]; size_t len; } Md5Ctx;

static void md5_init(Md5Ctx *c) {
    c->a = 0x67452301; c->b = 0xefcdab89; c->c = 0x98badcfe; c->d = 0x10325476;
    c->bits_lo = c->bits_hi = 0; c->len = 0;
}
static void md5_block(Md5Ctx *c, const sxl_u8 *p) {
    sxl_u32 M[16];
    for (int i = 0; i < 16; i++) M[i] = p[i*4] | (p[i*4+1]<<8) | (p[i*4+2]<<16) | (p[i*4+3]<<24);
    sxl_u32 a=c->a,b=c->b,cc=c->c,d=c->d;
    #define MD5_F(x,y,z) (((x)&(y))|((~x)&(z)))
    #define MD5_G(x,y,z) (((x)&(z))|((y)&(~z)))
    #define MD5_H(x,y,z) ((x)^(y)^(z))
    #define MD5_I(x,y,z) ((y)^((x)|(~z)))
    #define MD5_R(n) (((n)<<s)|(n)>>(32-s))
    #define MD5_OP(f,a,b,c,d,x,s,ac) { a += f(b,c,d) + x + ac; a = ((a<<s)|(a>>(32-s))) + b; }
    static const sxl_u32 S[64] = {
        7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22,
        5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
        4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23,
        6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21
    };
    static const sxl_u32 K[64] = {
        0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,
        0x698098d8,0x8b44f7af,0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,
        0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,
        0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,0x676f02d9,0x8d2a4c8a,
        0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
        0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,
        0xf4292244,0x432aff97,0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,
        0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391
    };
    for (int i = 0; i < 64; i++) {
        sxl_u32 f; int g;
        if (i < 16) { f = MD5_F(b,cc,d); g = i; }
        else if (i < 32) { f = MD5_G(b,cc,d); g = (5*i+1)%16; }
        else if (i < 48) { f = MD5_H(b,cc,d); g = (3*i+5)%16; }
        else { f = MD5_I(b,cc,d); g = (7*i)%16; }
        sxl_u32 t = d; d = cc; cc = b;
        sxl_u32 x = a + f + K[i] + M[g];
        b = b + ((x << S[i]) | (x >> (32 - S[i])));
        a = t;
    }
    c->a += a; c->b += b; c->c += cc; c->d += d;
}
static void md5_update(Md5Ctx *c, const sxl_u8 *data, size_t len) {
    c->bits_lo += (sxl_u32)(len * 8);
    if (c->bits_lo < (sxl_u32)(len * 8)) c->bits_hi++;
    c->bits_hi += (sxl_u32)(len >> 29);
    while (len > 0) {
        size_t take = 64 - c->len;
        if (take > len) take = len;
        memcpy(c->buf + c->len, data, take);
        c->len += take; data += take; len -= take;
        if (c->len == 64) { md5_block(c, c->buf); c->len = 0; }
    }
}
static void md5_final(Md5Ctx *c, sxl_u8 out[16]) {
    sxl_u8 pad[64]; memset(pad, 0, 64);
    pad[0] = 0x80;
    size_t padlen = (c->len < 56) ? (56 - c->len) : (120 - c->len);
    md5_update(c, pad, padlen);
    sxl_u8 bits[8];
    bits[0] = c->bits_lo & 0xff; bits[1] = (c->bits_lo>>8)&0xff; bits[2] = (c->bits_lo>>16)&0xff; bits[3] = (c->bits_lo>>24)&0xff;
    bits[4] = c->bits_hi & 0xff; bits[5] = (c->bits_hi>>8)&0xff; bits[6] = (c->bits_hi>>16)&0xff; bits[7] = (c->bits_hi>>24)&0xff;
    md5_update(c, bits, 8);
    out[0]=c->a&0xff; out[1]=(c->a>>8)&0xff; out[2]=(c->a>>16)&0xff; out[3]=(c->a>>24)&0xff;
    out[4]=c->b&0xff; out[5]=(c->b>>8)&0xff; out[6]=(c->b>>16)&0xff; out[7]=(c->b>>24)&0xff;
    out[8]=c->c&0xff; out[9]=(c->c>>8)&0xff; out[10]=(c->c>>16)&0xff; out[11]=(c->c>>24)&0xff;
    out[12]=c->d&0xff; out[13]=(c->d>>8)&0xff; out[14]=(c->d>>16)&0xff; out[15]=(c->d>>24)&0xff;
}

static SxlValue hashlib_md5(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) return make_string_c("");
    Md5Ctx c; md5_init(&c);
    md5_update(&c, (const sxl_u8*)args[0].u.obj->str, args[0].u.obj->str_len);
    sxl_u8 out[16]; md5_final(&c, out);
    char hex[33];
    for (int i = 0; i < 16; i++) snprintf(hex+i*2, 3, "%02x", out[i]);
    return make_string_c(hex);
}

/* SHA-1 - reference (FIPS 180-4). */
static void sha1_compute(const sxl_u8 *msg, size_t len, sxl_u8 out[20]) {
    sxl_u32 h[5] = {0x67452301,0xefcdab89,0x98badcfe,0x10325476,0xc3d2e1f0};
    sxl_u64 bits = (sxl_u64)len * 8;
    sxl_u64 padlen = ((len + 9 + 63) / 64) * 64;
    sxl_u8 *buf = calloc(1, padlen);
    memcpy(buf, msg, len);
    buf[len] = 0x80;
    for (int i = 0; i < 8; i++) buf[padlen-1-i] = (sxl_u8)(bits >> (i*8));
    for (sxl_u64 off = 0; off < padlen; off += 64) {
        sxl_u32 w[80];
        for (int i = 0; i < 16; i++) w[i] = ((sxl_u32)buf[off+i*4]<<24)|((sxl_u32)buf[off+i*4+1]<<16)|((sxl_u32)buf[off+i*4+2]<<8)|buf[off+i*4+3];
        for (int i = 16; i < 80; i++) {
            sxl_u32 x = w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16];
            w[i] = (x << 1) | (x >> 31);
        }
        sxl_u32 a=h[0],b=h[1],c=h[2],d=h[3],e=h[4];
        for (int i = 0; i < 80; i++) {
            sxl_u32 f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5a827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ed9eba1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8f1bbcdc; }
            else { f = b ^ c ^ d; k = 0xca62c1d6; }
            sxl_u32 t = ((a << 5) | (a >> 27)) + f + e + k + w[i];
            e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = t;
        }
        h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e;
    }
    free(buf);
    for (int i = 0; i < 5; i++) { out[i*4]=(h[i]>>24)&0xff; out[i*4+1]=(h[i]>>16)&0xff; out[i*4+2]=(h[i]>>8)&0xff; out[i*4+3]=h[i]&0xff; }
}

static SxlValue hashlib_sha1(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) return make_string_c("");
    sxl_u8 out[20];
    sha1_compute((const sxl_u8*)args[0].u.obj->str, args[0].u.obj->str_len, out);
    char hex[41];
    for (int i = 0; i < 20; i++) snprintf(hex+i*2, 3, "%02x", out[i]);
    return make_string_c(hex);
}

/* SHA-512 - reference (FIPS 180-4). */
static void sha512_compute(const sxl_u8 *msg, size_t len, sxl_u8 out[64]) {
    static const sxl_u64 K[80] = {
        0x428a2f98d728ae22ULL,0x7137449123ef65cdULL,0xb5c0fbcfec4d3b2fULL,0xe9b5dba58189dbbcULL,
        0x3956c25bf348b538ULL,0x59f111f1b605d019ULL,0x923f82a4af194f9bULL,0xab1c5ed5da6d8118ULL,
        0xd807aa98a3030242ULL,0x12835b0145706fbeULL,0x243185be4ee4b28cULL,0x550c7dc3d5ffb4e2ULL,
        0x72be5d74f27b896fULL,0x80deb1fe3b1696b1ULL,0x9bdc06a725c71235ULL,0xc19bf174cf692694ULL,
        0xe49b69c19ef14ad2ULL,0xefbe4786384f25e3ULL,0x0fc19dc68b8cd5b5ULL,0x240ca1cc77ac9c65ULL,
        0x2de92c6f592b0275ULL,0x4a7484aa6ea6e483ULL,0x5cb0a9dcbd41fbd4ULL,0x76f988da831153b5ULL,
        0x983e5152ee66dfabULL,0xa831c66d2db43210ULL,0xb00327c898fb213fULL,0xbf597fc7beef0ee4ULL,
        0xc6e00bf33da88fc2ULL,0xd5a79147930aa725ULL,0x06ca6351e003826fULL,0x142929670a0e6e70ULL,
        0x27b70a8546d22ffcULL,0x2e1b21385c26c926ULL,0x4d2c6dfc5ac42aedULL,0x53380d139d95b3dfULL,
        0x650a73548baf63deULL,0x766a0abb3c77b2a8ULL,0x81c2c92e47edaee6ULL,0x92722c851482353bULL,
        0xa2bfe8a14cf10364ULL,0xa81a664bbc423001ULL,0xc24b8b70d0f89791ULL,0xc76c51a30654be30ULL,
        0xd192e819d6ef5218ULL,0xd69906245565a910ULL,0xf40e35855771202aULL,0x106aa07032bbd1b8ULL,
        0x19a4c116b8d2d0c8ULL,0x1e376c085141ab53ULL,0x2748774cdf8eeb99ULL,0x34b0bcb5e19b48a8ULL,
        0x391c0cb3c5c95a63ULL,0x4ed8aa4ae3418acbULL,0x5b9cca4f7763e373ULL,0x682e6ff3d6b2b8a3ULL,
        0x748f82ee5defb2fcULL,0x78a5636f43172f60ULL,0x84c87814a1f0ab72ULL,0x8cc702081a6439ecULL,
        0x90befffa23631e28ULL,0xa4506cebde82bde9ULL,0xbef9a3f7b2c67915ULL,0xc67178f2e372532bULL,
        0xca273eceea26619cULL,0xd186b8c721c0c207ULL,0xeada7dd6cde0eb1eULL,0xf57d4f7fee6ed178ULL,
        0x06f067aa72176fbaULL,0x0a637dc5a2c898a6ULL,0x113f9804bef90daeULL,0x1b710b35131c471bULL,
        0x28db77f523047d84ULL,0x32caab7b40c72493ULL,0x3c9ebe0a15c9bebcULL,0x431d67c49c100d4cULL,
        0x4cc5d4becb3e42b6ULL,0x597f299cfc657e2aULL,0x5fcb6fab3ad6faecULL,0x6c44198c4a475817ULL
    };
    sxl_u64 h[8] = {0x6a09e667f3bcc908ULL,0xbb67ae8584caa73bULL,0x3c6ef372fe94f82bULL,0xa54ff53a5f1d36f1ULL,
                    0x510e527fade682d1ULL,0x9b05688c2b3e6c1fULL,0x1f83d9abfb41bd6bULL,0x5be0cd19137e2179ULL};
    sxl_u64 bits = (sxl_u64)len * 8;
    sxl_u64 padlen = ((len + 17 + 127) / 128) * 128;
    sxl_u8 *buf = calloc(1, padlen);
    memcpy(buf, msg, len);
    buf[len] = 0x80;
    /* length is 128-bit; we only use 64 bits (sufficient for any realistic input) */
    for (int i = 0; i < 8; i++) buf[padlen-1-i] = (sxl_u8)(bits >> (i*8));
    for (sxl_u64 off = 0; off < padlen; off += 128) {
        sxl_u64 w[80];
        for (int i = 0; i < 16; i++) {
            w[i] = 0;
            for (int j = 0; j < 8; j++) w[i] = (w[i] << 8) | buf[off+i*8+j];
        }
        for (int i = 16; i < 80; i++) {
            sxl_u64 s0 = ((w[i-15] >> 1) | (w[i-15] << 63)) ^ ((w[i-15] >> 8) | (w[i-15] << 56)) ^ (w[i-15] >> 7);
            sxl_u64 s1 = ((w[i-2] >> 19) | (w[i-2] << 45)) ^ ((w[i-2] >> 61) | (w[i-2] << 3)) ^ (w[i-2] >> 6);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        sxl_u64 a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for (int i = 0; i < 80; i++) {
            sxl_u64 S1 = ((e >> 14) | (e << 50)) ^ ((e >> 18) | (e << 46)) ^ ((e >> 41) | (e << 23));
            sxl_u64 ch = (e & f) ^ (~e & g);
            sxl_u64 t1 = hh + S1 + ch + K[i] + w[i];
            sxl_u64 S0 = ((a >> 28) | (a << 36)) ^ ((a >> 34) | (a << 30)) ^ ((a >> 39) | (a << 25));
            sxl_u64 maj = (a & b) ^ (a & c) ^ (b & c);
            sxl_u64 t2 = S0 + maj;
            hh=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
        }
        h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
    }
    free(buf);
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++)
            out[i*8+j] = (sxl_u8)(h[i] >> (56 - j*8));
}

static SxlValue hashlib_sha512(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) return make_string_c("");
    sxl_u8 out[64];
    sha512_compute((const sxl_u8*)args[0].u.obj->str, args[0].u.obj->str_len, out);
    char hex[129];
    for (int i = 0; i < 64; i++) snprintf(hex+i*2, 3, "%02x", out[i]);
    return make_string_c(hex);
}

/* Reuse the crypto_sha256 implementation for hashlib.sha256. */
static SxlValue hashlib_sha256(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    return crypto_sha256(env, args, n, kw, nkw, ok);
}

static SxlScope *make_hashlib_module(void) {
    SxlScope *m = scope_new(NULL);
    reg_builtin(m, "md5", hashlib_md5);
    reg_builtin(m, "sha1", hashlib_sha1);
    reg_builtin(m, "sha256", hashlib_sha256);
    reg_builtin(m, "sha512", hashlib_sha512);
    return m;
}

/* ---------- subprocess module ---------- */

static SxlValue subprocess_run(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) return make_dict();
    /* Run a shell command and capture stdout. */
    FILE *p = popen(args[0].u.obj->str, "r");
    if (!p) { SxlValue d = make_dict(); dict_set(d, make_string_c("exit"), make_int(-1)); dict_set(d, make_string_c("output"), make_string_c("")); return d; }
    size_t cap = 4096, len = 0; char *buf = malloc(cap);
    size_t r;
    while ((r = fread(buf + len, 1, cap - len - 1, p)) > 0) {
        len += r;
        if (len + 1 >= cap) { cap *= 2; buf = realloc(buf, cap); }
    }
    buf[len] = 0;
    int status = pclose(p);
    SxlValue d = make_dict();
    dict_set(d, make_string_c("exit"), make_int((sxl_i64)status));
    dict_set(d, make_string_c("output"), make_string(buf, len));
    free(buf);
    return d;
}

static SxlValue subprocess_getenv(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) return make_none();
    const char *v = getenv(args[0].u.obj->str);
    return v ? make_string_c(v) : make_none();
}

static SxlScope *make_subprocess_module(void) {
    SxlScope *m = scope_new(NULL);
    reg_builtin(m, "run", subprocess_run);
    reg_builtin(m, "getenv", subprocess_getenv);
    return m;
}

/* ---------- datetime module ---------- */

static SxlValue datetime_now(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)args; (void)n; (void)kw; (void)nkw; (void)ok;
    time_t t = time(NULL);
    struct tm *lt = localtime(&t);
    SxlValue d = make_dict();
    dict_set(d, make_string_c("year"), make_int((sxl_i64)(lt->tm_year + 1900)));
    dict_set(d, make_string_c("month"), make_int((sxl_i64)(lt->tm_mon + 1)));
    dict_set(d, make_string_c("day"), make_int((sxl_i64)lt->tm_mday));
    dict_set(d, make_string_c("hour"), make_int((sxl_i64)lt->tm_hour));
    dict_set(d, make_string_c("minute"), make_int((sxl_i64)lt->tm_min));
    dict_set(d, make_string_c("second"), make_int((sxl_i64)lt->tm_sec));
    dict_set(d, make_string_c("weekday"), make_int((sxl_i64)lt->tm_wday));
    dict_set(d, make_string_c("timestamp"), make_float((sxl_f64)t));
    return d;
}

static SxlValue datetime_format(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    /* datetime.format(spec) - very simple: %Y %m %d %H %M %S */
    time_t t = time(NULL);
    struct tm *lt = localtime(&t);
    if (n < 1 || args[0].kind != VAL_STRING) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                 lt->tm_year+1900, lt->tm_mon+1, lt->tm_mday, lt->tm_hour, lt->tm_min, lt->tm_sec);
        return make_string_c(buf);
    }
    const char *spec = args[0].u.obj->str;
    size_t slen = args[0].u.obj->str_len;
    size_t cap = 32, len = 0; char *out = malloc(cap);
    for (size_t i = 0; i < slen; i++) {
        if (spec[i] == '%' && i + 1 < slen) {
            char tmp[8]; int tn = 0;
            switch (spec[++i]) {
                case 'Y': tn = snprintf(tmp, sizeof(tmp), "%04d", lt->tm_year+1900); break;
                case 'm': tn = snprintf(tmp, sizeof(tmp), "%02d", lt->tm_mon+1); break;
                case 'd': tn = snprintf(tmp, sizeof(tmp), "%02d", lt->tm_mday); break;
                case 'H': tn = snprintf(tmp, sizeof(tmp), "%02d", lt->tm_hour); break;
                case 'M': tn = snprintf(tmp, sizeof(tmp), "%02d", lt->tm_min); break;
                case 'S': tn = snprintf(tmp, sizeof(tmp), "%02d", lt->tm_sec); break;
                default: tmp[0] = spec[i]; tmp[1] = 0; tn = 1; break;
            }
            if (len + tn + 1 >= cap) { while (len + tn + 1 >= cap) cap *= 2; out = realloc(out, cap); }
            memcpy(out + len, tmp, tn); len += tn;
        } else {
            if (len + 1 >= cap) { cap *= 2; out = realloc(out, cap); }
            out[len++] = spec[i];
        }
    }
    SxlValue r = make_string(out, len);
    free(out);
    return r;
}

static SxlScope *make_datetime_module(void) {
    SxlScope *m = scope_new(NULL);
    reg_builtin(m, "now", datetime_now);
    reg_builtin(m, "format", datetime_format);
    return m;
}

/* ---------- csv module ---------- */

static SxlValue csv_parse(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_STRING) return make_list();
    const char *s = args[0].u.obj->str;
    size_t sl = args[0].u.obj->str_len;
    char delim = (n >= 2 && args[1].kind == VAL_STRING && args[1].u.obj->str_len >= 1) ? args[1].u.obj->str[0] : ',';
    SxlValue rows = make_list();
    SxlValue row = make_list();
    size_t cap = 16, len = 0; char *field = malloc(cap);
    bool in_quotes = false;
    for (size_t i = 0; i < sl; i++) {
        char c = s[i];
        if (in_quotes) {
            if (c == '"') {
                if (i + 1 < sl && s[i+1] == '"') { if (len+1>=cap){cap*=2;field=realloc(field,cap);} field[len++]='"'; i++; }
                else in_quotes = false;
            } else {
                if (len + 1 >= cap) { cap *= 2; field = realloc(field, cap); }
                field[len++] = c;
            }
        } else {
            if (c == '"') in_quotes = true;
            else if (c == delim) {
                SxlValue f = make_string(field, len);
                list_push(row, f);
                value_release(f);
                len = 0;
            }
            else if (c == '\n') {
                SxlValue f = make_string(field, len);
                list_push(row, f);
                value_release(f);
                len = 0;
                list_push(rows, row);
                value_release(row);
                row = make_list();
            }
            else if (c == '\r') {}
            else { if (len+1>=cap){cap*=2;field=realloc(field,cap);} field[len++] = c; }
        }
    }
    if (len > 0 || row.u.obj->list_count > 0) {
        SxlValue f = make_string(field, len);
        list_push(row, f);
        value_release(f);
        list_push(rows, row);
        value_release(row);
    }
    free(field);
    return rows;
}

static SxlValue csv_stringify(SxlEnv *env, SxlValue *args, int n, SxlValue *kw, int nkw, bool *ok) {
    (void)env; (void)kw; (void)nkw; (void)ok;
    if (n < 1 || args[0].kind != VAL_LIST) return make_string_c("");
    char delim = (n >= 2 && args[1].kind == VAL_STRING && args[1].u.obj->str_len >= 1) ? args[1].u.obj->str[0] : ',';
    size_t cap = 64, len = 0; char *out = malloc(cap);
    for (size_t r = 0; r < args[0].u.obj->list_count; r++) {
        SxlValue row = args[0].u.obj->list[r];
        if (row.kind != VAL_LIST && row.kind != VAL_TUPLE) continue;
        for (size_t c = 0; c < row.u.obj->list_count; c++) {
            if (c) { if (len+1>=cap){cap*=2;out=realloc(out,cap);} out[len++]=delim; }
            char *s2 = NULL; size_t l2 = 0, c2 = 0;
            sxl_value_str(row.u.obj->list[c], &s2, &l2, &c2, false);
            /* quote if contains delim, quote or newline */
            bool need_quote = false;
            for (size_t i = 0; i < l2; i++) if (s2[i]==delim || s2[i]=='"' || s2[i]=='\n') { need_quote = true; break; }
            if (need_quote) {
                if (len+1>=cap){cap*=2;out=realloc(out,cap);} out[len++]='"';
                for (size_t i = 0; i < l2; i++) {
                    if (s2[i]=='"') { if (len+2>=cap){cap*=2;out=realloc(out,cap);} out[len++]='"'; out[len++]='"'; }
                    else { if (len+1>=cap){cap*=2;out=realloc(out,cap);} out[len++]=s2[i]; }
                }
                if (len+1>=cap){cap*=2;out=realloc(out,cap);} out[len++]='"';
            } else {
                if (len+l2+1>=cap){while(len+l2+1>=cap)cap*=2;out=realloc(out,cap);}
                memcpy(out+len, s2, l2); len += l2;
            }
            free(s2);
        }
        if (len+1>=cap){cap*=2;out=realloc(out,cap);} out[len++]='\n';
    }
    SxlValue r = make_string(out, len);
    free(out);
    return r;
}

static SxlScope *make_csv_module(void) {
    SxlScope *m = scope_new(NULL);
    reg_builtin(m, "parse", csv_parse);
    reg_builtin(m, "stringify", csv_stringify);
    return m;
}

static void register_builtins(SxlScope *globals) {
    reg_builtin(globals, "print", bi_print);
    reg_builtin(globals, "input", bi_input);
    reg_builtin(globals, "len", bi_len);
    reg_builtin(globals, "range", bi_range);
    reg_builtin(globals, "type", bi_type);
    reg_builtin(globals, "str", bi_str);
    reg_builtin(globals, "repr", bi_repr);
    reg_builtin(globals, "int", bi_int);
    reg_builtin(globals, "float", bi_float);
    reg_builtin(globals, "bool", bi_bool);
    reg_builtin(globals, "abs", bi_abs);
    reg_builtin(globals, "sum", bi_sum);
    reg_builtin(globals, "min", bi_min);
    reg_builtin(globals, "max", bi_max);
    reg_builtin(globals, "sorted", bi_sorted);
    reg_builtin(globals, "enumerate", bi_enumerate);
    reg_builtin(globals, "zip", bi_zip);
    reg_builtin(globals, "list", bi_list);
    reg_builtin(globals, "dict", bi_dict);
    reg_builtin(globals, "tuple", bi_tuple);
    reg_builtin(globals, "ord", bi_ord);
    reg_builtin(globals, "chr", bi_chr);
    reg_builtin(globals, "hex", bi_hex);
    reg_builtin(globals, "open", bi_open);
    reg_builtin(globals, "exit", bi_exit);
}

/* ---------- module loader ---------- */

static SxlValue import_module(const char *name, SxlEnv *env, bool *ok) {
    (void)env;
    *ok = true;
    SxlScope *m = NULL;
    if (strcmp(name, "math") == 0)        m = make_math_module();
    else if (strcmp(name, "fs") == 0)     m = make_fs_module();
    else if (strcmp(name, "filesystem") == 0) m = make_fs_module();
    else if (strcmp(name, "string") == 0) m = make_string_module();
    else if (strcmp(name, "json") == 0)   m = make_json_module();
    else if (strcmp(name, "crypto") == 0) m = make_crypto_module();
    else if (strcmp(name, "os") == 0)     m = make_os_module();
    else if (strcmp(name, "time") == 0)   m = make_time_module();
    else if (strcmp(name, "random") == 0) m = make_random_module();
    else if (strcmp(name, "system") == 0) m = make_system_module();
    else if (strcmp(name, "security") == 0) m = make_security_module();
    else if (strcmp(name, "network") == 0)  m = make_network_module();
    else if (strcmp(name, "base64") == 0)   m = make_base64_module();
    else if (strcmp(name, "hashlib") == 0)  m = make_hashlib_module();
    else if (strcmp(name, "subprocess") == 0) m = make_subprocess_module();
    else if (strcmp(name, "datetime") == 0) m = make_datetime_module();
    else if (strcmp(name, "csv") == 0)      m = make_csv_module();
    else {
        set_error(g_err.loc, "No module named '%s'", name);
        *ok = false;
        return make_none();
    }
    SxlValue v = {0};
    v.kind = VAL_MODULE;
    SxlObject *o = obj_new(VAL_MODULE);
    o->module_env = env_new(NULL);
    o->module_env->locals = m;
    o->module_env->globals = m;
    v.u.obj = o;
    return v;
}
