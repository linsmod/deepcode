#ifndef CMOCK_WIN_COMPAT_H
#define CMOCK_WIN_COMPAT_H
#ifdef _WIN32
typedef struct { void *si_addr; } siginfo_t;
#endif
#endif
