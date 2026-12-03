#pragma once

#include <sys/types.h>

#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

__BEGIN_DECLS
extern char **environ;
ssize_t read(int fd, void *buf, size_t count);
ssize_t write(int fd, const void *buf, size_t count);
int close(int fd);
int dup3(int oldfd, int newfd, int flags);
int pipe2(int pipefd[2], int flags);
int chdir(const char *path);
char *getcwd(char *buf, size_t size);
off_t lseek(int fd, off_t offset, int whence);
pid_t fork(void);
pid_t getpid(void);
pid_t getppid(void);
pid_t gettid(void);
int execve(const char *path, char *const argv[], char *const envp[]);
int execveat(int dirfd, const char *path, char *const argv[],
             char *const envp[], int flags);
int execv(const char *path, char *const argv[]);
long syscall(long number, ...);
// Ours (kernel/syscall/netdev.cc): the e1000's MAC address (-1, errno
// ENODEV without a card), and the share of received frames the driver drops
// on purpose (returns the old share; -1 only reads it).
int getmac(unsigned char mac[6]);
int net_drop(int percent);
__attribute__((noreturn)) void _exit(int status);
__END_DECLS
