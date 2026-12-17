#pragma once

#include <sys/types.h>

#ifndef SEEK_SET
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#endif

#define F_OK 0
#define R_OK 4
#define W_OK 2
#define X_OK 1

ssize_t read(int fd, void *buf, usize len);
ssize_t write(int fd, const void *buf, usize len);
int close(int fd);
off_t lseek(int fd, off_t offset, int whence);
int pipe(int fds[2]);
int pipe2(int fds[2], int flags);
int dup2(int oldfd, int newfd);
pid_t fork(void);
int execv(const char *path, const char *const argv[]);
int chdir(const char *path);
char *getcwd(char *buf, usize size);
int unlink(const char *path);
void *sbrk(intptr_t incr);
int usleep(unsigned int usec);
int isatty(int fd);
int access(const char *path, int mode);
pid_t getpid(void);
