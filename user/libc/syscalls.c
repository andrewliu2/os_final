#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include <time.h>

int errno;
char **environ;

long __syscall_result(long result) {
  if ((unsigned long)result >= (unsigned long)-4095) {
    errno = (int)-result;
    return -1;
  }
  return result;
}

ssize_t read(int fd, void *buf, size_t count) {
  return syscall(SYS_read, fd, buf, count);
}

ssize_t write(int fd, const void *buf, size_t count) {
  return syscall(SYS_write, fd, buf, count);
}

int open(const char *path, int flags, ...) {
  mode_t mode = 0;
  if (flags & O_CREAT) {
    va_list args;
    va_start(args, flags);
    mode = va_arg(args, mode_t);
    va_end(args);
  }
  return (int)syscall(SYS_open, path, flags, mode);
}

int openat(int dirfd, const char *path, int flags, ...) {
  mode_t mode = 0;
  if (flags & O_CREAT) {
    va_list args;
    va_start(args, flags);
    mode = va_arg(args, mode_t);
    va_end(args);
  }
  return (int)syscall(SYS_openat, dirfd, path, flags, mode);
}

int close(int fd) { return (int)syscall(SYS_close, fd); }

off_t lseek(int fd, off_t offset, int whence) {
  return syscall(SYS_lseek, fd, offset, whence);
}

void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset) {
  return (void *)syscall(SYS_mmap, addr, length, prot, flags, fd, offset);
}

int munmap(void *addr, size_t length) {
  return (int)syscall(SYS_munmap, addr, length);
}

pid_t fork(void) { return (pid_t)syscall(SYS_fork); }
pid_t getpid(void) { return (pid_t)syscall(SYS_getpid); }
pid_t getppid(void) { return (pid_t)syscall(SYS_getppid); }
pid_t gettid(void) { return (pid_t)syscall(SYS_gettid); }

int execve(const char *path, char *const argv[], char *const envp[]) {
  return (int)syscall(SYS_execve, path, argv, envp);
}

int execveat(int dirfd, const char *path, char *const argv[],
             char *const envp[], int flags) {
  return (int)syscall(SYS_execveat, dirfd, path, argv, envp, flags);
}

int execv(const char *path, char *const argv[]) {
  return execve(path, argv, environ);
}

pid_t wait4(pid_t pid, int *status, int options, struct rusage *usage) {
  return (pid_t)syscall(SYS_wait4, pid, status, options, usage);
}

pid_t waitpid(pid_t pid, int *status, int options) {
  return wait4(pid, status, options, NULL);
}

int reboot(int command) {
  return (int)syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
                      command, NULL);
}

int sched_yield(void) { return (int)syscall(SYS_sched_yield); }

void _exit(int status) {
  syscall(SYS_exit_group, status);
  __builtin_trap();
}

void exit(int status) { _exit(status); }
void _Exit(int status) { _exit(status); }

#include <signal.h>
extern void __signal_restorer(void);
int sigemptyset(sigset_t *set) { *set = 0; return 0; }
int sigaddset(sigset_t *set, int signal) {
  if (signal < 1 || signal > 64) { errno = EINVAL; return -1; }
  *set |= 1UL << (signal - 1); return 0;
}
int sigaction(int signal, const struct sigaction *action, struct sigaction *old) {
  if (action == NULL) return (int)syscall(13, signal, NULL, old, 8);
  struct sigaction copy = *action;
  if (!(copy.sa_flags & SA_RESTORER)) {
    copy.sa_flags |= SA_RESTORER;
    copy.sa_restorer = __signal_restorer;
  }
  return (int)syscall(13, signal, &copy, old, 8);
}
int kill(pid_t pid, int signal) { return (int)syscall(62, pid, signal); }
unsigned int alarm(unsigned int seconds) { return (unsigned int)syscall(37, seconds); }

int dup3(int oldfd, int newfd, int flags) { return (int)syscall(SYS_dup3, oldfd, newfd, flags); }
int pipe2(int pipefd[2], int flags) { return (int)syscall(SYS_pipe2, pipefd, flags); }
int chdir(const char *path) { return (int)syscall(SYS_chdir, path); }
char *getcwd(char *buf, size_t size) {
  return syscall(SYS_getcwd, buf, size) < 0 ? NULL : buf;
}
int clock_gettime(clockid_t clock, struct timespec *tp) {
  return (int)syscall(SYS_clock_gettime, clock, tp);
}

int nanosleep(const struct timespec *request, struct timespec *remaining) {
  return (int)syscall(SYS_nanosleep, request, remaining);
}

#include <sys/socket.h>
int socket(int domain, int type, int protocol) { return (int)syscall(41, domain, type, protocol); }
int bind(int fd, const struct sockaddr *address, socklen_t length) { return (int)syscall(49, fd, address, length); }
ssize_t sendto(int fd, const void *buffer, size_t length, int flags, const struct sockaddr *address, socklen_t address_length) { return syscall(44, fd, buffer, length, flags, address, address_length); }
ssize_t recvfrom(int fd, void *buffer, size_t length, int flags, struct sockaddr *address, socklen_t *address_length) { return syscall(45, fd, buffer, length, flags, address, address_length); }

int getmac(unsigned char mac[6]) { return (int)syscall(SYS_getmac, mac); }

int net_drop(int percent) { return (int)syscall(SYS_net_drop, percent); }
