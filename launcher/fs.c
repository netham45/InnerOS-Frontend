/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "fs.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
uint8_t *fs_readfile(const char *path, size_t *size) {
 int fd=open(path,O_RDONLY);
 if(fd<0) return NULL;
 struct stat st;
 if(fstat(fd,&st) || st.st_size<=0 || st.st_size>512*1024*1024) { close(fd); return NULL; }
 size_t len=(size_t)st.st_size, used=0;
 uint8_t *buf=malloc(len);
 if(!buf) { close(fd); return NULL; }
 while(used<len) {
  ssize_t n=read(fd,buf+used,len-used);
  if(n<0 && errno==EINTR) continue;
  if(n<=0) { free(buf); close(fd); return NULL; }
  used+=n;
 }
 close(fd);
 if(size) *size=len;
 return buf;
}
/* True when path is a regular file holding exactly these bytes: the installer then leaves it alone instead of rewriting megabytes of
 * driver libraries (create, write, fsync, rename on the console's /data) at every run. */
int fs_file_matches(const char *path, const void *data, size_t size) {
 int fd=open(path,O_RDONLY|O_NOFOLLOW);
 if(fd<0) return 0;
 struct stat st;
 if(fstat(fd,&st) || !S_ISREG(st.st_mode) || (uint64_t)st.st_size!=size) { close(fd); return 0; }
 unsigned char chunk[65536];
 const unsigned char *want=data;
 size_t at=0;
 while(at<size) {
  size_t n=size-at<sizeof(chunk)?size-at:sizeof(chunk);
  ssize_t got=read(fd,chunk,n);
  if(got<0 && errno==EINTR) continue;
  if(got<=0 || memcmp(chunk,want+at,(size_t)got)) { close(fd); return 0; }
  at+=(size_t)got;
 }
 close(fd);
 return 1;
}
