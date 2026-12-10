#include "util.h"
#include "log.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifdef __PROSPERO__
#include <ps5/kernel.h>
#endif

long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void sleep_ms(int ms)
{
    if (ms > 0) usleep((useconds_t)ms * 1000);
}

void console_firmware(char *out, size_t n)
{
#ifdef __PROSPERO__
    uint32_t fw = kernel_get_fw_version();
    snprintf(out, n, "%x.%02x", (fw >> 24) & 0xFF, (fw >> 16) & 0xFF);
#else
    if (n) out[0] = 0;
#endif
}

int local_ipv4(char *out, size_t n)
{
    struct ifaddrs *list, *ifa;
    int found = 0;
    if (getifaddrs(&list) != 0) return 0;
    for (ifa = list; ifa && !found; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK)) continue;
        found = inet_ntop(AF_INET, &((struct sockaddr_in *)ifa->ifa_addr)->sin_addr, out, (socklen_t)n) != NULL;
    }
    freeifaddrs(list);
    return found;
}

#define THREAD_STACK (512 * 1024)

typedef struct {
    void *(*fn)(void *);
    void *arg;
    const char *name;
} thread_boot_t;

static void *thread_boot(void *p)
{
    thread_boot_t b = *(thread_boot_t *)p;
    free(p);
    log_thread_name(b.name);
    return b.fn(b.arg);
}

int thread_start(pthread_t *t, void *(*fn)(void *), void *arg, const char *name)
{
    thread_boot_t *b = malloc(sizeof(*b));
    if (!b) return 0;
    b->fn = fn;
    b->arg = arg;
    b->name = name;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, THREAD_STACK);
    int err = pthread_create(t, &attr, thread_boot, b);
    pthread_attr_destroy(&attr);
    if (err != 0) {
        free(b);
        log_line("thread: %s not started (error %d)", name, err);
        return 0;
    }
    return 1;
}
