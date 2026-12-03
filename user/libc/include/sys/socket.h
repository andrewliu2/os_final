#pragma once
#include <sys/types.h>

typedef unsigned int socklen_t;
#define AF_INET 2
#define SOCK_DGRAM 2
#define MSG_DONTWAIT 0x40
struct sockaddr { unsigned short sa_family; char sa_data[14]; };
__BEGIN_DECLS
int socket(int domain, int type, int protocol);
int bind(int fd, const struct sockaddr *address, socklen_t length);
ssize_t sendto(int fd, const void *buffer, size_t length, int flags, const struct sockaddr *address, socklen_t address_length);
ssize_t recvfrom(int fd, void *buffer, size_t length, int flags, struct sockaddr *address, socklen_t *address_length);
__END_DECLS
