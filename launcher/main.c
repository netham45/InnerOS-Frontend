/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/time.h>
#include <unistd.h>
#include <ps5/kernel.h>
#include "ps5log.h"
#include "hbldr.h"
#include "fs.h"

#define TITLE "PSWL00001"
#define APP "/user/app/" TITLE
#define ROOT PS5WL_DATA_ROOT
#define TARGET ROOT "/bin/ps5wl-compositor.elf"
#define ASSET(name, file) \
 __asm__(".section .rodata\n.global " #name "\n.global " #name "_end\n" \
 #name ":\n.incbin \"" file "\"\n" #name "_end:\n.previous\n"); \
 extern const unsigned char name[], name##_end[]
#ifndef PS5WL_DESKTOP_SESSION
#define PS5WL_DESKTOP_SESSION 0
#endif
#ifndef PS5WL_GPU_VIRGL
#define PS5WL_GPU_VIRGL 0
#endif
#ifndef PS5WL_SSH_FORWARD
#define PS5WL_SSH_FORWARD 0
#endif
#ifndef PS5WL_SCRIPTED_INPUT
#define PS5WL_SCRIPTED_INPUT 0
#endif
#if PS5WL_SCRIPTED_INPUT != 0 && PS5WL_SCRIPTED_INPUT != 1
#error "PS5WL_SCRIPTED_INPUT must be 0 or 1"
#endif
#if PS5WL_SSH_FORWARD != 0 && PS5WL_SSH_FORWARD != 1
#error "PS5WL_SSH_FORWARD must be 0 or 1"
#endif
#ifndef PS5WL_GPU_TEST_ROOT
#define PS5WL_GPU_TEST_ROOT 0
#endif
#if PS5WL_GPU_TEST_ROOT != 0 && PS5WL_GPU_TEST_ROOT != 1
#error "PS5WL_GPU_TEST_ROOT must be 0 or 1"
#endif
#ifndef PS5WL_GPU_TEST_ROOT_IMAGE
#define PS5WL_GPU_TEST_ROOT_IMAGE "/data/lkl/gputest-root.img"
#endif
#ifndef PS5WL_GPU_LOG_VERBOSE
#define PS5WL_GPU_LOG_VERBOSE 0
#endif
#ifndef PS5WL_PROFILE_BENCH_ROOT
#define PS5WL_PROFILE_BENCH_ROOT 0
#endif
#ifndef PS5WL_PROFILE_BENCH_IMAGE
#define PS5WL_PROFILE_BENCH_IMAGE "/data/lkl/bench-root.img"
#endif
#if PS5WL_GPU_TEST_ROOT && PS5WL_PROFILE_BENCH_ROOT
#error "GPU test and profiling bench roots are mutually exclusive"
#endif
#ifndef PS5WL_PROFILE_BENCH_UNDERLYING
#define PS5WL_PROFILE_BENCH_UNDERLYING 0
#endif
#ifndef PS5WL_INSTALL_STARTUP_TRACE
#define PS5WL_INSTALL_STARTUP_TRACE 0
#endif
#if PS5WL_INSTALL_STARTUP_TRACE != 0 && PS5WL_INSTALL_STARTUP_TRACE != 1
#error "PS5WL_INSTALL_STARTUP_TRACE must be 0 or 1"
#endif
#if PS5WL_INSTALL_STARTUP_TRACE
#define INSTALL_STEP(...) ps5log(__VA_ARGS__)
#else
#define INSTALL_STEP(...) ((void)0)
#endif
#ifndef UNINSTALL
ASSET(payload, "payload.elf");
ASSET(demo_payload, "demo.elf");
ASSET(vulkan_payload, "vulkan.so");
ASSET(egl_payload, "egl.so");
ASSET(gl_payload, "gl.so");
ASSET(gallium_payload, "gallium.so");
#if PS5WL_DESKTOP_SESSION
/* Replace a previous demo-only manifest too: an absent file leaves its
 * autostart in place across installer upgrades. Empty is accepted by the
 * compositor's line-oriented parser and launches no native demo. */
static const char autostart[] = "";
#else
static const char autostart[] = ROOT "/bin/ps5wl-demo.elf\n";
#endif
ASSET(icon, "icon0.png");
static const char param[] = "{\"titleId\":\"" TITLE "\",\"applicationCategoryType\":65536,"
 "\"deeplinkUri\":\"http://127.0.0.1:9581/launch\",\"localizedParameters\":{"
 "\"defaultLanguage\":\"en-US\",\"en-US\":{\"titleName\":\"PS5 Wayland\"}}}\n";
#endif
/* API signatures and registration: Payload Manager v0.5.2
 * src/app_installer.c:33-36,51-68,136-175; metadata assets/param.json.
 * Service authid prerequisite: websrv 7748df9 src/ps5/sys.c:554-556. */
int sceAppInstUtilInitialize(void);
int sceAppInstUtilTerminate(void);
int sceAppInstUtilAppInstallAll(void *);
int sceAppInstUtilAppUnInstall(const char *);
int sceUserServiceInitialize(void *);
static volatile sig_atomic_t running = 1;
static void stop(int sig) { (void)sig; running = 0; }

#ifndef UNINSTALL
static int directory(const char *path) {
 INSTALL_STEP("installer startup mkdir begin path=%s", path);
 if (!mkdir(path, 0755)) return 0;
 struct stat st;
 return errno == EEXIST && !stat(path, &st) && S_ISDIR(st.st_mode) ? 0 : -1;
}
static int save(const char *path, const void *data, size_t size) {
 char tmp[512];
 if (snprintf(tmp, sizeof(tmp), "%s.new", path) >= (int)sizeof(tmp)) return -1;
 if (fs_file_matches(path, data, size)) {
  INSTALL_STEP("installer startup save unchanged path=%s bytes=%zu", path, size);
  return 0;
 }
 INSTALL_STEP("installer startup save begin path=%s bytes=%zu", path, size);
 int fd = open(tmp, O_CREAT | O_WRONLY | O_TRUNC, 0755);
 if (fd < 0) return -1;
 const unsigned char *p = data;
 size_t left = size;
 while (left) {
  ssize_t n = write(fd, p, left);
  if (n < 0 && errno == EINTR) continue;
  if (n <= 0) { close(fd); unlink(tmp); return -1; }
  p += n; left -= n;
 }
 INSTALL_STEP("installer startup save write done path=%s", path);
 int rc = fsync(fd);
 INSTALL_STEP("installer startup save fsync end path=%s rc=%d errno=%d", path, rc, errno);
 if (close(fd)) rc = -1;
 if (!rc) rc = rename(tmp, path);
 if (rc) unlink(tmp);
 INSTALL_STEP("installer startup save end path=%s rc=%d errno=%d", path, rc, errno);
 return rc;
}
#if PS5WL_SCRIPTED_INPUT
/* Only an explicitly opted-in installer provisions this fixed recipe.
 * Never write it to a log or expose it in HTTP responses. */
static int install_recipe(void) {
 static const char recipe[] =
  "wait greeter\nlogin ubuntu/lkl-g-k1\nkey Enter\nwait kwin\n"
  "key Alt+Space\ntext glxgears\nkey Enter\n"
  "key Alt+Space\ntext vkcube\nkey Enter\nwait vkcube\n"
  "key Alt+Space\ntext konsole --hold -e glxinfo\nkey Enter\n"
  "delay 90\nlogout\nwait greeter\n";
 if (fs_file_matches(ROOT "/script-input.recipe", recipe, sizeof(recipe)-1)) {
  INSTALL_STEP("installer startup script unchanged");
  return 0;
 }
 const char *tmp=ROOT "/script-input.recipe.new";
 INSTALL_STEP("installer startup script begin path=%s bytes=%zu", tmp, sizeof(recipe)-1);
 int fd=open(tmp,O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW,0600);
 if(fd<0) return -1; /* never silently reuse a stale installer recipe */
 size_t at=0;
 while(at<sizeof(recipe)-1) {
  ssize_t n=write(fd,recipe+at,sizeof(recipe)-1-at);
  if(n<0 && errno==EINTR) continue;
  if(n<=0) {close(fd); unlink(tmp); return -1;}
  at+=(size_t)n;
 }
 int rc=fsync(fd);
 INSTALL_STEP("installer startup script fsync end rc=%d errno=%d", rc, errno);
 if(close(fd)) rc=-1;
 if(!rc) rc=rename(tmp,ROOT "/script-input.recipe");
 if(rc) unlink(tmp);
 INSTALL_STEP("installer startup script end rc=%d errno=%d", rc, errno);
 return rc;
}
#endif

static int install(void) {
 if (directory(ROOT) || directory(ROOT "/bin") || directory(APP) || directory(APP "/sce_sys")) return -1;
 if (strcmp(PS5WL_LIB_DIR, ROOT) && directory(PS5WL_LIB_DIR)) return -1;
 INSTALL_STEP("installer startup directories ready");
#if PS5WL_SCRIPTED_INPUT
 if (install_recipe()) return -1;
 INSTALL_STEP("installer startup scripted-input ready");
#endif
 if (save(PS5WL_LIB_DIR "/libvulkan.so.1", vulkan_payload, vulkan_payload_end-vulkan_payload) ||
     save(PS5WL_LIB_DIR "/libgallium-26.2.0.so", gallium_payload, gallium_payload_end-gallium_payload) ||
     save(PS5WL_LIB_DIR "/libEGL.so.1", egl_payload, egl_payload_end-egl_payload) ||
     save(PS5WL_LIB_DIR "/libGL.so.1", gl_payload, gl_payload_end-gl_payload) ||
     save(ROOT "/bin/ps5wl-demo.elf", demo_payload, demo_payload_end-demo_payload) ||
     save(TARGET, payload, payload_end-payload) ||
     save(ROOT "/autostart.txt", autostart, sizeof(autostart)-1) ||
     save(APP "/sce_sys/param.json", param, sizeof(param)-1) ||
     save(APP "/sce_sys/icon0.png", icon, icon_end-icon)) return -1;
 ps5log("installed demo bytes=%zu autostart=%s", (size_t)(demo_payload_end-demo_payload),
        PS5WL_DESKTOP_SESSION ? "disabled (guest desktop only)" : ROOT "/bin/ps5wl-demo.elf");
 ps5log("installed Vulkan driver bytes=%zu path=%s", (size_t)(vulkan_payload_end-vulkan_payload),
        PS5WL_LIB_DIR "/libvulkan.so.1");
 ps5log("installed hardware GL libraries gallium=%zu EGL=%zu GL=%zu path=%s",
        (size_t)(gallium_payload_end-gallium_payload),
        (size_t)(egl_payload_end-egl_payload),
        (size_t)(gl_payload_end-gl_payload), PS5WL_LIB_DIR);
 INSTALL_STEP("installer startup title registration begin title=%s", TITLE);
 uint32_t handle;
 int (*install_dir)(const char *, const char *, void *) = NULL;
 if (!kernel_dynlib_handle(-1, "libSceAppInstUtil.sprx", &handle))
  install_dir = (void *)kernel_dynlib_resolve(-1, handle, "Wudg3Xe3heE");
 int rc = install_dir ? install_dir(TITLE, "/user/app/", NULL) : sceAppInstUtilAppInstallAll(NULL);
 ps5log("register title=%s method=%s rc=0x%x bytes=%zu", TITLE,
        install_dir ? "AppInstallTitleDir" : "AppInstallAll", rc, (size_t)(payload_end-payload));
 return rc ? -1 : 0;
}
static void reply(int fd, const char *status, const char *body) {
 char header[256];
 int n = snprintf(header, sizeof(header), "HTTP/1.1 %s\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %zu\r\nConnection: close\r\nCache-Control: no-store\r\n\r\n", status, strlen(body));
 const char *parts[] = {header, body};
 size_t sizes[] = {(size_t)n, strlen(body)};
 for (int part=0; part<2; part++) {
  const char *p=parts[part]; size_t left=sizes[part];
  while(left) { ssize_t sent=send(fd,p,left,0); if(sent<0 && errno==EINTR) continue; if(sent<=0) return; p+=sent; left-=sent; }
 }
}
#if PS5WL_SCRIPTED_INPUT
static int forward_recipe(void) {
 char data[2049];
 int file=open(ROOT "/script-input.recipe",O_RDONLY|O_NOFOLLOW);
 if(file<0) return -1;
 struct stat st;
 if(fstat(file,&st) || !S_ISREG(st.st_mode) || (st.st_mode & 0077) ||
    st.st_size <= 0 || st.st_size > 2048) { close(file); return -1; }
 size_t at=0;
 while(at<(size_t)st.st_size) {
  ssize_t n=read(file,data+at,(size_t)st.st_size-at);
  if(n<0 && errno==EINTR) continue;
  if(n<=0) {close(file); return -1;}
  at+=(size_t)n;
 }
 close(file);
 int fd=socket(AF_UNIX,SOCK_STREAM,0);
 if(fd<0) return -1;
 struct timeval timeout={.tv_sec=3};
 setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));
 setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));
 struct sockaddr_un addr={.sun_family=AF_UNIX};
 strcpy(addr.sun_path,ROOT "/script-input.sock");
 if(connect(fd,(void *)&addr,sizeof(addr))) {close(fd); return -1;}
 at=0;
 while(at<(size_t)st.st_size) {
  ssize_t n=send(fd,data+at,(size_t)st.st_size-at,0);
  if(n<0 && errno==EINTR) continue;
  if(n<=0) {close(fd); return -1;}
  at+=(size_t)n;
 }
 shutdown(fd,SHUT_WR);
 char accepted=0;
 int rc=recv(fd,&accepted,1,0)==1 && accepted=='Y' ? 0 : -1;
 close(fd);
 memset(data,0,sizeof(data));
 return rc;
}
#endif
static int serve(int sock) {
 pid_t child = -1;
 static char *argv[] = {TARGET, NULL};
 static char *envp[] = {"HOME=" ROOT, "XDG_RUNTIME_DIR=/system_tmp",
  "WAYLAND_DISPLAY=wayland-0",
#if PS5WL_SCRIPTED_INPUT
  "PS5WL_SCRIPTED_INPUT=1",
#endif
#if PS5WL_SSH_FORWARD
  /* Native app only. The BOOT recipe refuses to expose guest sshd otherwise. */
  "PS5WL_SSH_FORWARD=1",
#endif
#if PS5WL_GPU_VIRGL
  "PS5WL_GPU_VIRGL=1",
  /* PS5 SDK rtld ignores RUNPATH for nested Mesa DT_NEEDED entries. P8
   * proved native /data DSOs load with this path; guest env stays stock. */
  "LD_LIBRARY_PATH=" PS5WL_LIB_DIR,
  /* Native renderer diagnostics only; never enter the stock guest. */
#if PS5WL_GPU_LOG_VERBOSE
  "MESA_DEBUG=1", "LIBGL_DEBUG=verbose", "EGL_LOG_LEVEL=debug",
#endif
#endif
#if PS5WL_PROFILE_BENCH_ROOT
  "PS5WL_LKL_ROOT_IMG=" PS5WL_PROFILE_BENCH_IMAGE, "PS5WL_PROFILE_GUEST=1",
#endif
#if PS5WL_GPU_TEST_ROOT
  /* Only this native PS5 session selects the independent custom GPU test
   * image; the user's stock /data/lkl/root.img is never changed. */
  "PS5WL_LKL_ROOT_IMG=" PS5WL_GPU_TEST_ROOT_IMAGE,
#endif
#if PS5WL_PROFILE_BENCH_UNDERLYING
  "PS5WL_LKL_TRY_UNDERLYING=1",
#endif
  NULL};
 while (running) {
  int fd = accept(sock, NULL, NULL);
  if (fd < 0) { if(errno == EINTR) continue; return -1; }
  struct timeval timeout = {.tv_sec=3};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
  char buf[2048]; size_t used=0;
  while(used<sizeof(buf)-1) {
   ssize_t n=recv(fd,buf+used,sizeof(buf)-1-used,0);
   if(n<=0) break;
   used+=n; buf[used]=0;
   if(strstr(buf,"\r\n\r\n")) break;
  }
  buf[used]=0;
  if (!strncmp(buf, "GET /launch HTTP/1.", 18)) {
   if (child > 0 && !kill(child, 0)) {
    reply(fd,"200 OK","<h1>PS5 Wayland is already running</h1><p>Return to the PS5 Wayland foreground app.</p>");
    close(fd); continue;
   }
   ps5log("launch HTTP request; foreground launch target=%s", TARGET);
   reply(fd,"200 OK","<h1>Starting PS5 Wayland</h1><p>The foreground app will replace this browser. Close any running game first. Logs: port 9580.</p>");
   close(fd);
   child=hbldr_launch(ROOT,TARGET,STDERR_FILENO,argv,envp);
   ps5log("foreground launch result pid=%d errno=%d", (int)child, errno);
#if PS5WL_SCRIPTED_INPUT
  } else if (!strncmp(buf,"POST /input/run HTTP/1.",sizeof("POST /input/run HTTP/1.")-1) &&
      strstr(buf,"\r\nX-PS5WL-Input: 1\r\n") &&
      strstr(buf,"\r\nContent-Length: 0\r\n") &&
      child>0 && !kill(child,0)) {
   int rc=forward_recipe();
   reply(fd,rc ? "409 Conflict" : "202 Accepted",
      rc ? "Script not accepted; compositor unavailable, busy or recipe invalid." :
      "Script accepted. Follow compositor logs for completion.");
#endif
  } else {
   reply(fd,"404 Not Found","<h1>PS5 Wayland</h1><a href='/launch'>Launch</a>"); close(fd);
  }
 }
 return 0;
}
#endif

int main(void) {
 syscall(SYS_thr_set_name, -1,
#ifdef UNINSTALL
 "ps5wl-uninstall.elf"
#else
 "ps5wl-install.elf"
#endif
 );
 if (ps5log_init("ps5wl-launcher", 9580)) return 1;
 INSTALL_STEP("installer main entered pid=%d log_port=9580", getpid());
#if PS5WL_INSTALL_STARTUP_TRACE
 if (ps5log_wait_client(15000)) {
  ps5log("installer startup logger client timeout errno=%d; refusing install", errno);
  ps5log_flush_wait(30000);
  return 1;
 }
 INSTALL_STEP("installer startup logger client connected; installing only after observer attaches");
#endif
#if PS5WL_PROFILE_BENCH_ROOT
 ps5log("profile guest image=%s (user root.img untouched)", PS5WL_PROFILE_BENCH_IMAGE);
#endif
 ps5log("started pid=%d uid=%u firmware=0x%08x mode=%s", getpid(), getuid(), kernel_get_fw_version(),
#ifdef UNINSTALL
 "uninstall"
#else
 "install/server"
#endif
 );
 signal(SIGPIPE,SIG_IGN);
 INSTALL_STEP("installer startup authid begin");
 uint64_t old_authid=kernel_get_ucred_authid(-1);
 int credential_rc=kernel_set_ucred_authid(-1,0x4801000000000013ULL);
 ps5log("launcher authid previous=0x%llx set_rc=%d effective_uid=%u",
        (unsigned long long)old_authid,credential_rc,geteuid());
 if(credential_rc) { ps5log_flush_wait(30000); return 1; }
 signal(SIGINT,stop); signal(SIGTERM,stop);
 INSTALL_STEP("installer startup appinst initialize begin");
 int rc=sceAppInstUtilInitialize();
 ps5log("sceAppInstUtilInitialize rc=0x%x",rc);
 if(rc) { ps5log_flush_wait(30000); return 1; }
#ifdef UNINSTALL
 rc=sceAppInstUtilAppUnInstall(TITLE);
 ps5log("unregister title=%s rc=0x%x",TITLE,rc);
 {
  const char *files[]={APP "/sce_sys/icon0.png", APP "/sce_sys/param.json", TARGET, TARGET ".new",
   ROOT "/bin/ps5wl-demo.elf", ROOT "/bin/ps5wl-demo.elf.new",
   PS5WL_LIB_DIR "/libvulkan.so.1", PS5WL_LIB_DIR "/libvulkan.so.1.new",
   PS5WL_LIB_DIR "/libgallium-26.2.0.so", PS5WL_LIB_DIR "/libgallium-26.2.0.so.new",
   PS5WL_LIB_DIR "/libEGL.so.1", PS5WL_LIB_DIR "/libEGL.so.1.new",
   PS5WL_LIB_DIR "/libGL.so.1", PS5WL_LIB_DIR "/libGL.so.1.new",
   ROOT "/autostart.txt", ROOT "/autostart.txt.new",
   ROOT "/script-input.recipe", ROOT "/script-input.recipe.new", ROOT "/script-input.sock"};
  for(size_t i=0;i<sizeof(files)/sizeof(files[0]);i++) if(unlink(files[i]) && errno!=ENOENT) { ps5log("unlink %s errno=%d",files[i],errno); rc=-1; }
  const char *dirs[]={APP "/sce_sys",APP,ROOT "/bin",
   strcmp(PS5WL_LIB_DIR,ROOT) ? PS5WL_LIB_DIR : NULL,ROOT};
  for(size_t i=0;i<sizeof(dirs)/sizeof(dirs[0]);i++) {
   if(!dirs[i]) continue;
   int result=rmdir(dirs[i]), error=errno;
   if(result && error!=ENOENT) {
    ps5log("rmdir %s errno=%d (unrelated files retained)",dirs[i],error);
    if(error!=ENOTEMPTY) rc=-1;
   }
  }
  if(hbldr_remove()) rc=-1;
 }
 sceAppInstUtilTerminate();
 ps5log("uninstall complete rc=%d",rc);
 ps5log_flush_wait(30000);
 return rc ? 1 : 0;
#else
 INSTALL_STEP("installer startup HTTP9581 socket/bind/listen begin");
 int sock=socket(AF_INET,SOCK_STREAM,0);
 struct sockaddr_in addr={.sin_family=AF_INET,.sin_port=htons(9581),.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
 if(sock<0 || bind(sock,(void *)&addr,sizeof(addr)) || listen(sock,8)) {
  ps5log("loopback 9581 unavailable errno=%d; stop existing receipt-owned installer before updating",errno);
  if(sock>=0) close(sock);
  sceAppInstUtilTerminate(); ps5log_flush_wait(30000); return 1;
 }
 INSTALL_STEP("installer startup install begin");
 rc=install();
 ps5log("install result=%d errno=%d stable_target=%s",rc,errno,TARGET);
 sceAppInstUtilTerminate();
 if(!rc) {
  INSTALL_STEP("installer startup user-service initialize begin");
  int priority=256;
  rc=sceUserServiceInitialize(&priority);
  ps5log("sceUserServiceInitialize rc=0x%x; ready http=127.0.0.1:9581 logs=9580",rc);
  if(!rc) rc=serve(sock);
 }
 close(sock); ps5log_flush_wait(30000); return rc ? 1 : 0;
#endif
}
