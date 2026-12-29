#define _POSIX_C_SOURCE 200809L
#define _XOPEN_SOURCE 700

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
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
#include <time.h>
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
#define MAX_TOKENS       32
#define DISPLAY_HITS_CAP 5000
#define MAX_DEPTH_BITS   64
#define PEEK_ITEMS       3
#define PREVIEW_MAX_DIRS   6
#define PREVIEW_MAX_DEPTH  3
#define PREVIEW_MAX_ITEMS  4
#define PREVIEW_ROW_BUDGET 10
#define ARENA_BLOCK_SIZE (64u * 1024u)
#define MAX_WORKERS      8
#define LOCAL_Q_FLUSH    32
#define LOCAL_HITS_FLUSH 32

static const unsigned char g_ascii_lower[256] = {
    0x00,0x01,0x02,0x03,0x04,0x05,0x06,0x07,0x08,0x09,0x0a,0x0b,0x0c,0x0d,0x0e,0x0f,
    0x10,0x11,0x12,0x13,0x14,0x15,0x16,0x17,0x18,0x19,0x1a,0x1b,0x1c,0x1d,0x1e,0x1f,
    0x20,0x21,0x22,0x23,0x24,0x25,0x26,0x27,0x28,0x29,0x2a,0x2b,0x2c,0x2d,0x2e,0x2f,
    0x30,0x31,0x32,0x33,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x3b,0x3c,0x3d,0x3e,0x3f,
    0x40,0x61,0x62,0x63,0x64,0x65,0x66,0x67,0x68,0x69,0x6a,0x6b,0x6c,0x6d,0x6e,0x6f,
    0x70,0x71,0x72,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x5b,0x5c,0x5d,0x5e,0x5f,
    0x60,0x61,0x62,0x63,0x64,0x65,0x66,0x67,0x68,0x69,0x6a,0x6b,0x6c,0x6d,0x6e,0x6f,
    0x70,0x71,0x72,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x7b,0x7c,0x7d,0x7e,0x7f,
    0x80,0x81,0x82,0x83,0x84,0x85,0x86,0x87,0x88,0x89,0x8a,0x8b,0x8c,0x8d,0x8e,0x8f,
    0x90,0x91,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0x9b,0x9c,0x9d,0x9e,0x9f,
    0xa0,0xa1,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,0xa8,0xa9,0xaa,0xab,0xac,0xad,0xae,0xaf,
    0xb0,0xb1,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xbb,0xbc,0xbd,0xbe,0xbf,
    0xc0,0xc1,0xc2,0xc3,0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xcb,0xcc,0xcd,0xce,0xcf,
    0xd0,0xd1,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xdb,0xdc,0xdd,0xde,0xdf,
    0xe0,0xe1,0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xeb,0xec,0xed,0xee,0xef,
    0xf0,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,0xf9,0xfa,0xfb,0xfc,0xfd,0xfe,0xff
};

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
        size_t need = size + align;
        size_t cap = need > ARENA_BLOCK_SIZE ? need : ARENA_BLOCK_SIZE;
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
            size_t need = size + align;
            size_t cap = need > ARENA_BLOCK_SIZE ? need : ARENA_BLOCK_SIZE;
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

static char *arena_strdup_n(Arena *a, const char *s, size_t len) {
    char *p = arena_alloc(a, len + 1, 1);
    if (len > 0) memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

static char *arena_strdup(Arena *a, const char *s) {
    return arena_strdup_n(a, s, strlen(s));
}

static void arena_reset(Arena *a) {
    if (!a->head) return;
    for (ArenaBlock *b = a->head; b; b = b->next) {
        if (b->used == 0) break;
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
    int         score;
    int16_t     depth;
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
    uint16_t off;
    uint16_t len;
    uint16_t cp_off;
    uint16_t cp_len;
} QueryToken;

typedef struct {
    char       raw[MAX_SEARCH];
    char       folded[MAX_SEARCH];
    uint32_t   cps[MAX_SEARCH];
    uint32_t   tok_cps[MAX_SEARCH];
    QueryToken tokens[MAX_TOKENS];
    uint16_t   raw_len;
    uint16_t   cp_len;
    uint16_t   ntokens;
    bool       case_sens;
    bool       is_ascii;
} CompiledQuery;

typedef struct {
    const char *rel;
    const char *path;
    const char *link_target;
    int         score;
    uint16_t    name_off;
    uint16_t    rel_len;
    uint16_t    path_len;
    uint8_t     flags;
} SearchHit;

typedef struct {
    const char *dir_path;
    const char *rel_prefix;
    uint16_t    dir_len;
    uint16_t    rel_len;
    int16_t     depth;
} QueueItem;

struct SearchPool;

typedef struct {
    struct SearchPool *pool;
    Arena              arena;
    pthread_mutex_t    hits_mu;
    SearchHit         *hits;
    size_t             hits_len;
    size_t             hits_cap;
    SearchHit         *local_hits;
    size_t             local_hits_len;
    size_t             local_hits_cap;
    QueueItem         *local_q;
    size_t             local_q_len;
    size_t             local_q_cap;
} WorkerArg;

typedef struct SearchPool {
    pthread_t       *threads;
    WorkerArg       *args;
    int              nworkers;
    bool             initialized;
    QueueItem       *q;
    size_t           q_head;
    size_t           q_tail;
    size_t           q_cap;
    int              active_workers;
    int              workers_done;
    uint64_t         scanned;
    uint64_t         hits_total;
    int              stop_flag;
    bool             stop;
    bool             running;
    bool             shutdown;
    uint64_t         generation;
    CompiledQuery    cq;
    pthread_mutex_t  mu;
    pthread_cond_t   cv_work;
    pthread_cond_t   cv_done;
} SearchPool;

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
    SearchPool     pool;
    SearchHit     *snap_hits;
    size_t         snap_cap;
    char           active_query[MAX_SEARCH];
    char           selected_path[PATH_MAX];
    bool           search_active;
    bool           user_moved_sel;
    uint64_t       last_seen_hits;
    uint64_t       last_seen_scanned;
    uint64_t       last_refresh_ms;
    uint64_t       total_hits_shown;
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

static inline bool is_dot_entry(const char *name) {
    return name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'));
}

static const char *short_path_name(const char *path) {
    if (!path || !*path) return ".";
    if (path[0] == '/' && path[1] == '\0') return "/";
    const char *slash = strrchr(path, '/');
    return (slash && slash[1] != '\0') ? (slash + 1) : path;
}

static size_t join_path_n(char *out, size_t out_sz, const char *dir, size_t dlen,
                          const char *name, size_t nlen) {
    if (out_sz == 0) return 0;
    if (dlen == 1 && dir[0] == '/') {
        size_t copy = nlen < out_sz - 2 ? nlen : out_sz - 2;
        out[0] = '/';
        memcpy(out + 1, name, copy);
        out[1 + copy] = '\0';
        return 1 + copy;
    }
    size_t pos = dlen < out_sz - 1 ? dlen : out_sz - 1;
    memcpy(out, dir, pos);
    if (pos < out_sz - 1) out[pos++] = '/';
    size_t rem = out_sz - 1 - pos;
    size_t copy = nlen < rem ? nlen : rem;
    memcpy(out + pos, name, copy);
    out[pos + copy] = '\0';
    return pos + copy;
}

static inline uint32_t utf8_decode(const char *s, size_t *step) {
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

static inline bool cp_is_upper(uint32_t cp) {
    if (cp >= 'A' && cp <= 'Z') return true;
    if (cp >= 0x0410u && cp <= 0x042Fu) return true;
    if (cp == 0x0401u) return true;
    return false;
}

static inline uint32_t cp_to_lower(uint32_t cp) {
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

static inline bool cp_eq(uint32_t a, uint32_t b, bool case_sens) {
    return case_sens ? (a == b) : (cp_to_lower(a) == cp_to_lower(b));
}

static int cmp_utf8_ci(const char *a, const char *b) {
    while (*a && *b) {
        unsigned char ua = (unsigned char)*a;
        unsigned char ub = (unsigned char)*b;
        if (ua < 0x80 && ub < 0x80) {
            unsigned char la = g_ascii_lower[ua];
            unsigned char lb = g_ascii_lower[ub];
            if (la != lb) return (la < lb) ? -1 : 1;
            a++;
            b++;
            continue;
        }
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

static size_t utf8_strlen_n(const char *s, size_t byte_len) {
    size_t n = 0;
    for (size_t i = 0; i < byte_len; i++) {
        if (((unsigned char)s[i] & 0xC0) != 0x80) n++;
    }
    return n;
}

static size_t utf8_strlen(const char *s) {
    size_t n = 0;
    while (*s) {
        if (((unsigned char)*s & 0xC0) != 0x80) n++;
        s++;
    }
    return n;
}

static inline bool is_sep_char(char c) {
    return c == '/' || c == '\\' || c == ' ' || c == '.' || c == '_' || c == '-';
}

static inline bool is_tok_sep(char c) {
    return c == '/' || c == '\\' || c == ' ' || c == '.';
}

static void compile_query(CompiledQuery *cq, const char *q) {
    size_t qlen = strlen(q);
    if (qlen >= MAX_SEARCH) qlen = MAX_SEARCH - 1;
    memcpy(cq->raw, q, qlen);
    cq->raw[qlen] = '\0';
    cq->raw_len = (uint16_t)qlen;
    cq->case_sens = false;
    cq->is_ascii = true;
    cq->cp_len = 0;
    cq->ntokens = 0;

    for (size_t i = 0; i < qlen; i++) {
        unsigned char c = (unsigned char)cq->raw[i];
        if (c >= 0x80) cq->is_ascii = false;
        if (c >= 'A' && c <= 'Z') cq->case_sens = true;
    }

    if (!cq->is_ascii) {
        size_t pos = 0;
        while (pos < qlen) {
            size_t step = 1;
            uint32_t cp = utf8_decode(cq->raw + pos, &step);
            if (cp_is_upper(cp)) cq->case_sens = true;
            pos += step;
        }
    }

    size_t pos = 0;
    while (pos < qlen && cq->cp_len < MAX_SEARCH - 1) {
        size_t step = 1;
        uint32_t cp = utf8_decode(cq->raw + pos, &step);
        cq->cps[cq->cp_len++] = cq->case_sens ? cp : cp_to_lower(cp);
        pos += step;
    }

    if (cq->is_ascii) {
        for (size_t i = 0; i < qlen; i++) {
            unsigned char c = (unsigned char)cq->raw[i];
            cq->folded[i] = cq->case_sens ? (char)c : (char)g_ascii_lower[c];
        }
        cq->folded[qlen] = '\0';
    } else {
        memcpy(cq->folded, cq->raw, qlen + 1);
    }

    size_t tpos = 0;
    uint16_t tok_cp_pos = 0;
    while (tpos < qlen && cq->ntokens < MAX_TOKENS) {
        while (tpos < qlen && is_tok_sep(cq->raw[tpos])) tpos++;
        if (tpos >= qlen) break;
        size_t start = tpos;
        uint16_t cp_start = tok_cp_pos;
        while (tpos < qlen && !is_tok_sep(cq->raw[tpos])) {
            size_t step = 1;
            uint32_t cp = utf8_decode(cq->raw + tpos, &step);
            if (tok_cp_pos < MAX_SEARCH - 1) {
                cq->tok_cps[tok_cp_pos++] = cq->case_sens ? cp : cp_to_lower(cp);
            }
            tpos += step;
        }
        QueryToken *tk = &cq->tokens[cq->ntokens++];
        tk->off = (uint16_t)start;
        tk->len = (uint16_t)(tpos - start);
        tk->cp_off = cp_start;
        tk->cp_len = (uint16_t)(tok_cp_pos - cp_start);
    }
}

static const char *find_substr_ascii(const char *hay, size_t hlen,
                                     const char *ndl, size_t nlen,
                                     bool case_sens) {
    if (nlen == 0) return hay;
    if (nlen > hlen) return NULL;
    size_t limit = hlen - nlen;
    unsigned char first = (unsigned char)ndl[0];
    if (case_sens) {
        const char *p = hay;
        const char *end = hay + limit + 1;
        while (p < end) {
            const char *m = memchr(p, (int)first, (size_t)(end - p));
            if (!m) return NULL;
            if (nlen == 1 || memcmp(m + 1, ndl + 1, nlen - 1) == 0) return m;
            p = m + 1;
        }
        return NULL;
    }
    for (size_t i = 0; i <= limit; i++) {
        if (g_ascii_lower[(unsigned char)hay[i]] != first) continue;
        size_t j = 1;
        while (j < nlen && g_ascii_lower[(unsigned char)hay[i + j]] == (unsigned char)ndl[j]) {
            j++;
        }
        if (j == nlen) return hay + i;
    }
    return NULL;
}

static const char *find_substr_cps(const char *hay, const uint32_t *ndl_cps,
                                   size_t ncp, bool case_sens, size_t *match_bytes) {
    if (ncp == 0) {
        if (match_bytes) *match_bytes = 0;
        return hay;
    }
    uint32_t first = ndl_cps[0];
    for (const char *h = hay; *h; ) {
        size_t sh = 1;
        uint32_t ch = utf8_decode(h, &sh);
        uint32_t cf = case_sens ? ch : cp_to_lower(ch);
        if (cf == first) {
            const char *hp = h + sh;
            size_t k = 1;
            while (k < ncp && *hp) {
                size_t s2 = 1;
                uint32_t c2 = utf8_decode(hp, &s2);
                if ((case_sens ? c2 : cp_to_lower(c2)) != ndl_cps[k]) break;
                hp += s2;
                k++;
            }
            if (k == ncp) {
                if (match_bytes) *match_bytes = (size_t)(hp - h);
                return h;
            }
        }
        h += sh;
    }
    return NULL;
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

static int fuzzy_score_str_ascii(const char *text, size_t tlen,
                                 const char *folded_q, size_t qlen,
                                 int base_bonus, bool case_sens) {
    if (qlen == 0) return 1;
    if (qlen > tlen) return 0;

    const char *sub = find_substr_ascii(text, tlen, folded_q, qlen, case_sens);
    if (sub) {
        int score = 300 + base_bonus;
        if (sub == text) score += 100;
        else if (is_sep_char(sub[-1])) score += 50;
        score -= (int)utf8_strlen_n(text, tlen);
        return score > 1 ? score : 1;
    }

    int score = base_bonus;
    int consec = 0;
    size_t qi = 0;
    size_t prev_end = (size_t)-1;

    for (size_t i = 0; i < tlen && qi < qlen; i++) {
        unsigned char c = (unsigned char)text[i];
        unsigned char fc = case_sens ? c : g_ascii_lower[c];
        if (fc == (unsigned char)folded_q[qi]) {
            score += 12;
            if (prev_end == i) {
                consec++;
                score += 18 * consec;
            } else {
                consec = 0;
            }
            if (i == 0 || is_sep_char(text[i - 1])) {
                score += 16;
            }
            prev_end = i + 1;
            qi++;
        }
    }

    if (qi != qlen) return 0;
    score -= (int)(utf8_strlen_n(text, tlen) / 3);
    return score > 1 ? score : 1;
}

static int fuzzy_score_str_utf8(const char *text, size_t tlen,
                                const uint32_t *q_cps, size_t q_len,
                                int base_bonus, bool case_sens) {
    if (q_len == 0) return 1;

    size_t match_bytes = 0;
    const char *sub = find_substr_cps(text, q_cps, q_len, case_sens, &match_bytes);
    if (sub) {
        int score = 300 + base_bonus;
        if (sub == text) score += 100;
        else if (is_sep_char(sub[-1])) score += 50;
        score -= (int)utf8_strlen_n(text, tlen);
        return score > 1 ? score : 1;
    }

    int score = base_bonus;
    int consec = 0;
    const char *p = text;
    const char *end = text + tlen;
    size_t qi = 0;
    const char *prev_end = NULL;

    while (p < end && qi < q_len) {
        size_t sp = 1;
        uint32_t cp = utf8_decode(p, &sp);
        uint32_t cf = case_sens ? cp : cp_to_lower(cp);
        if (cf == q_cps[qi]) {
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
            qi++;
        }
        p += sp;
    }

    if (qi != q_len) return 0;
    score -= (int)(utf8_strlen_n(text, tlen) / 3);
    return score > 1 ? score : 1;
}

static int fuzzy_score_entry_compiled(const char *rel_path, size_t rel_len,
                                      const char *name, size_t name_len,
                                      const CompiledQuery *cq) {
    if (cq->raw_len == 0) return 1;

    bool has_prefix = (rel_path != name);
    int sc;

    if (cq->is_ascii) {
        sc = fuzzy_score_str_ascii(name, name_len, cq->folded, cq->raw_len, 120, cq->case_sens);
        if (sc > 0) return sc;
        if (!has_prefix) return 0;

        sc = fuzzy_score_str_ascii(rel_path, rel_len, cq->folded, cq->raw_len, 0, cq->case_sens);
        if (sc > 0) return sc;

        if (cq->ntokens == 0) return 0;

        int total = 0;
        const char *cursor = rel_path;
        const char *rend = rel_path + rel_len;
        for (uint16_t t = 0; t < cq->ntokens; t++) {
            const QueryToken *tk = &cq->tokens[t];
            const char *tok = cq->folded + tk->off;
            size_t tlen = tk->len;
            size_t rem = (size_t)(rend - cursor);
            const char *hit = find_substr_ascii(cursor, rem, tok, tlen, cq->case_sens);
            if (hit) {
                int bonus = (hit == cursor || is_sep_char(hit[-1])) ? 40 : 15;
                total += 80 + bonus;
                cursor = hit + tlen;
            } else {
                const char *p = cursor;
                size_t qi = 0;
                const char *prev_end = NULL;
                int sub_sc = 0;
                while (p < rend && qi < tlen) {
                    unsigned char c = (unsigned char)*p;
                    unsigned char fc = cq->case_sens ? c : g_ascii_lower[c];
                    if (fc == (unsigned char)tok[qi]) {
                        sub_sc += 10;
                        if (prev_end && p == prev_end) sub_sc += 12;
                        if (p == rel_path || is_sep_char(p[-1])) sub_sc += 10;
                        prev_end = p + 1;
                        qi++;
                    }
                    p++;
                }
                if (qi != tlen) return 0;
                total += sub_sc;
                cursor = p;
            }
        }
        total -= (int)(utf8_strlen_n(rel_path, rel_len) / 4);
        return total > 1 ? total : 1;
    }

    sc = fuzzy_score_str_utf8(name, name_len, cq->cps, cq->cp_len, 120, cq->case_sens);
    if (sc > 0) return sc;
    if (!has_prefix) return 0;

    sc = fuzzy_score_str_utf8(rel_path, rel_len, cq->cps, cq->cp_len, 0, cq->case_sens);
    if (sc > 0) return sc;

    if (cq->ntokens == 0) return 0;

    int total = 0;
    const char *cursor = rel_path;
    const char *rend = rel_path + rel_len;
    for (uint16_t t = 0; t < cq->ntokens; t++) {
        const QueryToken *tk = &cq->tokens[t];
        const uint32_t *tcps = cq->tok_cps + tk->cp_off;
        size_t tcp_len = tk->cp_len;
        size_t match_bytes = 0;
        const char *hit = find_substr_cps(cursor, tcps, tcp_len, cq->case_sens, &match_bytes);
        if (hit) {
            int bonus = (hit == cursor || is_sep_char(hit[-1])) ? 40 : 15;
            total += 80 + bonus;
            cursor = hit + match_bytes;
        } else {
            const char *p = cursor;
            size_t qi = 0;
            const char *prev_end = NULL;
            int sub_sc = 0;
            while (p < rend && qi < tcp_len) {
                size_t sp = 1;
                uint32_t cp = utf8_decode(p, &sp);
                if ((cq->case_sens ? cp : cp_to_lower(cp)) == tcps[qi]) {
                    sub_sc += 10;
                    if (prev_end && p == prev_end) sub_sc += 12;
                    if (p == rel_path || is_sep_char(p[-1])) sub_sc += 10;
                    prev_end = p + sp;
                    qi++;
                }
                p += sp;
            }
            if (qi != tcp_len) return 0;
            total += sub_sc;
            cursor = p;
        }
    }
    total -= (int)(utf8_strlen_n(rel_path, rel_len) / 4);
    return total > 1 ? total : 1;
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

    size_t dlen = strlen(dir_path);
    size_t cap = 32;
    size_t len = 0;
    DirEntry *list = xmalloc(cap * sizeof(DirEntry));

    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        const char *dname = de->d_name;
        if (is_dot_entry(dname)) continue;
        if (len == cap) {
            cap *= 2;
            list = xrealloc(list, cap * sizeof(DirEntry));
        }

        size_t nlen = strlen(dname);
        char full[PATH_MAX];
        size_t flen = join_path_n(full, sizeof(full), dir_path, dlen, dname, nlen);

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

        DirEntry *e = &list[len++];
        e->name = arena_strdup_n(a, dname, nlen);
        e->path = arena_strdup_n(a, full, flen);
        e->is_symlink = is_symlink;
        e->is_dir = is_dir;
        e->is_dir_target = is_dir_target;
        e->link_target = NULL;

        if (is_symlink) {
            char target[PATH_MAX];
            ssize_t r = readlink(full, target, sizeof(target) - 1);
            if (r > 0) {
                target[r] = '\0';
                e->link_target = arena_strdup_n(a, target, (size_t)r);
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
        if (!is_dot_entry(de->d_name)) {
            found = true;
            break;
        }
    }
    closedir(dp);
    return found;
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
        r->depth = (int16_t)depth;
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
        int bn = snprintf(buf, sizeof(buf), "%zu unlisted", count - limit);
        r->name = arena_strdup_n(&app->row_arena, buf, bn > 0 ? (size_t)bn : 0);
        r->path = arena_strdup(&app->row_arena, dir_path);
        r->depth = (int16_t)depth;
        r->branch_mask = mask;
        r->flags = RF_UNLISTED | RF_LAST;
    }

    free(entries);
    arena_free(&tmp);
}

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000u);
}

static void worker_flush_hits(WorkerArg *wa) {
    if (wa->local_hits_len == 0) return;
    pthread_mutex_lock(&wa->hits_mu);
    size_t need = wa->hits_len + wa->local_hits_len;
    if (need > wa->hits_cap) {
        size_t ncap = wa->hits_cap ? wa->hits_cap * 2 : 128;
        while (ncap < need) ncap *= 2;
        wa->hits = xrealloc(wa->hits, ncap * sizeof(SearchHit));
        wa->hits_cap = ncap;
    }
    memcpy(wa->hits + wa->hits_len, wa->local_hits,
           wa->local_hits_len * sizeof(SearchHit));
    wa->hits_len += wa->local_hits_len;
    pthread_mutex_unlock(&wa->hits_mu);
    __atomic_fetch_add(&wa->pool->hits_total, (uint64_t)wa->local_hits_len, __ATOMIC_RELAXED);
    wa->local_hits_len = 0;
}

static void worker_push_hit(WorkerArg *wa, const char *rel, size_t rel_len,
                            size_t name_off, const char *path, size_t path_len,
                            const char *link_target, size_t link_len,
                            uint8_t flags, int score) {
    if (wa->local_hits_len == wa->local_hits_cap) {
        wa->local_hits_cap = wa->local_hits_cap ? wa->local_hits_cap * 2 : LOCAL_HITS_FLUSH;
        wa->local_hits = xrealloc(wa->local_hits, wa->local_hits_cap * sizeof(SearchHit));
    }
    SearchHit *h = &wa->local_hits[wa->local_hits_len++];
    h->rel = arena_strdup_n(&wa->arena, rel, rel_len);
    h->path = arena_strdup_n(&wa->arena, path, path_len);
    h->link_target = link_target ? arena_strdup_n(&wa->arena, link_target, link_len) : NULL;
    h->name_off = (uint16_t)name_off;
    h->rel_len = (uint16_t)rel_len;
    h->path_len = (uint16_t)path_len;
    h->flags = flags;
    h->score = score;
    if (wa->local_hits_len >= LOCAL_HITS_FLUSH) {
        worker_flush_hits(wa);
    }
}

static void worker_push_local_dir(WorkerArg *wa, const char *full, size_t flen,
                                  const char *rel, size_t rlen, int depth) {
    if (wa->local_q_len == wa->local_q_cap) {
        wa->local_q_cap = wa->local_q_cap ? wa->local_q_cap * 2 : 32;
        wa->local_q = xrealloc(wa->local_q, wa->local_q_cap * sizeof(QueueItem));
    }
    QueueItem *qi = &wa->local_q[wa->local_q_len++];
    qi->dir_path = arena_strdup_n(&wa->arena, full, flen);
    qi->rel_prefix = arena_strdup_n(&wa->arena, rel, rlen);
    qi->dir_len = (uint16_t)flen;
    qi->rel_len = (uint16_t)rlen;
    qi->depth = (int16_t)depth;
}

static void pool_flush_local_q(SearchPool *pool, WorkerArg *wa) {
    if (wa->local_q_len == 0) return;
    pthread_mutex_lock(&pool->mu);
    if (!pool->stop) {
        if (pool->q_head == pool->q_tail) {
            pool->q_head = 0;
            pool->q_tail = 0;
        } else if (pool->q_head > 1024 && pool->q_head >= pool->q_tail / 2) {
            size_t rem = pool->q_tail - pool->q_head;
            memmove(pool->q, pool->q + pool->q_head, rem * sizeof(QueueItem));
            pool->q_head = 0;
            pool->q_tail = rem;
        }
        size_t need = pool->q_tail + wa->local_q_len;
        if (need > pool->q_cap) {
            size_t ncap = pool->q_cap ? pool->q_cap * 2 : 256;
            while (ncap < need) ncap *= 2;
            pool->q = xrealloc(pool->q, ncap * sizeof(QueueItem));
            pool->q_cap = ncap;
        }
        memcpy(pool->q + pool->q_tail, wa->local_q, wa->local_q_len * sizeof(QueueItem));
        pool->q_tail += wa->local_q_len;
        if (wa->local_q_len == 1) {
            pthread_cond_signal(&pool->cv_work);
        } else {
            pthread_cond_broadcast(&pool->cv_work);
        }
    }
    pthread_mutex_unlock(&pool->mu);
    wa->local_q_len = 0;
}

static void *search_worker(void *arg) {
    WorkerArg *wa = (WorkerArg *)arg;
    SearchPool *pool = wa->pool;
    uint64_t my_gen = 0;

    for (;;) {
        pthread_mutex_lock(&pool->mu);
        while (!pool->shutdown && pool->generation == my_gen) {
            pthread_cond_wait(&pool->cv_work, &pool->mu);
        }
        if (pool->shutdown) {
            pthread_mutex_unlock(&pool->mu);
            return NULL;
        }
        my_gen = pool->generation;
        pthread_mutex_unlock(&pool->mu);

        for (;;) {
            QueueItem qi;
            pthread_mutex_lock(&pool->mu);
            while (!pool->stop && pool->q_head == pool->q_tail) {
                if (pool->active_workers == 0) {
                    pool->stop = true;
                    __atomic_store_n(&pool->stop_flag, 1, __ATOMIC_RELAXED);
                    pthread_cond_broadcast(&pool->cv_work);
                    break;
                }
                pthread_cond_wait(&pool->cv_work, &pool->mu);
            }
            if (pool->stop) {
                pool->workers_done++;
                if (pool->workers_done == pool->nworkers) {
                    pool->running = false;
                    pthread_cond_signal(&pool->cv_done);
                }
                pthread_mutex_unlock(&pool->mu);
                break;
            }
            qi = pool->q[pool->q_head++];
            if (pool->q_head == pool->q_tail) {
                pool->q_head = 0;
                pool->q_tail = 0;
            }
            pool->active_workers++;
            pthread_mutex_unlock(&pool->mu);

            DIR *dp = opendir(qi.dir_path);
            if (dp) {
                uint64_t local_scanned = 0;
                bool has_prefix = (qi.rel_len > 0);
                struct dirent *de;

                while ((de = readdir(dp)) != NULL) {
                    const char *dname = de->d_name;
                    if (is_dot_entry(dname)) continue;

                    local_scanned++;
                    if ((local_scanned & 63u) == 0) {
                        __atomic_fetch_add(&pool->scanned, local_scanned, __ATOMIC_RELAXED);
                        local_scanned = 0;
                        if (__atomic_load_n(&pool->stop_flag, __ATOMIC_RELAXED)) break;
                    }

                    size_t nlen = strlen(dname);
                    char full[PATH_MAX];
                    size_t flen = 0;
                    bool full_ready = false;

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
                        flen = join_path_n(full, sizeof(full), qi.dir_path, qi.dir_len, dname, nlen);
                        full_ready = true;
                        struct stat lst;
                        if (lstat(full, &lst) != 0) continue;
                        is_dir = S_ISDIR(lst.st_mode);
                        is_symlink = S_ISLNK(lst.st_mode);
                        is_dir_target = is_dir;
                    }

                    char rel_buf[PATH_MAX];
                    const char *rel = dname;
                    size_t rlen = nlen;
                    size_t name_off = 0;
                    if (has_prefix) {
                        rlen = join_path_n(rel_buf, sizeof(rel_buf), qi.rel_prefix, qi.rel_len, dname, nlen);
                        rel = rel_buf;
                        name_off = (rlen >= nlen) ? (rlen - nlen) : 0;
                    }

                    int sc = fuzzy_score_entry_compiled(rel, rlen,
                                                        has_prefix ? (rel + name_off) : dname,
                                                        nlen, &pool->cq);
                    bool need_subdir = (is_dir && !is_symlink);

                    if (sc > 0 || need_subdir) {
                        if (!full_ready) {
                            flen = join_path_n(full, sizeof(full), qi.dir_path, qi.dir_len, dname, nlen);
                        }
                        if (sc > 0) {
                            char target_buf[PATH_MAX];
                            const char *link_target = NULL;
                            size_t link_len = 0;
                            if (is_symlink) {
                                ssize_t r = readlink(full, target_buf, sizeof(target_buf) - 1);
                                if (r > 0) {
                                    target_buf[r] = '\0';
                                    link_target = target_buf;
                                    link_len = (size_t)r;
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
                            worker_push_hit(wa, rel, rlen, name_off, full, flen,
                                            link_target, link_len, flags, sc);
                        }
                        if (need_subdir) {
                            worker_push_local_dir(wa, full, flen, rel, rlen, qi.depth + 1);
                            if (wa->local_q_len >= LOCAL_Q_FLUSH) {
                                pool_flush_local_q(pool, wa);
                            }
                        }
                    }
                }
                closedir(dp);

                if (wa->local_hits_len > 0) {
                    worker_flush_hits(wa);
                }
                if (wa->local_q_len > 0) {
                    pool_flush_local_q(pool, wa);
                }
                if (local_scanned > 0) {
                    __atomic_fetch_add(&pool->scanned, local_scanned, __ATOMIC_RELAXED);
                }
            }

            pthread_mutex_lock(&pool->mu);
            pool->active_workers--;
            if (pool->q_head == pool->q_tail && pool->active_workers == 0) {
                pool->stop = true;
                __atomic_store_n(&pool->stop_flag, 1, __ATOMIC_RELAXED);
                pthread_cond_broadcast(&pool->cv_work);
            }
            pthread_mutex_unlock(&pool->mu);
        }
    }
}

static int detect_worker_count(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 2) return 2;
    if (n > MAX_WORKERS) return MAX_WORKERS;
    return (int)n;
}

static void pool_init(SearchPool *pool) {
    if (pool->initialized) return;
    int nw = detect_worker_count();
    pool->nworkers = nw;
    pool->threads = xmalloc((size_t)nw * sizeof(pthread_t));
    pool->args = calloc((size_t)nw, sizeof(WorkerArg));
    if (!pool->args) {
        perror("calloc");
        exit(1);
    }
    pool->q_cap = 256;
    pool->q = xmalloc(pool->q_cap * sizeof(QueueItem));
    pthread_mutex_init(&pool->mu, NULL);
    pthread_cond_init(&pool->cv_work, NULL);
    pthread_cond_init(&pool->cv_done, NULL);
    pool->shutdown = false;
    pool->generation = 0;

    int created = 0;
    for (int i = 0; i < nw; i++) {
        pool->args[i].pool = pool;
        pthread_mutex_init(&pool->args[i].hits_mu, NULL);
        if (pthread_create(&pool->threads[i], NULL, search_worker, &pool->args[i]) == 0) {
            created++;
        } else {
            pthread_mutex_destroy(&pool->args[i].hits_mu);
        }
    }
    pool->nworkers = created;
    pool->initialized = true;
}

static void pool_cancel_and_wait(SearchPool *pool) {
    if (!pool->initialized) return;
    __atomic_store_n(&pool->stop_flag, 1, __ATOMIC_RELAXED);
    pthread_mutex_lock(&pool->mu);
    pool->stop = true;
    pthread_cond_broadcast(&pool->cv_work);
    while (pool->running && pool->workers_done < pool->nworkers) {
        pthread_cond_wait(&pool->cv_done, &pool->mu);
    }
    pool->running = false;
    pthread_mutex_unlock(&pool->mu);
}

static void pool_destroy(SearchPool *pool) {
    if (!pool->initialized) return;
    __atomic_store_n(&pool->stop_flag, 1, __ATOMIC_RELAXED);
    pthread_mutex_lock(&pool->mu);
    pool->shutdown = true;
    pool->stop = true;
    pthread_cond_broadcast(&pool->cv_work);
    pthread_mutex_unlock(&pool->mu);

    for (int i = 0; i < pool->nworkers; i++) {
        pthread_join(pool->threads[i], NULL);
    }
    for (int i = 0; i < pool->nworkers; i++) {
        pthread_mutex_destroy(&pool->args[i].hits_mu);
        free(pool->args[i].hits);
        free(pool->args[i].local_hits);
        free(pool->args[i].local_q);
        arena_free(&pool->args[i].arena);
    }
    free(pool->args);
    free(pool->threads);
    free(pool->q);
    pthread_cond_destroy(&pool->cv_done);
    pthread_cond_destroy(&pool->cv_work);
    pthread_mutex_destroy(&pool->mu);
    memset(pool, 0, sizeof(*pool));
}

static void split_input(const char *input, char *query_out, size_t query_sz,
                        const char **cmd_out, size_t *sep_pos_out);
static void rebuild_rows(App *app);

static int cmp_search_hit_desc(const void *a, const void *b) {
    const SearchHit *ha = (const SearchHit *)a;
    const SearchHit *hb = (const SearchHit *)b;
    if (ha->score != hb->score)
        return (hb->score > ha->score) ? 1 : -1;
    if (ha->rel_len != hb->rel_len)
        return (ha->rel_len < hb->rel_len) ? -1 : 1;
    return memcmp(ha->rel, hb->rel, ha->rel_len);
}

static void reset_root_row(App *app) {
    app->rows.len = 0;
    arena_reset(&app->row_arena);
    Row *root = row_list_push(&app->rows);
    root->name = arena_strdup(&app->row_arena, short_path_name(app->root));
    root->path = arena_strdup(&app->row_arena, app->root);
    root->flags = RF_DIR | RF_DIR_TARGET | RF_ROOT;
    root->depth = -1;
}

static void start_search_mt(App *app, const char *qonly) {
    SearchPool *pool = &app->pool;
    if (!pool->initialized) pool_init(pool);
    if (pool->nworkers <= 0) return;

    pool_cancel_and_wait(pool);

    for (int i = 0; i < pool->nworkers; i++) {
        pool->args[i].hits_len = 0;
        pool->args[i].local_hits_len = 0;
        pool->args[i].local_q_len = 0;
        arena_reset(&pool->args[i].arena);
    }

    size_t root_len = strlen(app->root);

    pthread_mutex_lock(&pool->mu);
    compile_query(&pool->cq, qonly);
    pool->q_head = 0;
    pool->q_tail = 1;
    pool->q[0].dir_path = app->root;
    pool->q[0].rel_prefix = "";
    pool->q[0].dir_len = (uint16_t)root_len;
    pool->q[0].rel_len = 0;
    pool->q[0].depth = 0;
    pool->active_workers = 0;
    pool->workers_done = 0;
    __atomic_store_n(&pool->scanned, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&pool->hits_total, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&pool->stop_flag, 0, __ATOMIC_RELAXED);
    pool->stop = false;
    pool->running = true;
    pool->generation++;
    pthread_cond_broadcast(&pool->cv_work);
    pthread_mutex_unlock(&pool->mu);

    snprintf(app->active_query, sizeof(app->active_query), "%s", qonly);
    app->search_active = true;
    app->user_moved_sel = false;
    app->selected_path[0] = '\0';
    app->last_seen_hits = 0;
    app->last_seen_scanned = 0;
    app->total_hits_shown = 0;
    app->last_refresh_ms = monotonic_ms();
}

static void shorten_dir_display(const char *dir, size_t dir_len, size_t max_cols,
                                char *out, size_t out_sz) {
    if (out_sz == 0) return;
    if (dir_len == 0) {
        out[0] = '\0';
        return;
    }
    size_t cols = utf8_strlen_n(dir, dir_len);
    if (cols <= max_cols || max_cols < 8) {
        size_t copy = dir_len < out_sz - 1 ? dir_len : out_sz - 1;
        memcpy(out, dir, copy);
        out[copy] = '\0';
        return;
    }

    const char *prefix = ".../";
    size_t prefix_len = 4;
    size_t budget = max_cols > prefix_len ? max_cols - prefix_len : 1;

    const char *best = NULL;
    for (size_t i = 0; i < dir_len; i++) {
        if (dir[i] == '/' && i + 1 < dir_len) {
            size_t tail_len = dir_len - (i + 1);
            if (utf8_strlen_n(dir + i + 1, tail_len) <= budget) {
                best = dir + i + 1;
                break;
            }
        }
    }

    if (best) {
        size_t tail_len = (size_t)((dir + dir_len) - best);
        if (prefix_len + tail_len < out_sz) {
            memcpy(out, prefix, prefix_len);
            memcpy(out + prefix_len, best, tail_len);
            out[prefix_len + tail_len] = '\0';
            return;
        }
    }

    const char *last_slash = NULL;
    for (size_t i = dir_len; i > 0; i--) {
        if (dir[i - 1] == '/') {
            last_slash = dir + i - 1;
            break;
        }
    }
    const char *tail = last_slash ? (last_slash + 1) : dir;
    size_t tail_len = (size_t)((dir + dir_len) - tail);
    size_t copy = tail_len;
    if (prefix_len + copy >= out_sz) copy = out_sz - prefix_len - 1;
    memcpy(out, prefix, prefix_len);
    memcpy(out + prefix_len, tail, copy);
    out[prefix_len + copy] = '\0';
}

static void emit_dir_preview(App *app, const char *dir_path, int depth,
                             uint64_t mask, int depth_left, int *budget) {
    if (depth_left <= 0 || *budget <= 0) return;

    Arena tmp = {0};
    size_t count = 0;
    DirEntry *entries = read_dir_sorted(dir_path, &count, &tmp);
    if (!entries || count == 0) {
        free(entries);
        arena_free(&tmp);
        return;
    }

    int max_items = (depth_left >= PREVIEW_MAX_DEPTH) ? PREVIEW_MAX_ITEMS : 3;
    if (max_items > *budget) max_items = *budget;
    if (max_items <= 0) {
        free(entries);
        arena_free(&tmp);
        return;
    }

    bool show_unlisted = ((int)count > max_items);
    size_t limit = show_unlisted ? (size_t)max_items : count;

    for (size_t i = 0; i < limit; i++) {
        DirEntry *e = &entries[i];
        bool is_last = (!show_unlisted && i == limit - 1);

        Row *r = row_list_push(&app->rows);
        r->name = arena_strdup(&app->row_arena, e->name);
        r->path = arena_strdup(&app->row_arena, e->path);
        r->link_target = e->link_target ? arena_strdup(&app->row_arena, e->link_target) : NULL;
        r->depth = (int16_t)depth;
        r->branch_mask = mask;
        r->score = 0;
        if (e->is_dir) r->flags |= RF_DIR;
        if (e->is_dir_target) r->flags |= RF_DIR_TARGET;
        if (e->is_symlink) r->flags |= RF_SYMLINK;
        if (is_last) r->flags |= RF_LAST;
        (*budget)--;

        if (e->is_dir && !e->is_symlink) {
            if (depth_left > 1 && *budget > 0) {
                uint64_t next_mask = mask;
                if (!is_last && depth < MAX_DEPTH_BITS) {
                    next_mask |= (UINT64_C(1) << depth);
                }
                emit_dir_preview(app, e->path, depth + 1, next_mask, depth_left - 1, budget);
            } else if (dir_has_children(e->path)) {
                r->flags |= RF_HAS_MORE;
            }
        }
    }

    if (show_unlisted) {
        Row *r = row_list_push(&app->rows);
        char buf[64];
        int bn = snprintf(buf, sizeof(buf), "%zu unlisted", count - limit);
        r->name = arena_strdup_n(&app->row_arena, buf, bn > 0 ? (size_t)bn : 0);
        r->path = arena_strdup(&app->row_arena, dir_path);
        r->depth = (int16_t)depth;
        r->branch_mask = mask;
        r->flags = RF_UNLISTED | RF_LAST;
        if (*budget > 0) (*budget)--;
    }

    free(entries);
    arena_free(&tmp);
}

static int build_flat_search_rows(App *app, size_t use_count) {
    if (use_count == 0) return 0;

    size_t max_dir_cols = (app->term_cols > 12) ? (size_t)(app->term_cols - 6) : 40;
    size_t root_len = strlen(app->root);

    int best_score = app->snap_hits[0].score;
    int previewed_dirs = 0;

    int first_hit_idx = 0;
    const char *prev_dir = NULL;
    size_t prev_dir_len = 0;
    bool have_prev = false;
    size_t last_group_row = (size_t)-1;

    for (size_t i = 0; i < use_count; i++) {
        const SearchHit *h = &app->snap_hits[i];
        size_t dir_len = (h->name_off > 0 && h->rel[h->name_off - 1] == '/')
                         ? (size_t)(h->name_off - 1)
                         : (size_t)h->name_off;
        const char *name = h->rel + h->name_off;
        size_t name_len = (h->rel_len >= h->name_off)
                          ? (size_t)(h->rel_len - h->name_off)
                          : strlen(name);

        bool same_group = have_prev && (dir_len == prev_dir_len) &&
                          (dir_len == 0 || memcmp(h->rel, prev_dir, dir_len) == 0);

        bool next_same_group = false;
        if (i + 1 < use_count) {
            const SearchHit *nh = &app->snap_hits[i + 1];
            size_t ndir_len = (nh->name_off > 0 && nh->rel[nh->name_off - 1] == '/')
                              ? (size_t)(nh->name_off - 1)
                              : (size_t)nh->name_off;
            next_same_group = (ndir_len == dir_len) &&
                              (dir_len == 0 || memcmp(nh->rel, h->rel, dir_len) == 0);
        }
        bool is_last_hit = !next_same_group;

        if (!same_group) {
            if (dir_len > 0) {
                char short_dir[PATH_MAX];
                shorten_dir_display(h->rel, dir_len, max_dir_cols,
                                    short_dir, sizeof(short_dir));

                char full_dir[PATH_MAX];
                join_path_n(full_dir, sizeof(full_dir),
                            app->root, root_len, h->rel, dir_len);

                Row *dr = row_list_push(&app->rows);
                dr->name = arena_strdup(&app->row_arena, short_dir);
                dr->path = arena_strdup(&app->row_arena, full_dir);
                dr->depth = 0;
                dr->branch_mask = 0;
                dr->score = 0;
                dr->flags = RF_DIR | RF_DIR_TARGET;
                last_group_row = app->rows.len - 1;
            } else {
                last_group_row = (size_t)-1;
            }
            prev_dir = h->rel;
            prev_dir_len = dir_len;
            have_prev = true;
        }

        int hit_depth = (dir_len > 0) ? 1 : 0;
        uint64_t hit_mask = (dir_len > 0) ? UINT64_C(1) : 0;

        Row *r = row_list_push(&app->rows);
        r->name = arena_strdup_n(&app->row_arena, name, name_len);
        r->path = arena_strdup(&app->row_arena, h->path);
        r->link_target = h->link_target ? arena_strdup(&app->row_arena, h->link_target) : NULL;
        r->depth = (int16_t)hit_depth;
        r->branch_mask = hit_mask;
        r->score = h->score;
        r->flags = h->flags | (is_last_hit ? RF_LAST : 0);
        size_t hit_row_idx = app->rows.len - 1;

        if (first_hit_idx == 0) {
            first_hit_idx = (int)hit_row_idx;
        }

        if ((h->flags & RF_DIR) && !(h->flags & RF_SYMLINK) &&
            previewed_dirs < PREVIEW_MAX_DIRS &&
            h->score >= best_score - 80) {
            uint64_t child_mask = hit_mask;
            if (!is_last_hit && hit_depth < MAX_DEPTH_BITS) {
                child_mask |= (UINT64_C(1) << hit_depth);
            }
            int preview_budget = PREVIEW_ROW_BUDGET;
            emit_dir_preview(app, h->path, hit_depth + 1, child_mask,
                             PREVIEW_MAX_DEPTH, &preview_budget);
            previewed_dirs++;
        }
    }

    if (last_group_row != (size_t)-1) {
        app->rows.items[last_group_row].flags |= RF_LAST;
        for (size_t k = last_group_row + 1; k < app->rows.len; k++) {
            app->rows.items[k].branch_mask &= ~UINT64_C(1);
        }
    }

    return first_hit_idx;
}

static bool sync_search_results(App *app, bool force) {
    SearchPool *pool = &app->pool;
    if (!pool->initialized || !app->search_active) return false;

    pthread_mutex_lock(&pool->mu);
    bool still_running = pool->running;
    pthread_mutex_unlock(&pool->mu);

    uint64_t scanned = __atomic_load_n(&pool->scanned, __ATOMIC_RELAXED);
    uint64_t hits_est = __atomic_load_n(&pool->hits_total, __ATOMIC_RELAXED);
    uint64_t now = monotonic_ms();
    uint64_t elapsed = now - app->last_refresh_ms;

    uint64_t min_interval = 50;
    if (hits_est >= 25000) min_interval = 700;
    else if (hits_est >= 5000) min_interval = 350;
    else if (hits_est >= 500) min_interval = 150;

    bool finished = !still_running;
    bool new_hits = (hits_est != app->last_seen_hits);
    bool new_scan = (scanned != app->last_seen_scanned);

    if (!force && !finished) {
        if (elapsed < min_interval) return false;
        if (!new_hits && !new_scan) return false;
    }

    app->last_refresh_ms = now;
    app->last_seen_scanned = scanned;

    if (!force && !finished && !new_hits) {
        return true; 
    }

    size_t total = 0;
    for (int i = 0; i < pool->nworkers; i++) {
        WorkerArg *wa = &pool->args[i];
        pthread_mutex_lock(&wa->hits_mu);
        total += wa->hits_len;
        pthread_mutex_unlock(&wa->hits_mu);
    }

    if (total > app->snap_cap) {
        size_t ncap = app->snap_cap ? app->snap_cap * 2 : 256;
        while (ncap < total) ncap *= 2;
        app->snap_hits = xrealloc(app->snap_hits, ncap * sizeof(SearchHit));
        app->snap_cap = ncap;
    }

    size_t copied = 0;
    for (int i = 0; i < pool->nworkers; i++) {
        WorkerArg *wa = &pool->args[i];
        pthread_mutex_lock(&wa->hits_mu);
        if (wa->hits_len > 0) {
            size_t room = total > copied ? total - copied : 0;
            size_t take = wa->hits_len < room ? wa->hits_len : room;
            if (take > 0) {
                memcpy(app->snap_hits + copied, wa->hits, take * sizeof(SearchHit));
                copied += take;
            }
        }
        pthread_mutex_unlock(&wa->hits_mu);
    }

    app->last_seen_hits = (uint64_t)copied;
    app->total_hits_shown = (uint64_t)copied;

    if (copied > 1) {
        qsort(app->snap_hits, copied, sizeof(SearchHit), cmp_search_hit_desc);
    }
    size_t use_count = copied > DISPLAY_HITS_CAP ? DISPLAY_HITS_CAP : copied;

    reset_root_row(app);

    int first_hit_idx = build_flat_search_rows(app, use_count);

    if (app->user_moved_sel && app->selected_path[0]) {
        int found_idx = -1;
        for (size_t i = 0; i < app->rows.len; i++) {
            if (strcmp(app->rows.items[i].path, app->selected_path) == 0) {
                found_idx = (int)i;
                break;
            }
        }
        if (found_idx >= 0) {
            app->selected = found_idx;
        } else if (app->selected >= (int)app->rows.len) {
            app->selected = (int)app->rows.len - 1;
        }
    } else if (first_hit_idx > 0) {
        app->selected = first_hit_idx;
        app->scroll = 0;
    }

    if (app->selected >= (int)app->rows.len)
        app->selected = (int)app->rows.len - 1;
    if (app->selected < 0)
        app->selected = 0;

    if (finished) {
        app->search_active = false;
    }
    return true;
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
        size_t len = strlen(input);
        if (len >= query_sz) len = query_sz - 1;
        memcpy(query_out, input, len);
        query_out[len] = '\0';
        if (cmd_out) *cmd_out = NULL;
        if (sep_pos_out) *sep_pos_out = len;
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
    char qonly[MAX_SEARCH];
    split_input(app->search, qonly, sizeof(qonly), NULL, NULL);
    if (qonly[0] == '\0') {
        pool_cancel_and_wait(&app->pool);
        app->search_active = false;
        app->active_query[0] = '\0';
        app->user_moved_sel = false;
        app->selected_path[0] = '\0';
        app->total_hits_shown = 0;
        reset_root_row(app);
        build_browse_dir(app, app->root, 0, 0, 0);
        if (app->selected >= (int)app->rows.len)
            app->selected = (int)app->rows.len - 1;
        if (app->selected < 0)
            app->selected = 0;
    } else {
        reset_root_row(app);
        app->selected = 0;
        app->scroll = 0;
        start_search_mt(app, qonly);
        sync_search_results(app, false);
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
                if (r->flags & RF_DIR_TARGET) {
                    sb_puts(sb, C_DIR);
                    sb_puts(sb, "/");
                }
                if (r->link_target) {
                    sb_puts(sb, C_LINK);
                    sb_puts(sb, " -> ");
                    sb_puts(sb, C_LINK_DST);
                    sb_puts(sb, r->link_target);
                }
            } else if (r->flags & RF_DIR) {
                sb_append_name(sb, r->name, C_DIR, bg,
                               (r->score > 0 ? hl_query : NULL));
                sb_puts(sb, C_DIR);
                sb_puts(sb, "/");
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
    if (app->active_query[0] && (app->search_active || app->total_hits_shown > DISPLAY_HITS_CAP)) {
        char status[64];
        int sn = 0;
        if (app->search_active) {
            uint64_t sc = __atomic_load_n(&app->pool.scanned, __ATOMIC_RELAXED);
            uint64_t ht = __atomic_load_n(&app->pool.hits_total, __ATOMIC_RELAXED);
            sn = snprintf(status, sizeof(status), "... %llu / %llu",
                          (unsigned long long)sc, (unsigned long long)ht);
        } else {
            sn = snprintf(status, sizeof(status), "top %d / %llu",
                          DISPLAY_HITS_CAP, (unsigned long long)app->total_hits_shown);
        }
        size_t input_cols = utf8_strlen_n(app->search, app->search_len);
        if (sn > 0 && app->term_cols > (int)input_cols + sn + 2) {
            char spos[48];
            int col_start = app->term_cols - sn;
            snprintf(spos, sizeof(spos), "\x1b[%d;%dH", app->term_rows, col_start);
            sb_puts(sb, spos);
            sb_puts(sb, C_DIM);
            sb_puts(sb, C_INPUT_BG);
            sb_append(sb, status, (size_t)sn);
        }
    }
    sb_puts(sb, C_RESET);

    if (app->out_open) {
        render_output_popup(app, sb);
        char hide_pos[48];
        int hn = snprintf(hide_pos, sizeof(hide_pos), "\x1b[%d;1H\x1b[?25l", app->term_rows);
        if (hn > 0) sb_append(sb, hide_pos, (size_t)hn);
        (void)!write(STDOUT_FILENO, sb->data, sb->len);
        return;
    }

    size_t col = utf8_strlen_n(app->search, app->search_len) + 1;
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
    app->user_moved_sel = true;
    snprintf(app->selected_path, sizeof(app->selected_path), "%s", app->rows.items[next].path);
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
    pool_destroy(&app->pool);
    for (size_t i = 0; i < app->hist_len; i++) {
        free(app->hist[i]);
    }
    free(app->hist);
    free(app->snap_hits);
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

        if (app.search_active && sync_search_results(&app, false)) {
            render(&app);
        }

        struct pollfd pfd;
        pfd.fd = STDIN_FILENO;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int timeout_ms = app.search_active ? 40 : 100;
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr > 0 && (pfd.revents & POLLIN)) {
            unsigned char c;
            ssize_t n = read(STDIN_FILENO, &c, 1);
            if (n == 1) {
                handle_key(&app, c);
                if (!g_quit) render(&app);
            } else if (n < 0 && errno != EINTR && errno != EAGAIN) {
                break;
            }
        } else if (pr < 0 && errno != EINTR) {
            break;
        }
    }

    disable_raw_mode(&app);
    app_cleanup(&app);
    return 0;
}

