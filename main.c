#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define C_RESET    "\x1b[0m"
#define C_DIR      "\x1b[38;2;208;145;125m"
#define C_FILE     "\x1b[38;2;200;196;190m"
#define C_LINK     "\x1b[38;2;209;122;158m"
#define C_LINK_DST "\x1b[38;2;150;138;134m"
#define C_TREE     "\x1b[38;2;108;104;100m"
#define C_DIM      "\x1b[38;2;125;120;115m"
#define C_MATCH    "\x1b[1;38;2;228;188;108m"
#define C_SEL_BG   "\x1b[48;2;54;49;48m"
#define C_INPUT_BG "\x1b[48;2;28;25;24m"
#define C_POP_BG   "\x1b[48;2;35;31;30m"
#define C_BORDER   "\x1b[38;2;168;118;110m"

#define MAX_SEARCH       256
#define MAX_DEPTH_SEARCH 8
#define MAX_SCAN_NODES   80000
#define MAX_SEARCH_HITS  1500
#define MAX_DEPTH_BITS   64
#define PEEK_ITEMS       3
#define ARENA_BLOCK_SIZE (64u * 1024u)
#define MAX_WORKERS      8

typedef struct ArenaBlock {
    struct ArenaBlock *next;
    size_t cap;
    size_t used;
    unsigned char data[];
} ArenaBlock;

typedef struct {
    ArenaBlock *head;
    ArenaBlock *cur;
} Arena;

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) {
        perror("malloc");
        exit(1);
    }
    return p;
}

static void *xrealloc(void *ptr, size_t n) {
    void *p = realloc(ptr, n ? n : 1);
    if (!p) {
        perror("realloc");
        exit(1);
    }
    return p;
}

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = xmalloc(n);
    memcpy(p, s, n);
    return p;
}

static ArenaBlock *arena_new_block(size_t cap) {
    ArenaBlock *b = xmalloc(sizeof(ArenaBlock) + cap);
    b->next = NULL;
    b->cap = cap;
    b->used = 0;
    return b;
}

static void *arena_alloc(Arena *a, size_t size, size_t align) {
    if (!a->head) {
        size_t cap = size + align > ARENA_BLOCK_SIZE ? size + align : ARENA_BLOCK_SIZE;
        a->head = arena_new_block(cap);
        a->cur = a->head;
    }
    ArenaBlock *b = a->cur;
    size_t mask = align - 1;
    size_t pos = (b->used + mask) & ~mask;
    if (pos + size > b->cap) {
        if (b->next && size <= b->next->cap) {
            b = b->next;
            b->used = 0;
            a->cur = b;
            pos = 0;
        } else {
            size_t cap = size > ARENA_BLOCK_SIZE ? size : ARENA_BLOCK_SIZE;
            ArenaBlock *nb = arena_new_block(cap);
            nb->next = b->next;
            b->next = nb;
            a->cur = nb;
            b = nb;
            pos = 0;
        }
    }
    b->used = pos + size;
    return b->data + pos;
}

static char *arena_strdup(Arena *a, const char *s) {
    size_t n = strlen(s) + 1;
    char *p = arena_alloc(a, n, 1);
    memcpy(p, s, n);
    return p;
}

static void arena_reset(Arena *a) {
    if (!a->head) return;
    for (ArenaBlock *b = a->head; b; b = b->next) {
        b->used = 0;
    }
    a->cur = a->head;
}

static void arena_free(Arena *a) {
    ArenaBlock *b = a->head;
    while (b) {
        ArenaBlock *next = b->next;
        free(b);
        b = next;
    }
    a->head = NULL;
    a->cur = NULL;
}

typedef struct {
    const char *name;
    const char *path;
    const char *link_target;
    uint64_t    branch_mask;
    int         depth;
    int         score;
    uint8_t     flags;
} Row;

enum {
    RF_DIR        = 1u << 0,
    RF_DIR_TARGET = 1u << 1,
    RF_SYMLINK    = 1u << 2,
    RF_HAS_MORE   = 1u << 3,
    RF_UNLISTED   = 1u << 4,
    RF_ROOT       = 1u << 5,
    RF_LAST       = 1u << 6
};

typedef struct {
    Row   *items;
    size_t len;
    size_t cap;
} RowList;

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} StrBuf;

typedef struct {
    char *name;
    char *path;
    char *link_target;
    bool  is_dir;
    bool  is_dir_target;
    bool  is_symlink;
} DirEntry;

typedef struct {
    char           root[PATH_MAX];
    char           search[MAX_SEARCH];
    size_t         search_len;
    char         **hist;
    size_t         hist_len;
    size_t         hist_cap;
    Arena          row_arena;
    RowList        rows;
    StrBuf         render_buf;
    int            selected;
    int            scroll;
    int            term_rows;
    int            term_cols;
    char          *out_buf;
    size_t         out_len;
    char           out_title[128];
    int            out_scroll;
    bool           out_open;
    struct termios orig_term;
    bool           term_raw;
} App;

static volatile sig_atomic_t g_resized = 0;
static volatile sig_atomic_t g_quit    = 0;

static void join_path(char *out, size_t out_sz, const char *dir, const char *name) {
    if (out_sz == 0) return;
    size_t dlen = strlen(dir);
    size_t nlen = strlen(name);
    if (dlen == 1 && dir[0] == '/') {
        size_t copy = nlen < out_sz - 1 ? nlen : out_sz - 1;
        out[0] = '/';
        memcpy(out + 1, name, copy);
        out[1 + copy] = '\0';
    } else {
        size_t pos = dlen < out_sz - 1 ? dlen : out_sz - 1;
        memcpy(out, dir, pos);
        if (pos < out_sz - 1) out[pos++] = '/';
        size_t rem = out_sz - 1 - pos;
        size_t copy = nlen < rem ? nlen : rem;
        memcpy(out + pos, name, copy);
        out[pos + copy] = '\0';
    }
}

static uint32_t utf8_decode(const char *s, size_t *step) {
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) {
        *step = 1;
        return c;
    }
    if ((c & 0xE0) == 0xC0 && s[1]) {
        *step = 2;
        return ((uint32_t)(c & 0x1F) << 6) | (uint32_t)((unsigned char)s[1] & 0x3F);
    }
    if ((c & 0xF0) == 0xE0 && s[1] && s[2]) {
        *step = 3;
        return ((uint32_t)(c & 0x0F) << 12) |
               ((uint32_t)((unsigned char)s[1] & 0x3F) << 6) |
               (uint32_t)((unsigned char)s[2] & 0x3F);
    }
    if ((c & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        *step = 4;
        return ((uint32_t)(c & 0x07) << 18) |
               ((uint32_t)((unsigned char)s[1] & 0x3F) << 12) |
               ((uint32_t)((unsigned char)s[2] & 0x3F) << 6) |
               (uint32_t)((unsigned char)s[3] & 0x3F);
    }
    *step = 1;
    return c;
}

static bool cp_is_upper(uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z') return true;
    if (cp >= 0x0410u && cp <= 0x042Fu) return true;
    if (cp == 0x0401u) return true;
    return false;
}

static uint32_t cp_to_lower(uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z') return cp + 32u;
    if (cp >= 0x0410u && cp <= 0x042Fu) return cp + 0x20u;
    if (cp == 0x0401u) return 0x0451u;
    return cp;
}

static bool query_is_case_sensitive(const char *q) {
    const char *p = q;
    while (*p) {
        size_t step = 1;
        uint32_t cp = utf8_decode(p, &step);
        if (cp_is_upper(cp)) return true;
        p += step;
    }
    return false;
}

static bool cp_eq(uint32_t a, uint32_t b, bool case_sens) {
    return case_sens ? (a == b) : (cp_to_lower(a) == cp_to_lower(b));
}

static int cmp_utf8_ci(const char *a, const char *b) {
    while (*a && *b) {
        size_t sa = 1, sb = 1;
        uint32_t ca = cp_to_lower(utf8_decode(a, &sa));
        uint32_t cb = cp_to_lower(utf8_decode(b, &sb));
        if (ca != cb) return (ca < cb) ? -1 : 1;
        a += sa;
        b += sb;
    }
    if (*a) return 1;
    if (*b) return -1;
    return 0;
}

static size_t utf8_strlen(const char *s) {
    size_t n = 0;
    while (*s) {
        size_t step = 1;
        (void)utf8_decode(s, &step);
        s += step;
        n++;
    }
    return n;
}

static const char *find_substr_smart(const char *haystack, const char *needle,
                                     bool case_sens, size_t *match_bytes) {
    if (!needle || !*needle) {
        if (match_bytes) *match_bytes = 0;
        return haystack;
    }
    for (const char *h = haystack; *h; ) {
        const char *hp = h;
        const char *np = needle;
        while (*hp && *np) {
            size_t sh = 1, sn = 1;
            uint32_t ch = utf8_decode(hp, &sh);
            uint32_t cn = utf8_decode(np, &sn);
            if (!cp_eq(ch, cn, case_sens)) break;
            hp += sh;
            np += sn;
        }
        if (*np == '\0') {
            if (match_bytes) *match_bytes = (size_t)(hp - h);
            return h;
        }
        size_t step = 1;
        (void)utf8_decode(h, &step);
        h += step;
    }
    return NULL;
}

static Row *row_list_push(RowList *rl) {
    if (rl->len == rl->cap) {
        rl->cap = rl->cap ? rl->cap * 2 : 256;
        rl->items = xrealloc(rl->items, rl->cap * sizeof(Row));
    }
    Row *r = &rl->items[rl->len++];
    memset(r, 0, sizeof(*r));
    return r;
}

static void sb_append(StrBuf *sb, const char *s, size_t n) {
    if (sb->len + n + 1 > sb->cap) {
        sb->cap = sb->cap ? sb->cap * 2 : 8192;
        while (sb->len + n + 1 > sb->cap) sb->cap *= 2;
        sb->data = xrealloc(sb->data, sb->cap);
    }
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

static void sb_puts(StrBuf *sb, const char *s) {
    sb_append(sb, s, strlen(s));
}

static void on_sigwinch(int sig) {
    (void)sig;
    g_resized = 1;
}

static void on_sigint(int sig) {
    (void)sig;
    g_quit = 1;
}

static void update_term_size(App *app) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0) {
        app->term_rows = ws.ws_row;
        app->term_cols = ws.ws_col;
    } else {
        app->term_rows = 24;
        app->term_cols = 80;
    }
}

static void disable_raw_mode(App *app) {
    if (!app->term_raw) return;
    const char *seq = "\x1b[?25h\x1b[0m\x1b[?1049l";
    (void)!write(STDOUT_FILENO, seq, strlen(seq));
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &app->orig_term);
    app->term_raw = false;
}

static void enable_raw_mode(App *app) {
    if (tcgetattr(STDIN_FILENO, &app->orig_term) == -1) {
        perror("tcgetattr");
        exit(1);
    }
    struct termios raw = app->orig_term;
    raw.c_iflag &= ~(tcflag_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_oflag &= ~(tcflag_t)(OPOST);
    raw.c_cflag |= (CS8);
    raw.c_lflag &= ~(tcflag_t)(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN]  = 0;
    raw.c_cc[VTIME] = 1;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == -1) {
        perror("tcsetattr");
        exit(1);
    }
    app->term_raw = true;
    const char *seq = "\x1b[?1049h\x1b[2J\x1b[H";
    (void)!write(STDOUT_FILENO, seq, strlen(seq));
}

static int cmp_dir_entry(const void *a, const void *b) {
    const DirEntry *ea = (const DirEntry *)a;
    const DirEntry *eb = (const DirEntry *)b;
    return cmp_utf8_ci(ea->name, eb->name);
}

static DirEntry *read_dir_sorted(const char *dir_path, size_t *out_count, Arena *a) {
    *out_count = 0;
    DIR *dp = opendir(dir_path);
    if (!dp) return NULL;

    size_t cap = 32;
    size_t len = 0;
    DirEntry *list = xmalloc(cap * sizeof(DirEntry));

    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        if (len == cap) {
            cap *= 2;
            list = xrealloc(list, cap * sizeof(DirEntry));
        }

        char full[PATH_MAX];
        join_path(full, sizeof(full), dir_path, de->d_name);

        struct stat lst;
        if (lstat(full, &lst) != 0)
            continue;

        DirEntry *e = &list[len++];
        e->name = arena_strdup(a, de->d_name);
        e->path = arena_strdup(a, full);
        e->is_symlink = S_ISLNK(lst.st_mode);
        e->is_dir = S_ISDIR(lst.st_mode);
        e->is_dir_target = e->is_dir;
        e->link_target = NULL;

        if (e->is_symlink) {
            char target[PATH_MAX];
            ssize_t r = readlink(full, target, sizeof(target) - 1);
            if (r > 0) {
                target[r] = '\0';
                e->link_target = arena_strdup(a, target);
            }
            struct stat tst;
            if (stat(full, &tst) == 0 && S_ISDIR(tst.st_mode)) {
                e->is_dir_target = true;
            }
        }
    }
    closedir(dp);

    if (len > 1) {
        qsort(list, len, sizeof(DirEntry), cmp_dir_entry);
    }
    *out_count = len;
    return list;
}

static bool dir_has_children(const char *dir_path) {
    DIR *dp = opendir(dir_path);
    if (!dp) return false;
    struct dirent *de;
    bool found = false;
    while ((de = readdir(dp)) != NULL) {
        if (strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0) {
            found = true;
            break;
        }
    }
    closedir(dp);
    return found;
}

static bool is_sep_char(char c) {
    return c == '/' || c == '\\' || c == ' ' || c == '.' || c == '_' || c == '-';
}

static int fuzzy_score_str(const char *text, const char *query,
                           int base_bonus, bool case_sens) {
    if (!query || !*query) return 1;

    size_t match_bytes = 0;
    const char *sub = find_substr_smart(text, query, case_sens, &match_bytes);
    if (sub) {
        int score = 300 + base_bonus;
        if (sub == text) score += 100;
        else if (is_sep_char(sub[-1])) score += 50;
        score -= (int)utf8_strlen(text);
        return score > 1 ? score : 1;
    }

    int score = base_bonus;
    int consec = 0;
    const char *p = text;
    const char *q = query;
    const char *prev_end = NULL;

    while (*p && *q) {
        size_t sp = 1, sq = 1;
        uint32_t cp = utf8_decode(p, &sp);
        uint32_t cq = utf8_decode(q, &sq);
        if (cp_eq(cp, cq, case_sens)) {
            score += 12;
            if (prev_end && p == prev_end) {
                consec++;
                score += 18 * consec;
            } else {
                consec = 0;
            }
            if (p == text || is_sep_char(p[-1])) {
                score += 16;
            }
            prev_end = p + sp;
            q += sq;
        }
        p += sp;
    }

    if (*q != '\0') return 0;
    score -= (int)(utf8_strlen(text) / 3);
    return score > 1 ? score : 1;
}

static int fuzzy_score_entry(const char *rel_path, const char *name, const char *query) {
    if (!query || !*query) return 1;

    bool case_sens = query_is_case_sensitive(query);

    int sc = fuzzy_score_str(name, query, 120, case_sens);
    if (sc > 0) return sc;

    sc = fuzzy_score_str(rel_path, query, 0, case_sens);
    if (sc > 0) return sc;

    char qcopy[MAX_SEARCH];
    snprintf(qcopy, sizeof(qcopy), "%s", query);

    int total = 0;
    int parts = 0;
    const char *cursor = rel_path;
    char *tok = qcopy;

    while (*tok) {
        while (*tok == '/' || *tok == '\\' || *tok == ' ' || *tok == '.') tok++;
        if (!*tok) break;
        char *end = tok;
        while (*end && *end != '/' && *end != '\\' && *end != ' ' && *end != '.') end++;
        char saved = *end;
        *end = '\0';

        size_t match_bytes = 0;
        const char *hit = find_substr_smart(cursor, tok, case_sens, &match_bytes);
        if (hit) {
            int bonus = (hit == cursor || is_sep_char(hit[-1])) ? 40 : 15;
            total += 80 + bonus;
            cursor = hit + match_bytes;
        } else {
            const char *p = cursor;
            const char *q = tok;
            const char *prev_end = NULL;
            int sub_sc = 0;
            while (*p && *q) {
                size_t sp = 1, sq = 1;
                uint32_t cp = utf8_decode(p, &sp);
                uint32_t cq = utf8_decode(q, &sq);
                if (cp_eq(cp, cq, case_sens)) {
                    sub_sc += 10;
                    if (prev_end && p == prev_end) sub_sc += 12;
                    if (p == rel_path || is_sep_char(p[-1])) sub_sc += 10;
                    prev_end = p + sp;
                    q += sq;
                }
                p += sp;
            }
            if (*q != '\0') return 0;
            total += sub_sc;
            cursor = p;
        }

        parts++;
        *end = saved;
        tok = end;
    }

    if (parts == 0) return 0;
    total -= (int)(utf8_strlen(rel_path) / 4);
    return total > 1 ? total : 1;
}

static void build_browse_dir(App *app, const char *dir_path, int depth,
                             uint64_t mask, int max_items) {
    Arena tmp = {0};
    size_t count = 0;
    DirEntry *entries = read_dir_sorted(dir_path, &count, &tmp);
    if (!entries || count == 0) {
        free(entries);
        arena_free(&tmp);
        return;
    }

    bool show_unlisted = (max_items > 0 && (int)count > max_items);
    size_t limit = show_unlisted ? (size_t)max_items : count;

    for (size_t i = 0; i < limit; i++) {
        DirEntry *e = &entries[i];
        bool is_last = (!show_unlisted && i == limit - 1);

        Row *r = row_list_push(&app->rows);
        r->name = arena_strdup(&app->row_arena, e->name);
        r->path = arena_strdup(&app->row_arena, e->path);
        r->link_target = e->link_target ? arena_strdup(&app->row_arena, e->link_target) : NULL;
        r->depth = depth;
        r->branch_mask = mask;
        if (e->is_dir) r->flags |= RF_DIR;
        if (e->is_dir_target) r->flags |= RF_DIR_TARGET;
        if (e->is_symlink) r->flags |= RF_SYMLINK;
        if (is_last) r->flags |= RF_LAST;

        if (e->is_dir && !e->is_symlink) {
            if (depth == 0) {
                uint64_t next_mask = mask;
                if (!is_last && depth < MAX_DEPTH_BITS)
                    next_mask |= (UINT64_C(1) << depth);
                build_browse_dir(app, e->path, depth + 1, next_mask, PEEK_ITEMS);
            } else if (dir_has_children(e->path)) {
                r->flags |= RF_HAS_MORE;
            }
        }
    }

    if (show_unlisted) {
        Row *r = row_list_push(&app->rows);
        char buf[64];
        snprintf(buf, sizeof(buf), "%zu unlisted", count - limit);
        r->name = arena_strdup(&app->row_arena, buf);
        r->path = arena_strdup(&app->row_arena, dir_path);
        r->depth = depth;
        r->branch_mask = mask;
        r->flags = RF_UNLISTED | RF_LAST;
    }

    free(entries);
    arena_free(&tmp);
}

typedef struct {
    const char *rel;
    const char *name;
    const char *path;
    const char *link_target;
    int         score;
    uint8_t     flags;
} SearchHit;

typedef struct {
    char *dir_path;
    char *rel_prefix;
    int   depth;
} QueueItem;

typedef struct {
    QueueItem      *q;
    size_t          q_head;
    size_t          q_tail;
    size_t          q_cap;
    int             active_workers;
    int             scanned;
    int             hits_total;
    bool            stop;
    const char     *query;
    pthread_mutex_t mu;
    pthread_cond_t  cv;
} SearchCtx;

typedef struct {
    SearchCtx *ctx;
    Arena      arena;
    SearchHit *hits;
    size_t     hits_len;
    size_t     hits_cap;
} WorkerArg;

static void worker_push_hit(WorkerArg *wa, const char *rel, const char *name,
                            const char *path, const char *link_target,
                            uint8_t flags, int score) {
    if (wa->hits_len == wa->hits_cap) {
        wa->hits_cap = wa->hits_cap ? wa->hits_cap * 2 : 64;
        wa->hits = xrealloc(wa->hits, wa->hits_cap * sizeof(SearchHit));
    }
    SearchHit *h = &wa->hits[wa->hits_len++];
    h->rel = arena_strdup(&wa->arena, rel);
    h->name = arena_strdup(&wa->arena, name);
    h->path = arena_strdup(&wa->arena, path);
    h->link_target = link_target ? arena_strdup(&wa->arena, link_target) : NULL;
    h->flags = flags;
    h->score = score;
}

static void ctx_push_dir(SearchCtx *ctx, const char *dir_path,
                         const char *rel_prefix, int depth) {
    if (ctx->q_tail == ctx->q_cap) {
        ctx->q_cap = ctx->q_cap ? ctx->q_cap * 2 : 256;
        ctx->q = xrealloc(ctx->q, ctx->q_cap * sizeof(QueueItem));
    }
    ctx->q[ctx->q_tail].dir_path = xstrdup(dir_path);
    ctx->q[ctx->q_tail].rel_prefix = xstrdup(rel_prefix);
    ctx->q[ctx->q_tail].depth = depth;
    ctx->q_tail++;
    pthread_cond_signal(&ctx->cv);
}

static void *search_worker(void *arg) {
    WorkerArg *wa = (WorkerArg *)arg;
    SearchCtx *ctx = wa->ctx;

    for (;;) {
        QueueItem qi;
        pthread_mutex_lock(&ctx->mu);
        while (!ctx->stop && ctx->q_head == ctx->q_tail) {
            if (ctx->active_workers == 0) {
                ctx->stop = true;
                pthread_cond_broadcast(&ctx->cv);
                pthread_mutex_unlock(&ctx->mu);
                return NULL;
            }
            pthread_cond_wait(&ctx->cv, &ctx->mu);
        }
        if (ctx->stop) {
            pthread_mutex_unlock(&ctx->mu);
            return NULL;
        }
        qi = ctx->q[ctx->q_head++];
        ctx->active_workers++;
        pthread_mutex_unlock(&ctx->mu);

        DIR *dp = opendir(qi.dir_path);
        if (dp) {
            int local_scanned = 0;
            int local_hits = 0;
            struct dirent *de;

            while ((de = readdir(dp)) != NULL) {
                if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
                    continue;

                local_scanned++;
                if ((local_scanned & 63) == 0) {
                    pthread_mutex_lock(&ctx->mu);
                    ctx->scanned += local_scanned;
                    ctx->hits_total += local_hits;
                    bool abort_now = (ctx->stop || ctx->scanned >= MAX_SCAN_NODES ||
                                      ctx->hits_total >= MAX_SEARCH_HITS);
                    if (abort_now) {
                        ctx->stop = true;
                        pthread_cond_broadcast(&ctx->cv);
                    }
                    pthread_mutex_unlock(&ctx->mu);
                    local_scanned = 0;
                    local_hits = 0;
                    if (abort_now) break;
                }

                char full[PATH_MAX];
                join_path(full, sizeof(full), qi.dir_path, de->d_name);

                char rel[PATH_MAX];
                if (qi.rel_prefix[0] == '\0') {
                    snprintf(rel, sizeof(rel), "%s", de->d_name);
                } else {
                    join_path(rel, sizeof(rel), qi.rel_prefix, de->d_name);
                }

                bool is_dir = false;
                bool is_symlink = false;
                bool is_dir_target = false;
                bool type_known = false;

#if defined(DT_DIR) && defined(DT_REG) && defined(DT_LNK)
                if (de->d_type == DT_DIR) {
                    is_dir = true;
                    is_dir_target = true;
                    type_known = true;
                } else if (de->d_type == DT_REG) {
                    type_known = true;
                } else if (de->d_type == DT_LNK) {
                    is_symlink = true;
                    type_known = true;
                }
#endif
                if (!type_known) {
                    struct stat lst;
                    if (lstat(full, &lst) != 0) continue;
                    is_dir = S_ISDIR(lst.st_mode);
                    is_symlink = S_ISLNK(lst.st_mode);
                    is_dir_target = is_dir;
                }

                int sc = fuzzy_score_entry(rel, de->d_name, ctx->query);
                if (sc > 0) {
                    char target_buf[PATH_MAX];
                    const char *link_target = NULL;
                    if (is_symlink) {
                        ssize_t r = readlink(full, target_buf, sizeof(target_buf) - 1);
                        if (r > 0) {
                            target_buf[r] = '\0';
                            link_target = target_buf;
                        }
                        struct stat tst;
                        if (stat(full, &tst) == 0 && S_ISDIR(tst.st_mode)) {
                            is_dir_target = true;
                        }
                    }
                    uint8_t flags = 0;
                    if (is_dir) flags |= RF_DIR;
                    if (is_dir_target) flags |= RF_DIR_TARGET;
                    if (is_symlink) flags |= RF_SYMLINK;
                    worker_push_hit(wa, rel, de->d_name, full, link_target, flags, sc);
                    local_hits++;
                }

                if (is_dir && !is_symlink && qi.depth < MAX_DEPTH_SEARCH) {
                    pthread_mutex_lock(&ctx->mu);
                    if (!ctx->stop && ctx->scanned < MAX_SCAN_NODES &&
                        ctx->hits_total < MAX_SEARCH_HITS) {
                        ctx_push_dir(ctx, full, rel, qi.depth + 1);
                    }
                    pthread_mutex_unlock(&ctx->mu);
                }
            }
            closedir(dp);

            if (local_scanned > 0 || local_hits > 0) {
                pthread_mutex_lock(&ctx->mu);
                ctx->scanned += local_scanned;
                ctx->hits_total += local_hits;
                if (ctx->scanned >= MAX_SCAN_NODES || ctx->hits_total >= MAX_SEARCH_HITS) {
                    ctx->stop = true;
                    pthread_cond_broadcast(&ctx->cv);
                }
                pthread_mutex_unlock(&ctx->mu);
            }
        }

        free(qi.dir_path);
        free(qi.rel_prefix);

        pthread_mutex_lock(&ctx->mu);
        ctx->active_workers--;
        if (ctx->q_head == ctx->q_tail && ctx->active_workers == 0) {
            ctx->stop = true;
            pthread_cond_broadcast(&ctx->cv);
        }
        pthread_mutex_unlock(&ctx->mu);
    }
}

typedef struct SNode {
    const char    *name;
    const char    *path;
    const char    *link_target;
    struct SNode **children;
    size_t         child_len;
    size_t         child_cap;
    int            self_score;
    int            best_score;
    uint8_t        flags;
} SNode;

static SNode *snode_new(Arena *a, const char *name, const char *path,
                        const char *link_target, uint8_t flags) {
    SNode *n = arena_alloc(a, sizeof(SNode), _Alignof(SNode));
    memset(n, 0, sizeof(*n));
    n->name = arena_strdup(a, name);
    n->path = arena_strdup(a, path);
    n->link_target = link_target ? arena_strdup(a, link_target) : NULL;
    n->flags = flags;
    return n;
}

static SNode *snode_find_child(SNode *parent, const char *name) {
    for (size_t i = 0; i < parent->child_len; i++) {
        if (strcmp(parent->children[i]->name, name) == 0)
            return parent->children[i];
    }
    return NULL;
}

static SNode *snode_add_child(SNode *parent, SNode *child) {
    if (parent->child_len == parent->child_cap) {
        parent->child_cap = parent->child_cap ? parent->child_cap * 2 : 8;
        parent->children = xrealloc(parent->children, parent->child_cap * sizeof(SNode *));
    }
    parent->children[parent->child_len++] = child;
    return child;
}

static void snode_free_child_arrays(SNode *n) {
    for (size_t i = 0; i < n->child_len; i++) {
        snode_free_child_arrays(n->children[i]);
    }
    free(n->children);
}

static int cmp_snode(const void *a, const void *b) {
    const SNode *na = *(const SNode *const *)a;
    const SNode *nb = *(const SNode *const *)b;
    if (na->best_score != nb->best_score)
        return (nb->best_score > na->best_score) ? 1 : -1;
    return cmp_utf8_ci(na->name, nb->name);
}

static void snode_sort_rec(SNode *n) {
    for (size_t i = 0; i < n->child_len; i++) {
        snode_sort_rec(n->children[i]);
        if (n->children[i]->best_score > n->best_score)
            n->best_score = n->children[i]->best_score;
    }
    if (n->self_score > n->best_score)
        n->best_score = n->self_score;
    if (n->child_len > 1)
        qsort(n->children, n->child_len, sizeof(SNode *), cmp_snode);
}

static void insert_search_hit(Arena *a, SNode *tree_root, const char *root_path,
                              const SearchHit *h) {
    SNode *cur = tree_root;
    char rel_copy[PATH_MAX];
    snprintf(rel_copy, sizeof(rel_copy), "%s", h->rel);

    char acc_path[PATH_MAX];
    snprintf(acc_path, sizeof(acc_path), "%s", root_path);

    char *p = rel_copy;
    while (*p) {
        char *slash = strchr(p, '/');
        bool is_leaf = (slash == NULL);
        if (slash) *slash = '\0';

        char next_path[PATH_MAX];
        join_path(next_path, sizeof(next_path), acc_path, p);
        snprintf(acc_path, sizeof(acc_path), "%s", next_path);

        SNode *child = snode_find_child(cur, p);
        if (!child) {
            if (is_leaf) {
                child = snode_new(a, h->name, h->path, h->link_target, h->flags);
            } else {
                child = snode_new(a, p, acc_path, NULL, RF_DIR | RF_DIR_TARGET);
            }
            snode_add_child(cur, child);
        }

        if (is_leaf) {
            if (h->score > child->self_score) child->self_score = h->score;
            if (h->score > child->best_score) child->best_score = h->score;
            break;
        }
        cur = child;
        p = slash + 1;
    }
}

static void flatten_snode(App *app, const SNode *node, int depth, uint64_t mask) {
    for (size_t i = 0; i < node->child_len; i++) {
        const SNode *c = node->children[i];
        bool is_last = (i == node->child_len - 1);

        Row *r = row_list_push(&app->rows);
        r->name = arena_strdup(&app->row_arena, c->name);
        r->path = arena_strdup(&app->row_arena, c->path);
        r->link_target = c->link_target ? arena_strdup(&app->row_arena, c->link_target) : NULL;
        r->depth = depth;
        r->branch_mask = mask;
        r->score = c->self_score;
        r->flags = c->flags | (is_last ? RF_LAST : 0);

        if ((c->flags & RF_DIR) && !(c->flags & RF_SYMLINK)) {
            if (c->child_len > 0) {
                uint64_t next_mask = mask;
                if (!is_last && depth < MAX_DEPTH_BITS)
                    next_mask |= (UINT64_C(1) << depth);
                flatten_snode(app, c, depth + 1, next_mask);
            } else if (dir_has_children(c->path)) {
                r->flags |= RF_HAS_MORE;
            }
        }
    }
}

static int detect_worker_count(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 2) return 2;
    if (n > MAX_WORKERS) return MAX_WORKERS;
    return (int)n;
}

static void split_input(const char *input, char *query_out, size_t query_sz,
                        const char **cmd_out, size_t *sep_pos_out);
static void rebuild_rows(App *app);

static void build_search_mt(App *app) {
    int nworkers = detect_worker_count();

    SearchCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    char qonly[MAX_SEARCH];
    split_input(app->search, qonly, sizeof(qonly), NULL, NULL);
    ctx.query = qonly;
    pthread_mutex_init(&ctx.mu, NULL);
    pthread_cond_init(&ctx.cv, NULL);
    ctx_push_dir(&ctx, app->root, "", 0);

    WorkerArg *args = xmalloc((size_t)nworkers * sizeof(WorkerArg));
    pthread_t *threads = xmalloc((size_t)nworkers * sizeof(pthread_t));
    memset(args, 0, (size_t)nworkers * sizeof(WorkerArg));

    for (int i = 0; i < nworkers; i++) {
        args[i].ctx = &ctx;
        if (pthread_create(&threads[i], NULL, search_worker, &args[i]) != 0) {
            search_worker(&args[i]);
            threads[i] = (pthread_t)0;
        }
    }
    for (int i = 0; i < nworkers; i++) {
        if (threads[i]) pthread_join(threads[i], NULL);
    }

    for (size_t i = ctx.q_head; i < ctx.q_tail; i++) {
        free(ctx.q[i].dir_path);
        free(ctx.q[i].rel_prefix);
    }
    free(ctx.q);
    pthread_cond_destroy(&ctx.cv);
    pthread_mutex_destroy(&ctx.mu);
    free(threads);

    Arena tree_arena = {0};
    SNode *tree_root = snode_new(&tree_arena, app->root, app->root, NULL, RF_DIR | RF_DIR_TARGET);
    for (int i = 0; i < nworkers; i++) {
        for (size_t j = 0; j < args[i].hits_len; j++) {
            insert_search_hit(&tree_arena, tree_root, app->root, &args[i].hits[j]);
        }
        free(args[i].hits);
        arena_free(&args[i].arena);
    }
    free(args);

    if (tree_root->child_len > 0) {
        snode_sort_rec(tree_root);
        flatten_snode(app, tree_root, 0, 0);
    }
    snode_free_child_arrays(tree_root);
    arena_free(&tree_arena);
}

static void split_input(const char *input, char *query_out, size_t query_sz,
                        const char **cmd_out, size_t *sep_pos_out) {
    const char *sep = NULL;
    for (const char *p = input; *p; p++) {
        if (*p == ':' || *p == ' ') {
            sep = p;
            break;
        }
    }
    if (!sep) {
        snprintf(query_out, query_sz, "%s", input);
        if (cmd_out) *cmd_out = NULL;
        if (sep_pos_out) *sep_pos_out = strlen(input);
        return;
    }
    size_t qlen = (size_t)(sep - input);
    if (qlen >= query_sz) qlen = query_sz - 1;
    memcpy(query_out, input, qlen);
    query_out[qlen] = '\0';
    if (sep_pos_out) *sep_pos_out = (size_t)(sep - input);
    if (cmd_out) {
        const char *c = sep + 1;
        while (*c == ' ') c++;
        *cmd_out = *c ? c : NULL;
    }
}

static bool input_in_cmd_mode(const char *input) {
    for (const char *p = input; *p; p++) {
        if (*p == ':' || *p == ' ') return true;
    }
    return false;
}

static void sb_append_shell_quoted(StrBuf *sb, const char *path) {
    sb_puts(sb, "'");
    for (const char *p = path; *p; p++) {
        if (*p == '\'') {
            sb_puts(sb, "'\\''");
        } else {
            sb_append(sb, p, 1);
        }
    }
    sb_puts(sb, "'");
}

static bool is_interactive_cmd(const char *cmd);

static void run_shell_command(App *app, const char *cmd, const char *target_path) {
    const char *shell = getenv("SHELL");
    if (!shell || !*shell) shell = "/bin/sh";

    StrBuf full = {0};
    const char *ph = strstr(cmd, "{}");
    if (ph) {
        const char *p = cmd;
        while ((ph = strstr(p, "{}")) != NULL) {
            sb_append(&full, p, (size_t)(ph - p));
            sb_append_shell_quoted(&full, target_path);
            p = ph + 2;
        }
        sb_puts(&full, p);
    } else {
        sb_puts(&full, cmd);
        sb_puts(&full, " ");
        sb_append_shell_quoted(&full, target_path);
    }

    if (is_interactive_cmd(cmd)) {
        disable_raw_mode(app);
        pid_t pid = fork();
        int status = 0;
        if (pid == 0) {
            (void)!chdir(app->root);
            execl(shell, shell, "-c", full.data, (char *)NULL);
            _exit(127);
        } else if (pid > 0) {
            while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
        }
        free(full.data);
        enable_raw_mode(app);
        update_term_size(app);
        app->search[0] = '\0';
        app->search_len = 0;
        app->selected = 0;
        app->scroll = 0;
        rebuild_rows(app);
        return;
    }

    int pfd[2];
    if (pipe(pfd) != 0) {
        free(full.data);
        return;
    }

    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > 2) close(devnull);
        }
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        if (pfd[1] > 2) close(pfd[1]);
        (void)!chdir(app->root);
        execl(shell, shell, "-c", full.data, (char *)NULL);
        _exit(127);
    }

    close(pfd[1]);
    StrBuf cap = {0};
    char tmp[4096];
    for (;;) {
        ssize_t r = read(pfd[0], tmp, sizeof(tmp));
        if (r > 0) {
            if (cap.len < 65536) {
                size_t keep = (size_t)r;
                if (cap.len + keep > 65536) keep = 65536 - cap.len;
                sb_append(&cap, tmp, keep);
            }
        } else if (r == 0 || (r < 0 && errno != EINTR)) {
            break;
        }
    }
    close(pfd[0]);

    int status = 0;
    if (pid > 0) {
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }

    free(app->out_buf);
    app->out_buf = NULL;
    app->out_len = 0;
    app->out_open = false;
    app->out_scroll = 0;

    if (cap.len > 0) {
        app->out_buf = cap.data;
        app->out_len = cap.len;
        snprintf(app->out_title, sizeof(app->out_title), "%s", cmd);
        app->out_open = true;
    } else if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
        char msg[64];
        int mn = snprintf(msg, sizeof(msg), "exit status %d", WEXITSTATUS(status));
        free(cap.data);
        app->out_buf = xstrdup(msg);
        app->out_len = (size_t)(mn > 0 ? mn : 0);
        snprintf(app->out_title, sizeof(app->out_title), "%s", cmd);
        app->out_open = true;
    } else {
        free(cap.data);
    }

    free(full.data);
    app->search[0] = '\0';
    app->search_len = 0;
    app->selected = 0;
    app->scroll = 0;
    rebuild_rows(app);
}

static void rebuild_rows(App *app) {
    app->rows.len = 0;
    arena_reset(&app->row_arena);

    Row *root = row_list_push(&app->rows);
    root->name = arena_strdup(&app->row_arena, app->root);
    root->path = arena_strdup(&app->row_arena, app->root);
    root->flags = RF_DIR | RF_DIR_TARGET | RF_ROOT;
    root->depth = -1;

    char qonly[MAX_SEARCH];
    split_input(app->search, qonly, sizeof(qonly), NULL, NULL);
    if (qonly[0] == '\0') {
        build_browse_dir(app, app->root, 0, 0, 0);
    } else {
        build_search_mt(app);
    }

    if (app->selected >= (int)app->rows.len)
        app->selected = (int)app->rows.len - 1;
    if (app->selected < 0)
        app->selected = 0;

    if (qonly[0] != '\0' && app->rows.len > 1) {
        int best_idx = 0;
        int best_score = 0;
        for (size_t i = 1; i < app->rows.len; i++) {
            if (app->rows.items[i].score > best_score) {
                best_score = app->rows.items[i].score;
                best_idx = (int)i;
            }
        }
        if (best_idx > 0) {
            app->selected = best_idx;
        }
    }
}

static void sb_append_name(StrBuf *sb, const char *name, const char *base_color,
                           const char *bg_color, const char *query) {
    if (!query || !*query) {
        sb_puts(sb, base_color);
        sb_puts(sb, name);
        return;
    }

    bool case_sens = query_is_case_sensitive(query);
    size_t match_bytes = 0;
    const char *sub = find_substr_smart(name, query, case_sens, &match_bytes);
    if (sub) {
        size_t pre = (size_t)(sub - name);
        if (pre > 0) {
            sb_puts(sb, base_color);
            sb_append(sb, name, pre);
        }
        sb_puts(sb, C_MATCH);
        if (bg_color) sb_puts(sb, bg_color);
        sb_append(sb, sub, match_bytes);
        sb_puts(sb, C_RESET);
        if (bg_color) sb_puts(sb, bg_color);
        sb_puts(sb, base_color);
        sb_puts(sb, sub + match_bytes);
        return;
    }

    const char *q = query;
    while (*q && is_sep_char(*q)) q++;
    for (const char *p = name; *p; ) {
        size_t sp = 1, sq = 1;
        uint32_t cp = utf8_decode(p, &sp);
        uint32_t cq = *q ? utf8_decode(q, &sq) : 0;
        if (*q && cp_eq(cp, cq, case_sens)) {
            sb_puts(sb, C_MATCH);
            if (bg_color) sb_puts(sb, bg_color);
            sb_append(sb, p, sp);
            sb_puts(sb, C_RESET);
            if (bg_color) sb_puts(sb, bg_color);
            q += sq;
            while (*q && is_sep_char(*q)) q++;
        } else {
            sb_puts(sb, base_color);
            sb_append(sb, p, sp);
        }
        p += sp;
    }
}

static bool is_interactive_cmd(const char *cmd) {
    static const char *const list[] = {
        "vi", "vim", "nvim", "nano", "emacs", "less", "more", "man",
        "top", "htop", "btop", "ranger", "lf", "mc", "fzf", "ssh",
        "python", "python3", "node", "bash", "zsh", "fish", "sh", NULL
    };
    while (*cmd == ' ') cmd++;
    const char *end = cmd;
    while (*end && *end != ' ' && *end != '\t') end++;
    const char *slash = end;
    while (slash > cmd && slash[-1] != '/') slash--;
    size_t len = (size_t)(end - slash);
    for (int i = 0; list[i]; i++) {
        if (strlen(list[i]) == len && strncmp(slash, list[i], len) == 0)
            return true;
    }
    return false;
}

static size_t collect_out_lines(const char *buf, size_t len,
                                const char ***starts_out, size_t **lens_out) {
    size_t cap = 64, n = 0;
    const char **starts = xmalloc(cap * sizeof(const char *));
    size_t *lens = xmalloc(cap * sizeof(size_t));
    size_t i = 0;
    while (i < len) {
        size_t s = i;
        while (i < len && buf[i] != '\n') i++;
        size_t l = i - s;
        if (l > 0 && buf[s + l - 1] == '\r') l--;
        if (n == cap) {
            cap *= 2;
            starts = xrealloc(starts, cap * sizeof(const char *));
            lens = xrealloc(lens, cap * sizeof(size_t));
        }
        starts[n] = buf + s;
        lens[n] = l;
        n++;
        if (i < len && buf[i] == '\n') i++;
    }
    *starts_out = starts;
    *lens_out = lens;
    return n;
}

static bool cp_is_wide(uint32_t cp) {
    if (cp >= 0x1100u && cp <= 0x115Fu) return true;
    if (cp >= 0x2E80u && cp <= 0x303Eu) return true;
    if (cp >= 0x3040u && cp <= 0xA4CFu) return true;
    if (cp >= 0xAC00u && cp <= 0xD7A3u) return true;
    if (cp >= 0xF900u && cp <= 0xFAFFu) return true;
    if (cp >= 0xFE10u && cp <= 0xFE6Fu) return true;
    if (cp >= 0xFF00u && cp <= 0xFF60u) return true;
    if (cp >= 0x1F300u && cp <= 0x1FAFFu) return true;
    return false;
}

static void sb_append_utf8_clipped(StrBuf *sb, const char *s, size_t byte_len, size_t max_cols) {
    size_t pos = 0;
    size_t cols = 0;
    while (pos < byte_len && cols < max_cols) {
        if (s[pos] == '\x1b' && pos + 1 < byte_len && s[pos + 1] == '[') {
            size_t start = pos;
            pos += 2;
            while (pos < byte_len) {
                unsigned char ch = (unsigned char)s[pos++];
                if (ch >= 0x40 && ch <= 0x7E) break;
            }
            sb_append(sb, s + start, pos - start);
            continue;
        }
        if (s[pos] == '\t') {
            size_t sp = 4 - (cols & 3);
            if (cols + sp > max_cols) sp = max_cols - cols;
            for (size_t k = 0; k < sp; k++) sb_append(sb, " ", 1);
            cols += sp;
            pos++;
            continue;
        }
        size_t step = 1;
        char tmp[5] = {0};
        size_t rem = byte_len - pos;
        size_t copy = rem < 4 ? rem : 4;
        memcpy(tmp, s + pos, copy);
        uint32_t cp = utf8_decode(tmp, &step);
        if (step > rem) step = rem;
        size_t w = cp_is_wide(cp) ? 2u : 1u;
        if (cols + w > max_cols) break;
        sb_append(sb, s + pos, step);
        pos += step;
        cols += w;
    }
}

static void render_output_popup(App *app, StrBuf *sb) {
    int tw = app->term_cols;
    int th = app->term_rows;
    if (tw < 16 || th < 6) return;

    int box_w = tw - 6;
    if (box_w > 110) box_w = 110;
    if (box_w < 16) box_w = tw - 2;
    int inner_w = box_w - 4;
    if (inner_w < 8) inner_w = 8;

    const char **starts = NULL;
    size_t *lens = NULL;
    size_t nlines = collect_out_lines(app->out_buf ? app->out_buf : "", app->out_len, &starts, &lens);

    int max_body_h = th - 6;
    if (max_body_h < 3) max_body_h = 3;
    int body_h = (int)nlines;
    if (body_h < 1) body_h = 1;
    if (body_h > max_body_h) body_h = max_body_h;

    int max_scroll = (int)nlines > body_h ? (int)nlines - body_h : 0;
    if (app->out_scroll > max_scroll) app->out_scroll = max_scroll;
    if (app->out_scroll < 0) app->out_scroll = 0;

    int box_h = body_h + 2;
    int top = (th - box_h) / 2;
    if (top < 1) top = 1;
    int left = (tw - box_w) / 2 + 1;
    if (left < 1) left = 1;

    char pos[48];
    snprintf(pos, sizeof(pos), "\x1b[%d;%dH", top, left);
    sb_puts(sb, pos);
    sb_puts(sb, C_BORDER);
    sb_puts(sb, "╭─ ");
    size_t title_chars = utf8_strlen(app->out_title);
    if ((int)title_chars > inner_w - 2) title_chars = (size_t)(inner_w - 2);
    sb_puts(sb, C_DIR);
    sb_append_utf8_clipped(sb, app->out_title, strlen(app->out_title), title_chars);
    sb_puts(sb, C_BORDER);
    sb_puts(sb, " ");
    int dash_rem = box_w - 5 - (int)title_chars;
    for (int i = 0; i < dash_rem; i++) sb_puts(sb, "─");
    sb_puts(sb, "╮");
    sb_puts(sb, C_RESET);

    int right_col = left + box_w - 1;
    for (int y = 0; y < body_h; y++) {
        int row_y = top + 1 + y;
        snprintf(pos, sizeof(pos), "\x1b[%d;%dH", row_y, left);
        sb_puts(sb, pos);
        sb_puts(sb, C_RESET);
        sb_puts(sb, C_BORDER);
        sb_puts(sb, "│");
        for (int k = 0; k < box_w - 2; k++) sb_append(sb, " ", 1);
        sb_puts(sb, "│");

        int li = app->out_scroll + y;
        if (li < (int)nlines && lens[li] > 0) {
            snprintf(pos, sizeof(pos), "\x1b[%d;%dH", row_y, left + 2);
            sb_puts(sb, pos);
            sb_puts(sb, C_FILE);
            sb_append_utf8_clipped(sb, starts[li], lens[li], (size_t)inner_w);
            sb_puts(sb, C_RESET);
        }

        snprintf(pos, sizeof(pos), "\x1b[%d;%dH", row_y, right_col);
        sb_puts(sb, pos);
        sb_puts(sb, C_BORDER);
        sb_puts(sb, "│");
        sb_puts(sb, C_RESET);
    }

    snprintf(pos, sizeof(pos), "\x1b[%d;%dH", top + 1 + body_h, left);
    sb_puts(sb, pos);
    sb_puts(sb, C_BORDER);
    sb_puts(sb, "╰");
    for (int i = 0; i < box_w - 2; i++) sb_puts(sb, "─");
    sb_puts(sb, "╯");
    sb_puts(sb, C_RESET);

    free(starts);
    free(lens);
}



static void render(App *app) {
    int list_height = app->term_rows - 1;
    if (list_height < 1) list_height = 1;

    if (app->selected < app->scroll)
        app->scroll = app->selected;
    if (app->selected >= app->scroll + list_height)
        app->scroll = app->selected - list_height + 1;
    if (app->scroll < 0) app->scroll = 0;

    char qonly[MAX_SEARCH];
    size_t sep_pos = 0;
    split_input(app->search, qonly, sizeof(qonly), NULL, &sep_pos);
    const char *hl_query = qonly[0] ? qonly : NULL;

    StrBuf *sb = &app->render_buf;
    sb->len = 0;
    sb_puts(sb, "\x1b[?25l\x1b[H");

    for (int y = 0; y < list_height; y++) {
        int idx = app->scroll + y;
        sb_puts(sb, "\x1b[2K");

        if (idx >= (int)app->rows.len) {
            sb_puts(sb, "\r\n");
            continue;
        }

        const Row *r = &app->rows.items[idx];
        bool sel = (idx == app->selected);
        const char *bg = sel ? C_SEL_BG : NULL;

        if (sel) sb_puts(sb, C_SEL_BG);

        if (r->flags & RF_ROOT) {
            sb_puts(sb, C_DIR);
            sb_puts(sb, r->name);
        } else {
            sb_puts(sb, C_TREE);
            for (int d = 0; d < r->depth; d++) {
                if (d < MAX_DEPTH_BITS && (r->branch_mask & (UINT64_C(1) << d))) {
                    sb_puts(sb, "│   ");
                } else {
                    sb_puts(sb, "    ");
                }
            }
            sb_puts(sb, (r->flags & RF_LAST) ? "└── " : "├── ");

            if (r->flags & RF_UNLISTED) {
                sb_puts(sb, C_DIM);
                sb_puts(sb, r->name);
            } else if (r->flags & RF_SYMLINK) {
                sb_append_name(sb, r->name, C_LINK, bg,
                               (r->score > 0 ? hl_query : NULL));
                if (r->link_target) {
                    sb_puts(sb, C_LINK);
                    sb_puts(sb, " -> ");
                    sb_puts(sb, C_LINK_DST);
                    sb_puts(sb, r->link_target);
                }
            } else if (r->flags & RF_DIR) {
                sb_append_name(sb, r->name, C_DIR, bg,
                               (r->score > 0 ? hl_query : NULL));
                if (r->flags & RF_HAS_MORE) {
                    sb_puts(sb, C_DIM);
                    sb_puts(sb, " ..");
                }
            } else {
                sb_append_name(sb, r->name, C_FILE, bg,
                               (r->score > 0 ? hl_query : NULL));
            }
        }

        if (sel) sb_puts(sb, "\x1b[K");
        sb_puts(sb, C_RESET);
        sb_puts(sb, "\r\n");
    }

    sb_puts(sb, "\x1b[2K");
    sb_puts(sb, C_INPUT_BG);
    sb_puts(sb, C_FILE);
    if (app->search_len > 0) {
        if (sep_pos < app->search_len) {
            if (sep_pos > 0) {
                sb_append(sb, app->search, sep_pos);
            }
            sb_puts(sb, C_MATCH);
            sb_append(sb, app->search + sep_pos, 1);
            sb_puts(sb, C_LINK);
            if (sep_pos + 1 < app->search_len) {
                sb_append(sb, app->search + sep_pos + 1, app->search_len - sep_pos - 1);
            }
        } else {
            sb_append(sb, app->search, app->search_len);
        }
    }
    sb_puts(sb, C_INPUT_BG);
    sb_puts(sb, "\x1b[K");
    sb_puts(sb, C_RESET);

    if (app->out_open) {
        render_output_popup(app, sb);
        char hide_pos[48];
        int hn = snprintf(hide_pos, sizeof(hide_pos), "\x1b[%d;1H\x1b[?25l", app->term_rows);
        if (hn > 0) sb_append(sb, hide_pos, (size_t)hn);
        (void)!write(STDOUT_FILENO, sb->data, sb->len);
        return;
    }

    size_t col = utf8_strlen(app->search) + 1;
    if ((int)col > app->term_cols) col = (size_t)app->term_cols;
    char cur_pos[48];
    int pn = snprintf(cur_pos, sizeof(cur_pos), "\x1b[%d;%zuH\x1b[?25h", app->term_rows, col);
    if (pn > 0) sb_append(sb, cur_pos, (size_t)pn);

    (void)!write(STDOUT_FILENO, sb->data, sb->len);
}

static void hist_push(App *app, const char *path) {
    if (app->hist_len > 0 && strcmp(app->hist[app->hist_len - 1], path) == 0)
        return;
    if (app->hist_len == app->hist_cap) {
        app->hist_cap = app->hist_cap ? app->hist_cap * 2 : 16;
        app->hist = xrealloc(app->hist, app->hist_cap * sizeof(char *));
    }
    app->hist[app->hist_len++] = xstrdup(path);
}

static void move_selection(App *app, int delta) {
    if (app->rows.len == 0) return;
    int next = app->selected + delta;
    if (next < 0) next = 0;
    if (next >= (int)app->rows.len) next = (int)app->rows.len - 1;
    app->selected = next;
}

static void chdir_to(App *app, const char *path, bool record_history) {
    char resolved[PATH_MAX];
    if (!realpath(path, resolved)) return;
    struct stat st;
    if (stat(resolved, &st) != 0 || !S_ISDIR(st.st_mode)) return;

    if (record_history && strcmp(app->root, resolved) != 0) {
        hist_push(app, app->root);
    }

    (void)!chdir(resolved);
    snprintf(app->root, sizeof(app->root), "%s", resolved);
    app->search[0] = '\0';
    app->search_len = 0;
    app->selected = 0;
    app->scroll = 0;
    rebuild_rows(app);
}

static void go_parent(App *app) {
    if (strcmp(app->root, "/") == 0) return;
    char parent[PATH_MAX];
    snprintf(parent, sizeof(parent), "%s", app->root);
    char *slash = strrchr(parent, '/');
    if (!slash) return;
    if (slash == parent) {
        parent[1] = '\0';
    } else {
        *slash = '\0';
    }
    chdir_to(app, parent, false);
}

static bool go_back(App *app) {
    if (app->hist_len == 0) return false;
    char *prev = app->hist[--app->hist_len];
    chdir_to(app, prev, false);
    free(prev);
    return true;
}

static void clear_search_or_back(App *app) {
    if (app->search_len > 0) {
        app->search[0] = '\0';
        app->search_len = 0;
        app->selected = 0;
        app->scroll = 0;
        rebuild_rows(app);
    } else {
        go_back(app);
    }
}

static void open_with_xdg(const char *path) {
    if (!path || !*path) return;
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int fd = open("/dev/null", O_RDWR);
        if (fd >= 0) {
            dup2(fd, STDIN_FILENO);
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > 2) close(fd);
        }
        execlp("xdg-open", "xdg-open", path, (char *)NULL);
        _exit(127);
    }
}

static void open_shell_at_selected(App *app) {
    if (app->rows.len == 0) return;
    const Row *r = &app->rows.items[app->selected];
    char target_dir[PATH_MAX];
    if (r->flags & (RF_ROOT | RF_UNLISTED | RF_DIR_TARGET)) {
        snprintf(target_dir, sizeof(target_dir), "%s", r->path);
    } else {
        snprintf(target_dir, sizeof(target_dir), "%s", r->path);
        char *slash = strrchr(target_dir, '/');
        if (slash) {
            if (slash == target_dir) target_dir[1] = '\0';
            else *slash = '\0';
        }
    }

    const char *shell = getenv("SHELL");
    if (!shell || !*shell) shell = "/bin/sh";

    tcsetattr(STDIN_FILENO, TCSAFLUSH, &app->orig_term);
    const char *prep = "\x1b[0m\x1b[?25h\x1b[H\x1b[J";
    (void)!write(STDOUT_FILENO, prep, strlen(prep));

    pid_t pid = fork();
    int status = 0;
    if (pid == 0) {
        (void)!chdir(target_dir);
        execl(shell, shell, (char *)NULL);
        _exit(127);
    } else if (pid > 0) {
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }

    struct termios raw = app->orig_term;
    raw.c_iflag &= ~(tcflag_t)(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_oflag &= ~(tcflag_t)(OPOST);
    raw.c_cflag |= (CS8);
    raw.c_lflag &= ~(tcflag_t)(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 1;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
    update_term_size(app);
    (void)!chdir(app->root);
    rebuild_rows(app);
}

static void activate_selected(App *app) {
    if (app->rows.len == 0) return;
    const Row *r = &app->rows.items[app->selected];
    char qonly[MAX_SEARCH];
    const char *cmd = NULL;
    split_input(app->search, qonly, sizeof(qonly), &cmd, NULL);
    if (cmd && *cmd) {
        run_shell_command(app, cmd, r->path);
        return;
    }
    if (r->flags & RF_ROOT) {
        go_parent(app);
    } else if (r->flags & (RF_UNLISTED | RF_DIR_TARGET)) {
        chdir_to(app, r->path, true);
    } else {
        open_with_xdg(r->path);
    }
}

static void pop_utf8_char(App *app) {
    if (app->search_len == 0) return;
    size_t i = app->search_len - 1;
    while (i > 0 && ((unsigned char)app->search[i] & 0xC0) == 0x80) {
        i--;
    }
    app->search[i] = '\0';
    app->search_len = i;
}

static void pop_word(App *app) {
    while (app->search_len > 0 && is_sep_char(app->search[app->search_len - 1])) {
        pop_utf8_char(app);
    }
    while (app->search_len > 0 && !is_sep_char(app->search[app->search_len - 1])) {
        pop_utf8_char(app);
    }
}

static void handle_key(App *app, unsigned char c) {
    if (app->out_open) {
        if (c == 0x1b) {
            unsigned char seq[4];
            ssize_t n = read(STDIN_FILENO, &seq[0], 1);
            if (n <= 0) {
                app->out_open = false;
                return;
            }
            if (seq[0] == '[') {
                n = read(STDIN_FILENO, &seq[1], 1);
                if (n > 0 && seq[1] == 'A') {
                    if (app->out_scroll > 0) app->out_scroll--;
                    return;
                }
                if (n > 0 && seq[1] == 'B') {
                    app->out_scroll++;
                    return;
                }
            }
            app->out_open = false;
            return;
        }
        if (c == 0x0b) {
            if (app->out_scroll > 0) app->out_scroll--;
            return;
        }
        if (c == 0x0a) {
            app->out_scroll++;
            return;
        }
        app->out_open = false;
        return;
    }
    if (c == 0x1b) {
        unsigned char seq[4];
        ssize_t n = read(STDIN_FILENO, &seq[0], 1);
        if (n <= 0) {
            g_quit = 1;
            return;
        }
        if (seq[0] == '[') {
            n = read(STDIN_FILENO, &seq[1], 1);
            if (n <= 0) return;
            switch (seq[1]) {
                case 'A': move_selection(app, -1); break;
                case 'B': move_selection(app,  1); break;
                case 'C': {
                    if (app->rows.len > 0) {
                        const Row *r = &app->rows.items[app->selected];
                        if ((r->flags & (RF_DIR_TARGET | RF_UNLISTED)) && !(r->flags & RF_ROOT))
                            chdir_to(app, r->path, true);
                    }
                    break;
                }
                case 'D':
                    if (!go_back(app)) go_parent(app);
                    break;
                case '5':
                    (void)!read(STDIN_FILENO, &seq[2], 1);
                    move_selection(app, -(app->term_rows / 2));
                    break;
                case '6':
                    (void)!read(STDIN_FILENO, &seq[2], 1);
                    move_selection(app,  (app->term_rows / 2));
                    break;
                default: break;
            }
        }
        return;
    }

    switch (c) {
        case 0x03:
        case 0x11:
            g_quit = 1;
            return;
        case 0x04:
            open_shell_at_selected(app);
            return;
        case 0x0a:
            move_selection(app, 1);
            return;
        case 0x0b:
            move_selection(app, -1);
            return;
        case 0x08:
            clear_search_or_back(app);
            return;
        case 0x17:
            if (app->search_len > 0) {
                bool was_cmd = input_in_cmd_mode(app->search);
                pop_word(app);
                bool is_cmd = input_in_cmd_mode(app->search);
                if (!was_cmd || !is_cmd) {
                    app->selected = 0;
                    app->scroll = 0;
                    rebuild_rows(app);
                }
            }
            return;
        case 0x0c:
        case 0x0d:
            activate_selected(app);
            return;
        case 0x7f:
            if (app->search_len > 0) {
                bool was_cmd = input_in_cmd_mode(app->search);
                pop_utf8_char(app);
                bool is_cmd = input_in_cmd_mode(app->search);
                if (!was_cmd || !is_cmd) {
                    app->selected = 0;
                    app->scroll = 0;
                    rebuild_rows(app);
                }
            }
            return;
        default:
            if (c >= 0x20 && app->search_len < MAX_SEARCH - 1) {
                app->search[app->search_len++] = (char)c;
                app->search[app->search_len] = '\0';
                if ((c & 0x80) != 0) {
                    int extra = 0;
                    if ((c & 0xE0) == 0xC0) extra = 1;
                    else if ((c & 0xF0) == 0xE0) extra = 2;
                    else if ((c & 0xF8) == 0xF0) extra = 3;
                    for (int k = 0; k < extra && app->search_len < MAX_SEARCH - 1; k++) {
                        unsigned char nb;
                        if (read(STDIN_FILENO, &nb, 1) == 1) {
                            app->search[app->search_len++] = (char)nb;
                            app->search[app->search_len] = '\0';
                        }
                    }
                }
                if (!input_in_cmd_mode(app->search)) {
                    app->selected = 0;
                    app->scroll = 0;
                    rebuild_rows(app);
                }
            }
            return;
    }
}

static void app_cleanup(App *app) {
    for (size_t i = 0; i < app->hist_len; i++) {
        free(app->hist[i]);
    }
    free(app->hist);
    free(app->rows.items);
    free(app->out_buf);
    free(app->render_buf.data);
    arena_free(&app->row_arena);
}

int main(int argc, char **argv) {
    App app;
    memset(&app, 0, sizeof(app));

    const char *start_dir = (argc > 1) ? argv[1] : ".";
    if (!realpath(start_dir, app.root)) {
        perror("realpath");
        return 1;
    }

    signal(SIGWINCH, on_sigwinch);
    signal(SIGINT,   on_sigint);
    signal(SIGTERM,  on_sigint);

    update_term_size(&app);
    enable_raw_mode(&app);
    rebuild_rows(&app);
    render(&app);

    while (!g_quit) {
        if (g_resized) {
            g_resized = 0;
            update_term_size(&app);
            render(&app);
        }

        unsigned char c;
        ssize_t n = read(STDIN_FILENO, &c, 1);
        if (n == 1) {
            handle_key(&app, c);
            if (!g_quit) render(&app);
        } else if (n < 0 && errno != EINTR && errno != EAGAIN) {
            break;
        }
    }

    disable_raw_mode(&app);
    app_cleanup(&app);
    return 0;
}