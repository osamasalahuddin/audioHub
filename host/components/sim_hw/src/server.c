/* server.c - the TCP ports. One plain thread, outside FreeRTOS, on localhost.
 *
 *   base + 0        control channel, one JSON object per line
 *   base + 10 + n   UART n, telnet protocol
 *   base + 20 + n   UART n, raw bytes
 *   base + 30 + n   I2S n: you receive what is on data-out, and send data-in
 *   base + 40       DAC: u8 pairs (GPIO25, GPIO26)
 *   base + 50       Bluetooth: s16le PCM for the simulated phone to play
 *
 * Any number of clients can be connected to a port. Each sees everything from
 * the moment it connects; one that reads too slowly loses data, because a real
 * wire would not wait for it either. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>
#include "sim_hw.h"

/* send() and recv() are wrapped for the app's benefit (net_sim.c), hence read()
 * and write() here. The sockets do not block, and SIGPIPE is masked. */

enum kind { K_CTL, K_TELNET, K_RAW, K_DAC, K_BT };

typedef struct {
    int port;               /* relative to the base */
    enum kind kind;
    int out, in;            /* rings, -1 = none */
    int fd;
} listener_t;

static listener_t s_listen[] = {
    {0, K_CTL, -1, -1, -1},
    {10, K_TELNET, SIM_RING_UART0_TX, SIM_RING_UART0_RXNET, -1},
    {11, K_TELNET, SIM_RING_UART1_TX, SIM_RING_UART1_RXNET, -1},
    {12, K_TELNET, SIM_RING_UART2_TX, SIM_RING_UART2_RXNET, -1},
    {20, K_RAW, SIM_RING_UART0_TX, SIM_RING_UART0_RXNET, -1},
    {21, K_RAW, SIM_RING_UART1_TX, SIM_RING_UART1_RXNET, -1},
    {22, K_RAW, SIM_RING_UART2_TX, SIM_RING_UART2_RXNET, -1},
    {30, K_RAW, SIM_RING_I2S0_TX, SIM_RING_I2S0_RXNET, -1},
    {31, K_RAW, SIM_RING_I2S1_TX, SIM_RING_I2S1_RXNET, -1},
    {40, K_DAC, SIM_RING_DAC, -1, -1},
    {50, K_BT, -1, SIM_RING_BT_PCMNET, -1},
};
#define LISTENERS (int)(sizeof(s_listen) / sizeof(s_listen[0]))
#define CLIENTS 32
#define OUT_MAX (1 << 20)

typedef struct {
    int fd;                 /* -1 = free */
    int id;                 /* unique, so that late replies cannot reach a new client */
    const listener_t *l;
    uint32_t pos;           /* where we are in the out ring */
    char *line;             /* control: partial input line */
    size_t line_len;
    uint8_t *out;           /* waiting to be sent */
    size_t out_len, out_cap;
    int tn;                 /* telnet: parser state */
    bool tn_cr, tn_binary;
} client_t;

static client_t s_client[CLIENTS];
static int s_next_id = 1;
static int s_wake = -1;
/* Protects the client table's output side: replies come from FreeRTOS tasks too. */
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;

static void drop(client_t *c)
{
    close(c->fd);
    c->fd = -1;
    free(c->line);
    free(c->out);
    c->line = NULL;
    c->out = NULL;
    c->line_len = c->out_len = c->out_cap = 0;
}

static bool queue(client_t *c, const void *data, size_t len)
{
    if (c->out_len + len > OUT_MAX) {
        return false;
    }
    if (c->out_len + len > c->out_cap) {
        size_t cap = (c->out_len + len) * 2;
        uint8_t *n = realloc(c->out, cap);
        if (!n) {
            return false;
        }
        c->out = n;
        c->out_cap = cap;
    }
    memcpy(c->out + c->out_len, data, len);
    c->out_len += len;
    return true;
}

/* client: an id, 0 for everybody on the control channel, -1 for shared memory only. */
void sim_server_send(int client, const char *line, size_t len)
{
    sim_sig_t s;
    sim_sig_block(&s);
    pthread_mutex_lock(&s_lock);
    if (client <= 0) {
        sim_ring_put(&g_pool->ring[SIM_RING_CTL_EVT], line, len);
    }
    for (int i = 0; i < CLIENTS && client >= 0; i++) {
        client_t *c = &s_client[i];
        if (c->fd >= 0 && c->l->kind == K_CTL && (client == 0 || c->id == client)) {
            queue(c, line, len);
        }
    }
    pthread_mutex_unlock(&s_lock);
    uint64_t one = 1;
    (void)!write(s_wake, &one, sizeof(one));
    sim_sig_restore(&s);
}

static void flush(client_t *c)
{
    if (!c->out_len) {
        return;
    }
    ssize_t n = write(c->fd, c->out, c->out_len);
    if (n > 0) {
        memmove(c->out, c->out + n, c->out_len - n);
        c->out_len -= n;
    } else if (n < 0 && errno != EAGAIN && errno != EINTR) {
        drop(c);
    }
}

/* ---- telnet (RFC 854/856/858) ---- */

enum { TN_SE = 240, TN_SB = 250, TN_WILL = 251, TN_WONT, TN_DO, TN_DONT, TN_IAC };
enum { S_DATA, S_IAC, S_OPT, S_SB, S_SB_IAC };

static size_t telnet_in(client_t *c, uint8_t *b, size_t len)
{
    size_t n = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t ch = b[i];
        switch (c->tn & 0xff) {
        case S_DATA:
            if (ch == TN_IAC) {
                c->tn = S_IAC;
            } else if (c->tn_cr && ch == 0) {
                c->tn_cr = false;       /* CR NUL means a bare CR */
            } else {
                c->tn_cr = ch == '\r' && !c->tn_binary;
                b[n++] = ch;
            }
            break;
        case S_IAC:
            if (ch == TN_IAC) {
                b[n++] = ch;
                c->tn = S_DATA;
            } else if (ch >= TN_WILL && ch <= TN_DONT) {
                c->tn = S_OPT | (ch << 8);
            } else {
                c->tn = ch == TN_SB ? S_SB : S_DATA;
            }
            break;
        case S_OPT:
            if (ch == 0) {
                if ((c->tn >> 8) == TN_WILL) {
                    c->tn_binary = true;
                } else if ((c->tn >> 8) == TN_WONT) {
                    c->tn_binary = false;
                }
            } else if (ch != 3) {       /* refuse whatever we did not offer */
                uint8_t verb = (c->tn >> 8) == TN_WILL ? TN_DONT : (c->tn >> 8) == TN_DO ? TN_WONT : 0;
                uint8_t no[3] = {TN_IAC, verb, ch};
                if (verb) {
                    queue(c, no, 3);
                }
            }
            c->tn = S_DATA;
            break;
        case S_SB:
            c->tn = ch == TN_IAC ? S_SB_IAC : S_SB;
            break;
        case S_SB_IAC:
            c->tn = ch == TN_SE ? S_DATA : S_SB;
            break;
        }
    }
    return n;
}

/* ---- input ---- */

/* How much we may read from this client: stop reading when the simulated input
 * is full, so that TCP makes the sender wait. */
static size_t room(const client_t *c)
{
    if (c->l->kind == K_CTL) {
        return 4096;
    }
    return c->l->in < 0 ? 4096 : sim_ring_space(&g_pool->ring[c->l->in]);
}

static void feed_lines(int client, char **line, size_t *len, const uint8_t *data, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (data[i] == '\n') {
            (*line)[*len] = 0;
            if (*len) {
                sim_ctl_exec_line(client, *line);
            }
            *len = 0;
        } else if (*len < 65535 && data[i] != '\r') {
            (*line)[(*len)++] = data[i];
        }
    }
}

static void input(client_t *c)
{
    uint8_t buf[4096];
    size_t max = room(c);
    if (!max) {
        return;
    }
    ssize_t n = read(c->fd, buf, max < sizeof(buf) ? max : sizeof(buf));
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
        pthread_mutex_lock(&s_lock);
        drop(c);
        pthread_mutex_unlock(&s_lock);
        return;
    }
    if (n < 0) {
        return;
    }
    if (c->l->kind == K_CTL) {
        if (!c->line && !(c->line = malloc(65536))) {
            return;
        }
        feed_lines(c->id, &c->line, &c->line_len, buf, n);
        return;
    }
    size_t len = n;
    if (c->l->kind == K_TELNET) {
        pthread_mutex_lock(&s_lock);
        len = telnet_in(c, buf, n);
        pthread_mutex_unlock(&s_lock);
    }
    if (c->l->in >= 0 && len) {
        sim_ring_push(&g_pool->ring[c->l->in], buf, len);
        sim_engine_kick();
    }
}

/* ---- output ---- */

static bool output(client_t *c)
{
    bool more = false;
    pthread_mutex_lock(&s_lock);
    if (c->l->out >= 0 && c->out_len < 65536) {
        uint8_t buf[8192], esc[16384];
        uint32_t n = sim_ring_peek(&g_pool->ring[c->l->out], &c->pos, buf, sizeof(buf), NULL);
        more = n == sizeof(buf);
        if (n && c->l->kind == K_TELNET) {
            size_t m = 0;
            for (uint32_t i = 0; i < n; i++) {
                esc[m++] = buf[i];
                if (buf[i] == TN_IAC) {
                    esc[m++] = TN_IAC;
                }
            }
            queue(c, esc, m);
        } else if (n) {
            queue(c, buf, n);
        }
    }
    flush(c);
    pthread_mutex_unlock(&s_lock);
    return more;
}

static void accept_client(listener_t *l)
{
    int fd = accept4(l->fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0) {
        return;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    pthread_mutex_lock(&s_lock);
    client_t *c = NULL;
    for (int i = 0; i < CLIENTS && !c; i++) {
        if (s_client[i].fd < 0) {
            c = &s_client[i];
        }
    }
    if (!c) {
        close(fd);
    } else {
        memset(c, 0, sizeof(*c));
        c->fd = fd;
        c->id = s_next_id++;
        c->l = l;
        if (l->out >= 0) {
            c->pos = __atomic_load_n(&g_pool->ring[l->out].wr, __ATOMIC_ACQUIRE);
        }
        if (l->kind == K_TELNET) {
            static const uint8_t hello[] = {TN_IAC, TN_WILL, 0, TN_IAC, TN_DO, 0, TN_IAC, TN_WILL, 3};
            queue(c, hello, sizeof(hello));
        }
    }
    pthread_mutex_unlock(&s_lock);
}

static void *server(void *arg)
{
    prctl(PR_SET_NAME, "sim_server");
    static char shm_buf[65536];
    char *shm_line = shm_buf;
    size_t shm_len = 0;
    bool more = false;

    for (;;) {
        struct pollfd p[1 + LISTENERS + CLIENTS];
        client_t *who[CLIENTS];
        int n = 0, clients = 0;
        bool streaming = false;
        p[n++] = (struct pollfd) {s_wake, POLLIN, 0};
        for (int i = 0; i < LISTENERS; i++) {
            p[n++] = (struct pollfd) {s_listen[i].fd, POLLIN, 0};
        }
        pthread_mutex_lock(&s_lock);
        for (int i = 0; i < CLIENTS; i++) {
            client_t *c = &s_client[i];
            if (c->fd >= 0) {
                bool blocked = c->l->kind != K_CTL && room(c) == 0;
                streaming |= c->l->out >= 0 || blocked;
                p[n++] = (struct pollfd) {c->fd, (blocked ? 0 : POLLIN) | (c->out_len ? POLLOUT : 0), 0};
                who[clients++] = c;
            }
        }
        pthread_mutex_unlock(&s_lock);

        poll(p, n, more ? 0 : streaming ? 1 : 10);

        if (p[0].revents) {
            uint64_t v;
            (void)!read(s_wake, &v, sizeof(v));
        }
        for (int i = 0; i < clients; i++) {
            if (p[1 + LISTENERS + i].revents & (POLLIN | POLLHUP | POLLERR)) {
                input(who[i]);
            }
        }
        more = false;
        for (int i = 0; i < CLIENTS; i++) {
            if (s_client[i].fd >= 0) {
                more |= output(&s_client[i]);
            }
        }
        for (int i = 0; i < LISTENERS; i++) {
            if (p[1 + i].revents) {
                accept_client(&s_listen[i]);
            }
        }
        uint8_t cmd[1024];
        uint32_t got;
        while ((got = sim_ring_pull(&g_pool->ring[SIM_RING_CTL_CMD], cmd, sizeof(cmd))) > 0) {
            feed_lines(-1, &shm_line, &shm_len, cmd, got);
        }
    }
    return NULL;
}

void sim_server_start(void)
{
    const char *e = getenv("SIM_PORT_BASE");
    int base = e && *e ? atoi(e) : 5500;
    g_pool->port_base = base;
    for (int i = 0; i < CLIENTS; i++) {
        s_client[i].fd = -1;
    }
    s_wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    for (int i = 0; i < LISTENERS; i++) {
        int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in a = {
            .sin_family = AF_INET, .sin_port = htons(base + s_listen[i].port),
            .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
        };
        if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(fd, 8) != 0) {
            fprintf(stderr, "sim: port %d: %s (set SIM_PORT_BASE to move all ports)\n",
                    base + s_listen[i].port, strerror(errno));
            exit(1);
        }
        s_listen[i].fd = fd;
    }
    fprintf(stderr, "sim: control %d | uart0-2 telnet %d-%d raw %d-%d | i2s0-1 %d-%d | dac %d | bt pcm %d\n",
            base, base + 10, base + 12, base + 20, base + 22, base + 30, base + 31, base + 40, base + 50);
    pthread_t t;
    if (pthread_create(&t, NULL, server, NULL) != 0) {
        perror("sim: pthread_create");
        exit(1);
    }
    pthread_detach(t);
}
