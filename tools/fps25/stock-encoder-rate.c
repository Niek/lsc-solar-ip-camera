
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef ENCODER_TEST
#define APP_PATH "/moobox/bin/app_media"
#define TARGET_COMM "mpp_md"
#define SLOT_TABLE UINT32_C(0x0014957c)
#define HANDLE_TABLE UINT32_C(0x001451b8)
#define SETTER UINT32_C(0x00032184)
#define SAFE_PC UINT32_C(0x000d36b0)
#define SAFE_NR 142
#else
#include "fixture-addresses.h"
#endif

enum { R0=0, R1=1, R2=2, R7=7, IP=12, SP=13, LR=14, PC=15,
       CPSR=16, PROFILE_WORDS=23, MIN_MEMORY=3000 };
_Static_assert(sizeof(long)==4,"This is an ARM32 stock helper");

static int memory_available(void)
{
    FILE *f=fopen("/proc/meminfo","r");
    char line[128];
    int value=-1;
    if (!f) return -1;
    while (fgets(line,sizeof(line),f))
        if (sscanf(line,"MemAvailable: %d",&value)==1) break;
    fclose(f);
    return value;
}

static int64_t uptime_ms(void)
{
    char line[64];
    unsigned sec, centi;
    FILE *f=fopen("/proc/uptime","r");
    if (!f) return -1;
    int ok=fgets(line,sizeof(line),f) && sscanf(line,"%u.%2u",&sec,&centi)==2;
    fclose(f);
    return ok ? (int64_t)sec*1000+centi*10 : -1;
}

static int wait_stop(pid_t tid, int ms, int *status)
{
    int64_t start=uptime_ms();
    if (start<0) return -1;
    do {
        pid_t got=waitpid(tid,status,__WALL|WNOHANG);
        if (got==tid) return WIFSTOPPED(*status)?0:-1;
        if (got<0 && errno!=EINTR) return -1;
        const struct timespec nap={0,2000000};
        nanosleep(&nap,NULL);
    } while (uptime_ms()>=0 && uptime_ms()-start<ms);
    errno=ETIMEDOUT;
    return -1;
}

static int read_words(pid_t tid, uint32_t at, uint32_t *p, unsigned n)
{
    for (unsigned i=0;i<n;++i) {
        errno=0;
        long value=ptrace(PTRACE_PEEKDATA,tid,(void *)(uintptr_t)(at+i*4),NULL);
        if (errno) return -1;
        p[i]=(uint32_t)value;
    }
    return 0;
}

static int write_words(pid_t tid, uint32_t at, const uint32_t *p, unsigned n)
{
    for (unsigned i=0;i<n;++i)
        if (ptrace(PTRACE_POKEDATA,tid,(void *)(uintptr_t)(at+i*4),(void *)(uintptr_t)p[i])<0)
            return -1;
    return 0;
}

static int target_ok(pid_t pid, pid_t tid)
{
    char file[96], value[128];
    int status;
    snprintf(file,sizeof(file),"/proc/%ld/exe",(long)pid);
    ssize_t n=readlink(file,value,sizeof(value)-1);
    if (n<0 || (size_t)n!=sizeof(APP_PATH)-1 || memcmp(value,APP_PATH,(size_t)n))
        return 0;
    snprintf(file,sizeof(file),"/proc/%ld/task/%ld/comm",(long)pid,(long)tid);
    FILE *f=fopen(file,"r");
    if (!f) return 0;
    status=fgets(value,sizeof(value),f) && !strcmp(value,TARGET_COMM "\n");
    fclose(f);
    return status;
}

static int check_driver_fd(pid_t pid, uint32_t fd)
{
    char file[96],value[128];
    snprintf(file,sizeof(file),"/proc/%ld/fd/%" PRIu32,(long)pid,fd);
    ssize_t n=readlink(file,value,sizeof(value)-1);
    return n==(ssize_t)(sizeof("/dev/venc-chn0")-1) &&
           !memcmp(value,"/dev/venc-chn0",sizeof("/dev/venc-chn0")-1);
}

static int cached_profile(pid_t pid, pid_t tid, uint32_t *handle,
                          uint32_t *profile_addr, uint32_t profile[PROFILE_WORDS])
{
    uint32_t active[3], context, channel, fd;
    if (read_words(tid,SLOT_TABLE,active,3)<0) {
        perror("read stock encoder slot");
        return -1;
    }
    printf("stock slot state=%" PRIu32 "/%" PRIu32 " handle=%" PRIu32 "\n",active[0],active[1],active[2]);
    if (active[0]!=1 || active[2]>7)
        return -1;
    *handle=active[2];
    if (read_words(tid,HANDLE_TABLE+12+4 * (*handle),&context,1)<0)
        return -1;
    if (context<0x150000 || context>0xfffff000u || (context&3)) {
        fprintf(stderr,"unexpected stock handle pointer=0x%08" PRIx32 "\n",context);
        return -1;
    }
    if (read_words(tid,context,&channel,1)<0 ||
        read_words(tid,context+220,&fd,1)<0)
        return -1;
    printf("stock handle channel=%" PRIu32 " descriptor=%" PRIu32 "\n",channel,fd);
    if (channel!=0 || !check_driver_fd(pid,fd))
        return -1;
    *profile_addr=context+4;
    if (read_words(tid,*profile_addr,profile,PROFILE_WORDS)<0 ||
        (profile[0]&0xffff)!=2304 || (profile[0]>>16)!=1296)
        return -1;
    return 0;
}

static int parse_pid(const char *text, pid_t *out)
{
    char *end;
    errno=0;
    long id=strtol(text,&end,10);
    if (errno || *end || id<2 || id>0x3fffff) return 0;
    *out=(pid_t)id;
    return 1;
}

int main(int argc, char **argv)
{
    pid_t pid,tid;
    if (argc!=4 || !parse_pid(argv[2],&pid) || !parse_pid(argv[3],&tid) ||
        pid==tid || !target_ok(pid,tid))
        return 2;
    bool check=!strcmp(argv[1],"--check");
    bool apply=!strcmp(argv[1],"--apply");
    if (!check && !apply && strcmp(argv[1],"--restore")) return 2;
    int amount=memory_available();
    if (apply && amount<MIN_MEMORY) {
        fprintf(stderr,"MemAvailable=%d minimum=%d\n",amount,MIN_MEMORY);
        return 2;
    }
    if (ptrace(PTRACE_SEIZE,tid,NULL,(void *)(uintptr_t)PTRACE_O_TRACESYSGOOD)<0) {
        perror("seize");
        return 2;
    }
    bool stopped=false, scratch_started=false, in_flight=false;
    int status, rc=3, forward=0;
    uint32_t saved[18], regs[18], before[PROFILE_WORDS], data[PROFILE_WORDS],
             backup[PROFILE_WORDS], where=0, handle, profile_addr;
    const char *phase="interrupt";
    if (ptrace(PTRACE_INTERRUPT,tid,NULL,NULL)<0 || wait_stop(tid,500,&status)<0)
        goto done;
    stopped=true;
    phase="read stock main handle";
    if (cached_profile(pid,tid,&handle,&profile_addr,before)<0) goto done;
    unsigned current=before[1]&0xffff;
    printf("cache fps=%u gop=%u bitrate=%u/%u handle=%" PRIu32 "\n",
           current,before[1]>>16,before[2]&0xffff,before[2]>>16,handle);
    if (check) { rc=0; goto done; }
    if (current!=(apply?15u:25u) || (before[1]>>16)!=30 ||
        !(before[2]&0xffff) || !(before[2]>>16))
        goto done;
    phase="stock select return";
    for (int i=0;i<20;++i) {
        if (ptrace(PTRACE_SYSCALL,tid,NULL,(void *)(uintptr_t)forward)<0)
            goto done;
        forward=0;
        stopped=false;
        if (wait_stop(tid,450,&status)<0) goto done;
        stopped=true;
        if (WSTOPSIG(status)!=(SIGTRAP|0x80)) {
            forward=(status>>16)==PTRACE_EVENT_STOP?0:WSTOPSIG(status);
            if (forward) goto done;
            continue;
        }
        if (ptrace(PTRACE_GETREGS,tid,NULL,saved)<0) goto done;
        if (saved[IP]==1 && saved[R7]==SAFE_NR && saved[PC]==SAFE_PC &&
            !(saved[CPSR]&32) && saved[R0]<0x80000000u)
            goto at_return;
    }
    goto done;

at_return:
    phase="verified stock cache and temporary arguments";
    if (read_words(tid,profile_addr,data,PROFILE_WORDS)<0 ||
        memcmp(data,before,sizeof(data)))
        goto done;
    data[1]=(data[1]&0xffff0000u)|(apply?25u:15u);
    where=(saved[SP]-128)&~7u;
    if (where<0x200000 || read_words(tid,where,backup,PROFILE_WORDS)<0)
        goto done;
    scratch_started=true;
    if (write_words(tid,where,data,PROFILE_WORDS)<0) goto done;
    memcpy(regs,saved,sizeof(regs));
    regs[R0]=handle;
    regs[R1]=where;
    regs[R2]=where+64;
    regs[SP]=where-8;
    regs[PC]=SETTER;
    regs[LR]=0;
    phase="stock setter call";
    if (ptrace(PTRACE_SETREGS,tid,NULL,regs)<0) goto done;
    if (ptrace(PTRACE_CONT,tid,NULL,NULL)<0) goto done;
    stopped=false;
    in_flight=true;
    if (wait_stop(tid,1500,&status)<0) {
        fputs("setter exceeded 1.5 s; waiting for its return before detach\n",stderr);
        if (wait_stop(tid,4500,&status)<0) goto done;
    }
    stopped=true;
    if (ptrace(PTRACE_GETREGS,tid,NULL,regs)<0 ||
        WSTOPSIG(status)!=SIGSEGV || regs[PC]!=0) {
        fputs("unexpected stop inside the stock setter\n",stderr);
        goto done;
    }
    in_flight=false;
    phase="verified stock setter readback";
    printf("stock setter return=%" PRId32 "\n",(int32_t)regs[R0]);
    if (regs[R0]==0 && read_words(tid,profile_addr,before,PROFILE_WORDS)==0 &&
        !memcmp(before,data,sizeof(data)))
        rc=0;

done:
    if (in_flight) {
        fprintf(stderr,"stock call state uncertain: %s\n",phase);
        return 5;
    }
    if (!stopped && ptrace(PTRACE_INTERRUPT,tid,NULL,NULL)==0)
        stopped=wait_stop(tid,500,&status)==0;
    if (!stopped) {
        fputs("could not restore stopped-thread state for detach\n",stderr);
        return 5;
    }
    if (scratch_started && (write_words(tid,where,backup,PROFILE_WORDS)<0 ||
                            ptrace(PTRACE_SETREGS,tid,NULL,saved)<0)) {
        perror("restore stock thread");
        return 5;
    }
    if (ptrace(PTRACE_DETACH,tid,NULL,(void *)(uintptr_t)forward)<0) {
        perror("detach");
        return 5;
    }
    if (rc) fprintf(stderr,"stopped before verification: %s\n",phase);
    else puts("stock thread detached with matching readback");
    return rc;
}
