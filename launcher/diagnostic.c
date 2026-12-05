/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include "fs.h"
#include "hbldr.h"
#include "ps5log.h"

/* Same embedded-asset convention as main.c; no installed asset is replaced. */
__asm__(".section .rodata\n.global diagnostic_payload\n.global diagnostic_payload_end\n"
        "diagnostic_payload:\n.incbin \"diagnostic.elf\"\n"
        "diagnostic_payload_end:\n.previous\n");
extern const unsigned char diagnostic_payload[], diagnostic_payload_end[];
int sceUserServiceInitialize(void *param);

#ifdef PS5WL_DIAGNOSTIC_VULKAN_SHA256
__asm__(".section .rodata\n.global diagnostic_vulkan\n.global diagnostic_vulkan_end\n"
        "diagnostic_vulkan:\n.incbin \"diagnostic-vulkan.so\"\n"
        "diagnostic_vulkan_end:\n.previous\n");
extern const unsigned char diagnostic_vulkan[], diagnostic_vulkan_end[];
#define DIAGNOSTIC_LIB_DIR PS5WL_DATA_ROOT "/diagnostic-vulkan"
#else
#define DIAGNOSTIC_LIB_DIR PS5WL_LIB_DIR
#endif

static int stage(char *path, const unsigned char *data, size_t left, bool durable) {
 int fd=mkstemp(path);
 if(fd<0) return -1;
 int error=0;
 if(durable && fchmod(fd,0644)) error=errno;
 while(left && !error) {
  ssize_t count=write(fd,data,left);
  if(count<0 && errno==EINTR) continue;
  if(count<=0) { error=count<0 ? errno : EIO; break; }
  data+=count;
  left-=(size_t)count;
 }
 if(durable && !error && fsync(fd)) error=errno;
 if(close(fd) && !error) error=errno;
 if(error) { unlink(path); errno=error; return -1; }
 return 0;
}

#ifdef PS5WL_DIAGNOSTIC_VULKAN_SHA256
static int stage_vulkan(void) {
 static const char path[]=DIAGNOSTIC_LIB_DIR "/libvulkan.so.1";
 char tmp[]=DIAGNOSTIC_LIB_DIR "/.libvulkan.so.1.XXXXXX";
 if(mkdir(DIAGNOSTIC_LIB_DIR,0755)) {
  struct stat st;
  if(errno!=EEXIST || lstat(DIAGNOSTIC_LIB_DIR,&st)) return -1;
  if(!S_ISDIR(st.st_mode)) { errno=ENOTDIR; return -1; }
 }
 const size_t size=(size_t)(diagnostic_vulkan_end-diagnostic_vulkan);
 if(!fs_file_matches(path,diagnostic_vulkan,size)) {
  if(stage(tmp,diagnostic_vulkan,size,true)) return -1;
  if(!fs_file_matches(tmp,diagnostic_vulkan,size)) { unlink(tmp); errno=EIO; return -1; }
  if(rename(tmp,path)) { int error=errno; unlink(tmp); errno=error; return -1; }
 }
 ps5log("diagnostic Vulkan bytes verified sha256=%s size=%zu",PS5WL_DIAGNOSTIC_VULKAN_SHA256,size);
 return 0;
}
#endif

#ifndef PS5WL_DIAGNOSTIC_SECONDS
#define PS5WL_DIAGNOSTIC_SECONDS 75
#endif
int main(void) {
 syscall(SYS_thr_set_name,-1,"ps5wl-launch-diag");
 if(ps5log_init("ps5wl-launch-diag",9586)) _exit(1);
 signal(SIGPIPE,SIG_IGN);
 int result=1;
 pid_t child=-1;
 char path[]=PS5WL_DATA_ROOT "/ps5wl-diagnostic-XXXXXX";
 /* Same service authorization as main.c, cited to websrv 7748df9
  * src/ps5/sys.c:554-556. Changes only this background driver's credentials. */
 int auth_rc=kernel_set_ucred_authid(-1,0x4801000000000013ULL);
 ps5log("isolated driver pid=%d auth_rc=%d bytes=%zu",getpid(),auth_rc,
        (size_t)(diagnostic_payload_end-diagnostic_payload));
 if(auth_rc) goto done;
 int user_rc=sceUserServiceInitialize(NULL);
 ps5log("sceUserServiceInitialize rc=0x%x",user_rc);
 if(user_rc) goto done;
 if(mkdir(PS5WL_DATA_ROOT,0755) && errno!=EEXIST) {
  ps5log("diagnostic directory failed errno=%d",errno);
  goto done;
 }
#ifdef PS5WL_DIAGNOSTIC_VULKAN_SHA256
 if(stage_vulkan()) { ps5log("diagnostic Vulkan staging failed errno=%d",errno); goto done; }
#endif
 if(stage(path,diagnostic_payload,(size_t)(diagnostic_payload_end-diagnostic_payload),false)) {
  ps5log("diagnostic staging failed errno=%d",errno);
  goto done;
 }
 char *argv[]={path,NULL};
 char *envp[]={"HOME=" PS5WL_DATA_ROOT,"XDG_RUNTIME_DIR=/system_tmp","WAYLAND_DISPLAY=wayland-0",
               "LD_LIBRARY_PATH=" DIAGNOSTIC_LIB_DIR,NULL};
 /* Existing foreground-only loader refuses any already-running BigApp.
  * It copies the ELF before returning; no fork/GPU/budget API is added here. */
 child=hbldr_launch(PS5WL_DATA_ROOT,path,STDERR_FILENO,argv,envp);
 int launch_error=errno;
 int unlink_rc=unlink(path), unlink_error=unlink_rc ? errno : 0;
 ps5log("diagnostic launch child=%d errno=%d staging_unlink=%d errno=%d",
        child,child<0 ? launch_error : 0,unlink_rc,unlink_error);
 if(child<0 || unlink_rc) goto done;
 /* SceSysCore, not this driver, owns the signed child: waitpid is not valid.
  * Do not signal or terminate an application on timeout; coordinator owns it. */
 for(int tick=0;tick<PS5WL_DIAGNOSTIC_SECONDS*10;tick++) {
  if(kill(child,0)<0) {
   if(errno==ESRCH) { result=0; ps5log("diagnostic child=%d disappeared",child); }
   else ps5log("diagnostic child status failed errno=%d",errno);
   goto done;
  }
  usleep(100000);
 }
 ps5log("diagnostic child=%d still present after%d seconds; coordinator cleanup required",child,PS5WL_DIAGNOSTIC_SECONDS);
done:
 ps5log("diagnostic result=%d child=%d",result,child);
 ps5log("EXIT %d",result);
 ps5log_flush_wait(3000);
 /* This is a plain background driver, never the native BigApp body. */
 _exit(result);
}
