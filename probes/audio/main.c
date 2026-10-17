/* Audio ABI: SDL ee4c47dc src/audio/ps5/SDL_ps5audio.h and
 * prospero-win native/pw_audio_ps5.c (sources recorded in RESULTS.md). */
#include "ps5log.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <math.h>
#ifndef PROBE
#define PROBE 1
#endif
#ifndef FOREGROUND
#define FOREGROUND 0
#endif
#ifndef REPEAT
#define REPEAT 0
#endif
int sceAudioOutInit(void);
int sceAudioOutOpen(int,int,int,uint32_t,uint32_t,uint32_t);
int sceAudioOutOutput(int,const void *);
int sceAudioOutClose(int);
int sceAudioOutSetVolume(int,int,const int32_t *);
int sceUserServiceInitialize(void *);
int sceUserServiceGetInitialUser(int *);
int sceSystemServiceLoadExec(const char *,const char *const *);
static void finish(int rc) {
    ps5log("EXIT %d",rc);
    ps5log_flush_wait(2000);
    if(FOREGROUND) { sceSystemServiceLoadExec("exit",NULL); for(;;) pause(); }
    _exit(rc);
}
static void deadline(int sig) {
    (void)sig;
    static const char line[]="EXIT 124 watchdog\n";
    ps5log_emergency_write(line,sizeof(line)-1);
    if(FOREGROUND) sceSystemServiceLoadExec("exit",NULL);
    else _exit(124);
}
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC,&t); return t.tv_sec+t.tv_nsec/1e9; }
static int open_port(int user,unsigned grain,unsigned rate,unsigned format) {
    int h=sceAudioOutOpen(user,0,0,grain,rate,format);
    ps5log("open user=0x%x grain=%u rate=%u format=%u rc=%d hex=0x%x",user,grain,rate,format,h,h);
    return h;
}
static int tone(int h) {
    int16_t samples[512]; int errors=0,calls=0; double start=now();
    ps5log("tone START 1kHz three beeps over10 seconds; human confirmation pending");
    while(now()-start<10.0) {
        double elapsed=now()-start;
        int beep=(elapsed<1.0 || (elapsed>=3.0&&elapsed<4.0) || (elapsed>=6.0&&elapsed<7.0));
        for(int i=0;i<256;i++) samples[2*i]=samples[2*i+1]=beep ? (int16_t)(4096*sin(2*3.141592653589793*1000*(calls*256+i)/48000.0)) : 0;
        int rc=sceAudioOutOutput(h,samples);
        if(rc<0) { ps5log("output call=%d rc=0x%x",calls,rc); errors++; break; }
        calls++;
        if(calls>200000) { errors++; break; }
    }
    ps5log("tone END calls=%d errors=%d elapsed=%.6f",calls,errors,now()-start);
    return errors ? 1 : 0;
}
int main(void) {
    ps5log_init("audio-p1",FOREGROUND?9530:9620+PROBE-1);
    signal(SIGALRM,deadline); signal(SIGPIPE,SIG_IGN); alarm(REPEAT?1800:55);
    ps5log("P%d foreground=%d pid=%d uid=%u euid=%u",PROBE,FOREGROUND,getpid(),getuid(),geteuid());
    int init=sceAudioOutInit(); ps5log("sceAudioOutInit rc=%d hex=0x%x",init,init);
    int user=-1,ur=sceUserServiceInitialize(NULL),ir=sceUserServiceGetInitialUser(&user);
    ps5log("user initialize=0x%x initial_rc=0x%x initial=0x%x",ur,ir,user);
    int success=0;
    for(int i=0;i<(REPEAT?1:2);i++) {
        if(i&&ir<0) continue;
        int h=open_port(i?user:0xff,256,48000,1);
        if(h>0) { int32_t volume[8]={0x8000,0x8000,0x8000,0x8000,0x8000,0x8000,0x8000,0x8000};
            ps5log("volume rc=0x%x",sceAudioOutSetVolume(h,3,volume));
            ps5log("repeat=%d self-deadline=%ds",REPEAT,REPEAT?1800:55);
            for(int repeat=0;repeat<(REPEAT?179:1);repeat++) {
                int rc=tone(h); success|=!rc; if(rc)break;
            }
            ps5log("close rc=0x%x",sceAudioOutClose(h)); }
    }
    finish(success?0:1);
}
