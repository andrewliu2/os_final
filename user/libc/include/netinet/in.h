#pragma once
#include <stdint.h>
#include <sys/socket.h>
typedef uint16_t in_port_t;
typedef uint32_t in_addr_t;
struct in_addr { in_addr_t s_addr; };
struct sockaddr_in { uint16_t sin_family; in_port_t sin_port; struct in_addr sin_addr; unsigned char sin_zero[8]; };
#define INADDR_ANY 0
#define INADDR_LOOPBACK 0x7f000001U
static inline uint16_t htons(uint16_t n) { return __builtin_bswap16(n); }
static inline uint16_t ntohs(uint16_t n) { return __builtin_bswap16(n); }
static inline uint32_t htonl(uint32_t n) { return __builtin_bswap32(n); }
static inline uint32_t ntohl(uint32_t n) { return __builtin_bswap32(n); }
