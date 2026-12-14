// net_selftest.c — самотест транспортного слоя (net.c) без сервера и клиентов.
//
// Два канала conn_t на двух UDP-сокетах localhost одновременно передают друг другу
// тысячи строк разной длины. Эмуляция сети (IDZ5_NET_FAULTS) теряет, дублирует и
// переставляет датаграммы; тест проверяет, что каждая строка пришла ровно один раз,
// без искажений и строго по порядку.
//   использование: net_selftest [число_строк] [потери%] [дубли%] [перестановки%] [стартовый_seq]
//   Стартовый seq, например 4294967200, проверяет переход счётчика датаграмм через 2^32.
#define _POSIX_C_SOURCE 200809L
#include "net.h"
#include "util.h"

#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    conn_t c;
    int    sent, got, bad;
    char   tag;
} end_t;

static void make_line(char tag, int i, char *out, size_t cap) {
    // Длина от 5 до ~1100 байт, содержимое выводится из номера: проверяется без хранения.
    const int len = 5 + (int)(((unsigned)i * 2654435761u) % 1100u);
    int n = snprintf(out, cap, "%c%d:", tag, i);
    for (int k = 0; n < len && n < (int)cap - 1; k++, n++) out[n] = (char)('a' + (i + k) % 26);
    out[n] = '\0';
}

static void pump(end_t *e, int total) {
    const long now = now_ms();
    // Подать новые строки порциями, чтобы очередь не росла бесконечно.
    while (e->sent < total && e->c.wlen - e->c.woff < 200000) {
        char line[PROTO_MAX_LINE];
        make_line(e->tag, e->sent, line, sizeof(line));
        conn_send(&e->c, "%s", line);
        e->sent++;
    }
    conn_flush(&e->c, now);
}

static void recv_into(end_t *e, int fd, char peer_tag) {
    uint8_t buf[NET_MAX_DGRAM + 64];
    struct sockaddr_in from;
    ssize_t n;
    while ((n = net_recv(fd, buf, sizeof(buf), &from)) >= 0) {
        pkt_hdr_t h;
        if (!net_pkt_parse(buf, (size_t)n, &h)) continue;
        conn_on_packet(&e->c, &h, now_ms());
        char line[PROTO_MAX_LINE], want[PROTO_MAX_LINE];
        int lr;
        while ((lr = conn_getline(&e->c, line, sizeof(line))) > 0) {
            make_line(peer_tag, e->got, want, sizeof(want));
            if (strcmp(line, want) != 0) e->bad++;
            e->got++;
        }
    }
}

int main(int argc, char **argv) {
    const int total = argc > 1 ? atoi(argv[1]) : 1500;
    char faults[96];
    snprintf(faults, sizeof(faults), "loss=%d,dup=%d,reorder=%d,seed=5",
             argc > 2 ? atoi(argv[2]) : 20, argc > 3 ? atoi(argv[3]) : 10, argc > 4 ? atoi(argv[4]) : 15);
    setenv("IDZ5_NET_FAULTS", faults, 1);

    int pa = 0, pb = 0;
    const int fa = net_udp_bind("127.0.0.1", 0, &pa), fb = net_udp_bind("127.0.0.1", 0, &pb);
    if (fa < 0 || fb < 0) { fprintf(stderr, "не удалось создать сокеты\n"); return 2; }
    struct sockaddr_in aa, ab;
    net_resolve("127.0.0.1", pa, &aa);
    net_resolve("127.0.0.1", pb, &ab);

    end_t A, B;
    memset(&A, 0, sizeof(A)); memset(&B, 0, sizeof(B));
    A.tag = 'A'; B.tag = 'B';
    conn_init(&A.c, fa, &ab, 111, 64u << 20, 10);
    conn_init(&B.c, fb, &aa, 222, 64u << 20, 10);
    conn_set_rto(&A.c, 10, 200);
    conn_set_rto(&B.c, 10, 200);
    if (argc > 5) {                     // начать нумерацию у границы 2^32 (обе стороны согласованно)
        const uint32_t st = (uint32_t)strtoul(argv[5], NULL, 10);
        A.c.snd_una = A.c.snd_nxt = A.c.rcv_nxt = st;
        B.c.snd_una = B.c.snd_nxt = B.c.rcv_nxt = st;
    }

    const long t0 = now_ms();
    while ((A.got < total || B.got < total || conn_has_output(&A.c) || conn_has_output(&B.c)) && now_ms() - t0 < 60000) {
        pump(&A, total);
        pump(&B, total);
        struct pollfd p[2] = { { fa, POLLIN, 0 }, { fb, POLLIN, 0 } };
        (void)poll(p, 2, 5);
        recv_into(&B, fb, 'A');          // B получает то, что отправил A
        recv_into(&A, fa, 'B');
    }
    const long ms = now_ms() - t0;
    printf("faults: %s\n", faults);
    printf("A->B: отправлено %d, получено %d, искажений %d\n", A.sent, B.got, B.bad);
    printf("B->A: отправлено %d, получено %d, искажений %d\n", B.sent, A.got, A.bad);
    printf("датаграмм: A отправил %lu (повторов %lu), B отправил %lu (повторов %lu); дубликатов принято: %lu/%lu; время %ld мс\n",
           A.c.n_tx, A.c.n_retx, B.c.n_tx, B.c.n_retx, A.c.n_dup, B.c.n_dup, ms);
    const int ok = A.got == total && B.got == total && !A.bad && !B.bad && !conn_has_output(&A.c) && !conn_has_output(&B.c);
    printf(ok ? "NET_SELFTEST_OK\n" : "NET_SELFTEST_FAIL\n");
    conn_free(&A.c); conn_free(&B.c);
    close(fa); close(fb);
    return ok ? 0 : 1;
}
