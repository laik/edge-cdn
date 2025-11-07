/* edge_proxy.c
 *
 * CDN Edge proxy with:
 *  - URL-based upstream (parse host[:port] from the absolute URL, supports http only)
 *  - Item-count + size-based LRU eviction (configurable)
 *  - Per-key in-progress de-duplication to avoid thundering-herd
 *  - 256 subdirs cache/<00..ff>/<sha1>.cache, tmp write + atomic rename
 *
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <ctype.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <openssl/sha.h>
#include <sys/stat.h>
#include <dirent.h>
#include <stdint.h>
#include <limits.h>
#include <inttypes.h>

#define BACKLOG 128
#define BUF_SIZE 16384
#define CACHE_DIR "./cache"
#define MAX_HEADER 8192
#define SHA1_HEX_LEN 40
#define HASH_TABLE_SIZE 131071 /* prime-ish */

/* ---------- Config defaults ---------- */
static size_t default_max_items = 50000;
static uint64_t default_max_bytes = (uint64_t)10 * 1024 * 1024 * 1024ULL; /* 10GB */

/* ---------- Utility parse size with suffix K/M/G ---------- */
static uint64_t parse_size_arg(const char *s) {
    if (!s) return 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 10);
    if (end == s) return 0;
    while (isspace((unsigned char)*end)) end++;
    if (*end == '\0') return v;
    if (end[1] == '\0') {
        switch (toupper((unsigned char)*end)) {
            case 'K': return v * 1024ULL;
            case 'M': return v * 1024ULL * 1024ULL;
            case 'G': return v * 1024ULL * 1024ULL * 1024ULL;
            default: return v;
        }
    }
    return v;
}

/* ---------- Simple hash table for cache entries ---------- */

typedef struct lru_node lru_node;

typedef struct cache_entry {
    char sha1[SHA1_HEX_LEN + 1]; /* key */
    lru_node *node;
    struct cache_entry *next;
} cache_entry;

static cache_entry *hash_table[HASH_TABLE_SIZE];
static pthread_mutex_t hash_lock = PTHREAD_MUTEX_INITIALIZER;

static unsigned long simple_hash(const char *s) {
    unsigned long h = 5381;
    for (const unsigned char *p = (const unsigned char*)s; *p; ++p)
        h = ((h << 5) + h) + *p;
    return h % HASH_TABLE_SIZE;
}

static cache_entry *hash_get_locked(const char *sha1) {
    unsigned long idx = simple_hash(sha1);
    cache_entry *e = hash_table[idx];
    while (e) {
        if (strcmp(e->sha1, sha1) == 0) return e;
        e = e->next;
    }
    return NULL;
}

static int hash_put_locked(const char *sha1, lru_node *node) {
    unsigned long idx = simple_hash(sha1);
    cache_entry *e = malloc(sizeof(cache_entry));
    if (!e) return -1;
    strcpy(e->sha1, sha1);
    e->node = node;
    e->next = hash_table[idx];
    hash_table[idx] = e;
    return 0;
}

static int hash_remove_locked(const char *sha1) {
    unsigned long idx = simple_hash(sha1);
    cache_entry *e = hash_table[idx];
    cache_entry *prev = NULL;
    while (e) {
        if (strcmp(e->sha1, sha1) == 0) {
            if (prev) prev->next = e->next;
            else hash_table[idx] = e->next;
            free(e);
            return 0;
        }
        prev = e;
        e = e->next;
    }
    return -1;
}

/* ---------- LRU doubly linked list, and size accounting ---------- */

struct lru_node {
    char sha1[SHA1_HEX_LEN + 1];
    lru_node *prev;
    lru_node *next;
    uint64_t filesize; /* cached file size in bytes */
};

static lru_node *lru_head = NULL;
static lru_node *lru_tail = NULL;
static size_t lru_count = 0;
static size_t lru_max_items;
static uint64_t lru_max_bytes;
static uint64_t total_cache_bytes = 0;

static pthread_mutex_t lru_lock = PTHREAD_MUTEX_INITIALIZER;

static void lru_move_to_head_locked(lru_node *n) {
    if (!n || lru_head == n) return;
    if (n->prev) n->prev->next = n->next;
    if (n->next) n->next->prev = n->prev;
    if (lru_tail == n) lru_tail = n->prev;
    n->prev = NULL;
    n->next = lru_head;
    if (lru_head) lru_head->prev = n;
    lru_head = n;
    if (!lru_tail) lru_tail = n;
}

static void lru_insert_head_locked(lru_node *n) {
    n->prev = NULL;
    n->next = lru_head;
    if (lru_head) lru_head->prev = n;
    lru_head = n;
    if (!lru_tail) lru_tail = n;
    lru_count++;
    total_cache_bytes += n->filesize;
}

static lru_node *lru_pop_tail_locked() {
    lru_node *t = lru_tail;
    if (!t) return NULL;
    if (t->prev) {
        lru_tail = t->prev;
        lru_tail->next = NULL;
    } else {
        lru_head = lru_tail = NULL;
    }
    t->prev = t->next = NULL;
    lru_count--;
    if (total_cache_bytes >= t->filesize) total_cache_bytes -= t->filesize;
    else total_cache_bytes = 0;
    return t;
}

/* Evict until under both limits. Caller must hold lru_lock and hash_lock */
static void evict_if_needed_locked() {
    while ((lru_count > lru_max_items) || (total_cache_bytes > lru_max_bytes)) {
        lru_node *victim = lru_pop_tail_locked();
        if (!victim) break;
        /* remove from hash */
        hash_remove_locked(victim->sha1);
        /* unlink file */
        char path[PATH_MAX];
        snprintf(path, sizeof path, CACHE_DIR"/%02x/%s.cache", (unsigned char)victim->sha1[0], victim->sha1);
        unlink(path);
        free(victim);
    }
}

/* ---------- In-progress (per-key) map to dedupe concurrent fetches ---------- */

typedef struct inprog {
    char sha1[SHA1_HEX_LEN + 1];
    int fetching; /* 1 if someone is fetching */
    int failed;   /* 1 if fetch failed */
    pthread_cond_t cond;
    struct inprog *next;
} inprog;

static inprog *inprog_table[HASH_TABLE_SIZE];
static pthread_mutex_t inprog_lock = PTHREAD_MUTEX_INITIALIZER;

static inprog *inprog_get_locked(const char *sha1) {
    unsigned long idx = simple_hash(sha1);
    inprog *p = inprog_table[idx];
    while (p) {
        if (strcmp(p->sha1, sha1) == 0) return p;
        p = p->next;
    }
    return NULL;
}

static inprog *inprog_create_locked(const char *sha1) {
    unsigned long idx = simple_hash(sha1);
    inprog *p = malloc(sizeof(inprog));
    if (!p) return NULL;
    strcpy(p->sha1, sha1);
    p->fetching = 1;
    p->failed = 0;
    pthread_cond_init(&p->cond, NULL);
    p->next = inprog_table[idx];
    inprog_table[idx] = p;
    return p;
}

static void inprog_remove_locked(const char *sha1) {
    unsigned long idx = simple_hash(sha1);
    inprog *p = inprog_table[idx];
    inprog *prev = NULL;
    while (p) {
        if (strcmp(p->sha1, sha1) == 0) {
            if (prev) prev->next = p->next;
            else inprog_table[idx] = p->next;
            pthread_cond_destroy(&p->cond);
            free(p);
            return;
        }
        prev = p; p = p->next;
    }
}

/* ---------- Utilities: ensure cache dirs, sha1, path ---------- */

static void ensure_cache_dir() {
    struct stat st;
    if (stat(CACHE_DIR, &st) == -1) {
        if (mkdir(CACHE_DIR, 0755) == -1) {
            perror("mkdir cache");
            exit(1);
        }
    }
    for (int i = 0; i < 256; ++i) {
        char subdir[PATH_MAX];
        snprintf(subdir, sizeof subdir, CACHE_DIR"/%02x", i);
        struct stat st2;
        if (stat(subdir, &st2) == -1) {
            if (mkdir(subdir, 0755) == -1) {
                perror("mkdir subdir");
                exit(1);
            }
        }
    }
}

static void url_to_sha1hex(const char *url, char *out_hex /*41 bytes*/) {
    unsigned char hash[SHA_DIGEST_LENGTH];
    SHA1((unsigned char*)url, strlen(url), hash);
    for (int i = 0; i < SHA_DIGEST_LENGTH; ++i)
        sprintf(out_hex + i*2, "%02x", hash[i]);
    out_hex[40] = '\0';
}

/* Build cache path from sha1 */
static void cache_path_from_sha1(const char *sha1, char *out_path, size_t out_len) {
    snprintf(out_path, out_len, CACHE_DIR"/%02x/%s.cache", (unsigned char)sha1[0], sha1);
}

/* read line from socket (up to \n). returns bytes read or -1 on error, 0 on EOF */
static ssize_t read_line(int fd, char *buf, size_t maxlen) {
    size_t n = 0;
    char c;
    ssize_t r;
    while (n + 1 < maxlen) {
        r = recv(fd, &c, 1, 0);
        if (r == 0) return (n > 0) ? (ssize_t)n : 0;
        if (r < 0) return -1;
        buf[n++] = c;
        if (c == '\n') break;
    }
    buf[n] = '\0';
    return n;
}

static ssize_t send_all(int fd, const void *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t r = send(fd, (char*)buf + sent, len - sent, 0);
        if (r <= 0) return -1;
        sent += r;
    }
    return sent;
}

/* connect to host:port (no TLS) */
static int connect_to_host(const char *host, const char *port) {
    struct addrinfo hints, *res, *rp;
    int sfd = -1;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0) return -1;
    for (rp = res; rp != NULL; rp = rp->ai_next) {
        sfd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (sfd == -1) continue;
        if (connect(sfd, rp->ai_addr, rp->ai_addrlen) == 0) break;
        close(sfd);
        sfd = -1;
    }
    freeaddrinfo(res);
    return sfd;
}

/* stream from src to dst and optionally write to cache_fd */
static int stream_copy_fd(int src_fd, int dst_fd, int cache_fd) {
    char buf[BUF_SIZE];
    ssize_t r;
    while ((r = recv(src_fd, buf, sizeof buf, 0)) > 0) {
        if (send_all(dst_fd, buf, r) != r) return -1;
        if (cache_fd != -1) {
            ssize_t w = write(cache_fd, buf, r);
            if (w != r) {
                close(cache_fd);
                cache_fd = -1;
            }
        }
    }
    if (r < 0) return -1;
    return 0;
}

/* ---------- URL parse: extract scheme, host, optional port, and path ---------- */
/* Very small parser for absolute-URI like: http://host[:port]/path...  */

typedef struct url_parts {
    char scheme[8]; /* "http" */
    char host[256];
    char port[8];
    char path[2048];
} url_parts;

static int parse_absolute_url(const char *url, url_parts *out) {
    memset(out, 0, sizeof *out);
    const char *p = strstr(url, "://");
    if (!p) return -1;
    size_t schemelen = p - url;
    if (schemelen >= sizeof out->scheme) return -1;
    memcpy(out->scheme, url, schemelen);
    out->scheme[schemelen] = '\0';
    const char *hoststart = p + 3;
    const char *pathstart = strchr(hoststart, '/');
    size_t hostlen = pathstart ? (size_t)(pathstart - hoststart) : strlen(hoststart);
    char hostport[512];
    if (hostlen >= sizeof hostport) return -1;
    memcpy(hostport, hoststart, hostlen);
    hostport[hostlen] = '\0';
    /* split host:port */
    char *colon = strchr(hostport, ':');
    if (colon) {
        *colon = '\0';
        strncpy(out->host, hostport, sizeof out->host - 1);
        strncpy(out->port, colon + 1, sizeof out->port - 1);
    } else {
        strncpy(out->host, hostport, sizeof out->host - 1);
        /* default port */
        if (strcmp(out->scheme, "http") == 0) strncpy(out->port, "80", sizeof out->port - 1);
        else if (strcmp(out->scheme, "https") == 0) strncpy(out->port, "443", sizeof out->port - 1);
        else return -1;
    }
    if (pathstart) {
        strncpy(out->path, pathstart, sizeof out->path - 1);
    } else {
        strncpy(out->path, "/", sizeof out->path - 1);
    }
    return 0;
}

/* ---------- Worker logic with in-progress dedupe and size-based eviction ---------- */

struct worker_arg {
    int client_fd;
};

static void *worker(void *arg) {
    struct worker_arg *wa = (struct worker_arg*)arg;
    int client = wa->client_fd;
    char line[MAX_HEADER];
    ssize_t n = read_line(client, line, sizeof line);
    if (n <= 0) { close(client); free(wa); return NULL; }

    char method[16], path[2048];
    if (sscanf(line, "%15s %2047s", method, path) != 2) {
        const char *bad = "HTTP/1.1 400 Bad Request\r\nContent-Length:11\r\n\r\nBad Request";
        send_all(client, bad, strlen(bad));
        close(client);
        free(wa);
        return NULL;
    }

    /* consume remaining headers */
    while ((n = read_line(client, line, sizeof line)) > 0) {
        if (strcmp(line, "\r\n") == 0 || strcmp(line, "\n") == 0) break;
    }

    if (strcasecmp(method, "GET") != 0) {
        const char *notimpl = "HTTP/1.1 501 Not Implemented\r\nContent-Length:19\r\n\r\nOnly GET is supported";
        send_all(client, notimpl, strlen(notimpl));
        close(client);
        free(wa);
        return NULL;
    }

    const char *url = path;
    if (!(strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0)) {
        const char *bad = "HTTP/1.1 400 Bad Request\r\nContent-Length:21\r\n\r\nExpected absolute URL";
        send_all(client, bad, strlen(bad));
        close(client);
        free(wa);
        return NULL;
    }

    /* parse url */
    url_parts up;
    if (parse_absolute_url(url, &up) != 0) {
        const char *bad = "HTTP/1.1 400 Bad Request\r\nContent-Length:16\r\n\r\nMalformed URL\r\n";
        send_all(client, bad, strlen(bad));
        close(client);
        free(wa);
        return NULL;
    }

    if (strcmp(up.scheme, "https") == 0) {
        /* TLS upstream not implemented in this demo */
        const char *notimpl = "HTTP/1.1 501 Not Implemented\r\nContent-Length:24\r\n\r\nHTTPS upstream not supported";
        send_all(client, notimpl, strlen(notimpl));
        close(client);
        free(wa);
        return NULL;
    }

    /* compute sha1 key from the entire absolute URL */
    char sha1hex[SHA1_HEX_LEN + 1];
    url_to_sha1hex(url, sha1hex);
    char cachepath[PATH_MAX];
    cache_path_from_sha1(sha1hex, cachepath, sizeof cachepath);

    /* Check cache hit */
    int hit = 0;
    pthread_mutex_lock(&lru_lock);
    pthread_mutex_lock(&hash_lock);
    cache_entry *e = hash_get_locked(sha1hex);
    if (e) {
        struct stat st;
        if (stat(cachepath, &st) == 0) {
            /* move to head */
            lru_move_to_head_locked(e->node);
            hit = 1;
        } else {
            /* file missing -> remove mapping */
            hash_remove_locked(sha1hex);
        }
    }
    pthread_mutex_unlock(&hash_lock);
    pthread_mutex_unlock(&lru_lock);

    if (hit) {
        int cfd = open(cachepath, O_RDONLY);
        if (cfd != -1) {
            char buf[BUF_SIZE];
            ssize_t r;
            while ((r = read(cfd, buf, sizeof buf)) > 0) {
                if (send_all(client, buf, r) != r) break;
            }
            close(cfd);
            close(client);
            free(wa);
            return NULL;
        }
        /* fallthrough to miss if open failed */
    }

    /* Miss: check in-progress map to dedupe. */
    inprog *ip = NULL;
    pthread_mutex_lock(&inprog_lock);
    ip = inprog_get_locked(sha1hex);
    if (ip) {
        /* someone else is fetching: wait on cond until done */
        while (ip->fetching) {
            pthread_cond_wait(&ip->cond, &inprog_lock);
        }
        /* finished: check if fetch succeeded by checking cache file */
        int served = 0;
        char cp[PATH_MAX];
        cache_path_from_sha1(sha1hex, cp, sizeof cp);
        struct stat st;
        if (stat(cp, &st) == 0) {
            /* serve from cache */
            pthread_mutex_unlock(&inprog_lock);
            int cfd = open(cp, O_RDONLY);
            if (cfd != -1) {
                char buf[BUF_SIZE];
                ssize_t r;
                while ((r = read(cfd, buf, sizeof buf)) > 0) {
                    if (send_all(client, buf, r) != r) break;
                }
                close(cfd);
            }
            close(client);
            free(wa);
            return NULL;
        } else {
            /* fetch failed or file missing */
            if (ip->failed) {
                pthread_mutex_unlock(&inprog_lock);
                const char *err = "HTTP/1.1 502 Bad Gateway\r\nContent-Length:11\r\n\r\nBad Gateway";
                send_all(client, err, strlen(err));
                close(client);
                free(wa);
                return NULL;
            }
            /* otherwise, try to fetch ourselves (rare) */
        }
    } else {
        /* create a new inprog entry and mark as fetching */
        ip = inprog_create_locked(sha1hex);
        if (!ip) {
            pthread_mutex_unlock(&inprog_lock);
            const char *err = "HTTP/1.1 500 Internal Server Error\r\nContent-Length:21\r\n\r\nServer internal error";
            send_all(client, err, strlen(err));
            close(client);
            free(wa);
            return NULL;
        }
        /* hold the inprog_lock while we will release and fetch */
        pthread_mutex_unlock(&inprog_lock);
    }

    /* Only the thread which created the inprog entry should reach here with ip->fetching==1.
       Others would have waited and returned above. */

    /* Connect to upstream host:port */
    int upfd = connect_to_host(up.host, up.port);
    if (upfd == -1) {
        /* mark inprog as failed and wake waiters */
        pthread_mutex_lock(&inprog_lock);
        ip->fetching = 0;
        ip->failed = 1;
        pthread_cond_broadcast(&ip->cond);
        /* remove inprog entry */
        inprog_remove_locked(sha1hex);
        pthread_mutex_unlock(&inprog_lock);

        const char *err = "HTTP/1.1 502 Bad Gateway\r\nContent-Length:11\r\n\r\nBad Gateway";
        send_all(client, err, strlen(err));
        close(client);
        free(wa);
        return NULL;
    }

    /* Build request to upstream */
    char req[4096];
    snprintf(req, sizeof req, "GET %s HTTP/1.0\r\nHost: %s\r\nConnection: close\r\n\r\n", up.path, up.host);
    if (send_all(upfd, req, strlen(req)) == -1) {
        close(upfd);
        pthread_mutex_lock(&inprog_lock);
        ip->fetching = 0;
        ip->failed = 1;
        pthread_cond_broadcast(&ip->cond);
        inprog_remove_locked(sha1hex);
        pthread_mutex_unlock(&inprog_lock);

        const char *err = "HTTP/1.1 502 Bad Gateway\r\nContent-Length:11\r\n\r\nBad Gateway";
        send_all(client, err, strlen(err));
        close(client);
        free(wa);
        return NULL;
    }

    /* open tmp file to write cache while streaming */
    char tmppath[PATH_MAX];
    cache_path_from_sha1(sha1hex, tmppath, sizeof tmppath);
    strncat(tmppath, ".tmp", sizeof tmppath - strlen(tmppath) - 1);
    int cachefd = open(tmppath, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (cachefd == -1) {
        /* continue without caching if cannot open tmp; but still stream to client */
        cachefd = -1;
    }

    /* stream upstream -> client, write to tmp */
    char buf[BUF_SIZE];
    ssize_t r;
    int stream_ok = 1;
    while ((r = recv(upfd, buf, sizeof buf, 0)) > 0) {
        if (send_all(client, buf, r) != r) { stream_ok = 0; break; }
        if (cachefd != -1) {
            ssize_t w = write(cachefd, buf, r);
            if (w != r) {
                close(cachefd);
                cachefd = -1;
            }
        }
    }
    if (r < 0) stream_ok = 0;
    if (cachefd != -1) close(cachefd);
    close(upfd);

    if (!stream_ok) {
        /* mark inprog failed */
        pthread_mutex_lock(&inprog_lock);
        ip->fetching = 0;
        ip->failed = 1;
        pthread_cond_broadcast(&ip->cond);
        inprog_remove_locked(sha1hex);
        pthread_mutex_unlock(&inprog_lock);

        /* remove tmp if exists */
        unlink(tmppath);
        close(client);
        free(wa);
        return NULL;
    }

    /* At this point stream was successful; if tmp exists -> rename to final and insert into LRU */
    struct stat sttmp;
    if (stat(tmppath, &sttmp) == 0) {
        char finalpath[PATH_MAX];
        cache_path_from_sha1(sha1hex, finalpath, sizeof finalpath);
        if (rename(tmppath, finalpath) == 0) {
            /* insert into LRU & hash under locks */
            lru_node *n = malloc(sizeof(lru_node));
            if (n) {
                strcpy(n->sha1, sha1hex);
                n->prev = n->next = NULL;
                n->filesize = (uint64_t)sttmp.st_size;
                pthread_mutex_lock(&lru_lock);
                pthread_mutex_lock(&hash_lock);
                if (hash_put_locked(sha1hex, n) == 0) {
                    lru_insert_head_locked(n);
                    evict_if_needed_locked(); /* may remove victims */
                } else {
                    /* hash put failed -> free node */
                    free(n);
                }
                pthread_mutex_unlock(&hash_lock);
                pthread_mutex_unlock(&lru_lock);
            }
        } else {
            /* rename failed: remove tmp */
            unlink(tmppath);
        }
    }

    /* mark inprog done and wake waiters */
    pthread_mutex_lock(&inprog_lock);
    ip->fetching = 0;
    ip->failed = 0;
    pthread_cond_broadcast(&ip->cond);
    inprog_remove_locked(sha1hex);
    pthread_mutex_unlock(&inprog_lock);

    close(client);
    free(wa);
    return NULL;
}

/* ---------- Listen/accept ---------- */

static int create_and_bind(const char *addr, const char *port) {
    struct addrinfo hints, *res, *rp;
    int sfd = -1, yes = 1;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    if (getaddrinfo(addr, port, &hints, &res) != 0) return -1;
    for (rp = res; rp; rp = rp->ai_next) {
        sfd = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (sfd == -1) continue;
        setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
        if (bind(sfd, rp->ai_addr, rp->ai_addrlen) == 0) break;
        close(sfd);
        sfd = -1;
    }
    freeaddrinfo(res);
    return sfd;
}

/* ---------- main ---------- */

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s listen_addr listen_port [--max-items N] [--max-bytes SIZE]\n", argv[0]);
        return 1;
    }
    const char *listen_addr = argv[1];
    const char *listen_port = argv[2];

    /* defaults */
    lru_max_items = default_max_items;
    lru_max_bytes = default_max_bytes;

    /* parse optional args */
    for (int i = 3; i < argc; ++i) {
        if (strcmp(argv[i], "--max-items") == 0 && i + 1 < argc) {
            long v = strtol(argv[i+1], NULL, 10);
            if (v > 0) lru_max_items = (size_t)v;
            i++;
        } else if (strcmp(argv[i], "--max-bytes") == 0 && i + 1 < argc) {
            uint64_t v = parse_size_arg(argv[i+1]);
            if (v > 0) lru_max_bytes = v;
            i++;
        } else {
            fprintf(stderr, "Unknown arg: %s\n", argv[i]);
        }
    }

    printf("Starting edge_proxy listening %s:%s, max-items=%zu, max-bytes=%" PRIu64 "\n",
           listen_addr, listen_port, lru_max_items, lru_max_bytes);

    ensure_cache_dir();

    int sfd = create_and_bind(listen_addr, listen_port);
    if (sfd == -1) { perror("bind"); return 1; }
    if (listen(sfd, BACKLOG) == -1) { perror("listen"); return 1; }

    while (1) {
        struct sockaddr_storage cli_addr;
        socklen_t cli_len = sizeof cli_addr;
        int c = accept(sfd, (struct sockaddr*)&cli_addr, &cli_len);
        if (c == -1) { perror("accept"); continue; }

        struct worker_arg *wa = malloc(sizeof *wa);
        if (!wa) { close(c); continue; }
        wa->client_fd = c;

        pthread_t tid;
        pthread_create(&tid, NULL, worker, wa);
        pthread_detach(tid);
    }

    close(sfd);
    return 0;
}