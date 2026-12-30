/* net_sim.c - the app's sockets, on the simulated 192.168.4.0/24 network.
 *
 * Sockets are ordinary Linux sockets. What the app sends to a station,
 * 192.168.4.x:port, goes to that station's host address, 127.0.0.1:port by
 * default, but only while the station is joined. Otherwise UDP disappears and
 * TCP connections time out, as they would on the air. In the other direction, a
 * server in the app listens on 127.0.0.1, and only hears programs whose address
 * belongs to a joined station; the app sees them as 192.168.4.x.
 *
 * The calls that can block give the CPU to other tasks while they wait. In the
 * Linux port of FreeRTOS a task blocked in the kernel still counts as running. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sim_hw.h"
#include "sim_net.h"

int __real_connect(int fd, const struct sockaddr *a, socklen_t len);
ssize_t __real_send(int fd, const void *buf, size_t len, int flags);
ssize_t __real_sendto(int fd, const void *buf, size_t len, int flags, const struct sockaddr *a, socklen_t alen);
ssize_t __real_recv(int fd, void *buf, size_t len, int flags);
ssize_t __real_recvfrom(int fd, void *buf, size_t len, int flags, struct sockaddr *a, socklen_t *alen);
int __real_select(int n, fd_set *r, fd_set *w, fd_set *e, struct timeval *t);
int __real_bind(int fd, const struct sockaddr *a, socklen_t len);
int __real_accept(int fd, struct sockaddr *a, socklen_t *len);
int __real_close(int fd);

volatile double g_sim_net_loss;

/* What we know about the app's sockets, by descriptor. */
static struct {
    uint32_t ip;            /* the station a TCP socket is connected to, 0 = none */
    bool void_;             /* connecting to nobody */
    bool reset;             /* the station went away */
} s_fd[1024];

static bool ours(int fd)
{
    return fd >= 0 && fd < 1024 && xTaskGetSchedulerState() == taskSCHEDULER_RUNNING;
}

static bool on_wifi(const struct sockaddr *a)
{
    return a && a->sa_family == AF_INET &&
           (((const struct sockaddr_in *)a)->sin_addr.s_addr & htonl(0xffffff00)) == htonl(0xc0a80400u);
}

static bool nonblocking(int fd, int flags)
{
    return (flags & MSG_DONTWAIT) || (fcntl(fd, F_GETFL) & O_NONBLOCK);
}

static int fail(int err)
{
    errno = err;
    return -1;
}

void sim_net_station_gone(uint32_t ip)
{
    for (int i = 0; i < 1024; i++) {
        if (s_fd[i].ip == ip) {
            s_fd[i].reset = true;
        }
    }
}

int __wrap_connect(int fd, const struct sockaddr *a, socklen_t len)
{
    if (!ours(fd) || !on_wifi(a)) {
        return __real_connect(fd, a, len);
    }
    struct sockaddr_in to = *(const struct sockaddr_in *)a;
    uint32_t ip = to.sin_addr.s_addr;
    memset(&s_fd[fd], 0, sizeof(s_fd[fd]));
    if (!sim_net_station(ip, &to.sin_addr.s_addr)) {
        if (nonblocking(fd, 0)) {
            s_fd[fd].void_ = true;
            return fail(EINPROGRESS);
        }
        vTaskDelay(pdMS_TO_TICKS(18000));       /* lwIP gives up after its SYN retries */
        return fail(ETIMEDOUT);
    }
    s_fd[fd].ip = ip;
    int r;
    do {
        r = __real_connect(fd, (struct sockaddr *)&to, sizeof(to));     /* local, so immediate */
    } while (r < 0 && errno == EINTR);
    return r;
}

static bool lost(void)
{
    static unsigned seed = 1;
    return g_sim_net_loss > 0 && rand_r(&seed) < g_sim_net_loss / 100.0 * RAND_MAX;
}

ssize_t __wrap_sendto(int fd, const void *buf, size_t len, int flags, const struct sockaddr *a, socklen_t alen)
{
    if (!ours(fd) || !on_wifi(a)) {
        return __real_sendto(fd, buf, len, flags, a, alen);
    }
    struct sockaddr_in to = *(const struct sockaddr_in *)a;
    if (!sim_net_station(to.sin_addr.s_addr, &to.sin_addr.s_addr) || lost()) {
        g_pool->wifi.udp_dropped++;
        return len;         /* the sender of a datagram never finds out */
    }
    ssize_t n;
    do {
        n = __real_sendto(fd, buf, len, flags | MSG_NOSIGNAL, (struct sockaddr *)&to, sizeof(to));
    } while (n < 0 && errno == EINTR);
    if (n < 0 && errno == ECONNREFUSED) {       /* nobody listens there; lwIP would not tell */
        g_pool->wifi.udp_dropped++;
        return len;
    }
    if (n >= 0) {
        g_pool->wifi.udp_tx++;
    }
    return n;
}

ssize_t __wrap_send(int fd, const void *buf, size_t len, int flags)
{
    if (!ours(fd)) {
        return __real_send(fd, buf, len, flags);
    }
    if (s_fd[fd].reset) {
        return fail(ECONNRESET);
    }
    if (s_fd[fd].void_) {
        return fail(ENOTCONN);
    }
    bool wait = !nonblocking(fd, flags);
    size_t done = 0;
    for (;;) {
        ssize_t n = __real_send(fd, (const char *)buf + done, len - done, flags | MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            done += n;
            if (s_fd[fd].ip) {
                g_pool->wifi.tcp_tx_bytes += n;
            }
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (done == len || !wait || (n < 0 && errno != EAGAIN)) {
            return done ? (ssize_t)done : n;
        }
        if (s_fd[fd].reset) {
            return fail(ECONNRESET);
        }
        vTaskDelay(1);
    }
}

/* How long a blocking call on this socket may take, in ticks. */
static TickType_t receive_limit(int fd)
{
    struct timeval tv = {0};
    socklen_t len = sizeof(tv);
    getsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, &len);
    return tv.tv_sec || tv.tv_usec ? pdMS_TO_TICKS(tv.tv_sec * 1000 + tv.tv_usec / 1000) : portMAX_DELAY;
}

static void give_address(const struct sockaddr_in *from, struct sockaddr *a, socklen_t *len)
{
    if (a && len) {
        memcpy(a, from, *len < sizeof(*from) ? *len : sizeof(*from));
        *len = sizeof(*from);
    }
}

ssize_t __wrap_recvfrom(int fd, void *buf, size_t len, int flags, struct sockaddr *a, socklen_t *alen)
{
    if (!ours(fd)) {
        return __real_recvfrom(fd, buf, len, flags, a, alen);
    }
    int type = 0;
    socklen_t tl = sizeof(type);
    getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl);
    TickType_t limit = receive_limit(fd), start = xTaskGetTickCount();
    bool wait = !nonblocking(fd, flags);
    for (;;) {
        if (s_fd[fd].reset) {
            return fail(ECONNRESET);
        }
        struct sockaddr_in from = {0};
        socklen_t fl = sizeof(from);
        ssize_t n = __real_recvfrom(fd, buf, len, flags | MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
        if (n >= 0) {
            if (type == SOCK_DGRAM) {
                if (!sim_net_from_host(from.sin_addr.s_addr, &from.sin_addr.s_addr) || lost()) {
                    g_pool->wifi.udp_dropped++;     /* not from anyone on the network */
                    continue;
                }
                give_address(&from, a, alen);
            }
            return n;
        }
        if (errno == EINTR || (type == SOCK_DGRAM && errno == ECONNREFUSED)) {
            continue;
        }
        if (errno != EAGAIN || !wait) {
            return -1;
        }
        if (xTaskGetTickCount() - start >= limit) {
            return fail(EAGAIN);
        }
        vTaskDelay(1);
    }
}

int __wrap_bind(int fd, const struct sockaddr *a, socklen_t len)
{
    if (!ours(fd) || !a || a->sa_family != AF_INET) {
        return __real_bind(fd, a, len);
    }
    struct sockaddr_in to = *(const struct sockaddr_in *)a;
    if (to.sin_addr.s_addr == htonl(INADDR_ANY) || on_wifi(a)) {
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);    /* not on this PC's real network */
    }
    return __real_bind(fd, (struct sockaddr *)&to, sizeof(to));
}

int __wrap_accept(int fd, struct sockaddr *a, socklen_t *len)
{
    if (!ours(fd)) {
        return __real_accept(fd, a, len);
    }
    TickType_t limit = receive_limit(fd), start = xTaskGetTickCount();
    bool wait = !nonblocking(fd, 0);
    for (;;) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 0) > 0) {
            struct sockaddr_in from = {0};
            socklen_t fl = sizeof(from);
            int c = __real_accept(fd, (struct sockaddr *)&from, &fl);
            if (c < 0) {
                if (errno == EINTR) {
                    continue;
                }
                return c;
            }
            uint32_t ip;
            if (c < 1024 && sim_net_from_host(from.sin_addr.s_addr, &ip)) {
                memset(&s_fd[c], 0, sizeof(s_fd[c]));
                s_fd[c].ip = from.sin_addr.s_addr = ip;
                give_address(&from, a, len);
                return c;
            }
            __real_close(c);        /* not on the network */
            continue;
        }
        if (!wait || xTaskGetTickCount() - start >= limit) {
            return fail(EAGAIN);
        }
        vTaskDelay(1);
    }
}

ssize_t __wrap_recv(int fd, void *buf, size_t len, int flags)
{
    return __wrap_recvfrom(fd, buf, len, flags, NULL, NULL);
}

int __wrap_select(int n, fd_set *r, fd_set *w, fd_set *e, struct timeval *t)
{
    if (xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) {
        return __real_select(n, r, w, e, t);
    }
    fd_set r0, w0, e0;
    FD_ZERO(&r0);
    w0 = e0 = r0;
    if (r) {
        r0 = *r;
    }
    if (w) {
        w0 = *w;
    }
    if (e) {
        e0 = *e;
    }
    for (int i = 0; i < n && i < 1024; i++) {
        if (s_fd[i].void_) {        /* never becomes ready */
            FD_CLR(i, &r0);
            FD_CLR(i, &w0);
            FD_CLR(i, &e0);
        }
    }
    TickType_t limit = t ? pdMS_TO_TICKS(t->tv_sec * 1000 + t->tv_usec / 1000) : portMAX_DELAY;
    TickType_t start = xTaskGetTickCount();
    for (;;) {
        fd_set r1 = r0, w1 = w0, e1 = e0;
        struct timeval now = {0};
        int k = __real_select(n, &r1, &w1, &e1, &now);
        if (k != 0 && !(k < 0 && errno == EINTR)) {
            if (r) {
                *r = r1;
            }
            if (w) {
                *w = w1;
            }
            if (e) {
                *e = e1;
            }
            return k;
        }
        if (k == 0 && xTaskGetTickCount() - start >= limit) {
            if (r) {
                FD_ZERO(r);
            }
            if (w) {
                FD_ZERO(w);
            }
            if (e) {
                FD_ZERO(e);
            }
            return 0;
        }
        if (k == 0) {
            vTaskDelay(1);
        }
    }
}

int __wrap_close(int fd)
{
    if (fd >= 0 && fd < 1024) {
        memset(&s_fd[fd], 0, sizeof(s_fd[fd]));
    }
    return __real_close(fd);
}
