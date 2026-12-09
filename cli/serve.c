/* `tstt serve`: the local app for the web app's "Local app" tab. One native binary, no dependencies.
 *
 * Listens on 127.0.0.1 only (default port 8765). GET /ws is a WebSocket (RFC 6455) speaking the same JSON protocol as
 * demo/server.py (its docstring is the reference); GET / is a short page pointing to the web app; GET /health is a
 * JSON status line. Browsers must send an allowed Origin (the web app's origins, this server's own, --allow-origin);
 * clients without an Origin header (scripts) are allowed. One client at a time: a second WebSocket gets an error
 * message and close code 1013.
 *
 * Threads: the network thread (poll loop: accept, HTTP, WebSocket frames, segmenter feed) and one engine thread that
 * makes every engine call (model loads, decodes) in order. Like demo/server.py, partials are never queued: the
 * current utterance is re-decoded at most every --interval-ms, only after the previous decode finished, and only
 * when no final is waiting; a final supersedes a partial that was decoding meanwhile. */
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE /* glibc/musl: _SC_NPROCESSORS_ONLN */
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include "../src/tstt.h"
#include "segmenter.h"
#include "ws.h"

#ifndef TSTT_VERSION
#define TSTT_VERSION "0.3.0-dev"
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#define WEB_APP_URL "https://tstt.spelabs.ai/"
static const char *WEB_ORIGINS[] = {"https://tstt.spelabs.ai", "https://spelabs-ai.github.io",
                                    "http://127.0.0.1:8000", "http://localhost:8000"};
#define MAX_MODELS 64
#define MAX_ORIGINS 32
#define MAX_CONNS 16
#define MAX_TEXT_MSG (64 * 1024)
#define MAX_BINARY_MSG ((size_t)TSTT_MAX_SAMPLES * 4 + 1024)
#define HTTP_TIMEOUT_S 10.0

/* ---------------------------------------------------------------- configuration */
static struct {
    int port, threads, preload, quiet;
    double interval_ms;
    seg_params seg;
    const char *model_path;
    const char *lang;      /* --lang: language of a Cohere model when the page does not send one ("en" by default) */
    const char *dirs[16];
    int ndirs;
    char origins[MAX_ORIGINS][256];
    int norigins;
} cfg;

typedef struct {
    char name[256], path[1024], info[512];
    tstt_model *m;
    double load_ms;
    long long bytes;
} model_ent;
static model_ent models[MAX_MODELS];
static int nmodels, default_model = -1, web_model = -1;
static const char *models_from; /* directory the models came from (for the startup message) */

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void logf_(const char *fmt, ...) {
    if (cfg.quiet) return;
    va_list ap;
    va_start(ap, fmt);
    fputs("[tstt serve] ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* ---------------------------------------------------------------- shared state (mu) */
typedef enum { J_LOAD, J_FINAL, J_STOP, J_FILE } jkind;
typedef struct job {
    struct job *next;
    jkind kind;
    unsigned gen;
    int model;
    float *audio;
    long long n, start, end;
    const char *reason;
    int idle;                 /* J_STOP: "stop" while not recording */
    long long total_samples;  /* J_STOP stats */
    double peak_db, floor_db;
    char name[256];           /* J_FILE */
    char lang[16];            /* J_LOAD / J_FILE: language the page asked for ("" = --lang) */
} job;

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static job *q_head, *q_tail;
static unsigned session_gen;     /* bumps when a client connects or disconnects */
static int mode_live;            /* network thread: recording (audio goes to the segmenter) */
static segmenter *seg;           /* the live segmenter (network thread feeds, engine thread reads for partials) */
static int n_final, seg_index;   /* per connection, see demo/server.py */

/* the client socket, guarded by smu so a send never targets a closed (or reused) descriptor */
static pthread_mutex_t smu = PTHREAD_MUTEX_INITIALIZER;
static int client_fd = -1;
static unsigned client_gen;

static void q_push(job *j) {
    j->next = NULL;
    if (q_tail) q_tail->next = j; else q_head = j;
    q_tail = j;
    pthread_cond_signal(&cv);
}
static job *q_pop(void) {
    job *j = q_head;
    if (j) { q_head = j->next; if (!q_head) q_tail = NULL; }
    return j;
}
static void job_free(job *j) { if (j) { free(j->audio); free(j); } }
static void q_clear(void) { job *j; while ((j = q_pop())) job_free(j); }
static job *job_new(jkind k) {
    job *j = (job *)calloc(1, sizeof *j);
    if (j) { j->kind = k; j->gen = session_gen; }
    return j;
}

/* ---------------------------------------------------------------- sending */
static int send_all(int fd, const void *buf, size_t n) {
    const char *p = (const char *)buf;
    while (n) {
        ssize_t k = send(fd, p, n, MSG_NOSIGNAL);
        if (k < 0) {
            if (errno == EINTR) continue;
            return -1; /* includes the SO_SNDTIMEO timeout */
        }
        p += k;
        n -= (size_t)k;
    }
    return 0;
}

static int send_frame_fd(int fd, int opcode, const void *data, size_t n) {
    uint8_t h[10];
    size_t hl = ws_frame_header(h, opcode, n);
    if (send_all(fd, h, hl)) return -1;
    return n ? send_all(fd, data, n) : 0;
}

/* send a text frame to the client of generation gen (dropped if that client is gone) */
static void send_text(unsigned gen, const sbuf *b) {
    if (b->oom) return;
    pthread_mutex_lock(&smu);
    if (client_fd >= 0 && client_gen == gen && send_frame_fd(client_fd, WS_TEXT, b->p, b->len))
        shutdown(client_fd, SHUT_RDWR); /* the network thread sees the hang-up and ends the session */
    pthread_mutex_unlock(&smu);
}

static void send_error(unsigned gen, const char *msg) {
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{\"type\":\"error\",\"message\":");
    sb_json_str(&b, msg, strlen(msg));
    sb_puts(&b, "}");
    send_text(gen, &b);
    sb_free(&b);
}

/* ---------------------------------------------------------------- models */
static int ends_with(const char *s, const char *suf) {
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && !strcmp(s + a - b, suf);
}

static void add_model(const char *dir, const char *name) {
    for (int i = 0; i < nmodels; i++)
        if (!strcmp(models[i].name, name)) return; /* first directory wins */
    if (nmodels >= MAX_MODELS || strlen(name) >= sizeof models[0].name) return;
    model_ent *e = &models[nmodels];
    memset(e, 0, sizeof *e);
    snprintf(e->name, sizeof e->name, "%s", name);
    if (dir) {
        if (snprintf(e->path, sizeof e->path, "%s/%s", dir, name) >= (int)sizeof e->path) return;
    } else snprintf(e->path, sizeof e->path, "%s", cfg.model_path);
    struct stat st;
    if (stat(e->path, &st) || !S_ISREG(st.st_mode)) return;
    e->bytes = (long long)st.st_size;
    nmodels++;
}

static void scan_dir(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    char *names[MAX_MODELS];
    int n = 0;
    struct dirent *de;
    while ((de = readdir(d)) && n < MAX_MODELS)
        if (de->d_name[0] != '.' && ends_with(de->d_name, ".tstt")) names[n++] = strdup(de->d_name);
    closedir(d);
    for (int i = 1; i < n; i++) /* sorted, for a stable list */
        for (int j = i; j > 0 && strcmp(names[j - 1], names[j]) > 0; j--) { char *t = names[j]; names[j] = names[j - 1]; names[j - 1] = t; }
    for (int i = 0; i < n; i++) { if (names[i]) add_model(dir, names[i]); free(names[i]); }
}

static int find_model(const char *name) {
    for (int i = 0; i < nmodels; i++)
        if (!strcmp(models[i].name, name)) return i;
    return -1;
}

/* Default (old demo page) = the Tiny int8 model if present; web default = the most accurate model present: a Cohere
 * Transcribe 2 model (installed with install.sh --multilingual; int8 before 4-bit), else the Accurate int8 model (same
 * rule as demo/server.py web_model), else the default. */
static void pick_defaults(void) {
    static const char *tiny[] = {"tiny.q8.tstt", "ctc_small.q8.tstt"};
    static const char *acc[] = {"accurate.q8.tstt", "pk110t.q8.tstt", "pk110.q8.tstt"};
    default_model = web_model = -1;
    for (size_t k = 0; k < sizeof tiny / sizeof *tiny && default_model < 0; k++) default_model = find_model(tiny[k]);
    if (default_model < 0 && nmodels) default_model = 0;
    web_model = find_model("cohere_nano.q8.tstt");
    for (int i = 0; i < nmodels && web_model < 0; i++)
        if (strstr(models[i].name, "cohere") && strstr(models[i].name, ".q8.")) web_model = i;
    for (int i = 0; i < nmodels && web_model < 0; i++)
        if (strstr(models[i].name, "cohere")) web_model = i;
    if (web_model < 0) web_model = find_model("accurate.q8.tstt");
    for (int i = 0; i < nmodels && web_model < 0; i++)
        if (strstr(models[i].name, "parakeet") && strstr(models[i].name, ".q8.")) web_model = i;
    for (size_t k = 1; k < sizeof acc / sizeof *acc && web_model < 0; k++) web_model = find_model(acc[k]);
    if (web_model < 0) web_model = default_model;
}

static int auto_threads(const model_ent *e) {
    if (cfg.threads > 0) return cfg.threads;
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    if (cores < 1) cores = 1;
    (void)e;
    /* 4 threads, leaving one core for the browser: on an M2, 4 threads decode a 20 s segment 2.6x (Accurate) / 2.3x
     * (Tiny) faster than 1; 6 or 8 add nothing (efficiency cores). See docs/WEB.md, "Local app: numbers". */
    long want = cores - 1 < 4 ? cores - 1 : 4;
    return want < 1 ? 1 : (int)want;
}

/* engine thread (or main, before the threads start) */
static tstt_model *get_model(int i) {
    model_ent *e = &models[i];
    if (!e->m) {
        double t = now();
        e->m = tstt_load(e->path);
        if (!e->m) return NULL;
        e->load_ms = (now() - t) * 1000;
        tstt_set_threads(e->m, auto_threads(e));
        snprintf(e->info, sizeof e->info, "%s threads=%d", tstt_info(e->m), tstt_get_threads(e->m));
    }
    return e->m;
}

/* engine thread: the language of a Cohere model for this request (other models ignore it). 0 = ok. */
static int set_lang(int mi, const char *lang) {
    return tstt_set_language(models[mi].m, lang && lang[0] ? lang : cfg.lang);
}

static char text_out[1 << 16];
static int decode(int mi, const float *a, long long n, double *ms) {
    double t = now();
    int r = n > TSTT_MAX_SAMPLES ? -1 : tstt_transcribe(models[mi].m, a, (int)n, text_out, sizeof text_out);
    *ms = (now() - t) * 1000;
    if (r < 0) text_out[0] = 0;
    return r;
}

static int blank(const char *s) {
    for (; *s; s++)
        if (*s != ' ' && *s != '\t' && *s != '\n' && *s != '\r') return 0;
    return 1;
}

/* ---------------------------------------------------------------- engine thread */
static volatile int quit_flag;

static void put_seg_fields(sbuf *b, int idx, double ms, long long n) {
    sb_printf(b, ",\"seg\":%d,\"text\":", idx);
    sb_json_str(b, text_out, strlen(text_out));
    sb_puts(b, ",\"decode_ms\":");
    sb_json_num(b, ms, 1);
    sb_puts(b, ",\"seg_sec\":");
    sb_json_num(b, (double)n / SEG_SR, 3);
}

typedef struct { unsigned gen; int model; double total_ms; int nsegs; } file_ctx;

static void file_seg_cb(void *ud, const float *audio, long long n, long long start, long long end, const char *reason) {
    (void)start;
    file_ctx *fc = (file_ctx *)ud;
    fc->nsegs++;
    pthread_mutex_lock(&mu);
    int alive = fc->gen == session_gen;
    pthread_mutex_unlock(&mu);
    if (!alive) return;
    double ms;
    decode(fc->model, audio, n, &ms);
    fc->total_ms += ms;
    if (blank(text_out)) return;
    pthread_mutex_lock(&mu);
    if (fc->gen != session_gen) { pthread_mutex_unlock(&mu); return; }
    n_final++;
    int idx = seg_index++;
    pthread_mutex_unlock(&mu);
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{\"type\":\"final\",\"source\":\"file\"");
    put_seg_fields(&b, idx, ms, n);
    sb_printf(&b, ",\"audio_end\":%lld,\"reason\":\"%s\"}", end, reason);
    send_text(fc->gen, &b);
    sb_free(&b);
}

static void run_file(job *j) {
    double t0 = now();
    if (!get_model(j->model)) { send_error(j->gen, "could not load the model"); return; }
    if (set_lang(j->model, j->lang)) { send_error(j->gen, "unsupported language"); return; }
    if (j->n > TSTT_MAX_SAMPLES) { send_error(j->gen, "file longer than 1 hour"); return; }
    file_ctx fc = {j->gen, j->model, 0, 0};
    if (seg_offline(&cfg.seg, j->audio, j->n, file_seg_cb, &fc)) { send_error(j->gen, "out of memory"); return; }
    double dur = (double)j->n / SEG_SR;
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{\"type\":\"file_done\",\"name\":");
    sb_json_str(&b, j->name, strlen(j->name));
    sb_puts(&b, ",\"audio_sec\":"); sb_json_num(&b, dur, 2);
    sb_printf(&b, ",\"segments\":%d,\"decode_ms\":", fc.nsegs); sb_json_num(&b, fc.total_ms, 1);
    sb_puts(&b, ",\"wall_ms\":"); sb_json_num(&b, (now() - t0) * 1000, 1);
    sb_puts(&b, ",\"rtf\":"); sb_json_num(&b, dur > 0 ? fc.total_ms / 1000 / dur : 0, 4);
    sb_puts(&b, "}");
    send_text(j->gen, &b);
    sb_free(&b);
}

static void *engine_thread(void *arg) {
    (void)arg;
    int live = 0, cur_model = -1;
    unsigned live_gen = 0;
    double last_t = 0;
    long last_version = -1;
    float *pbuf = NULL;
    long long pcap = 0;
    pthread_mutex_lock(&mu);
    while (!quit_flag) {
        if (live && live_gen != session_gen) live = 0; /* the client went away */
        job *j = q_pop();
        if (!j) {
            if (!live) { pthread_cond_wait(&cv, &mu); continue; }
            double wait = cfg.interval_ms / 1000 - (now() - last_t);
            if (wait > 0) {
                struct timespec ts;
                clock_gettime(CLOCK_REALTIME, &ts);
                double tt = ts.tv_sec + ts.tv_nsec * 1e-9 + wait;
                ts.tv_sec = (time_t)tt;
                ts.tv_nsec = (long)((tt - (double)ts.tv_sec) * 1e9);
                if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
                pthread_cond_timedwait(&cv, &mu, &ts);
                continue;
            }
            /* partial tick: only if there is speech, the audio changed, and no final is waiting */
            if (seg && seg_has_speech(seg) && seg_version(seg) != last_version && cur_model >= 0) {
                last_version = seg_version(seg);
                long long n, start;
                const float *cur = seg_current(seg, &n, &start);
                if (n > pcap) {
                    float *nb = (float *)realloc(pbuf, sizeof(float) * (size_t)n);
                    if (!nb) { last_t = now(); continue; }
                    pbuf = nb;
                    pcap = n;
                }
                if (n) memcpy(pbuf, cur, sizeof(float) * (size_t)n);
                unsigned gen = session_gen;
                pthread_mutex_unlock(&mu);
                last_t = now();
                double ms;
                decode(cur_model, pbuf, n, &ms);
                pthread_mutex_lock(&mu);
                if (!q_head && gen == session_gen) { /* a final queued meanwhile supersedes this partial */
                    int idx = seg_index;
                    pthread_mutex_unlock(&mu);
                    sbuf b;
                    sb_init(&b);
                    sb_puts(&b, "{\"type\":\"partial\"");
                    put_seg_fields(&b, idx, ms, n);
                    sb_printf(&b, ",\"audio_start\":%lld,\"audio_end\":%lld}", start, start + n);
                    send_text(gen, &b);
                    sb_free(&b);
                    pthread_mutex_lock(&mu);
                }
            } else last_t = now();
            continue;
        }
        if (j->gen != session_gen) { job_free(j); continue; } /* from a client that is gone */
        pthread_mutex_unlock(&mu);
        sbuf b;
        sb_init(&b);
        if (j->kind == J_LOAD) {
            tstt_model *m = get_model(j->model);
            int bad_lang = m && set_lang(j->model, j->lang);
            if (bad_lang) m = NULL;
            pthread_mutex_lock(&mu);
            if (j->gen == session_gen) {
                if (m) {
                    cur_model = j->model;
                    live = 1; live_gen = j->gen; last_t = 0; last_version = -1;
                    pthread_mutex_unlock(&mu);
                    model_ent *e = &models[j->model];
                    sb_puts(&b, "{\"type\":\"ready\",\"model\":");
                    sb_json_str(&b, e->name, strlen(e->name));
                    sb_puts(&b, ",\"info\":");
                    sb_json_str(&b, e->info, strlen(e->info));
                    sb_puts(&b, ",\"load_ms\":"); sb_json_num(&b, e->load_ms, 1);
                    const char *L = j->lang[0] ? j->lang : cfg.lang;
                    sb_puts(&b, ",\"lang\":"); sb_json_str(&b, L, strlen(L));
                    sb_puts(&b, "}");
                    send_text(j->gen, &b);
                } else {
                    /* like demo/server.py: recording stops, queued finals are dropped */
                    mode_live = 0;
                    cur_model = -1;
                    job **pp = &q_head;
                    q_tail = NULL;
                    while (*pp) {
                        if ((*pp)->kind == J_FINAL && (*pp)->gen == j->gen) { job *d = *pp; *pp = d->next; job_free(d); }
                        else { q_tail = *pp; pp = &(*pp)->next; }
                    }
                    pthread_mutex_unlock(&mu);
                    char msg[400];
                    if (bad_lang) snprintf(msg, sizeof msg, "unsupported language '%s'", j->lang[0] ? j->lang : cfg.lang);
                    else snprintf(msg, sizeof msg, "could not load %s (not a valid .tstt file?)", models[j->model].name);
                    send_error(j->gen, msg);
                }
            } else pthread_mutex_unlock(&mu);
        } else if (j->kind == J_FINAL) {
            if (cur_model >= 0) {
                double ms;
                decode(cur_model, j->audio, j->n, &ms);
                pthread_mutex_lock(&mu);
                int ok = j->gen == session_gen;
                int idx = seg_index;
                if (ok) { if (!blank(text_out)) n_final++; seg_index++; last_version = -1; }
                pthread_mutex_unlock(&mu);
                if (ok) {
                    sb_puts(&b, "{\"type\":\"final\"");
                    put_seg_fields(&b, idx, ms, j->n);
                    sb_printf(&b, ",\"audio_start\":%lld,\"audio_end\":%lld,\"reason\":\"%s\"}", j->start, j->end, j->reason);
                    send_text(j->gen, &b);
                }
            }
        } else if (j->kind == J_STOP) {
            pthread_mutex_lock(&mu);
            int segs = n_final;
            if (!j->idle) live = 0;
            pthread_mutex_unlock(&mu);
            sb_printf(&b, "{\"type\":\"stopped\",\"segments\":%d,\"audio_sec\":", segs);
            if (j->idle) sb_puts(&b, "0}");
            else {
                sb_json_num(&b, (double)j->total_samples / SEG_SR, 2);
                sb_puts(&b, ",\"peak_db\":"); sb_json_num(&b, j->peak_db, 1);
                sb_puts(&b, ",\"floor_db\":"); sb_json_num(&b, j->floor_db, 1);
                sb_puts(&b, "}");
            }
            send_text(j->gen, &b);
        } else if (j->kind == J_FILE) {
            run_file(j);
        }
        sb_free(&b);
        job_free(j);
        pthread_mutex_lock(&mu);
    }
    pthread_mutex_unlock(&mu);
    free(pbuf);
    return NULL;
}

/* ---------------------------------------------------------------- network thread: session */
static ws_reader rd;
static int ws_fd = -1;
static unsigned ws_gen;
static int pending_file = -1; /* model index after a "file" message, until its binary frame */
static char pending_name[256];
static char pending_lang[16];

static void final_cb(void *ud, const float *audio, long long n, long long start, long long end, const char *reason) {
    (void)ud;
    job *j = job_new(J_FINAL);
    if (!j) return;
    j->audio = (float *)malloc(sizeof(float) * (size_t)(n ? n : 1));
    if (!j->audio) { free(j); return; }
    if (n) memcpy(j->audio, audio, sizeof(float) * (size_t)n);
    j->n = n; j->start = start; j->end = end; j->reason = reason;
    j->model = -1;
    q_push(j);
}

static void sanitize(float *x, size_t n) {
    for (size_t i = 0; i < n; i++) {
        float v = x[i];
        if (!isfinite(v)) v = 0.0f; /* np.nan_to_num(nan=0, posinf=0, neginf=0) */
        x[i] = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
    }
}

static void send_hello(unsigned gen) {
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{\"type\":\"hello\",\"server\":\"tstt serve\",\"version\":\"" TSTT_VERSION "\",\"models\":[");
    for (int i = 0; i < nmodels; i++) {
        if (i) sb_puts(&b, ",");
        sb_json_str(&b, models[i].name, strlen(models[i].name));
    }
    sb_puts(&b, "],\"default\":");
    if (default_model >= 0) sb_json_str(&b, models[default_model].name, strlen(models[default_model].name)); else sb_puts(&b, "null");
    sb_puts(&b, ",\"web_default\":");
    if (web_model >= 0) sb_json_str(&b, models[web_model].name, strlen(models[web_model].name)); else sb_puts(&b, "null");
    sb_puts(&b, ",\"lang\":"); sb_json_str(&b, cfg.lang, strlen(cfg.lang));
    sb_puts(&b, ",\"config\":{\"interval_ms\":"); sb_json_num(&b, cfg.interval_ms, 3);
    sb_puts(&b, ",\"silence_ms\":"); sb_json_num(&b, cfg.seg.silence_ms, 3);
    sb_puts(&b, ",\"max_seg_s\":"); sb_json_num(&b, cfg.seg.max_seg_s, 3);
    sb_puts(&b, "}}");
    send_text(gen, &b);
    sb_free(&b);
}

static void on_text(const char *s, size_t n) {
    json_field f[4] = {{"type", 0, "", 0}, {"model", 0, "", 0}, {"name", 0, "", 0}, {"lang", 0, "", 0}};
    if (json_get_fields(s, n, f, 4)) { send_error(ws_gen, "bad JSON"); return; }
    char lang[16] = "";
    if (f[3].type == JF_STRING) {
        if (strlen(f[3].str) >= sizeof lang) { send_error(ws_gen, "unsupported language"); return; }
        snprintf(lang, sizeof lang, "%s", f[3].str);
    }
    const char *t = f[0].type == JF_STRING ? f[0].str : NULL;
    int is_start = t && !strcmp(t, "start"), is_file = t && !strcmp(t, "file");
    int mi = default_model;
    if (f[1].type == JF_STRING && f[1].str[0]) mi = find_model(f[1].str);
    else if (f[1].type == JF_OTHER) mi = -1; /* a number, object, ...: not a model name */
    if ((is_start || is_file) && mi < 0) {
        char msg[400];
        if (f[1].type == JF_STRING && f[1].str[0]) snprintf(msg, sizeof msg, "unknown model '%s'", f[1].str);
        else snprintf(msg, sizeof msg, "unknown model");
        send_error(ws_gen, msg);
        return;
    }
    if (is_start) {
        pthread_mutex_lock(&mu);
        if (!mode_live) {
            segmenter *ns = seg_new(&cfg.seg);
            job *j = ns ? job_new(J_LOAD) : NULL;
            if (j) {
                seg_free(seg);
                seg = ns;
                mode_live = 1;
                j->model = mi;
                memcpy(j->lang, lang, sizeof lang);
                q_push(j);
            } else seg_free(ns);
        }
        pthread_mutex_unlock(&mu);
    } else if (t && !strcmp(t, "stop")) {
        pthread_mutex_lock(&mu);
        job *j = job_new(J_STOP);
        if (j) {
            if (!mode_live) j->idle = 1;
            else {
                mode_live = 0;
                seg_flush(seg, final_cb, NULL);
                j->total_samples = seg_total_samples(seg);
                j->peak_db = seg_peak_db(seg);
                j->floor_db = seg_floor_db(seg);
            }
            q_push(j);
        }
        pthread_mutex_unlock(&mu);
    } else if (is_file) {
        pthread_mutex_lock(&mu);
        int live = mode_live;
        pthread_mutex_unlock(&mu);
        if (live) send_error(ws_gen, "stop recording before transcribing a file");
        else {
            pending_file = mi;
            const char *nm = f[2].type == JF_STRING ? f[2].str : "file", *sl = strrchr(nm, '/');
            snprintf(pending_name, sizeof pending_name, "%s", sl ? sl + 1 : nm);
            memcpy(pending_lang, lang, sizeof lang);
        }
    } else if (t && !strcmp(t, "reset")) {
        pthread_mutex_lock(&mu);
        n_final = 0;
        pthread_mutex_unlock(&mu);
    } else {
        char msg[400];
        if (t) snprintf(msg, sizeof msg, "unknown message type '%s'", t);
        else snprintf(msg, sizeof msg, "unknown message type");
        send_error(ws_gen, msg);
    }
}

static void on_binary(void) {
    if (rd.msg_len % 4) { send_error(ws_gen, "binary frames must be float32 samples (length a multiple of 4)"); return; }
    if (pending_file >= 0) {
        size_t len;
        uint8_t *buf = ws_take_message(&rd, &len);
        job *j;
        pthread_mutex_lock(&mu);
        j = job_new(J_FILE);
        if (j) {
            j->model = pending_file;
            j->audio = (float *)buf;
            j->n = (long long)(len / 4);
            snprintf(j->name, sizeof j->name, "%s", pending_name);
            memcpy(j->lang, pending_lang, sizeof j->lang);
            if (j->audio) sanitize(j->audio, (size_t)j->n);
            q_push(j);
        } else free(buf);
        pthread_mutex_unlock(&mu);
        pending_file = -1;
        return;
    }
    float *x = (float *)rd.msg; /* malloc'd, so aligned for float; little-endian hosts only (all release targets) */
    size_t n = rd.msg_len / 4;
    pthread_mutex_lock(&mu);
    if (mode_live && n) {
        sanitize(x, n);
        seg_feed(seg, x, (long long)n, final_cb, NULL);
    }
    pthread_mutex_unlock(&mu);
}

static void end_session(const char *why) {
    if (ws_fd < 0) return;
    pthread_mutex_lock(&mu);
    session_gen++;
    mode_live = 0;
    q_clear();
    seg_free(seg);
    seg = NULL;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
    shutdown(ws_fd, SHUT_RDWR); /* unblocks an engine-thread send in progress */
    pthread_mutex_lock(&smu);
    close(ws_fd);
    client_fd = -1;
    pthread_mutex_unlock(&smu);
    ws_fd = -1;
    pending_file = -1;
    ws_reader_free(&rd);
    logf_("client disconnected (%s)", why);
}

static void send_close(int fd, int code) {
    uint8_t p[2] = {(uint8_t)(code >> 8), (uint8_t)code};
    send_frame_fd(fd, WS_CLOSE, p, 2);
}

/* read from the session socket; returns -1 when the session ended */
static int session_read(void) {
    uint8_t buf[65536];
    ssize_t k = recv(ws_fd, buf, sizeof buf, 0);
    if (k == 0 || (k < 0 && errno != EINTR && errno != EAGAIN)) { end_session("connection closed"); return -1; }
    if (k < 0) return 0;
    size_t off = 0;
    while (off < (size_t)k || rd.in_payload) {
        ws_event ev;
        int st;
        size_t used = ws_feed(&rd, buf + off, (size_t)k - off, &ev, &st);
        off += used;
        if (st == 0) break;
        if (st != 1) {
            char why[64];
            snprintf(why, sizeof why, "protocol error, close code %d", st);
            pthread_mutex_lock(&smu);
            send_close(ws_fd, st);
            pthread_mutex_unlock(&smu);
            end_session(why);
            return -1;
        }
        if (ev.opcode == WS_TEXT) on_text((const char *)ev.data, ev.len);
        else if (ev.opcode == WS_BINARY) on_binary();
        else if (ev.opcode == WS_PING) {
            pthread_mutex_lock(&smu);
            send_frame_fd(ws_fd, WS_PONG, ev.data, ev.len);
            pthread_mutex_unlock(&smu);
        } else if (ev.opcode == WS_CLOSE) {
            pthread_mutex_lock(&smu);
            send_close(ws_fd, ev.close_code == 1005 ? 1000 : ev.close_code);
            pthread_mutex_unlock(&smu);
            end_session("client closed");
            return -1;
        }
    }
    return 0;
}

/* ---------------------------------------------------------------- network thread: HTTP */
typedef struct { int fd; char buf[HTTP_MAX_HEAD]; size_t len; double t0; } conn;
static conn conns[MAX_CONNS];

static void http_reply(int fd, const char *status, const char *ctype, const char *extra, const char *body) {
    char head[512];
    size_t bl = strlen(body);
    int k = snprintf(head, sizeof head,
                     "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n"
                     "X-Content-Type-Options: nosniff\r\n%sConnection: close\r\n\r\n",
                     status, ctype, bl, extra ? extra : "");
    if (k > 0 && send_all(fd, head, (size_t)k) == 0) send_all(fd, body, bl);
}

static int host_ok(const http_req *r) {
    if (!r->has_host) return 0;
    const char *h = r->host, *names[] = {"127.0.0.1", "localhost", "[::1]"};
    for (int i = 0; i < 3; i++) {
        size_t k = strlen(names[i]);
        if (!strncmp(h, names[i], k) && (h[k] == 0 || h[k] == ':')) {
            for (const char *p = h[k] ? h + k + 1 : h + k; *p; p++)
                if (*p < '0' || *p > '9') return 0;
            return 1;
        }
    }
    return 0;
}

static int origin_ok(const http_req *r) {
    if (!r->has_origin) return 1; /* not a browser (scripts, curl): allowed, like demo/server.py */
    for (int i = 0; i < cfg.norigins; i++)
        if (!strcmp(r->origin, cfg.origins[i])) return 1;
    return 0;
}

static void serve_page(int fd) {
    sbuf b;
    sb_init(&b);
    char url[128];
    if (cfg.port == 8765) snprintf(url, sizeof url, "%s", WEB_APP_URL);
    else snprintf(url, sizeof url, "%s?port=%d", WEB_APP_URL, cfg.port);
    sb_printf(&b, "<!doctype html><html lang=en><meta charset=utf-8><meta name=viewport content=\"width=device-width\">"
                  "<title>tstt local app</title><body style=\"font:16px/1.5 system-ui,sans-serif;max-width:36em;"
                  "margin:3em auto;padding:0 1em;background:#050608;color:#e8e8e8\"><h1 style=\"font-size:1.3em\">"
                  "tstt local app is running</h1><p>Open <a style=\"color:#b7ff5a\" href=\"%s\">%s</a> and pick "
                  "<b>Local app</b>. Speech is transcribed on this computer; audio never leaves it.</p>", url, url);
    if (web_model >= 0) {
        sb_puts(&b, "<p>Model: <code>");
        for (const char *p = models[web_model].name; *p; p++) /* names are file names: escape for HTML */
            if (*p == '<') sb_puts(&b, "&lt;"); else if (*p == '&') sb_puts(&b, "&amp;"); else sb_put(&b, p, 1);
        sb_puts(&b, "</code></p>");
    }
    sb_puts(&b, "<p style=\"color:#888\">tstt " TSTT_VERSION " &middot; listening on 127.0.0.1 only</p></body></html>\n");
    if (!b.oom) http_reply(fd, "200 OK", "text/html; charset=utf-8", NULL, b.p);
    sb_free(&b);
}

static void serve_health(int fd) {
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{\"ok\":true,\"server\":\"tstt serve\",\"version\":\"" TSTT_VERSION "\",\"web_default\":");
    if (web_model >= 0) sb_json_str(&b, models[web_model].name, strlen(models[web_model].name)); else sb_puts(&b, "null");
    pthread_mutex_lock(&smu);
    int busy = client_fd >= 0;
    pthread_mutex_unlock(&smu);
    sb_printf(&b, ",\"busy\":%s}\n", busy ? "true" : "false");
    if (!b.oom) http_reply(fd, "200 OK", "application/json", NULL, b.p);
    sb_free(&b);
}

/* A complete request head is in c->buf. Returns 1 if the connection became the WebSocket session. */
static int handle_request(conn *c, int rc, const http_req *r) {
    int fd = c->fd;
    if (rc == -2) { http_reply(fd, "431 Request Header Fields Too Large", "text/plain", NULL, "request too large\n"); return 0; }
    if (rc < 0) { http_reply(fd, "400 Bad Request", "text/plain", NULL, "bad request\n"); return 0; }
    if (!host_ok(r)) { http_reply(fd, "421 Misdirected Request", "text/plain", NULL, "this server only answers to 127.0.0.1 / localhost\n"); return 0; }
    if (strcmp(r->method, "GET")) { http_reply(fd, "405 Method Not Allowed", "text/plain", "Allow: GET\r\n", "method not allowed\n"); return 0; }
    if (!strcmp(r->path, "/")) { serve_page(fd); return 0; }
    if (!strcmp(r->path, "/health")) { serve_health(fd); return 0; }
    if (strcmp(r->path, "/ws")) { http_reply(fd, "404 Not Found", "text/plain", NULL, "not found\n"); return 0; }
    if (!origin_ok(r)) {
        logf_("refused a WebSocket from origin %s (not allowed; see --allow-origin)", r->origin);
        http_reply(fd, "403 Forbidden", "text/plain", NULL, "origin not allowed\n");
        return 0;
    }
    if (!r->has_upgrade || !http_has_token(r->upgrade, "websocket") || !http_has_token(r->connection, "upgrade") ||
        !r->has_key) {
        http_reply(fd, "400 Bad Request", "text/plain", NULL, "expected a WebSocket upgrade\n");
        return 0;
    }
    if (!r->has_version || strcmp(r->version, "13")) {
        http_reply(fd, "426 Upgrade Required", "text/plain", "Sec-WebSocket-Version: 13\r\n", "WebSocket version 13 only\n");
        return 0;
    }
    char accept[29];
    if (ws_accept_key(r->key, accept)) { http_reply(fd, "400 Bad Request", "text/plain", NULL, "bad Sec-WebSocket-Key\n"); return 0; }
    char resp[256];
    int k = snprintf(resp, sizeof resp, "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                        "Sec-WebSocket-Accept: %s\r\n\r\n", accept);
    if (send_all(fd, resp, (size_t)k)) return 0;
    /* The current client may have hung up a moment ago (a page reload) with data still in flight: read what it
     * sends for up to 0.5 s, and take the new client if the old one is gone by then. */
    for (double t_end = now() + 0.5; ws_fd >= 0 && now() < t_end;) {
        struct pollfd pf = {ws_fd, POLLIN, 0};
        int left = (int)((t_end - now()) * 1000) + 1;
        if (poll(&pf, 1, left < 50 ? left : 50) < 0 && errno != EINTR) break;
        if (pf.revents) session_read();
    }
    if (ws_fd >= 0) { /* one client at a time */
        static const char busy[] = "{\"type\":\"error\",\"message\":\"The tstt local app is already in use by another "
                                   "page or tab. Close it there, then try again.\"}";
        send_frame_fd(fd, WS_TEXT, busy, sizeof busy - 1);
        send_close(fd, 1013);
        logf_("refused a second client (one at a time)");
        return 0;
    }
    ws_fd = fd;
    ws_reader_init(&rd, MAX_TEXT_MSG, MAX_BINARY_MSG);
    pthread_mutex_lock(&mu);
    session_gen++;
    ws_gen = session_gen;
    n_final = 0;
    seg_index = 0;
    mode_live = 0;
    pthread_mutex_unlock(&mu);
    pthread_mutex_lock(&smu);
    client_fd = fd;
    client_gen = ws_gen;
    pthread_mutex_unlock(&smu);
    logf_("client connected (origin %s)", r->has_origin ? r->origin : "none");
    send_hello(ws_gen);
    /* bytes after the head (a client that sent a frame right away) */
    size_t head = (size_t)rc;
    if (c->len > head) {
        size_t off = head;
        while (off < c->len && ws_fd >= 0) {
            ws_event ev;
            int st;
            off += ws_feed(&rd, (const uint8_t *)c->buf + off, c->len - off, &ev, &st);
            if (st == 0) break;
            if (st != 1) { send_close(fd, st); end_session("protocol error"); break; }
            if (ev.opcode == WS_TEXT) on_text((const char *)ev.data, ev.len);
            else if (ev.opcode == WS_BINARY) on_binary();
            else if (ev.opcode == WS_CLOSE) { send_close(fd, 1000); end_session("client closed"); break; }
            else if (ev.opcode == WS_PING) send_frame_fd(fd, WS_PONG, ev.data, ev.len);
        }
    }
    return 1;
}

static void conn_read(conn *c) {
    ssize_t k = recv(c->fd, c->buf + c->len, sizeof c->buf - c->len, 0);
    if (k <= 0) {
        if (k < 0 && (errno == EINTR || errno == EAGAIN)) return;
        close(c->fd);
        c->fd = -1;
        return;
    }
    c->len += (size_t)k;
    http_req r;
    int rc = http_parse(c->buf, c->len, &r);
    if (rc == 0) return;
    int became_ws = handle_request(c, rc, &r);
    if (!became_ws) close(c->fd);
    c->fd = -1;
}

static void set_sock_opts(int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one); /* partials are small and latency-sensitive */
    struct timeval tv = {10, 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv); /* a client that stops reading cannot block us forever */
}

static void on_signal(int sig) { (void)sig; quit_flag = 1; }

/* ---------------------------------------------------------------- main */
static void usage(FILE *f) {
    fprintf(f,
            "usage: tstt serve [options]\n"
            "  Local app for the tstt web app (" WEB_APP_URL ", \"Local app\"): a WebSocket server on\n"
            "  127.0.0.1 only, speaking the protocol of demo/server.py.\n"
            "options:\n"
            "  --port N            port (default 8765; 0 = any free port)\n"
            "  --model FILE        serve this model only (default: every .tstt file in the model directories)\n"
            "  --models-dir DIR    look for models here (repeatable; default: the first of $TSTT_MODELS,\n"
            "                      <binary dir>/../models, ~/.tstt/models, ./models that has *.tstt files)\n"
            "  --allow-origin URL  also accept WebSocket connections from this page origin (repeatable)\n"
            "  --lang CODE         language of a Cohere Transcribe 2 model when the page sends none (default en;\n"
            "                      auto = detect, or ar de el es fr it ja ko nl pl pt vi zh)\n"
            "  -t, --threads N     engine threads (default: 4, at most the number of cores - 1)\n"
            "  --interval-ms X     partial re-decode period (default 250)\n"
            "  --silence-ms X      silence that ends an utterance (default 700)\n"
            "  --max-seg-s X       longest segment before a forced cut (default 20)\n"
            "  --no-preload        load the model on the first request instead of at startup\n"
            "  -q, --quiet         no log lines\n");
}

static int add_origin(const char *o) {
    if (cfg.norigins >= MAX_ORIGINS) return -1;
    size_t k = strlen(o);
    while (k > 0 && o[k - 1] == '/') k--;
    if (k == 0 || k >= sizeof cfg.origins[0]) return -1;
    memcpy(cfg.origins[cfg.norigins], o, k);
    cfg.origins[cfg.norigins++][k] = 0;
    return 0;
}

int tstt_serve_main(int argc, char **argv, const char *argv0) {
    memset(&cfg, 0, sizeof cfg);
    cfg.port = 8765;
    cfg.preload = 1;
    cfg.interval_ms = 250;
    cfg.lang = "en";
    seg_default_params(&cfg.seg);
    const char *extra_origins[MAX_ORIGINS];
    int nextra = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        char *end = NULL;
#define NEED_ARG if (!v) { fprintf(stderr, "tstt serve: %s needs a value\n", a); return 2; } i++
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(stdout); return 0; }
        else if (!strcmp(a, "--port")) {
            NEED_ARG;
            long p = strtol(v, &end, 10);
            if (*end || p < 0 || p > 65535) { fprintf(stderr, "tstt serve: bad port %s\n", v); return 2; }
            cfg.port = (int)p;
        } else if (!strcmp(a, "--model")) { NEED_ARG; cfg.model_path = v; }
        else if (!strcmp(a, "--lang")) { NEED_ARG; if (strlen(v) >= 16) { fprintf(stderr, "tstt serve: bad --lang %s\n", v); return 2; } cfg.lang = v; }
        else if (!strcmp(a, "--models-dir")) { NEED_ARG; if (cfg.ndirs < 12) cfg.dirs[cfg.ndirs++] = v; }
        else if (!strcmp(a, "--allow-origin")) { NEED_ARG; if (nextra < MAX_ORIGINS) extra_origins[nextra++] = v; }
        else if (!strcmp(a, "-t") || !strcmp(a, "--threads")) {
            NEED_ARG;
            long t = strtol(v, &end, 10);
            if (*end || t < 1 || t > 64) { fprintf(stderr, "tstt serve: bad thread count %s\n", v); return 2; }
            cfg.threads = (int)t;
        } else if (!strcmp(a, "--interval-ms") || !strcmp(a, "--silence-ms") || !strcmp(a, "--max-seg-s")) {
            NEED_ARG;
            double x = strtod(v, &end);
            if (*end || !(x > 0) || x > 1e6) { fprintf(stderr, "tstt serve: bad value %s for %s\n", v, a); return 2; }
            if (!strcmp(a, "--interval-ms")) cfg.interval_ms = x;
            else if (!strcmp(a, "--silence-ms")) cfg.seg.silence_ms = x;
            else {
                if (x > 600) { fprintf(stderr, "tstt serve: --max-seg-s at most 600\n"); return 2; }
                cfg.seg.max_seg_s = x;
            }
        } else if (!strcmp(a, "--no-preload")) cfg.preload = 0;
        else if (!strcmp(a, "-q") || !strcmp(a, "--quiet")) cfg.quiet = 1;
        else { fprintf(stderr, "tstt serve: unknown option %s\n", a); usage(stderr); return 2; }
#undef NEED_ARG
    }

    /* models */
    char dirbuf[4][1024];
    const char *searched[16];
    int nsearched = 0;
    if (cfg.model_path) {
        const char *sl = strrchr(cfg.model_path, '/');
        add_model(NULL, sl ? sl + 1 : cfg.model_path);
        if (!nmodels) { fprintf(stderr, "tstt serve: cannot read %s\n", cfg.model_path); return 1; }
    } else {
        /* --models-dir: every given directory. Otherwise the first of these that has models: $TSTT_MODELS,
         * <binary dir>/../models (~/.tstt/bin/tstt -> ~/.tstt/models; build/tstt -> models/ of a clone),
         * ~/.tstt/models, ./models */
        for (int i = 0; i < cfg.ndirs; i++) searched[nsearched++] = cfg.dirs[i];
        const char *env = getenv("TSTT_MODELS"), *home = getenv("HOME");
        if (!cfg.ndirs) {
            if (env && *env) searched[nsearched++] = env;
            const char *sl = argv0 ? strrchr(argv0, '/') : NULL;
            if (sl && (size_t)(sl - argv0) < sizeof dirbuf[1] - 12) {
                snprintf(dirbuf[1], sizeof dirbuf[1], "%.*s/../models", (int)(sl - argv0), argv0);
                searched[nsearched++] = dirbuf[1];
            }
            if (home && *home) { snprintf(dirbuf[0], sizeof dirbuf[0], "%s/.tstt/models", home); searched[nsearched++] = dirbuf[0]; }
            searched[nsearched++] = "models";
        }
        for (int i = 0; i < nsearched && (cfg.ndirs || !nmodels); i++) {
            scan_dir(searched[i]);
            if (nmodels && !models_from) models_from = searched[i];
        }
        if (!nmodels) {
            fprintf(stderr, "tstt serve: no models (*.tstt) found. Looked in:");
            for (int i = 0; i < nsearched; i++) fprintf(stderr, " %s", searched[i]);
            fprintf(stderr, "\nInstall one with the installer (see https://github.com/spelabs-ai/tstt#local-app), or pass "
                            "--model FILE.\n");
            return 1;
        }
    }
    pick_defaults();

    /* origins: this server's own pages, the web app, --allow-origin */
    char own[64];
    snprintf(own, sizeof own, "http://127.0.0.1:%d", cfg.port); add_origin(own);
    snprintf(own, sizeof own, "http://localhost:%d", cfg.port); add_origin(own);
    for (size_t i = 0; i < sizeof WEB_ORIGINS / sizeof *WEB_ORIGINS; i++) add_origin(WEB_ORIGINS[i]);
    for (int i = 0; i < nextra; i++)
        if (add_origin(extra_origins[i])) { fprintf(stderr, "tstt serve: bad --allow-origin %s\n", extra_origins[i]); return 2; }

    signal(SIGPIPE, SIG_IGN);
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) { perror("tstt serve: socket"); return 1; }
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)cfg.port);
    sa.sin_addr.s_addr = htonl(0x7f000001u); /* never beyond this machine */
    if (bind(lfd, (struct sockaddr *)&sa, sizeof sa) || listen(lfd, 16)) {
        fprintf(stderr, "tstt serve: cannot listen on 127.0.0.1:%d: %s%s\n", cfg.port, strerror(errno),
                errno == EADDRINUSE ? " (is tstt serve already running? Or use --port N and open the page with ?port=N)" : "");
        return 1;
    }
    socklen_t sl = sizeof sa;
    getsockname(lfd, (struct sockaddr *)&sa, &sl);
    cfg.port = ntohs(sa.sin_port);
    /* the own-origin entries were added with the requested port; fix them for --port 0 */
    snprintf(cfg.origins[0], sizeof cfg.origins[0], "http://127.0.0.1:%d", cfg.port);
    snprintf(cfg.origins[1], sizeof cfg.origins[1], "http://localhost:%d", cfg.port);

    if (cfg.preload && web_model >= 0) {
        if (!get_model(web_model)) { fprintf(stderr, "tstt serve: could not load %s\n", models[web_model].path); return 1; }
        if (set_lang(web_model, NULL)) { fprintf(stderr, "tstt serve: %s does not support --lang %s\n", models[web_model].name, cfg.lang); return 2; }
        logf_("loaded %s in %.0f ms (%s)", models[web_model].name, models[web_model].load_ms, models[web_model].info);
    }
    struct sigaction sact;
    memset(&sact, 0, sizeof sact);
    sact.sa_handler = on_signal;
    sigaction(SIGINT, &sact, NULL);
    sigaction(SIGTERM, &sact, NULL);

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 8u << 20); /* same as a main thread (musl's default is only 128 KiB) */
    int terr = pthread_create(&th, &attr, engine_thread, NULL);
    pthread_attr_destroy(&attr);
    if (terr) { fprintf(stderr, "tstt serve: cannot start a thread\n"); return 1; }
    printf("tstt %s: local app listening on http://127.0.0.1:%d (Ctrl-C to stop)\n", TSTT_VERSION, cfg.port);
    printf("model: %s", web_model >= 0 ? models[web_model].name : "?");
    if (nmodels > 1) printf(" (+%d more)", nmodels - 1);
    if (models_from) printf(" in %s", models_from);
    printf("\nOpen %s%s and pick \"Local app\". Audio stays on this computer.\n", WEB_APP_URL,
           cfg.port == 8765 ? "" : (snprintf(own, sizeof own, "?port=%d", cfg.port), own));
    fflush(stdout);

    for (int i = 0; i < MAX_CONNS; i++) conns[i].fd = -1;
    while (!quit_flag) {
        struct pollfd pf[MAX_CONNS + 2];
        int idx[MAX_CONNS + 2], np = 0;
        if (ws_fd >= 0) { pf[np].fd = ws_fd; pf[np].events = POLLIN; idx[np++] = -1; } /* before new connections */
        pf[np].fd = lfd; pf[np].events = POLLIN; idx[np++] = -2;
        for (int i = 0; i < MAX_CONNS; i++)
            if (conns[i].fd >= 0) { pf[np].fd = conns[i].fd; pf[np].events = POLLIN; idx[np++] = i; }
        int r = poll(pf, (nfds_t)np, 1000);
        if (r < 0) { if (errno == EINTR) continue; perror("tstt serve: poll"); break; }
        double t = now();
        for (int k = 0; k < np; k++) {
            if (!pf[k].revents) continue;
            if (idx[k] == -2) {
                int fd = accept(lfd, NULL, NULL);
                if (fd < 0) continue;
                int slot = -1;
                for (int i = 0; i < MAX_CONNS && slot < 0; i++) if (conns[i].fd < 0) slot = i;
                if (slot < 0) { close(fd); continue; } /* too many half-open connections */
                set_sock_opts(fd);
                conns[slot].fd = fd;
                conns[slot].len = 0;
                conns[slot].t0 = t;
            } else if (idx[k] == -1) {
                if (ws_fd >= 0) session_read();
            } else if (conns[idx[k]].fd >= 0) conn_read(&conns[idx[k]]);
        }
        for (int i = 0; i < MAX_CONNS; i++) /* slow or idle HTTP clients */
            if (conns[i].fd >= 0 && t - conns[i].t0 > HTTP_TIMEOUT_S) { close(conns[i].fd); conns[i].fd = -1; }
    }
    printf("\ntstt serve: stopped\n");
    end_session("server stopped");
    pthread_mutex_lock(&mu);
    quit_flag = 1;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
    pthread_join(th, NULL);
    for (int i = 0; i < nmodels; i++) if (models[i].m) tstt_free(models[i].m);
    close(lfd);
    return 0;
}
