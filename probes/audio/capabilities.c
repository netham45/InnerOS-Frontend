/* Bounded P2-P8; APIs and limitations are cited in RESULTS.md. */
#include "ps5log.h"
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/ucred.h>
#include <sys/mman.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifndef HELPER
#define HELPER 0
#endif
#ifndef ABSOLUTE_NEEDED
#define ABSOLUTE_NEEDED 0
#endif
int sceAudioOutInit(void);
int sceAudioOutOpen(int,int,int,uint32_t,uint32_t,uint32_t);
int sceAudioOutOutput(int,const void *);
int sceAudioOutClose(int);
/* OpenOrbis AudioOut.h; PS5 ABI verified by P3 return/log, not assumed. */
int sceAudioOutGetLastOutputTime(int,uint64_t *);
static uint64_t ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return (uint64_t)t.tv_sec*1000000000+t.tv_nsec; }
static void deadline(int sig) { (void)sig; static const char s[]="EXIT 124 watchdog\n"; ps5log_emergency_write(s,sizeof(s)-1); _exit(124); }
static int openport(unsigned grain,unsigned rate,unsigned fmt) {
    int h=sceAudioOutOpen(0xff,0,0,grain,rate,fmt);
    ps5log("open grain=%u rate=%u format=%u rc=%d hex=0x%x",grain,rate,fmt,h,h);
    return h;
}
static int p2(void) {
    int init=sceAudioOutInit(); ps5log("init rc=0x%x",init);
    /* shadPS4 audioout.h:2/5 legacy8ch,6/7 standard8ch; PS5 routing unverified. */
    unsigned formats[]={1,4,2,5,6,7},grains[]={256,512,768,1024,1280,1536,1792,2048};
    unsigned char silence[2048*8*4]={0}; int accepted=0;
    for(unsigned f=0;f<sizeof(formats)/sizeof(formats[0]);f++) for(unsigned g=0;g<sizeof(grains)/sizeof(grains[0]);g++) {
        int h=openport(grains[g],48000,formats[f]);
        if(h>0) { int rc=sceAudioOutOutput(h,silence); ps5log("output rc=0x%x close=0x%x",rc,sceAudioOutClose(h)); accepted++; }
    }
    unsigned rates[]={44100,96000,32000};
    for(unsigned r=0;r<3;r++) { int h=openport(256,rates[r],1); if(h>0) ps5log("rate close=0x%x",sceAudioOutClose(h)); }
    int a=openport(256,48000,1),b=openport(256,48000,1);
    ps5log("simultaneous a=0x%x b=0x%x",a,b);
    if(a>0) { ps5log("multi output a=0x%x",sceAudioOutOutput(a,silence)); ps5log("multi close a=0x%x",sceAudioOutClose(a)); }
    if(b>0) { ps5log("multi output b=0x%x",sceAudioOutOutput(b,silence)); ps5log("multi close b=0x%x",sceAudioOutClose(b)); }
    return accepted?0:1;
}
static int p3(void) {
    ps5log("init rc=0x%x",sceAudioOutInit()); int h=openport(256,48000,1); if(h<=0)return 1;
    int16_t silence[512]={0}; uint64_t elapsed[2000],stamp[2000]; int rc[2000],trc[2000];
    uint64_t start=ns();
    for(int i=0;i<2000;i++) {
        if(i==1000) { ps5log("underrun injection sleep100ms after call999"); usleep(100000); }
        uint64_t a=ns(); rc[i]=sceAudioOutOutput(h,silence); elapsed[i]=ns()-a;
        stamp[i]=0; trc[i]=sceAudioOutGetLastOutputTime(h,&stamp[i]);
    }
    uint64_t total=ns()-start,min=UINT64_MAX,max=0,sum=0; int bad=0;
    ps5log("timing records grouped10: index:duration_ns/output_rc/time_rc/last_output_time");
    for(int base=0;base<2000;base+=10) {
        char line[1000]; size_t used=0;
        for(int i=base;i<base+10;i++) {
            if(elapsed[i]<min)min=elapsed[i]; if(elapsed[i]>max)max=elapsed[i]; sum+=elapsed[i]; bad+=rc[i]<0;
            int n=snprintf(line+used,sizeof(line)-used,"%d:%llu/%x/%x/%llu ",i,(unsigned long long)elapsed[i],rc[i],trc[i],(unsigned long long)stamp[i]);
            if(n<0||(size_t)n>=sizeof(line)-used)return 1; used+=(size_t)n;
        }
        ps5log("%s",line);
    }
    ps5log("summary calls=2000 min_ns=%llu max_ns=%llu mean_ns=%llu elapsed_ns=%llu errors=%d close=0x%x",(unsigned long long)min,(unsigned long long)max,(unsigned long long)(sum/2000),(unsigned long long)total,bad,sceAudioOutClose(h));
    return bad?1:0;
}
static int p4(void) {
    ps5log("init rc=0x%x",sceAudioOutInit());
    ps5log("P4 human observation pending: system-audio mixing/focus/suspend/rest cannot be inferred from successful writes; no power-state changes requested");
    int16_t samples[512]; int bad=0;
    for(int cycle=0;cycle<3;cycle++) {
        int h=openport(256,48000,1); if(h<=0)return 1;
        uint64_t start=ns(); int count=0;
        while(ns()-start<3000000000ULL) {
            for(int i=0;i<256;i++) samples[2*i]=samples[2*i+1]=((count*256+i)%48<24)?1024:-1024;
            int rc=sceAudioOutOutput(h,samples); if(rc<0) { ps5log("cycle=%d output=0x%x",cycle,rc); bad++; break; } count++;
        }
        ps5log("cycle=%d outputs=%d close=0x%x",cycle,count,sceAudioOutClose(h)); usleep(250000);
    }
    return bad?1:0;
}
#define ENDPOINT "/system_tmp/ps5wl-audio-creds"
#define SHMNAME "/pulse-shm-ps5wl-probe"
static int unixpeer(void) {
    int s=socket(AF_UNIX,SOCK_STREAM,0); if(s<0)return -1;
    struct sockaddr_un a={.sun_family=AF_UNIX}; strcpy(a.sun_path,ENDPOINT); a.sun_len=offsetof(struct sockaddr_un,sun_path)+strlen(a.sun_path)+1;
    struct timeval tv={15,0}; setsockopt(s,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv)); setsockopt(s,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof(tv));
    if(HELPER) { int rc=connect(s,(void *)&a,a.sun_len); ps5log("connect rc=%d errno=%d",rc,rc<0?errno:0); if(rc<0) {close(s);return -1;} return s; }
    unlink(ENDPOINT); int rc=bind(s,(void *)&a,a.sun_len); ps5log("bind rc=%d errno=%d",rc,rc<0?errno:0);
    if(rc<0||listen(s,1)<0) {close(s);return -1;}
    struct pollfd p={s,POLLIN,0}; rc=poll(&p,1,20000); int peer=rc>0?accept(s,NULL,NULL):-1; close(s);
    if(peer>=0) {setsockopt(peer,SOL_SOCKET,SO_RCVTIMEO,&tv,sizeof(tv));setsockopt(peer,SOL_SOCKET,SO_SNDTIMEO,&tv,sizeof(tv));}
    ps5log("accept fd=%d errno=%d",peer,peer<0?errno:0); return peer;
}
static int p5(void) {
    int s=unixpeer(); if(s<0)return 1; char byte='C'; struct iovec iov={&byte,1};
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(struct cmsgcred))]; } control={0};
    struct msghdr msg={.msg_iov=&iov,.msg_iovlen=1,.msg_control=control.bytes,.msg_controllen=sizeof(control.bytes)};
    int ok=0;
    if(HELPER) {
        struct cmsghdr *c=CMSG_FIRSTHDR(&msg); c->cmsg_level=SOL_SOCKET; c->cmsg_type=SCM_CREDS; c->cmsg_len=CMSG_LEN(sizeof(struct cmsgcred));
        int rc=sendmsg(s,&msg,0); ps5log("sendmsg SCM_CREDS rc=%d errno=%d own_uid=%u own_euid=%u",rc,rc<0?errno:0,getuid(),geteuid()); ok=rc==1;
    } else {
        int rc=recvmsg(s,&msg,0); ps5log("recvmsg rc=%d errno=%d flags=0x%x control=%u",rc,rc<0?errno:0,msg.msg_flags,(unsigned)msg.msg_controllen);
        for(struct cmsghdr *c=CMSG_FIRSTHDR(&msg);c;c=CMSG_NXTHDR(&msg,c)) if(c->cmsg_level==SOL_SOCKET&&c->cmsg_type==SCM_CREDS&&c->cmsg_len>=CMSG_LEN(sizeof(struct cmsgcred))) {
            struct cmsgcred cred; memcpy(&cred,CMSG_DATA(c),sizeof(cred)); ps5log("SCM_CREDS pid=%d uid=%u euid=%u gid=%u ngroups=%d",cred.cmcred_pid,cred.cmcred_uid,cred.cmcred_euid,cred.cmcred_gid,cred.cmcred_ngroups); ok=rc==1&&!(msg.msg_flags&MSG_CTRUNC);
        }
    }
    close(s); if(!HELPER)unlink(ENDPOINT);return ok?0:1;
}
static int p6(void) {
    ps5log("memfd_create symbol=%p (no guessed syscall)",dlsym(RTLD_DEFAULT,"memfd_create"));
    int s=unixpeer(); if(s<0)return 1; int fd=-1,ok=0; volatile uint32_t *m=MAP_FAILED; char ack=0;
    if(!HELPER)shm_unlink(SHMNAME);
    if(HELPER&&read(s,&ack,1)!=1)goto done;
    fd=shm_open(SHMNAME,HELPER?O_RDWR:O_CREAT|O_EXCL|O_RDWR,0600);
    ps5log("named shm_open fd=%d errno=%d",fd,fd<0?errno:0);if(fd<0)goto done;
    struct stat info={0}; int stat_rc=fstat(fd,&info);
    ps5log("named fstat rc=%d size=%lld errno=%d",stat_rc,(long long)info.st_size,stat_rc<0?errno:0);
    if(stat_rc<0||(HELPER&&info.st_size!=16384)) {
        ps5log("named object size mismatch: independent open did not resolve the sized object");
        goto done;
    }
    ps5log_flush_wait(100);
    if(!HELPER&&ftruncate(fd,16384)<0)goto done;
    if(!HELPER) { ack=1; if(write(s,&ack,1)!=1)goto done; }
    m=mmap(NULL,16384,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);ps5log("map=%p errno=%d",(void *)m,m==MAP_FAILED?errno:0);if(m==MAP_FAILED)goto done;
    ps5log_flush_wait(100);
    if(HELPER) { if(read(s,&ack,1)!=1)goto done; ok=m[0]==0x12345678; m[1]=0x87654321; ack=ok; if(write(s,&ack,1)!=1)ok=0; }
    else {m[0]=0x12345678;ack=1;if(write(s,&ack,1)!=1||read(s,&ack,1)!=1)goto done;ok=ack&&m[1]==0x87654321;}
    ps5log("named coherence direction=%s words=0x%x,0x%x verdict=%s",HELPER?"server-to-helper":"helper-to-server",m[0],m[1],ok?"PASS":"FAIL");
 done: if(m!=MAP_FAILED)munmap((void *)m,16384);if(fd>=0)close(fd);close(s);if(!HELPER){shm_unlink(SHMNAME);unlink(ENDPOINT);}return ok?0:1;
}
static int p7(void) {
    int s=socket(AF_INET,SOCK_STREAM,0);if(s<0)return 1;int one=1;setsockopt(s,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));
    struct sockaddr_in a={.sin_len=sizeof(a),.sin_family=AF_INET,.sin_port=htons(4713),.sin_addr={.s_addr=INADDR_ANY}};
    int rc=bind(s,(void *)&a,sizeof(a));ps5log("bind0.0.0.0:4713 rc=%d errno=%d",rc,rc<0?errno:0);if(rc<0){close(s);return 1;}
    rc=listen(s,1);ps5log("listen rc=%d errno=%d",rc,rc<0?errno:0);if(rc<0){close(s);return 1;}
    struct pollfd p={s,POLLIN,0};rc=poll(&p,1,20000);socklen_t len=sizeof(a);int peer=rc>0?accept(s,(void *)&a,&len):-1;
    ps5log("LAN accept fd=%d addr=%s errno=%d",peer,peer>=0?inet_ntoa(a.sin_addr):"none",peer<0?errno:0);if(peer>=0)close(peer);close(s);return peer>=0?0:1;
}
#if PROBE == 8
#if ABSOLUTE_NEEDED
#define AUDIO_MODULE_FILE "build/ps5/audio-probes/module-absolute.so"
#define AUDIO_DEP_FILE "build/ps5/audio-probes/dependency-absolute.so"
#else
#define AUDIO_MODULE_FILE "build/ps5/audio-probes/module.so"
#define AUDIO_DEP_FILE "build/ps5/audio-probes/dependency.so"
#endif
__asm__(".section .rodata\n.global audio_module_start\n.global audio_module_end\naudio_module_start:\n.incbin \"" AUDIO_MODULE_FILE "\"\naudio_module_end:\n.previous\n");
extern const unsigned char audio_module_start[],audio_module_end[];
__asm__(".section .rodata\n.global audio_dep_start\n.global audio_dep_end\naudio_dep_start:\n.incbin \"" AUDIO_DEP_FILE "\"\naudio_dep_end:\n.previous\n");
extern const unsigned char audio_dep_start[],audio_dep_end[];
__asm__(".section .rodata\n.global audio_standalone_start\n.global audio_standalone_end\naudio_standalone_start:\n.incbin \"build/ps5/audio-probes/standalone.so\"\naudio_standalone_end:\n.previous\n");
extern const unsigned char audio_standalone_start[],audio_standalone_end[];
static int stage(const char *path,const unsigned char *data,size_t size) {
    int fd=open(path,O_CREAT|O_EXCL|O_WRONLY,0600);
    ps5log("stage path=%s fd=%d errno=%d bytes=%zu",path,fd,fd<0?errno:0,size);
    if(fd<0)return -1;
    size_t off=0;
    while(off<size) { ssize_t n=write(fd,data+off,size-off); if(n<0&&errno==EINTR)continue; if(n<=0){close(fd);unlink(path);return -1;}off+=n; }
    return close(fd);
}
static const char *loader_error(void *handle) {
    if(handle)return "none";
    const char *error=dlerror();
    return error?error:"no pending loader error";
}
static int p8(void) {
    const char *path="/data/ps5wl/audio-probe.so",*dep="/data/ps5wl/libaudio-probe-dependency.so",*standalone="/data/ps5wl/audio-probe-standalone.so";
    if(stage(dep,audio_dep_start,audio_dep_end-audio_dep_start)<0)return 1;
    if(stage(path,audio_module_start,audio_module_end-audio_module_start)<0){unlink(dep);return 1;}
    if(stage(standalone,audio_standalone_start,audio_standalone_end-audio_standalone_start)<0){unlink(path);unlink(dep);return 1;}
    void *single=dlopen(standalone,RTLD_NOW|RTLD_LOCAL);ps5log("standalone dlopen handle=%p error=%s",single,loader_error(single));
    int (*fn)(int)=single?dlsym(single,"ps5wl_audio_module_probe"):NULL;int single_result=fn?fn(35):-1;
    ps5log("standalone symbol=%p result=%d expected42",fn,single_result);
    void *handle=dlopen(path,RTLD_NOW|RTLD_LOCAL);ps5log("automatic DT_NEEDED dlopen handle=%p error=%s",handle,loader_error(handle));
    fn=handle?dlsym(handle,"ps5wl_audio_module_probe"):NULL;int automatic=fn?fn(35):-1;
    ps5log("automatic DT_NEEDED symbol=%p result=%d expected42",fn,automatic);
    void *dependency=NULL;
    if(!handle) {
        dependency=dlopen(dep,RTLD_NOW|RTLD_GLOBAL);ps5log("explicit dependency dlopen handle=%p error=%s",dependency,loader_error(dependency));
        handle=dependency?dlopen(path,RTLD_NOW|RTLD_LOCAL):NULL;
        ps5log("preloaded DT_NEEDED dlopen handle=%p error=%s",handle,loader_error(handle));
    }
    fn=handle?dlsym(handle,"ps5wl_audio_module_probe"):NULL;int final_result=fn?fn(35):-1;
    ps5log("final DT_NEEDED symbol=%p result=%d expected42",fn,final_result);
    if(!handle&&!ABSOLUTE_NEEDED) {
        int env_rc=setenv("LD_LIBRARY_PATH","/data/ps5wl",1);
        ps5log("SDK search-path setenv rc=%d errno=%d",env_rc,env_rc<0?errno:0);
        handle=env_rc==0?dlopen(path,RTLD_NOW|RTLD_LOCAL):NULL;
        ps5log("LD_LIBRARY_PATH DT_NEEDED dlopen handle=%p error=%s",handle,loader_error(handle));
        fn=handle?dlsym(handle,"ps5wl_audio_module_probe"):NULL;int search_result=fn?fn(35):-1;
        ps5log("LD_LIBRARY_PATH DT_NEEDED symbol=%p result=%d expected42",fn,search_result);
    }
    if(handle)dlclose(handle);if(dependency)dlclose(dependency);if(single)dlclose(single);
    ps5log("unlink module=%d dependency=%d standalone=%d",unlink(path),unlink(dep),unlink(standalone));
    return single_result==42?0:1;
}
#endif
int main(void) {
    ps5log_init("audio-cap",9620+PROBE-1+(HELPER?10:0));signal(SIGALRM,deadline);signal(SIGPIPE,SIG_IGN);alarm(50);
    ps5log("P%d helper=%d pid=%d uid=%u euid=%u",PROBE,HELPER,getpid(),getuid(),geteuid());
    if(PROBE==8)ps5log("DT_NEEDED variant=%s",ABSOLUTE_NEEDED?"absolute /data/ps5wl/libaudio-probe-dependency.so":"relative SONAME with RUNPATH /data/ps5wl");
    if(PROBE==6)ps5log_flush_wait(300);
    int rc=1;
#if PROBE == 2
    rc=p2();
#elif PROBE == 3
    rc=p3();
#elif PROBE == 4
    rc=p4();
#elif PROBE == 5
    rc=p5();
#elif PROBE == 6
    rc=p6();
#elif PROBE == 7
    rc=p7();
#elif PROBE == 8
    rc=p8();
#endif
    ps5log("EXIT %d",rc);ps5log_flush_wait(2000);return rc;
}
