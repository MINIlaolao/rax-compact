#ifndef COMPAT_SYS_TIME_H
#define COMPAT_SYS_TIME_H

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>

static inline int gettimeofday(struct timeval *tp, void *tzp) {
    (void)tzp;
    FILETIME ft;
    ULARGE_INTEGER ui;
    GetSystemTimeAsFileTime(&ft);
    ui.LowPart = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    /* Convert 100-ns intervals since 1601-01-01 to Unix epoch 1970-01-01. */
    unsigned long long us = (ui.QuadPart - 116444736000000000ULL) / 10ULL;
    tp->tv_sec = (long)(us / 1000000ULL);
    tp->tv_usec = (long)(us % 1000000ULL);
    return 0;
}
#endif

#endif
