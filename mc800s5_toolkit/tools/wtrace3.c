/*
 * wtrace3.c - uses PTRACE_SEIZE instead of PTRACE_ATTACH
 * PTRACE_SEIZE (Linux 3.4+) attaches without stopping the process
 * and may succeed when PTRACE_ATTACH fails due to dumpable/scope restrictions.
 * Also traces ALL fds if no fd filter given.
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
#define PTRACE_SEIZE        0x4206
#endif
#ifndef PTRACE_INTERRUPT
#define PTRACE_INTERRUPT    0x4207
#endif
#ifndef PTRACE_LISTEN
#define PTRACE_LISTEN       0x4208
#endif
#ifndef PTRACE_EVENT_STOP
#define PTRACE_EVENT_STOP   128
#endif

#define ARM_NR_read   3
#define ARM_NR_write  4
#define MAX_FDS       16
#define DUMP_MAX      128

static int wfds[MAX_FDS], nfds=0;
static volatile int running=1;
static void sighdl(int s){running=0;(void)s;}

static void fix_ptrace_scope(void){
    int fd=open("/proc/sys/kernel/yama/ptrace_scope",O_WRONLY);
    if(fd>=0){write(fd,"0\n",2);close(fd);fprintf(stderr,"[*] ptrace_scope=0\n");}
    else fprintf(stderr,"[*] yama not present\n");
}

static ssize_t read_tracee(pid_t pid,unsigned long addr,void*buf,size_t len){
    struct iovec local={buf,len},remote={(void*)addr,len};
    ssize_t n=process_vm_readv(pid,&local,1,&remote,1,0);
    if(n>=0)return n;
    size_t done=0;unsigned char*p=buf;
    while(done<len){errno=0;long w=ptrace(PTRACE_PEEKDATA,pid,(void*)(addr+done),NULL);
        if(errno)break;size_t c=len-done;if(c>4)c=4;memcpy(p+done,&w,c);done+=c;}
    return(ssize_t)done;
}

static void hexprint(const unsigned char*b,size_t n){
    for(size_t i=0;i<n;i++){printf("%02x ",b[i]);if(i==7)printf(" ");}
    for(size_t i=n;i<DUMP_MAX;i++)printf("   ");
    printf("| ");for(size_t i=0;i<n;i++)putchar(isprint(b[i])?b[i]:'.');
}

static int watched(int fd){if(!nfds)return 1;for(int i=0;i<nfds;i++)if(wfds[i]==fd)return 1;return 0;}

int main(int argc,char**argv){
    if(argc<2){fprintf(stderr,"Usage: wtrace3 <pid> [fd...]\nExample: wtrace3 $(pidof comm_server) 6\n");return 1;}
    pid_t pid=(pid_t)atoi(argv[1]);
    for(int i=2;i<argc&&nfds<MAX_FDS;i++)wfds[nfds++]=atoi(argv[i]);
    fix_ptrace_scope();
    signal(SIGINT,sighdl);signal(SIGTERM,sighdl);

    /* Try PTRACE_SEIZE first (non-stopping attach) */
    int ret=ptrace(PTRACE_SEIZE,pid,NULL,(void*)PTRACE_O_TRACESYSGOOD);
    if(ret<0){
        perror("PTRACE_SEIZE");
        /* Fall back to PTRACE_ATTACH */
        fprintf(stderr,"[*] Trying PTRACE_ATTACH fallback...\n");
        if(ptrace(PTRACE_ATTACH,pid,NULL,NULL)<0){perror("PTRACE_ATTACH");return 1;}
    } else {
        fprintf(stderr,"[*] PTRACE_SEIZE succeeded\n");
        /* With SEIZE we need to INTERRUPT to get a stop */
        ptrace(PTRACE_INTERRUPT,pid,NULL,NULL);
    }

    int status;
    waitpid(pid,&status,0);
    ptrace(PTRACE_SETOPTIONS,pid,NULL,(void*)(long)PTRACE_O_TRACESYSGOOD);

    printf("Attached to pid %d",pid);
    if(nfds){printf(", fd filter:");for(int i=0;i<nfds;i++)printf(" %d",wfds[i]);}
    else printf(", all fds");
    printf("\nCtrl-C to detach.\n\n");fflush(stdout);
    ptrace(PTRACE_SYSCALL,pid,NULL,NULL);

    int in_sc=0;long last_nr=-1;unsigned long last_fd=0,last_buf=0,last_len=0;
    while(running){
        pid_t s=waitpid(pid,&status,0);
        if(s<0){if(errno==EINTR)continue;break;}
        if(WIFEXITED(status)||WIFSIGNALED(status)){printf("[%d] exited\n",pid);break;}
        if(!WIFSTOPPED(status)){ptrace(PTRACE_SYSCALL,pid,NULL,NULL);continue;}
        int sig=WSTOPSIG(status);
        if(sig==(SIGTRAP|0x80)){
            struct user_regs regs;
            if(ptrace(PTRACE_GETREGS,pid,NULL,&regs)<0){ptrace(PTRACE_SYSCALL,pid,NULL,NULL);continue;}
            long nr=(long)regs.uregs[7];
            if(!in_sc){
                in_sc=1;last_nr=nr;last_fd=regs.uregs[0];last_buf=regs.uregs[1];last_len=regs.uregs[2];
            } else {
                in_sc=0;long ret2=(long)regs.uregs[0];
                if((last_nr==ARM_NR_write||last_nr==ARM_NR_read)&&watched((int)last_fd)&&ret2>0){
                    size_t n=(size_t)ret2;if(n>DUMP_MAX)n=DUMP_MAX;
                    unsigned char buf[DUMP_MAX];memset(buf,0,sizeof(buf));
                    read_tracee(pid,last_buf,buf,n);
                    const char*nm=(last_nr==ARM_NR_write)?"W>>>":"R<<<";
                    printf("[%5d] %s fd=%-3lu %3ld bytes: ",pid,nm,last_fd,ret2);
                    hexprint(buf,n);
                    if((size_t)ret2>DUMP_MAX)printf("  [+%zu more]",(size_t)ret2-DUMP_MAX);
                    printf("\n");fflush(stdout);
                }
            }
            ptrace(PTRACE_SYSCALL,pid,NULL,NULL);
        } else {
            ptrace(PTRACE_SYSCALL,pid,NULL,(void*)(long)sig);
        }
    }
    printf("\nDetaching from pid %d\n",pid);
    ptrace(PTRACE_DETACH,pid,NULL,NULL);
    return 0;
}
