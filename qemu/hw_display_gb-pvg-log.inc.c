/* SPDX-License-Identifier: GPL-2.0-or-later
 * Copyright (C) 2026 Ferran Duarri.
 *
 * gb-pvg structured logging. Included from gb-pvg.c before anything logs.
 *
 *   T+  12.345 INFO  display  ONLINE signalled idx=0 mask=0xc
 *   T+  17.003 STATS  irq_disp=812 irq_gpu=9 vbl=0 present=402 ...
 *
 * - Every line carries a monotonic timestamp, a level and a category.
 * - Categories are switchable at run time:
 *       GBPVG_LOG=display=debug,exec=trace,*=info      (default: info; exec,
 *       census, ring, mmio default to warn so a normal run stays readable)
 * - Repeated messages are rate limited per normalized text (digits and hex
 *   collapsed): a burst is shown, the rest is counted and reported with the
 *   next line that gets through ("[+N suppressed]") and in the STATS block.
 * - Output goes to $GBPVG_LOG_DIR/gbpvg.log (default /tmp/gbpvg-runs/latest).
 *   WARN and ERROR lines are also forwarded to QEMU's own log.
 * - The older code logs through qemu_log_mask(); after this file that name is
 *   redirected here and each line is classified by content, so nothing needs
 *   rewriting at once.
 */

enum gbpvg_loglvl { GBL_ERROR = 0, GBL_WARN, GBL_INFO, GBL_DEBUG, GBL_TRACE };

#define GBPVG_LOG_CATS(X) \
    X(MISC, "misc")       \
    X(MILESTONE, "mile")  \
    X(DISPLAY, "display") \
    X(RING, "ring")       \
    X(STAMP, "stamp")     \
    X(IRQ, "irq")         \
    X(EXEC, "exec")       \
    X(CENSUS, "census")   \
    X(VK, "vk")           \
    X(SHADER, "shader")   \
    X(MMIO, "mmio")       \
    X(STATS, "stats")

enum gbpvg_logcat {
#define X(id, name) GBC_##id,
    GBPVG_LOG_CATS(X)
#undef X
    GBC_COUNT
};

static const char *const gbpvg_logcat_name[GBC_COUNT] = {
#define X(id, name) name,
    GBPVG_LOG_CATS(X)
#undef X
};

static const char *const gbpvg_loglvl_name[] = { "ERROR", "WARN ", "INFO ", "DEBUG", "TRACE" };

#define GBL_DEDUP_SLOTS 1024u
#define GBL_BURST       8u
#define GBL_REPEAT_MS   2000

struct gbpvg_logkey {
    uint64_t hash;
    uint64_t count;          /* every occurrence, printed or not */
    uint64_t suppressed;
    int64_t last_ms, first_ms;
    uint8_t cat, lvl;
    char sample[160];        /* first message of this template, for the histogram */
};

static struct {
    bool init;
    FILE *f, *fj;            /* gbpvg.log (text) and gbpvg.jsonl (one JSON object per printed line) */
    char dir[400];
    int64_t t0_ms;
    int level[GBC_COUNT];
    struct gbpvg_logkey key[GBL_DEDUP_SLOTS];
    uint64_t lines, dropped;
    uint64_t by_level[5];
} gbpvg_L;

static int64_t gbpvg_now_ms(void)
{
    return qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
}

static int gbpvg_parse_level(const char *s, size_t n)
{
    static const char *const names[] = { "error", "warn", "info", "debug", "trace" };
    int i;

    for (i = 0; i < 5; i++) {
        if (strlen(names[i]) == n && !g_ascii_strncasecmp(s, names[i], n)) {
            return i;
        }
    }
    return -1;
}

static void gbpvg_log_init(void)
{
    const char *dir = getenv("GBPVG_LOG_DIR");
    const char *spec = getenv("GBPVG_LOG");
    char path[512];
    int c;

    if (gbpvg_L.init) {
        return;
    }
    gbpvg_L.init = true;
    gbpvg_L.t0_ms = gbpvg_now_ms();
    for (c = 0; c < GBC_COUNT; c++) {
        gbpvg_L.level[c] = GBL_INFO;
    }
    /* noisy by default */
    gbpvg_L.level[GBC_EXEC] = GBL_WARN;
    gbpvg_L.level[GBC_CENSUS] = GBL_WARN;
    gbpvg_L.level[GBC_RING] = GBL_WARN;
    gbpvg_L.level[GBC_MMIO] = GBL_WARN;
    gbpvg_L.level[GBC_STAMP] = GBL_WARN;

    if (spec) {
        const char *p = spec;

        while (*p) {
            const char *eq = strchr(p, '=');
            const char *end = strchr(p, ',');
            size_t nlen, vlen;
            int lvl;

            if (!end) {
                end = p + strlen(p);
            }
            if (eq && eq < end) {
                nlen = (size_t)(eq - p);
                vlen = (size_t)(end - eq - 1);
                lvl = gbpvg_parse_level(eq + 1, vlen);
                if (lvl >= 0) {
                    if (nlen == 1 && p[0] == '*') {
                        for (c = 0; c < GBC_COUNT; c++) {
                            gbpvg_L.level[c] = lvl;
                        }
                    } else {
                        for (c = 0; c < GBC_COUNT; c++) {
                            if (strlen(gbpvg_logcat_name[c]) == nlen &&
                                !strncmp(gbpvg_logcat_name[c], p, nlen)) {
                                gbpvg_L.level[c] = lvl;
                            }
                        }
                    }
                }
            }
            p = *end ? end + 1 : end;
        }
    }
    if (!dir) {
        dir = "/tmp/gbpvg-runs/latest";
    }
    g_mkdir_with_parents(dir, 0755);
    snprintf(gbpvg_L.dir, sizeof(gbpvg_L.dir), "%s", dir);
    snprintf(path, sizeof(path), "%s/gbpvg.log", dir);
    gbpvg_L.f = fopen(path, "w");
    if (gbpvg_L.f) {
        setvbuf(gbpvg_L.f, NULL, _IOLBF, 0);
    }
    snprintf(path, sizeof(path), "%s/gbpvg.jsonl", dir);
    gbpvg_L.fj = fopen(path, "w");
    if (gbpvg_L.fj) {
        setvbuf(gbpvg_L.fj, NULL, _IOLBF, 0);
    }
    /* wall-clock anchor so device lines can be matched with the guest's own log (`log show`) */
    {
        time_t tt = time(NULL);
        struct tm tmv;
        char wall[40];

        localtime_r(&tt, &tmv);
        strftime(wall, sizeof(wall), "%Y-%m-%dT%H:%M:%S%z", &tmv);
        if (gbpvg_L.f) {
            fprintf(gbpvg_L.f, "T+   0.000 INFO  misc    T0 wall=%s pid=%d\n", wall, (int)getpid());
        }
        if (gbpvg_L.fj) {
            fprintf(gbpvg_L.fj, "{\"t\":0,\"lvl\":\"INFO\",\"cat\":\"misc\",\"id\":\"t0\",\"msg\":\"T0 wall=%s pid=%d\"}\n", wall, (int)getpid());
        }
    }
}

static uint64_t gbpvg_log_norm_hash(const char *s)
{
    uint64_t h = 1469598103934665603ull;
    bool in_num = false;

    for (; *s; s++) {
        char ch = *s;

        if ((ch >= '0' && ch <= '9') ||
            (in_num && ((ch >= 'a' && ch <= 'f') || ch == 'x'))) {
            if (!in_num) {
                h ^= '#';
                h *= 1099511628211ull;
                in_num = true;
            }
            continue;
        }
        in_num = false;
        h ^= (uint8_t)ch;
        h *= 1099511628211ull;
    }
    return h ? h : 1;
}

/* Returns true if this line may be printed. *suppressed receives the number of
 * identical lines swallowed since the last one that got through. */
static bool gbpvg_log_admit(uint64_t hash, int64_t now, uint64_t *suppressed, int cat, int lvl, const char *msg)
{
    uint32_t i = (uint32_t)(hash % GBL_DEDUP_SLOTS), n;
    struct gbpvg_logkey *k = NULL;

    *suppressed = 0;
    for (n = 0; n < GBL_DEDUP_SLOTS; n++, i = (i + 1) % GBL_DEDUP_SLOTS) {
        if (gbpvg_L.key[i].hash == hash) {
            k = &gbpvg_L.key[i];
            break;
        }
        if (gbpvg_L.key[i].hash == 0) {
            k = &gbpvg_L.key[i];
            k->hash = hash;
            break;
        }
    }
    if (!k) {
        return true;           /* table full: do not hide anything */
    }
    if (k->count == 0) {
        k->cat = (uint8_t)cat;
        k->lvl = (uint8_t)lvl;
        k->first_ms = now;
        snprintf(k->sample, sizeof(k->sample), "%.*s", (int)sizeof(k->sample) - 1, msg);
    }
    k->count++;
    if (k->count <= GBL_BURST) {
        k->last_ms = now;
        return true;
    }
    if (now - k->last_ms >= GBL_REPEAT_MS) {
        *suppressed = k->suppressed;
        k->suppressed = 0;
        k->last_ms = now;
        return true;
    }
    k->suppressed++;
    return false;
}

static void gbpvg_logv(int cat, int lvl, const char *fmt, va_list ap) G_GNUC_PRINTF(3, 0);
static void gbpvg_logv(int cat, int lvl, const char *fmt, va_list ap)
{
    char msg[1536];
    int64_t now;
    uint64_t sup = 0;

    if (!gbpvg_L.init) {
        gbpvg_log_init();
    }
    if (lvl > gbpvg_L.level[cat]) {
        gbpvg_L.dropped++;
        return;
    }
    vsnprintf(msg, sizeof(msg), fmt, ap);
    now = gbpvg_now_ms();
    if (cat != GBC_STATS && !gbpvg_log_admit(gbpvg_log_norm_hash(msg), now, &sup, cat, lvl, msg)) {
        gbpvg_L.dropped++;
        return;
    }
    gbpvg_L.lines++;
    gbpvg_L.by_level[lvl]++;
    if (gbpvg_L.f) {
        fprintf(gbpvg_L.f, "T+%8.3f %s %-7s %s", (double)(now - gbpvg_L.t0_ms) / 1000.0,
                gbpvg_loglvl_name[lvl], gbpvg_logcat_name[cat], msg);
        if (sup) {
            fprintf(gbpvg_L.f, "  [+%"PRIu64" suppressed]", sup);
        }
        fputc('\n', gbpvg_L.f);
    }
    if (gbpvg_L.fj && cat != GBC_STATS) {
        char esc[1700];
        size_t i, o = 0;

        for (i = 0; msg[i] && o + 8 < sizeof(esc); i++) {
            unsigned char ch = (unsigned char)msg[i];

            if (ch == '"' || ch == '\\') {
                esc[o++] = '\\';
                esc[o++] = (char)ch;
            } else if (ch < 0x20) {
                esc[o++] = ' ';
            } else {
                esc[o++] = (char)ch;
            }
        }
        esc[o] = 0;
        fprintf(gbpvg_L.fj, "{\"t\":%.3f,\"lvl\":\"%.5s\",\"cat\":\"%s\",\"id\":\"%016"PRIx64"\",\"msg\":\"%s\",\"sup\":%"PRIu64"}\n",
                (double)(now - gbpvg_L.t0_ms) / 1000.0, gbpvg_loglvl_name[lvl], gbpvg_logcat_name[cat],
                gbpvg_log_norm_hash(msg), esc, sup);
    }
    if (lvl <= GBL_WARN) {
        qemu_log_mask(LOG_UNIMP, "gb-pvg[%s]: %s\n", gbpvg_logcat_name[cat], msg);
    }
}

/* Complete per-template counts (printed or suppressed): gbpvg.hist.json, rewritten on every STATS tick. */
static void gbpvg_log_dump_hist(void)
{
    char path[512];
    FILE *f;
    uint32_t i, first = 1;

    if (!gbpvg_L.init || !gbpvg_L.dir[0]) {
        return;
    }
    snprintf(path, sizeof(path), "%s/gbpvg.hist.json.tmp", gbpvg_L.dir);
    f = fopen(path, "w");
    if (!f) {
        return;
    }
    fputs("[\n", f);
    for (i = 0; i < GBL_DEDUP_SLOTS; i++) {
        const struct gbpvg_logkey *k = &gbpvg_L.key[i];
        char esc[340];
        size_t j, o = 0;

        if (!k->hash || !k->count) {
            continue;
        }
        for (j = 0; k->sample[j] && o + 4 < sizeof(esc); j++) {
            unsigned char ch = (unsigned char)k->sample[j];

            if (ch == '"' || ch == '\\') {
                esc[o++] = '\\';
                esc[o++] = (char)ch;
            } else if (ch >= 0x20) {
                esc[o++] = (char)ch;
            }
        }
        esc[o] = 0;
        fprintf(f, "%s{\"id\":\"%016"PRIx64"\",\"cat\":\"%s\",\"lvl\":\"%.5s\",\"count\":%"PRIu64
                ",\"first_s\":%.3f,\"sample\":\"%s\"}", first ? "" : ",\n", k->hash, gbpvg_logcat_name[k->cat],
                gbpvg_loglvl_name[k->lvl], k->count, (double)(k->first_ms - gbpvg_L.t0_ms) / 1000.0, esc);
        first = 0;
    }
    fputs("\n]\n", f);
    fclose(f);
    {
        char fin[512];

        snprintf(fin, sizeof(fin), "%s/gbpvg.hist.json", gbpvg_L.dir);
        rename(path, fin);
    }
}

static void gbpvg_logf(int cat, int lvl, const char *fmt, ...) G_GNUC_PRINTF(3, 4);
static void gbpvg_logf(int cat, int lvl, const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    gbpvg_logv(cat, lvl, fmt, ap);
    va_end(ap);
}

/* Heuristic classification of the older free-form messages. */
static void gbpvg_log_classify(const char *line, bool is_error, int *cat, int *lvl)
{
    *cat = GBC_MISC;
    *lvl = is_error ? GBL_ERROR : GBL_INFO;

    if (strstr(line, "MILESTONE")) {
        *cat = GBC_MILESTONE;
    } else if (strstr(line, "GFX TRACE") || strstr(line, "IOSFC") || strstr(line, "MMIO")) {
        *cat = GBC_MMIO;
        *lvl = is_error ? GBL_ERROR : GBL_TRACE;
    } else if (strstr(line, "EXEC SUMMARY") || strstr(line, "EXEC OP") || strstr(line, "exec ")) {
        *cat = GBC_EXEC;
        if (!is_error) *lvl = strstr(line, "EXEC OP") ? GBL_DEBUG : GBL_INFO;
    } else if (strstr(line, "EXEC_INDIRECT2")) {
        *cat = GBC_EXEC;
        if (!is_error) *lvl = GBL_TRACE;
    } else if (strstr(line, "first child opcode") || strstr(line, "first root opcode")) {
        *cat = GBC_CENSUS;                 /* GBPVG_LOG=census=info lists every opcode the guest ever sends */
        if (!is_error) *lvl = GBL_INFO;
    } else if (strstr(line, "CENSUS")) {
        *cat = GBC_CENSUS;
        if (!is_error) *lvl = GBL_DEBUG;
    } else if (strstr(line, "xvk")) {
        *cat = GBC_VK;
    } else if (strstr(line, "display[") || strstr(line, "ONLINE") ||
               strstr(line, "SETUP_SHARED_STATE") || strstr(line, "descriptor")) {
        *cat = GBC_DISPLAY;
    } else if (strstr(line, "STAMP") || strstr(line, "stamp")) {
        *cat = GBC_STAMP;
        if (!is_error) *lvl = GBL_DEBUG;
    } else if (strstr(line, "child ch=") || strstr(line, "root ch=")) {
        *cat = GBC_RING;
        if (!is_error) *lvl = GBL_DEBUG;
    }
}

/* Drop-in for the old qemu_log_mask() call sites in gb-pvg.c. */
static void gbpvg_legacy_log(int mask, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
static void gbpvg_legacy_log(int mask, const char *fmt, ...)
{
    char buf[1536];
    va_list ap;
    int cat, lvl;
    size_t n;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    n = strlen(buf);
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) {
        buf[--n] = '\0';
    }
    /* strip the historical "gb-pvg: " prefix: the category replaces it */
    if (!strncmp(buf, "gb-pvg: ", 8)) {
        memmove(buf, buf + 8, strlen(buf + 8) + 1);
    }
    gbpvg_log_classify(buf, (mask & LOG_GUEST_ERROR) != 0, &cat, &lvl);
    gbpvg_logf(cat, lvl, "%s", buf);
}

#undef qemu_log_mask
#define qemu_log_mask(mask, ...) gbpvg_legacy_log((mask), __VA_ARGS__)
