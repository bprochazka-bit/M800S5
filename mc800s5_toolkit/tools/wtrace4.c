/*
 * wtrace4.c - syscall tracer: read, write, AND ioctl
 * ARM EABI syscall numbers:
 *   read   = 3
 *   write  = 4
 *   ioctl  = 54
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
#include <sys/ptrace.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/user.h>
#include <sys/uio.h>

#ifndef PTRACE_SEIZE
#define PTRACE_SEIZE     0x4206
#endif
#ifndef PTRACE_INTERRUPT
#define PTRACE_INTERRUPT 0x4207
#endif

#define ARM_NR_READ    3
#define ARM_NR_WRITE   4
#define ARM_NR_IOCTL   54

#define MAX_FDS   16
#define DUMP_MAX  64

static int wfds[MAX_FDS], nfds = 0;
static volatile int running = 1;
static void sighdl(int s) { running = 0; (void)s; }

static void fix_scope(void) {
    int fd = open("/proc/sys/kernel/yama/ptrace_scope", O_WRONLY);
    if (fd >= 0) { write(fd, "0\n", 2); close(fd); }
}

static ssize_t read_tracee(pid_t pid, unsigned long addr, void *buf, size_t len) {
    struct iovec local  = { buf, len };
    struct iovec remote = { (void*)addr, len };
    ssize_t n = process_vm_readv(pid, &local, 1, &remote, 1, 0);
    if (n >= 0) return n;
    size_t done = 0; unsigned char *p = buf;
    while (done < len) {
        errno = 0;
        long w = ptrace(PTRACE_PEEKDATA, pid, (void*)(addr+done), NULL);
        if (errno) break;
        size_t c = len-done; if (c>4) c=4;
        memcpy(p+done, &w, c); done += c;
    }
    return (ssize_t)done;
}

static void hexdump(const unsigned char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        printf("%02x ", b[i]);
        if (i == 7) printf(" ");
    }
    for (size_t i = n; i < DUMP_MAX; i++) printf("   ");
    printf("| ");
    for (size_t i = 0; i < n; i++) putchar(isprint(b[i]) ? b[i] : '.');
}

static int watched(int fd) {
    if (!nfds) return 1;
    for (int i = 0; i < nfds; i++) if (wfds[i] == fd) return 1;
    return 0;
}

static void usage(const char *p) {
    fprintf(stderr,
        "Usage: %s <pid> [fd...]\n"
        "Traces read(), write(), and ioctl() syscalls.\n"
        "No fd filter = trace all fds.\n"
        "Example: %s $(pidof media_server) 7 8 23 24\n", p, p);
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(argv[0]); return 1; }
    pid_t pid = (pid_t)atoi(argv[1]);
    for (int i = 2; i < argc && nfds < MAX_FDS; i++)
        wfds[nfds++] = atoi(argv[i]);

    fix_scope();
    signal(SIGINT, sighdl); signal(SIGTERM, sighdl);

    if (ptrace(PTRACE_SEIZE, pid, NULL, (void*)PTRACE_O_TRACESYSGOOD) < 0) {
        if (ptrace(PTRACE_ATTACH, pid, NULL, NULL) < 0) {
            perror("ptrace attach"); return 1;
        }
    } else {
        ptrace(PTRACE_INTERRUPT, pid, NULL, NULL);
    }

    int status;
    waitpid(pid, &status, 0);
    ptrace(PTRACE_SETOPTIONS, pid, NULL, (void*)(long)PTRACE_O_TRACESYSGOOD);

    printf("wtrace4: attached pid %d", pid);
    if (nfds) { printf(", fd filter:"); for (int i=0;i<nfds;i++) printf(" %d",wfds[i]); }
    else printf(", all fds");
    printf("\ntracing: read write ioctl\nCtrl-C to detach.\n\n");
    fflush(stdout);

    ptrace(PTRACE_SYSCALL, pid, NULL, NULL);

    int in_sc = 0;
    long last_nr = -1;
    unsigned long last_fd = 0, last_arg1 = 0, last_arg2 = 0, last_arg3 = 0;

    while (running) {
        pid_t s = waitpid(pid, &status, 0);
        if (s < 0) { if (errno == EINTR) continue; break; }
        if (WIFEXITED(status) || WIFSIGNALED(status)) {
            printf("[%d] exited\n", pid); break;
        }
        if (!WIFSTOPPED(status)) {
            ptrace(PTRACE_SYSCALL, pid, NULL, NULL); continue;
        }

        int sig = WSTOPSIG(status);
        if (sig == (SIGTRAP | 0x80)) {
            struct user_regs regs;
            if (ptrace(PTRACE_GETREGS, pid, NULL, &regs) < 0) {
                ptrace(PTRACE_SYSCALL, pid, NULL, NULL); continue;
            }
            long nr = (long)regs.uregs[7];

            if (!in_sc) {
                in_sc = 1;
                last_nr   = nr;
                last_fd   = regs.uregs[0];  /* r0 = fd / fd */
                last_arg1 = regs.uregs[0];  /* r0 */
                last_arg2 = regs.uregs[1];  /* r1 */
                last_arg3 = regs.uregs[2];  /* r2 */
            } else {
                in_sc = 0;
                long ret = (long)regs.uregs[0];

                if (last_nr == ARM_NR_READ || last_nr == ARM_NR_WRITE) {
                    if (watched((int)last_arg1) && ret > 0) {
                        size_t n = (size_t)ret; if (n > DUMP_MAX) n = DUMP_MAX;
                        unsigned char buf[DUMP_MAX]; memset(buf, 0, sizeof(buf));
                        read_tracee(pid, last_arg2, buf, n);
                        const char *nm = (last_nr == ARM_NR_WRITE) ? "W>>>" : "R<<<";
                        printf("[%5d] %s fd=%-3lu %3ld bytes: ", pid, nm, last_arg1, ret);
                        hexdump(buf, n);
                        if ((size_t)ret > DUMP_MAX) printf("  [+%zu more]", (size_t)ret - DUMP_MAX);
                        printf("\n"); fflush(stdout);
                    }
                } else if (last_nr == ARM_NR_IOCTL) {
                    if (watched((int)last_arg1)) {
                        /* arg1=fd, arg2=request, arg3=argp */
                        printf("[%5d] IOCTL fd=%-3lu req=0x%08lx arg=0x%08lx ret=%ld\n",
                               pid, last_arg1, last_arg2, last_arg3, ret);
                        fflush(stdout);
                    }
                }
            }
            ptrace(PTRACE_SYSCALL, pid, NULL, NULL);
        } else {
            ptrace(PTRACE_SYSCALL, pid, NULL, (void*)(long)sig);
        }
    }

    printf("\nDetaching pid %d\n", pid);
    ptrace(PTRACE_DETACH, pid, NULL, NULL);
    return 0;
}
