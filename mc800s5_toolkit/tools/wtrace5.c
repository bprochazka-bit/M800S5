/*
 * wtrace5.c — multi-thread ptrace tracer
 * Attaches to ALL threads of a process simultaneously.
 * Uses PTRACE_O_TRACECLONE to catch any new threads spawned after attach.
 * Traces read(), write(), ioctl() across all threads.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/ptrace.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/user.h>
#include <sys/uio.h>

#ifndef PTRACE_SEIZE
#define PTRACE_SEIZE        0x4206
#endif
#ifndef PTRACE_INTERRUPT
#define PTRACE_INTERRUPT    0x4207
#endif
#ifndef PTRACE_O_TRACECLONE
#define PTRACE_O_TRACECLONE 0x00000008
#endif
#ifndef PTRACE_EVENT_CLONE
#define PTRACE_EVENT_CLONE  3
#endif

#define ARM_NR_READ   3
#define ARM_NR_WRITE  4
#define ARM_NR_IOCTL  54

#define MAX_FDS    16
#define MAX_TIDS   128
#define DUMP_MAX   64

static int      wfds[MAX_FDS], nfds = 0;
static pid_t    tids[MAX_TIDS];
static int      ntids = 0;
static volatile int running = 1;
static void sighdl(int s) { running = 0; (void)s; }

/* per-thread syscall state */
static struct { pid_t tid; int in_sc; long nr; unsigned long a0,a1,a2; }
    state[MAX_TIDS];

static int state_idx(pid_t tid) {
    for (int i = 0; i < ntids; i++) if (state[i].tid == tid) return i;
    /* new thread — add it */
    if (ntids < MAX_TIDS) {
        state[ntids].tid = tid;
        state[ntids].in_sc = 0;
        return ntids++;
    }
    return -1;
}

static void fix_scope(void) {
    int fd = open("/proc/sys/kernel/yama/ptrace_scope", O_WRONLY);
    if (fd >= 0) { write(fd,"0\n",2); close(fd); }
}

static int watched(int fd) {
    if (!nfds) return 1;
    for (int i=0;i<nfds;i++) if (wfds[i]==fd) return 1;
    return 0;
}

static ssize_t read_tracee(pid_t tid, unsigned long addr, void *buf, size_t len) {
    struct iovec local  = {buf, len};
    struct iovec remote = {(void*)addr, len};
    ssize_t n = process_vm_readv(tid, &local, 1, &remote, 1, 0);
    if (n >= 0) return n;
    size_t done=0; unsigned char *p=buf;
    while (done<len) {
        errno=0;
        long w=ptrace(PTRACE_PEEKDATA,tid,(void*)(addr+done),NULL);
        if (errno) break;
        size_t c=len-done; if(c>4)c=4;
        memcpy(p+done,&w,c); done+=c;
    }
    return (ssize_t)done;
}

static void hexdump(const unsigned char *b, size_t n) {
    for (size_t i=0;i<n;i++){printf("%02x ",b[i]);if(i==7)printf(" ");}
    for (size_t i=n;i<DUMP_MAX;i++) printf("   ");
    printf("| ");
    for (size_t i=0;i<n;i++) putchar(isprint(b[i])?b[i]:'.');
}

/* Attach to one thread, return 0 on success */
static int attach_thread(pid_t tid) {
    if (ptrace(PTRACE_SEIZE, tid, NULL,
               (void*)(long)(PTRACE_O_TRACESYSGOOD|PTRACE_O_TRACECLONE)) < 0) {
        if (ptrace(PTRACE_ATTACH, tid, NULL, NULL) < 0) return -1;
    } else {
        ptrace(PTRACE_INTERRUPT, tid, NULL, NULL);
    }
    int status;
    waitpid(tid, &status, 0);
    ptrace(PTRACE_SETOPTIONS, tid, NULL,
           (void*)(long)(PTRACE_O_TRACESYSGOOD|PTRACE_O_TRACECLONE));
    ptrace(PTRACE_SYSCALL, tid, NULL, NULL);
    tids[ntids] = tid;
    state[ntids].tid = tid;
    state[ntids].in_sc = 0;
    ntids++;
    return 0;
}

/* Read all thread IDs from /proc/<pid>/task/ */
static int get_threads(pid_t pid) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/task", pid);
    DIR *d = opendir(path);
    if (!d) { perror(path); return -1; }
    struct dirent *e;
    int count = 0;
    while ((e = readdir(d)) != NULL && ntids < MAX_TIDS) {
        if (e->d_name[0] == '.') continue;
        pid_t tid = (pid_t)atoi(e->d_name);
        if (tid <= 0) continue;
        if (attach_thread(tid) == 0) {
            fprintf(stderr, "  attached tid %d\n", tid);
            count++;
        }
    }
    closedir(d);
    return count;
}

static void usage(const char *p) {
    fprintf(stderr,
        "Usage: %s <pid> [fd...]\n"
        "Attaches to ALL threads of <pid> and traces read/write/ioctl.\n"
        "Example: %s $(pidof media_server) 23\n", p, p);
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(argv[0]); return 1; }
    pid_t pid = (pid_t)atoi(argv[1]);
    for (int i=2; i<argc && nfds<MAX_FDS; i++)
        wfds[nfds++] = atoi(argv[i]);

    fix_scope();
    signal(SIGINT,  sighdl);
    signal(SIGTERM, sighdl);

    fprintf(stderr, "Attaching to all threads of pid %d...\n", pid);
    int n = get_threads(pid);
    if (n <= 0) { fprintf(stderr, "No threads attached\n"); return 1; }
    fprintf(stderr, "Attached to %d thread(s)\n", n);

    printf("wtrace5: pid=%d threads=%d", pid, n);
    if (nfds) { printf(" fd filter:"); for(int i=0;i<nfds;i++) printf(" %d",wfds[i]); }
    else printf(" all fds");
    printf("\nCtrl-C to detach.\n\n");
    fflush(stdout);

    while (running) {
        int status;
        pid_t tid = waitpid(-1, &status, 0);
        if (tid < 0) { if (errno==EINTR) continue; break; }

        if (WIFEXITED(status) || WIFSIGNALED(status)) {
            fprintf(stderr, "Thread %d exited\n", tid);
            continue;
        }
        if (!WIFSTOPPED(status)) {
            ptrace(PTRACE_SYSCALL, tid, NULL, NULL); continue;
        }

        int sig = WSTOPSIG(status);

        /* clone event — new thread created */
        if (status >> 8 == (SIGTRAP | (PTRACE_EVENT_CLONE << 8))) {
            unsigned long new_tid = 0;
            ptrace(PTRACE_GETEVENTMSG, tid, NULL, &new_tid);
            if (ntids < MAX_TIDS) {
                state[ntids].tid = (pid_t)new_tid;
                state[ntids].in_sc = 0;
                tids[ntids] = (pid_t)new_tid;
                ntids++;
                /* wait for the new thread to stop, then set options */
                waitpid((pid_t)new_tid, &status, 0);
                ptrace(PTRACE_SETOPTIONS, (pid_t)new_tid, NULL,
                       (void*)(long)(PTRACE_O_TRACESYSGOOD|PTRACE_O_TRACECLONE));
                ptrace(PTRACE_SYSCALL, (pid_t)new_tid, NULL, NULL);
                fprintf(stderr, "  new thread %lu\n", new_tid);
            }
            ptrace(PTRACE_SYSCALL, tid, NULL, NULL);
            continue;
        }

        if (sig == (SIGTRAP | 0x80)) {
            struct user_regs regs;
            if (ptrace(PTRACE_GETREGS, tid, NULL, &regs) < 0) {
                ptrace(PTRACE_SYSCALL, tid, NULL, NULL); continue;
            }
            long nr = (long)regs.uregs[7];
            int idx = state_idx(tid);
            if (idx < 0) { ptrace(PTRACE_SYSCALL, tid, NULL, NULL); continue; }

            if (!state[idx].in_sc) {
                state[idx].in_sc = 1;
                state[idx].nr = nr;
                state[idx].a0 = regs.uregs[0];
                state[idx].a1 = regs.uregs[1];
                state[idx].a2 = regs.uregs[2];
            } else {
                state[idx].in_sc = 0;
                long ret = (long)regs.uregs[0];
                long snr = state[idx].nr;
                unsigned long a0=state[idx].a0, a1=state[idx].a1, a2=state[idx].a2;

                if (snr == ARM_NR_READ || snr == ARM_NR_WRITE) {
                    if (watched((int)a0) && ret > 0) {
                        size_t n2=(size_t)ret; if(n2>DUMP_MAX)n2=DUMP_MAX;
                        unsigned char buf[DUMP_MAX]; memset(buf,0,sizeof(buf));
                        read_tracee(tid, a1, buf, n2);
                        const char *nm=(snr==ARM_NR_WRITE)?"W>>>":"R<<<";
                        printf("[%5d] %s fd=%-3lu %3ld bytes: ",tid,nm,a0,ret);
                        hexdump(buf,n2);
                        if((size_t)ret>DUMP_MAX)printf("  [+%zu more]",(size_t)ret-DUMP_MAX);
                        printf("\n"); fflush(stdout);
                    }
                } else if (snr == ARM_NR_IOCTL) {
                    if (watched((int)a0)) {
                        printf("[%5d] IOCTL fd=%-3lu req=0x%08lx arg=0x%08lx ret=%ld\n",
                               tid, a0, a1, a2, ret);
                        fflush(stdout);
                    }
                }
            }
            ptrace(PTRACE_SYSCALL, tid, NULL, NULL);
        } else {
            ptrace(PTRACE_SYSCALL, tid, NULL, (void*)(long)sig);
        }
    }

    fprintf(stderr, "\nDetaching all threads...\n");
    for (int i=0; i<ntids; i++)
        ptrace(PTRACE_DETACH, tids[i], NULL, NULL);
    return 0;
}
