/*
 * inject.c — Restart a named process with LD_PRELOAD injected
 *
 * Finds a process by name, reads its cmdline and environment from /proc,
 * kills it, then relaunches it with LD_PRELOAD set to the given .so.
 * Procman won't restart the original because a process with the same name
 * is already running.
 *
 * Usage:
 *   inject <process_name> <path_to.so>
 *
 * Examples:
 *   inject comm_server  /mnt/nand/silent.so
 *   inject media_server /mnt/nand/silent.so
 *
 * Build (ARM static):
 *   arm-linux-gnueabihf-gcc -O2 -static -march=armv7-a -mfpu=vfpv3-d16 \
 *       -mfloat-abi=hard -o inject inject.c
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <dirent.h>
#include <sys/types.h>
#include <sys/stat.h>

#define MAX_ARGS   128
#define MAX_CMDLEN 4096
#define MAX_ENVLEN 16384

/* Find PID of a process by name via /proc */
static pid_t find_pid(const char *name) {
    DIR *d = opendir("/proc");
    if (!d) return -1;

    struct dirent *e;
    pid_t found = -1;

    while ((e = readdir(d)) != NULL) {
        /* Only numeric entries */
        pid_t pid = (pid_t)atoi(e->d_name);
        if (pid <= 0) continue;

        char path[64];
        snprintf(path, sizeof(path), "/proc/%d/comm", pid);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;

        char comm[256] = {0};
        int n = read(fd, comm, sizeof(comm)-1);
        close(fd);
        if (n <= 0) continue;

        /* Strip trailing newline */
        comm[strcspn(comm, "\n")] = '\0';

        if (strcmp(comm, name) == 0) {
            found = pid;
            break;
        }
    }
    closedir(d);
    return found;
}

static int read_cmdline(pid_t pid, char *argv_out[], int *argc_out) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror("open cmdline"); return -1; }

    static char buf[MAX_CMDLEN];
    int n = read(fd, buf, sizeof(buf)-1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';

    *argc_out = 0;
    char *p = buf;
    while (p < buf + n && *argc_out < MAX_ARGS - 1) {
        argv_out[(*argc_out)++] = p;
        p += strlen(p) + 1;
    }
    argv_out[*argc_out] = NULL;
    return 0;
}

static int read_environ(pid_t pid, char *env_out[], int *envc_out) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/environ", pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) { perror("open environ"); return -1; }

    static char buf[MAX_ENVLEN];
    int n = read(fd, buf, sizeof(buf)-1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';

    *envc_out = 0;
    char *p = buf;
    while (p < buf + n && *envc_out < MAX_ARGS - 4) {
        /* Strip any existing LD_PRELOAD so we replace it cleanly */
        if (strncmp(p, "LD_PRELOAD=", 11) == 0) {
            p += strlen(p) + 1;
            continue;
        }
        env_out[(*envc_out)++] = p;
        p += strlen(p) + 1;
    }
    env_out[*envc_out] = NULL;
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr,
            "Usage: %s <process_name> <path_to.so>\n"
            "\n"
            "Restarts the named process with LD_PRELOAD set to the given .so.\n"
            "Procman will not restart the original because a process with the\n"
            "same name continues to run.\n"
            "\n"
            "Examples:\n"
            "  %s comm_server  /mnt/nand/silent.so\n"
            "  %s media_server /mnt/nand/silent.so\n",
            argv[0], argv[0], argv[0]);
        return 1;
    }

    const char *proc_name = argv[1];
    const char *so_path   = argv[2];

    /* Verify .so is readable */
    if (access(so_path, R_OK) < 0) {
        fprintf(stderr, "Cannot read %s: %s\n", so_path, strerror(errno));
        return 1;
    }

    /* Find the process */
    pid_t pid = find_pid(proc_name);
    if (pid < 0) {
        fprintf(stderr, "Process '%s' not found\n", proc_name);
        return 1;
    }
    printf("[*] Found %s as PID %d\n", proc_name, pid);

    /* Read cmdline and environment */
    char *ms_argv[MAX_ARGS]; int ms_argc = 0;
    char *ms_envp[MAX_ARGS]; int ms_envc = 0;

    if (read_cmdline(pid, ms_argv, &ms_argc) < 0) return 1;
    if (read_environ(pid, ms_envp, &ms_envc) < 0) return 1;

    printf("[*] Executable: %s\n", ms_argv[0]);

    if (access(ms_argv[0], X_OK) < 0) {
        fprintf(stderr, "Executable %s not accessible: %s\n",
                ms_argv[0], strerror(errno));
        return 1;
    }

    /* Add LD_PRELOAD to environment */
    static char env_preload[512];
    snprintf(env_preload, sizeof(env_preload), "LD_PRELOAD=%s", so_path);
    ms_envp[ms_envc++] = env_preload;
    ms_envp[ms_envc]   = NULL;

    printf("[*] Injecting: %s\n", so_path);
    printf("[*] Killing PID %d ...\n", pid);
    fflush(stdout);

    if (kill(pid, SIGKILL) < 0) {
        perror("kill");
        return 1;
    }

    /* Wait for process to die */
    usleep(400000);  /* 400ms */

    printf("[*] Launching %s with LD_PRELOAD ...\n", proc_name);
    fflush(stdout);

    pid_t child = fork();
    if (child < 0) { perror("fork"); return 1; }

    if (child == 0) {
        /* Child: become the target process */
        execve(ms_argv[0], ms_argv, ms_envp);
        perror("execve");
        _exit(127);
    }

    /* Give the child time to start */
    usleep(600000);  /* 600ms */

    /* Check it's still alive */
    char check[64];
    snprintf(check, sizeof(check), "/proc/%d/comm", child);
    if (access(check, F_OK) < 0) {
        fprintf(stderr, "[!] Process exited immediately — check .so compatibility\n");
        return 1;
    }

    printf("[+] %s running as PID %d with LD_PRELOAD=%s\n",
           proc_name, child, so_path);

    /* Detach — child is adopted by init, procman sees the process running */
    return 0;
}
