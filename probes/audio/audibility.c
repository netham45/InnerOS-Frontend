/* T1-T3: coordinator-authorized,20s audibility tests. AudioOut ABI:
 * SDL ee4c47dc0d617b3bc8f35108f9956baf228a1322 SDL_ps5audio.h.
 * ForegroundUser ABI matches compositor/src/backend/ps5/ps5.h:44-45. */
#include "ps5log.h"
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <time.h>
#include <unistd.h>
#ifndef TEST
#error TEST must be1,2 or3
#endif
int sceAudioOutInit(void);
int sceAudioOutOpen(int,int,int,uint32_t,uint32_t,uint32_t);
int sceAudioOutSetVolume(int,int,const int32_t *);
int sceAudioOutOutput(int,const void *);
int sceAudioOutClose(int);
int sceUserServiceInitialize(void *);
int sceUserServiceGetInitialUser(int *);
int sceUserServiceGetForegroundUser(int *);
int sceSystemServiceLoadExec(const char *,const char *const *);
static uint64_t ns(void) {struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return(uint64_t)t.tv_sec*1000000000+t.tv_nsec;}
static void finish(int rc) {
    ps5log("EXIT %d",rc);ps5log_flush_wait(2000);
    if(TEST==1){sceSystemServiceLoadExec("exit",NULL);for(;;)pause();}
    _exit(rc);
}
static void deadline(int sig) {
    (void)sig;static const char text[]="EXIT 124 watchdog\n";ps5log_emergency_write(text,sizeof(text)-1);
    if(TEST==1)sceSystemServiceLoadExec("exit",NULL);else _exit(124);
}
int main(void) {
    ps5log_init("audio-listen",TEST==1?9530:9639+TEST);
    signal(SIGALRM,deadline);signal(SIGPIPE,SIG_IGN);alarm(40);
    ps5log("T%d pid=%d foreground=%d duration20s",TEST,getpid(),TEST==1);
    int ur=sceUserServiceInitialize(NULL),initial=-1,foreground=-1;
    int ir=sceUserServiceGetInitialUser(&initial),fr=sceUserServiceGetForegroundUser(&foreground);
    ps5log("UserService initialize=0x%x InitialUser rc=0x%x id=0x%x ForegroundUser rc=0x%x id=0x%x",ur,ir,initial,fr,foreground);
    int user=0xff;
    if(TEST==3){if(fr>=0)user=foreground;else if(ir>=0)user=initial;else finish(2);}
    int init=sceAudioOutInit();ps5log("AudioOutInit rc=0x%x",init);
    int h=sceAudioOutOpen(user,0,0,256,48000,1);ps5log("Open user=0x%x grain256 rate48000 format1 handle=0x%x",user,h);if(h<=0)finish(1);
    int32_t volume[8]={0x8000,0x8000,0x8000,0x8000,0x8000,0x8000,0x8000,0x8000};
    ps5log("SetVolume rc=0x%x",sceAudioOutSetVolume(h,3,volume));
    unsigned freq=TEST==1?440:TEST==2?1000:660;
    ps5log("START T%d frequency=%u pattern=%s",TEST,freq,TEST==1?"2beeps/cycle":TEST==2?"4shortbeeps/cycle":"steady");
    uint64_t start=ns(),frame=0;int calls=0,error=0;int16_t pcm[512];
    while(ns()-start<20000000000ULL){
        /* All pattern/phase positions are sample-clock based;5s cycles. */
        for(int i=0;i<256;i++,frame++){
            uint64_t cycle=frame%240000;
            int on=TEST==3 || (TEST==1?(cycle<24000||(cycle>=48000&&cycle<72000)):(cycle<84000&&cycle%24000<12000));
            int16_t sample=on?(int16_t)(4096*sin(2*3.141592653589793*freq*(double)frame/48000.0)):0;
            pcm[2*i]=pcm[2*i+1]=sample;
        }
        int rc=sceAudioOutOutput(h,pcm);calls++;if(rc<0){ps5log("Output call=%d rc=0x%x",calls,rc);error=1;break;}
    }
    ps5log("END T%d calls=%d errors=%d elapsed_ns=%llu Close=0x%x",TEST,calls,error,(unsigned long long)(ns()-start),sceAudioOutClose(h));
    finish(error);
}
