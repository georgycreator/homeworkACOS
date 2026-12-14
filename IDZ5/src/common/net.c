// net.c — надёжная построчная доставка поверх UDP (см. описание в net.h).
#define _GNU_SOURCE
#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/errqueue.h>
#endif

#define NET_MAGIC 0xA5

// Неподтверждённая датаграмма в окне отправки.
struct npkt {
    uint32_t seq;
    uint16_t len;
    long     first_ms;      // когда отправлена впервые (для измерения RTT)
    long     sent_ms;       // когда отправлена в последний раз
    long     rto;           // текущий таймер повтора для этой датаграммы
    int      tries;         // сколько раз повторена
    int      sacked;        // получатель выборочно подтвердил её
    char     data[NET_MAX_PAYLOAD];
};

// ------------------------------------------------------------- заголовок

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static uint32_t get32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

int net_pkt_parse(const void *buf, size_t n, pkt_hdr_t *h) {
    const uint8_t *p = (const uint8_t *)buf;
    if (n < NET_HDR_LEN || n > NET_MAX_DGRAM || p[0] != NET_MAGIC) return 0;
    const int type = p[1];
    const size_t len = ((size_t)p[2] << 8) | p[3];
    if (type != PKT_DATA && type != PKT_ACK && type != PKT_RST) return 0;
    if (len != n - NET_HDR_LEN || len > NET_MAX_PAYLOAD) return 0;
    const char *pl = (const char *)(p + NET_HDR_LEN);
    // DATA несёт только целые строки; ACK — без нагрузки.
    if (type == PKT_DATA && (len == 0 || pl[len - 1] != '\n')) return 0;
    if (type == PKT_ACK && len != 0) return 0;
    h->type = (uint8_t)type;
    h->len = (uint16_t)len;
    h->sid = get32(p + 4);
    h->seq = get32(p + 8);
    h->ack = get32(p + 12);
    h->sack = get32(p + 16);
    h->payload = pl;
    return 1;
}

// ------------------------------------------------------- эмуляция плохой сети

static struct {
    int      init, enabled;
    int      loss, dup, reorder;          // проценты
    unsigned seed;
    int      held, held_fd;               // одна «задержанная» датаграмма (для перестановки)
    struct sockaddr_in held_to;
    size_t   held_len;
    uint8_t  held_buf[NET_MAX_DGRAM];
} F;

static void faults_init(void) {
    if (F.init) return;
    F.init = 1;
    F.seed = net_random_u32() ^ (unsigned)getpid();
    const char *e = getenv("IDZ5_NET_FAULTS");
    if (!e || !*e) return;
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s", e);
    for (char *tok = strtok(tmp, ","); tok; tok = strtok(NULL, ",")) {
        int v;
        if (sscanf(tok, "loss=%d", &v) == 1) F.loss = v;
        else if (sscanf(tok, "dup=%d", &v) == 1) F.dup = v;
        else if (sscanf(tok, "reorder=%d", &v) == 1) F.reorder = v;
        else if (sscanf(tok, "seed=%d", &v) == 1) F.seed = (unsigned)v ^ (unsigned)getpid() * 2654435761u;
    }
    F.enabled = F.loss > 0 || F.dup > 0 || F.reorder > 0;
}
static int chance(int pct) { return pct > 0 && (int)(rand_r(&F.seed) % 100u) < pct; }

static void raw_send(int fd, const struct sockaddr_in *to, const void *buf, size_t len) {
    // Ошибки (EAGAIN при переполнении буфера, ECONNREFUSED...) для надёжного слоя — «потеря».
    (void)sendto(fd, buf, len, MSG_NOSIGNAL, (const struct sockaddr *)to, sizeof(*to));
}

void net_send(int fd, const struct sockaddr_in *to, const void *buf, size_t len) {
    faults_init();
    if (!F.enabled) { raw_send(fd, to, buf, len); return; }
    if (chance(F.loss)) return;                                   // потеряна
    if (!F.held && chance(F.reorder) && len <= sizeof(F.held_buf)) {   // задержана: уйдёт после следующей
        memcpy(F.held_buf, buf, len);
        F.held_len = len; F.held_to = *to; F.held_fd = fd; F.held = 1;
        return;
    }
    raw_send(fd, to, buf, len);
    if (chance(F.dup)) raw_send(fd, to, buf, len);                // продублирована
    if (F.held) {
        F.held = 0;
        if (F.held_fd == fd) raw_send(fd, &F.held_to, F.held_buf, F.held_len);
    }
}

// ------------------------------------------------------------------ канал

static size_t utf8_cut(const char *s, size_t len) {
    // Не разрывать многобайтный символ UTF-8 при усечении.
    while (len > 0 && ((unsigned char)s[len] & 0xC0) == 0x80) len--;
    return len;
}

void conn_init(conn_t *c, int fd, const struct sockaddr_in *peer, uint32_t my_sid,
               size_t wmax, long rto_ms) {
    memset(c, 0, sizeof(*c));
    c->fd = fd;
    if (peer) c->peer = *peer;
    c->my_sid = my_sid;
    c->wmax = wmax;
    c->rto_min = rto_ms;
    c->rto_max = NET_RTO_CAP_MS > rto_ms ? NET_RTO_CAP_MS : rto_ms;
    c->rto = rto_ms;
}

void conn_set_rto(conn_t *c, long rto_min, long rto_max) {
    c->rto_min = rto_min;
    c->rto_max = rto_max < rto_min ? rto_min : rto_max;
    if (c->rto < c->rto_min) c->rto = c->rto_min;
    if (c->rto > c->rto_max) c->rto = c->rto_max;
}

void conn_free(conn_t *c) {
    free(c->wbuf);
    c->wbuf = NULL;
    c->woff = c->wlen = c->wcap = 0;
    for (int i = 0; i < NET_WIN; i++) {
        free(c->win[i]); c->win[i] = NULL;
        free(c->ooo[i]); c->ooo[i] = NULL;
    }
    c->rlen = 0;
    c->fd = -1;
}

// Маска выборочного подтверждения: бит i — получена датаграмма rcv_nxt+1+i.
static uint32_t sack_mask(const conn_t *c) {
    uint32_t m = 0;
    for (int i = 0; i < NET_WIN - 1; i++) {
        const uint32_t s = c->rcv_nxt + 1u + (uint32_t)i;
        if (c->ooo[s % NET_WIN] && c->ooo_seq[s % NET_WIN] == s) m |= 1u << i;
    }
    return m;
}

// Отправить одну датаграмму (в заголовок всегда попадает свежее подтверждение).
static void tx(conn_t *c, int type, uint32_t seq, const char *payload, size_t len) {
    uint8_t out[NET_MAX_DGRAM];
    out[0] = NET_MAGIC;
    out[1] = (uint8_t)type;
    out[2] = (uint8_t)(len >> 8);
    out[3] = (uint8_t)len;
    put32(out + 4, c->my_sid);
    put32(out + 8, seq);
    put32(out + 12, c->rcv_nxt);
    put32(out + 16, sack_mask(c));
    if (len) memcpy(out + NET_HDR_LEN, payload, len);
    net_send(c->fd, &c->peer, out, NET_HDR_LEN + len);
    c->need_ack = 0;
    c->n_tx++;
}

void net_send_rst(int fd, const struct sockaddr_in *to, uint32_t sid, const char *text) {
    uint8_t out[NET_HDR_LEN + 128];
    size_t len = text ? strlen(text) : 0;
    if (len > 120) len = 120;
    memset(out, 0, NET_HDR_LEN);
    out[0] = NET_MAGIC;
    out[1] = PKT_RST;
    out[2] = (uint8_t)(len >> 8);
    out[3] = (uint8_t)len;
    put32(out + 4, sid);
    if (len) memcpy(out + NET_HDR_LEN, text, len);
    net_send(fd, to, out, NET_HDR_LEN + len);
}

static void process_ack(conn_t *c, const pkt_hdr_t *h, long now) {
    const uint32_t ack = h->ack;
    // Подтверждать можно только отправленное: snd_una <= ack <= snd_nxt.
    if ((int32_t)(ack - c->snd_una) < 0 || (int32_t)(c->snd_nxt - ack) < 0) return;
    while (c->snd_una != ack) {
        npkt_t *p = c->win[c->snd_una % NET_WIN];
        if (p) {
            if (p->tries == 0) {                       // RTT измеряем только по неповторявшимся
                const long rtt = now - p->first_ms;
                c->srtt = c->srtt ? (c->srtt * 7 + rtt) / 8 : rtt;
                long r = c->srtt * 3;
                if (r < c->rto_min) r = c->rto_min;
                if (r > c->rto_max) r = c->rto_max;
                c->rto = r;
            }
            free(p);
            c->win[c->snd_una % NET_WIN] = NULL;
        }
        c->snd_una++;
    }
    for (int i = 0; i < NET_WIN - 1; i++) {
        if (!((h->sack >> i) & 1u)) continue;
        const uint32_t s = ack + 1u + (uint32_t)i;
        if ((int32_t)(s - c->snd_una) < 0 || (int32_t)(c->snd_nxt - s) <= 0) continue;
        npkt_t *p = c->win[s % NET_WIN];
        if (p && p->seq == s) p->sacked = 1;
    }
}

// Перенести в буфер строк датаграммы, пришедшие раньше времени, которые стали «по порядку».
// Вызывается и после приёма, и после того как приложение освободило место в буфере —
// иначе датаграмма, не поместившаяся сразу, осталась бы в очереди навсегда (отправитель
// уже считает её выборочно подтверждённой и повторять не станет).
static void drain_ooo(conn_t *c) {
    for (;;) {
        const unsigned idx = c->rcv_nxt % NET_WIN;
        if (!c->ooo[idx] || c->ooo_seq[idx] != c->rcv_nxt) break;
        if (c->rlen + c->ooo_len[idx] > sizeof(c->rbuf)) break;
        memcpy(c->rbuf + c->rlen, c->ooo[idx], c->ooo_len[idx]);
        c->rlen += c->ooo_len[idx];
        free(c->ooo[idx]);
        c->ooo[idx] = NULL;
        c->rcv_nxt++;
        c->need_ack = 1;                               // накопительное подтверждение продвинулось
    }
}

static void accept_data(conn_t *c, const pkt_hdr_t *h) {
    c->need_ack = 1;
    const int32_t d = (int32_t)(h->seq - c->rcv_nxt);
    if (d < 0) { c->n_dup++; return; }                 // дубликат: достаточно повторить ACK
    if (d >= NET_WIN) return;                          // слишком далеко впереди: отбросить
    if (d == 0) {
        if (c->rlen + h->len > sizeof(c->rbuf)) return;     // приложение ещё не разобрало строки
        memcpy(c->rbuf + c->rlen, h->payload, h->len);
        c->rlen += h->len;
        c->rcv_nxt++;
        drain_ooo(c);                                  // подтянуть ранее пришедшие, ставшие «по порядку»
        return;
    }
    const unsigned idx = h->seq % NET_WIN;             // пришла раньше времени — запомнить
    if (c->ooo[idx]) { c->n_dup++; return; }
    c->ooo[idx] = (char *)malloc(h->len);
    if (!c->ooo[idx]) return;
    memcpy(c->ooo[idx], h->payload, h->len);
    c->ooo_len[idx] = h->len;
    c->ooo_seq[idx] = h->seq;
}

int conn_on_packet(conn_t *c, const pkt_hdr_t *h, long now) {
    if (h->type == PKT_RST) {
        if (c->established && h->sid != c->peer_sid) return 0;
        c->reset = 1;
        size_t n = h->len < sizeof(c->reset_text) - 1 ? h->len : sizeof(c->reset_text) - 1;
        memcpy(c->reset_text, h->payload, n);
        c->reset_text[n] = '\0';
        return 1;
    }
    if (!c->established) { c->peer_sid = h->sid; c->established = 1; }
    else if (h->sid != c->peer_sid) return 0;          // чужой/прежний сеанс
    c->last_rx_ms = now;
    c->n_rx++;
    process_ack(c, h, now);
    if (h->type == PKT_DATA) accept_data(c, h);
    return 1;
}

int conn_getline(conn_t *c, char *out, size_t cap) {
    char *nl = memchr(c->rbuf, '\n', c->rlen);
    if (!nl) {
        if (c->rlen >= PROTO_MAX_LINE) return -1;      // нет '\n', а строка уже слишком длинная
        return 0;
    }
    size_t len = (size_t)(nl - c->rbuf);
    if (len >= PROTO_MAX_LINE) return -1;
    const size_t consumed = len + 1;
    if (len > 0 && c->rbuf[len - 1] == '\r') len--;
    if (len >= cap) len = cap - 1;
    memcpy(out, c->rbuf, len);
    out[len] = '\0';
    memmove(c->rbuf, c->rbuf + consumed, c->rlen - consumed);
    c->rlen -= consumed;
    drain_ooo(c);                                      // освободилось место — подтянуть отложенное
    return 1;
}

int conn_vsend(conn_t *c, const char *fmt, va_list ap) {
    if (c->fd < 0 || c->dead) return -1;
    char tmp[PROTO_MAX_LINE + 1];
    const int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    if (n < 0) return -1;
    size_t len = (size_t)n;
    if (len > PROTO_MAX_LINE - 1) len = utf8_cut(tmp, PROTO_MAX_LINE - 1);   // строка не длиннее лимита
    for (size_t i = 0; i < len; i++) if (tmp[i] == '\n') tmp[i] = ' ';      // одна строка — один '\n'

    const size_t need = len + 1;
    if (c->woff == c->wlen) c->woff = c->wlen = 0;
    if ((c->wlen - c->woff) + need > c->wmax) {        // слишком медленный получатель
        c->dead = 1;
        return -1;
    }
    if (c->wlen + need > c->wcap) {
        if (c->woff > 0) {
            memmove(c->wbuf, c->wbuf + c->woff, c->wlen - c->woff);
            c->wlen -= c->woff;
            c->woff = 0;
        }
        if (c->wlen + need > c->wcap) {
            size_t ncap = c->wcap ? c->wcap : 4096;
            while (ncap < c->wlen + need) ncap *= 2;
            char *p = (char *)realloc(c->wbuf, ncap);
            if (!p) { c->dead = 1; return -1; }
            c->wbuf = p;
            c->wcap = ncap;
        }
    }
    memcpy(c->wbuf + c->wlen, tmp, len);
    c->wlen += len;
    c->wbuf[c->wlen++] = '\n';
    return 0;
}

int conn_send(conn_t *c, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int r = conn_vsend(c, fmt, ap);
    va_end(ap);
    return r;
}

int conn_flush(conn_t *c, long now) {
    if (c->fd < 0 || c->dead) return -1;

    // 1) Новые датаграммы: упаковываем целые строки, пока есть место в окне.
    while (c->woff < c->wlen && (int32_t)(c->snd_nxt - c->snd_una) < NET_WIN) {
        const char *src = c->wbuf + c->woff;
        const size_t avail = c->wlen - c->woff;
        size_t n = avail;
        if (n > NET_MAX_PAYLOAD) {                     // режем по границе строки
            n = NET_MAX_PAYLOAD;
            while (n > 0 && src[n - 1] != '\n') n--;
            if (n == 0) { c->dead = 1; return -1; }    // недостижимо: строки короче лимита
        }
        npkt_t *p = (npkt_t *)malloc(sizeof(*p));
        if (!p) { c->dead = 1; return -1; }
        p->seq = c->snd_nxt;
        p->len = (uint16_t)n;
        memcpy(p->data, src, n);
        p->first_ms = p->sent_ms = now;
        p->rto = c->rto;
        p->tries = 0;
        p->sacked = 0;
        c->win[p->seq % NET_WIN] = p;
        c->snd_nxt++;
        c->woff += n;
        tx(c, PKT_DATA, p->seq, p->data, n);
    }
    if (c->woff == c->wlen) c->woff = c->wlen = 0;

    // 2) Повтор просроченных неподтверждённых датаграмм (с удвоением таймера).
    for (uint32_t s = c->snd_una; s != c->snd_nxt; s++) {
        npkt_t *p = c->win[s % NET_WIN];
        if (!p || p->sacked || now - p->sent_ms < p->rto) continue;
        p->tries++;
        p->sent_ms = now;
        p->rto = p->rto * 2 > c->rto_max ? c->rto_max : p->rto * 2;
        c->n_retx++;
        tx(c, PKT_DATA, p->seq, p->data, p->len);
    }

    // 3) Если подтверждение до сих пор не ушло вместе с данными — отправить его отдельно.
    if (c->need_ack) tx(c, PKT_ACK, 0, NULL, 0);
    return 0;
}

int conn_has_output(const conn_t *c) { return c->woff < c->wlen || c->snd_una != c->snd_nxt; }

long conn_timer_ms(const conn_t *c, long now) {
    long best = -1;
    for (uint32_t s = c->snd_una; s != c->snd_nxt; s++) {
        const npkt_t *p = c->win[s % NET_WIN];
        if (!p || p->sacked) continue;
        long left = p->sent_ms + p->rto - now;
        if (left < 0) left = 0;
        if (best < 0 || left < best) best = left;
    }
    return best;
}

// ----------------------------------------------------------------- сокеты

uint32_t net_random_u32(void) {
    uint32_t v = 0;
    const int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        const ssize_t r = read(fd, &v, sizeof(v));
        close(fd);
        if (r == (ssize_t)sizeof(v)) return v;
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint32_t)ts.tv_nsec ^ ((uint32_t)ts.tv_sec * 2654435761u) ^ ((uint32_t)getpid() << 16);
}

static int set_nonblock(int fd) {
    const int fl = fcntl(fd, F_GETFL, 0);
    return fl < 0 ? -1 : fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

// Общие настройки UDP-сокета: большие буферы (всплески при подключении наблюдателей)
// и получение ICMP-ошибок «порт закрыт» через очередь ошибок.
static void tune_udp(int fd) {
    int sz = 4 * 1024 * 1024;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
#ifdef IP_RECVERR
    int one = 1;
    (void)setsockopt(fd, IPPROTO_IP, IP_RECVERR, &one, sizeof(one));
#endif
}

int net_udp_bind(const char *host, int port, int *bound_port) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_PASSIVE;
    char ps[16];
    snprintf(ps, sizeof(ps), "%d", port);
    if (getaddrinfo((host && *host) ? host : NULL, ps, &hints, &res) != 0) return -1;

    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        // SO_REUSEADDR намеренно НЕ задаётся: для UDP он позволил бы запустить второй сервер
        // на том же порту, и датаграммы делились бы между ними.
        if (bind(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) return -1;
    if (set_nonblock(fd) < 0) { close(fd); return -1; }
    tune_udp(fd);
    if (bound_port) {
        struct sockaddr_in sa;
        socklen_t sl = sizeof(sa);
        *bound_port = port;
        if (getsockname(fd, (struct sockaddr *)&sa, &sl) == 0) *bound_port = ntohs(sa.sin_port);
    }
    return fd;
}

int net_udp_open(void) {
    const int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    if (set_nonblock(fd) < 0) { close(fd); return -1; }
    tune_udp(fd);
    return fd;
}

int net_resolve(const char *host, int port, struct sockaddr_in *out) {
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    char ps[16];
    snprintf(ps, sizeof(ps), "%d", port);
    if (getaddrinfo(host, ps, &hints, &res) != 0 || !res) return -1;
    memcpy(out, res->ai_addr, sizeof(*out));
    freeaddrinfo(res);
    return 0;
}

void net_addr_str(const struct sockaddr_in *a, char *buf, size_t cap) {
    char ip[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, &a->sin_addr, ip, sizeof(ip));
    snprintf(buf, cap, "%s:%d", ip, ntohs(a->sin_port));
}

ssize_t net_recv(int fd, void *buf, size_t cap, struct sockaddr_in *from) {
    for (;;) {
        socklen_t fl = sizeof(*from);
        const ssize_t n = recvfrom(fd, buf, cap, 0, (struct sockaddr *)from, &fl);
        if (n >= 0) return n;
        if (errno == EINTR) continue;
        return -1;                                     // EAGAIN или ошибка — данных нет
    }
}

int net_read_error(int fd, struct sockaddr_in *dest, int *refused) {
#ifdef IP_RECVERR
    char data[64], ctrl[512];
    struct sockaddr_in name;
    struct iovec iov = { data, sizeof(data) };
    struct msghdr m;
    memset(&m, 0, sizeof(m));
    memset(&name, 0, sizeof(name));
    m.msg_name = &name;
    m.msg_namelen = sizeof(name);
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = ctrl;
    m.msg_controllen = sizeof(ctrl);
    if (recvmsg(fd, &m, MSG_ERRQUEUE | MSG_DONTWAIT) < 0) {
        // Очередь пуста. Сбросить возможную «залипшую» ошибку сокета: иначе poll() возвращал бы
        // POLLERR немедленно и без конца (занятый цикл).
        int e = 0;
        socklen_t el = sizeof(e);
        (void)getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el);
        return 0;
    }
    memset(dest, 0, sizeof(*dest));
    if (m.msg_namelen >= sizeof(struct sockaddr_in) && name.sin_family == AF_INET) *dest = name;
    *refused = 0;
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&m); cm; cm = CMSG_NXTHDR(&m, cm)) {
        if (cm->cmsg_level != IPPROTO_IP || cm->cmsg_type != IP_RECVERR) continue;
        const struct sock_extended_err *ee = (const struct sock_extended_err *)CMSG_DATA(cm);
        if (ee->ee_errno == ECONNREFUSED || ee->ee_errno == EHOSTUNREACH || ee->ee_errno == ENETUNREACH)
            *refused = 1;
    }
    return 1;
#else
    (void)fd; (void)dest; (void)refused;
    return 0;
#endif
}
