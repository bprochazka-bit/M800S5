/*
 * writelog2.c - LD_PRELOAD write/read interceptor, uClibc-compatible
 *
 * Built WITHOUT libdl or libpthread to avoid glibc deps.
 * Uses __attribute__((constructor)) + direct PLT overriding.
 * All I/O uses raw Linux syscalls (swi #0) to avoid any libc calls
 * that could recurse back into our hooks.
 *
 * Compatible with uClibc, musl, glibc.
 */

#define _GNU_SOURCE
#include <stddef.h>
#include <sys/types.h>

/* ── raw syscalls (ARM EABI swi #0) ──────────────────────────── */
static __attribute__((noinline)) long
_sys3(long nr, long a, long b, long c) {
    register long r7 __asm__("r7") = nr;
    register long r0 __asm__("r0") = a;
    register long r1 __asm__("r1") = b;
    register long r2 __asm__("r2") = c;
    __asm__ __volatile__("swi #0"
        : "+r"(r0) : "r"(r1),"r"(r2),"r"(r7) : "memory");
    return r0;
}
static __attribute__((noinline)) long
_sys2(long nr, long a, long b) {
    register long r7 __asm__("r7") = nr;
    register long r0 __asm__("r0") = a;
    register long r1 __asm__("r1") = b;
    __asm__ __volatile__("swi #0"
        : "+r"(r0) : "r"(r1),"r"(r7) : "memory");
    return r0;
}

#define NR_read   3
#define NR_write  4
#define NR_open   5
#define NR_gettimeofday 78

#define O_WRONLY  1
#define O_CREAT   0100
#define O_APPEND  02000

static long  raw_write(int fd, const void *p, size_t n)
    { return _sys3(NR_write,(long)fd,(long)p,(long)n); }
static long  raw_read(int fd, void *p, size_t n)
    { return _sys3(NR_read,(long)fd,(long)p,(long)n); }
static long  raw_open(const char *p, int fl, int mo)
    { return _sys3(NR_open,(long)p,(long)fl,(long)mo); }

/* ── minimal libc substitutes ────────────────────────────────── */
static int my_strlen(const char *s){ int n=0; while(s[n])n++; return n; }
static int my_strcmp(const char *a,const char *b){
    while(*a&&*a==*b){a++;b++;} return (unsigned char)*a-(unsigned char)*b; }
static int my_strncmp(const char *a,const char *b,int n){
    while(n--&&*a&&*a==*b){a++;b++;} return n<0?0:(unsigned char)*a-(unsigned char)*b; }
static char *my_getenv(const char *key){
    extern char **environ;
    int kl=my_strlen(key);
    for(char **e=environ;*e;e++){
        if(my_strncmp(*e,key,kl)==0 && (*e)[kl]=='=')
            return *e+kl+1;
    }
    return (char*)0;
}
static int my_atoi(const char *s){
    int n=0; while(*s>='0'&&*s<='9')n=n*10+(*s++)-'0'; return n; }
static int my_isprint(int c){ return c>=32&&c<127; }

static void my_itoa_hex(unsigned char v, char *out){
    const char *h="0123456789abcdef";
    out[0]=h[v>>4]; out[1]=h[v&0xf]; out[2]=' ';
}

/* ── state ───────────────────────────────────────────────────── */
#define MAX_FDS 16
static int g_logfd   = -2;   /* -2 = not inited, -1 = failed */
static int g_fds[MAX_FDS];
static int g_nfds    = 0;
static int g_all     = 1;
static int g_do_read = 1;

/* ── init ────────────────────────────────────────────────────── */
static void init(void) __attribute__((constructor));
static void init(void) {
    if (g_logfd != -2) return;

    char *out = my_getenv("WRITELOG_OUT");
    if (!out) out = "/tmp/serial_log.txt";
    g_logfd = (int)raw_open(out, O_WRONLY|O_CREAT|O_APPEND, 0644);
    if (g_logfd < 0) g_logfd = -1;

    char *fds = my_getenv("WRITELOG_FDS");
    if (fds && my_strcmp(fds,"all")!=0) {
        g_all = 0;
        char *p = fds;
        while (*p && g_nfds < MAX_FDS) {
            g_fds[g_nfds++] = my_atoi(p);
            while (*p && *p != ',') p++;
            if (*p == ',') p++;
        }
    }

    char *rd = my_getenv("WRITELOG_READ");
    if (rd && my_strcmp(rd,"0")==0) g_do_read = 0;

    if (g_logfd >= 0) {
        const char hdr[] = "=== writelog2.so loaded ===\n";
        raw_write(g_logfd, hdr, sizeof(hdr)-1);
    }
}

static int watched(int fd) {
    if (g_all) return 1;
    for (int i=0;i<g_nfds;i++) if(g_fds[i]==fd) return 1;
    return 0;
}

/* ── logger ──────────────────────────────────────────────────── */
#define MAXDUMP 64
static void logit(const char *dir, int fd, const void *buf, long len) {
    if (g_logfd < 0 || len <= 0) return;

    char line[MAXDUMP*3 + MAXDUMP + 80];
    char *p = line;

    /* direction + fd + length */
    const char *d = dir; while(*d) *p++=*d++;
    *p++=' '; *p++='f'; *p++='d'; *p++='=';
    /* fd as decimal */
    char fdbuf[8]; int fi=7; fdbuf[fi]=0;
    int fv=fd; if(fv<0)fv=0;
    do{fdbuf[--fi]='0'+fv%10;fv/=10;}while(fv);
    const char *fp=fdbuf+fi; while(*fp)*p++=*fp++;
    *p++=' ';
    /* len */
    char lbuf[12]; int li=11; lbuf[li]=0;
    long lv=len; do{lbuf[--li]='0'+lv%10;lv/=10;}while(lv);
    const char *lp=lbuf+li; while(*lp)*p++=*lp++;
    const char *bs=" bytes: "; while(*bs)*p++=*bs++;

    /* hex dump */
    int n = (len>MAXDUMP)?MAXDUMP:(int)len;
    const unsigned char *b = (const unsigned char*)buf;
    for(int i=0;i<n;i++) { my_itoa_hex(b[i],p); p+=3; }
    if(len>MAXDUMP){*p++='.';}
    *p++='|';
    for(int i=0;i<n;i++) *p++=my_isprint(b[i])?b[i]:'.';
    *p++='\n';

    raw_write(g_logfd, line, (size_t)(p-line));
}

/* ── hooks ───────────────────────────────────────────────────── */

/* We override the weak symbols that uClibc/glibc export.
 * The real functions are called via syscall directly. */

ssize_t write(int fd, const void *buf, size_t count) {
    if (g_logfd == -2) init();
    /* call the real syscall */
    long ret = raw_write(fd, buf, count);
    if (watched(fd) && ret > 0)
        logit("W>>>", fd, buf, ret);
    return (ssize_t)ret;
}

ssize_t read(int fd, void *buf, size_t count) {
    if (g_logfd == -2) init();
    long ret = raw_read(fd, buf, count);
    if (g_do_read && watched(fd) && ret > 0)
        logit("R<<<", fd, buf, ret);
    return (ssize_t)ret;
}
