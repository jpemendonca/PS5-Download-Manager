#ifndef UTIL_H
#define UTIL_H

#include <pthread.h>
#include <stddef.h>

/* Milliseconds from a monotonic clock. */
long long now_ms(void);

/* Sleeps for ms milliseconds. */
void sleep_ms(int ms);

/* The console's LAN address: the first IPv4 interface up and not loopback. Returns 1 if found. */
int local_ipv4(char *out, size_t n);

/* The console's firmware as "9.60", or "" off the PS5. */
void console_firmware(char *out, size_t n);

/* Starts a thread with a 512 KB stack, named in log lines. The PS5's default stack is far smaller.
 * Returns 1 on success. */
int thread_start(pthread_t *t, void *(*fn)(void *), void *arg, const char *name);

#endif /* UTIL_H */
