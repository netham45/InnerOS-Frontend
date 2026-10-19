/* Plain-payload B1/B3 and logged-user B4/B5/B6; no foreground application.
 * AudioOut ABI: SDL ee4c47dc SDL_ps5audio.h / prospero-win f7dd924b.
 * Port types: shadPS4 audioout.h OrbisAudioOutPort (reviewed2026-10-19).
 * UserService ABI: OpenOrbis UserService.h / _types/user.h (four int32 IDs).
 * B2 is deliberately not compiled: no verified focus/attachment prototypes. */
#include "ps5log.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#if BACKGROUND_TEST < 1 || BACKGROUND_TEST > 6 || BACKGROUND_TEST == 2
#error Only B1 and B3 through B6 have verified API declarations
#endif
int sceAudioOutInit(void);
int sceAudioOutOpen(int,int,int,uint32_t,uint32_t,uint32_t);
int sceAudioOutSetVolume(int,int,const int32_t *);
int sceAudioOutOutput(int,const void *);
int sceAudioOutClose(int);
#if BACKGROUND_TEST >= 4
struct login_users { int32_t user_id[4]; };
int sceUserServiceInitialize(void *);
int sceUserServiceGetForegroundUser(int32_t *);
int sceUserServiceGetInitialUser(int32_t *);
int sceUserServiceGetLoginUserIdList(struct login_users *);
static int logged_in_user(void) {
    int rc=sceUserServiceInitialize(NULL);
    ps5log("UserServiceInitialize rc=0x%x",rc);
    int32_t foreground=-1,initial=-1;
    struct login_users users={{-1,-1,-1,-1}};
    int fr=sceUserServiceGetForegroundUser(&foreground);
    int ir=sceUserServiceGetInitialUser(&initial);
    int lr=sceUserServiceGetLoginUserIdList(&users);
    ps5log("ForegroundUser rc=0x%x id=0x%x InitialUser rc=0x%x id=0x%x LoginUserIdList rc=0x%x ids=0x%x,0x%x,0x%x,0x%x",
           fr,foreground,ir,initial,lr,users.user_id[0],users.user_id[1],users.user_id[2],users.user_id[3]);
    if(fr>=0&&foreground>=0&&foreground!=0xff)return foreground;
    if(ir>=0&&initial>=0&&initial!=0xff)return initial;
    if(lr>=0)for(unsigned i=0;i<4;i++)
        if(users.user_id[i]>=0&&users.user_id[i]!=0xff)return users.user_id[i];
    return -1;
}
#endif
#define LOG_PORT (9642 + BACKGROUND_TEST)
#define STOP_PORT (LOG_PORT + 1)
static uint64_t ns(void) {
    struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000000000+t.tv_nsec;
}
static void deadline(int sig) {
    (void)sig;static const char text[]="EXIT 124 watchdog\n";
    ps5log_emergency_write(text,sizeof(text)-1);_exit(124);
}
static void finish(int rc) {
    ps5log("EXIT %d",rc);ps5log_flush_wait(1500);_exit(rc);
}
static int control_listener(void) {
    int s=socket(AF_INET,SOCK_STREAM,0);ps5log("control socket rc=%d errno=%d",s,s<0?errno:0);if(s<0)return -1;
    int one=1,rc=setsockopt(s,SOL_SOCKET,SO_REUSEADDR,&one,sizeof(one));ps5log("control reuseaddr rc=%d errno=%d",rc,rc<0?errno:0);
    struct sockaddr_in a={.sin_len=sizeof(a),.sin_family=AF_INET,.sin_port=htons(STOP_PORT),.sin_addr={.s_addr=INADDR_ANY}};
    rc=bind(s,(void *)&a,sizeof(a));ps5log("control bind port=%d rc=%d errno=%d",STOP_PORT,rc,rc<0?errno:0);if(rc<0){close(s);return -1;}
    rc=listen(s,1);ps5log("control listen rc=%d errno=%d",rc,rc<0?errno:0);if(rc<0){close(s);return -1;}
    int flags=fcntl(s,F_GETFL,0);rc=flags<0?-1:fcntl(s,F_SETFL,flags|O_NONBLOCK);
    ps5log("control nonblocking rc=%d errno=%d",rc,rc<0?errno:0);if(rc<0){close(s);return -1;}return s;
}
static void output_codes(unsigned first,const int *codes,unsigned count) {
    char text[192];size_t used=0;
    for(unsigned i=0;i<count;i++) {
        int n=snprintf(text+used,sizeof(text)-used,"%s%x",i?",":"",(unsigned)codes[i]);
        if(n<0||(size_t)n>=sizeof(text)-used){ps5log("output code encoding failed");return;}
        used+=(size_t)n;
    }
    ps5log("Output first_call=%u count=%u rc_hex=%s",first,count,text);
}
int main(void) {
    int log_rc=ps5log_init("audio-background",LOG_PORT);if(log_rc)_exit(1);
    signal(SIGALRM,deadline);signal(SIGPIPE,SIG_IGN);alarm(35);
    const int type=(BACKGROUND_TEST==1||BACKGROUND_TEST==5)?1:(BACKGROUND_TEST==3||BACKGROUND_TEST==6)?127:0;
    const unsigned frequency=type==1?440:type==127?880:660;
    int user=0xff;
#if BACKGROUND_TEST >= 4
    user=logged_in_user();
    if(user<0){ps5log("no logged-in user resolved");finish(2);}
#endif
    ps5log("B%d pid=%d plain_payload=1 log_init_rc=%d type=%d user=0x%x duration20s stop_port=%d",BACKGROUND_TEST,getpid(),log_rc,type,user,STOP_PORT);
    int control=control_listener();if(control<0)finish(1);
    int rc=sceAudioOutInit();ps5log("AudioOutInit rc=%d hex=0x%x",rc,rc);if(rc<0){close(control);finish(1);}
    int h=sceAudioOutOpen(user,type,0,256,48000,1);
    ps5log("Open user=0x%x type=%d index=0 grain=256 rate=48000 format=1 rc=%d hex=0x%x",user,type,h,h);if(h<=0){close(control);finish(1);}
    int32_t volume[8]={0x8000,0x8000,0x8000,0x8000,0x8000,0x8000,0x8000,0x8000};
    rc=sceAudioOutSetVolume(h,3,volume);ps5log("SetVolume rc=%d hex=0x%x",rc,rc);
    if(rc<0){int cr=sceAudioOutClose(h);ps5log("Close rc=%d hex=0x%x",cr,cr);close(control);finish(1);}
    ps5log("START B%d frequency=%u pattern=%s cycle5s",BACKGROUND_TEST,frequency,type==127?"THREE250msbeeps":"TWO500msbeeps");
    uint64_t start=ns(),frame=0;unsigned calls=0,used=0;int codes[16],error=0,stopped=0;int16_t pcm[512];
    while(ns()-start<20000000000ULL) {
        if(calls%16==0){struct pollfd p={control,POLLIN,0};int pr=poll(&p,1,0);if(pr<0&&errno!=EINTR){ps5log("control poll rc=%d errno=%d",pr,errno);error=1;break;}if(pr>0&&(p.revents&POLLIN)){ps5log("control STOP requested");stopped=1;break;}}
        for(unsigned i=0;i<256;i++,frame++) {
            uint64_t cycle=frame%240000;
            int on=type==127?(cycle<60000&&cycle%24000<12000):(cycle<24000||(cycle>=48000&&cycle<72000));
            int16_t sample=on?(int16_t)(4096*sin(2*3.141592653589793*frequency*(double)frame/48000.0)):0;
            pcm[2*i]=pcm[2*i+1]=sample;
        }
        rc=sceAudioOutOutput(h,pcm);codes[used++]=rc;calls++;
        if(used==16){output_codes(calls-used,codes,used);used=0;}
        if(rc<0){error=1;break;}
    }
    if(used)output_codes(calls-used,codes,used);
    ps5log("END B%d calls=%u errors=%d stopped=%d elapsed_ns=%llu",BACKGROUND_TEST,calls,error,stopped,(unsigned long long)(ns()-start));
    rc=sceAudioOutClose(h);ps5log("Close rc=%d hex=0x%x",rc,rc);if(rc<0)error=1;
    close(control);finish(error);
}
