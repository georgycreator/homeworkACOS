// net.h — транспортный слой IDZ5: надёжная построчная доставка поверх UDP.
//
// UDP не даёт ни соединений, ни гарантий доставки, ни порядка. Прикладной протокол
// (см. proto.h) остаётся построчным и требует «надёжного упорядоченного потока строк»,
// поэтому здесь реализован небольшой транспортный протокол «MDP» (Mortar Datagram
// Protocol) поверх SOCK_DGRAM:
//
//   * каждая датаграмма начинается с 20-байтового заголовка (все числа — big-endian):
//        0      магия 0xA5
//        1      тип: 1 DATA, 2 ACK, 3 RST
//        2..3   длина полезной нагрузки
//        4..7   sid — идентификатор сеанса отправителя (случайный, выбирается при запуске)
//        8..11  seq — номер DATA-датаграммы (с 0, отдельно в каждом направлении)
//        12..15 ack — «жду seq=ack»: все датаграммы до ack доставлены (накопительное ACK)
//        16..19 sack — битовая маска: бит i == получена датаграмма ack+1+i (выборочное ACK)
//   * DATA несёт целые строки протокола (каждая заканчивается '\n'), до 1400 байт —
//     датаграмма не превышает MTU и не фрагментируется IP;
//   * отправитель держит окно из NET_WIN неподтверждённых датаграмм и повторяет их по таймеру
//     (RTO с экспоненциальным ростом; базовое значение подстраивается под измеренный RTT);
//   * получатель отбрасывает дубликаты, складывает пришедшие «не по порядку» датаграммы в
//     буфер и отдаёт приложению строки строго по порядку;
//   * RST — «сеанса не существует»: сервер отвечает им на DATA от неизвестного адреса
//     (клиент, которого сервер уже забыл, сразу узнаёт об этом).
// Живость собеседника определяет прикладной уровень (PING/PONG) и ICMP-ошибки
// (IP_RECVERR: «порт закрыт» приходит мгновенно, когда процесс убит).
//
// Для проверки надёжности предусмотрена эмуляция плохой сети: переменная окружения
//   IDZ5_NET_FAULTS="loss=20,dup=5,reorder=10,seed=7"
// заставляет программу терять, дублировать и переставлять свои исходящие датаграммы.
#ifndef NET_H
#define NET_H

#include <netinet/in.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include "proto.h"

#define NET_HDR_LEN      20
#define NET_MAX_PAYLOAD  1400
#define NET_MAX_DGRAM    (NET_HDR_LEN + NET_MAX_PAYLOAD)
#define NET_WIN          32          // окно отправки/приёма (датаграмм); совпадает с шириной sack
#define NET_RTO_CAP_MS   1000        // потолок таймера повторной отправки

enum { PKT_DATA = 1, PKT_ACK = 2, PKT_RST = 3 };

// Разобранный заголовок датаграммы.
typedef struct {
    uint8_t     type;
    uint16_t    len;
    uint32_t    sid, seq, ack, sack;
    const char *payload;             // указывает внутрь исходного буфера
} pkt_hdr_t;

// Проверить структуру датаграммы и разобрать заголовок. 1 — корректна, 0 — мусор.
int net_pkt_parse(const void *buf, size_t n, pkt_hdr_t *h);

typedef struct npkt npkt_t;          // отправленная, но не подтверждённая датаграмма

// «Канал» к одному собеседнику: состояние надёжной доставки поверх общего UDP-сокета.
typedef struct {
    int      fd;                     // UDP-сокет (у сервера общий для всех, закрывает его владелец)
    struct sockaddr_in peer;         // адрес собеседника
    uint32_t my_sid, peer_sid;       // идентификаторы сеансов: наш и собеседника
    int      established;            // от собеседника получена хотя бы одна корректная датаграмма
    int      reset;                  // получен RST
    char     reset_text[128];        // пояснение из RST

    // --- приём
    uint32_t rcv_nxt;                // следующий ожидаемый seq
    char    *ooo[NET_WIN];           // датаграммы, пришедшие раньше времени
    uint16_t ooo_len[NET_WIN];
    uint32_t ooo_seq[NET_WIN];
    char     rbuf[2 * NET_MAX_PAYLOAD];   // доставленные по порядку байты (целые строки)
    size_t   rlen;
    int      need_ack;               // собеседнику нужно отправить подтверждение

    // --- отправка
    char    *wbuf;                   // очередь строк, ещё не упакованных в датаграммы
    size_t   woff, wlen, wcap, wmax; // wmax — предел очереди (защита от медленных клиентов)
    npkt_t  *win[NET_WIN];           // неподтверждённые датаграммы (индекс seq % NET_WIN)
    uint32_t snd_una, snd_nxt;       // старейший неподтверждённый seq / следующий новый seq
    long     rto_min, rto_max, rto;  // таймер повторной отправки, мс
    long     srtt;                   // сглаженный RTT, мс (0 — ещё не измерялся)

    int      eof;                    // собеседник сообщил о закрытии (BYE) — выставляет приложение
    int      dead;                   // ошибка: переполнение очереди, ICMP «порт закрыт» и т. п.
    long     last_rx_ms;             // когда пришла последняя корректная датаграмма

    // Счётчики для статистики.
    unsigned long n_tx, n_retx, n_rx, n_dup;
} conn_t;

void conn_init(conn_t *c, int fd, const struct sockaddr_in *peer, uint32_t my_sid,
               size_t wmax, long rto_ms);
// Освободить буферы канала. Сокет НЕ закрывается (он может быть общим).
void conn_free(conn_t *c);
void conn_set_rto(conn_t *c, long rto_min, long rto_max);

// Принять корректно разобранную датаграмму от собеседника. 1 — принята, 0 — отброшена
// (чужой сеанс). Полученные строки становятся доступны через conn_getline().
int  conn_on_packet(conn_t *c, const pkt_hdr_t *h, long now);

// Достать следующую строку без '\n' (и без '\r').
// 1 — строка получена, 0 — полной строки пока нет, -1 — строка слишком длинная.
int  conn_getline(conn_t *c, char *out, size_t cap);

// Поставить строку в очередь отправки ('\n' добавляется автоматически; длиннее
// PROTO_MAX_LINE-1 байт строка усекается).
int  conn_send(conn_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int  conn_vsend(conn_t *c, const char *fmt, va_list ap);
// Упаковать очередь в датаграммы, отправить, повторить просроченные, выслать ACK.
// 0 — успех, -1 — канал неработоспособен.
int  conn_flush(conn_t *c, long now);
// Есть ли неотправленное или неподтверждённое.
int  conn_has_output(const conn_t *c);
// Через сколько мс нужен conn_flush для повторной отправки (-1 — таймер не нужен).
long conn_timer_ms(const conn_t *c, long now);

// ---- сокеты ----------------------------------------------------------------

// UDP-сокет сервера: привязка к host:port (port == 0 — любой свободный; фактический порт
// возвращается через *bound_port). Возвращает неблокирующий fd или -1.
int  net_udp_bind(const char *host, int port, int *bound_port);
// UDP-сокет клиента (порт назначит система при первой отправке). Неблокирующий fd или -1.
int  net_udp_open(void);
// Разрешить имя/адрес в IPv4-адрес сокета. 0 — успех.
int  net_resolve(const char *host, int port, struct sockaddr_in *out);
// «ip:port» в буфер.
void net_addr_str(const struct sockaddr_in *a, char *buf, size_t cap);
static inline int net_addr_eq(const struct sockaddr_in *a, const struct sockaddr_in *b) {
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}
// Принять одну датаграмму (неблокирующе). Возвращает длину или -1 (нет данных).
ssize_t net_recv(int fd, void *buf, size_t cap, struct sockaddr_in *from);
// Отправить датаграмму (с учётом эмуляции сбоев). Ошибки отправки игнорируются —
// для надёжного слоя это обычная «потеря».
void net_send(int fd, const struct sockaddr_in *to, const void *buf, size_t len);
// Отправить RST с текстовым пояснением.
void net_send_rst(int fd, const struct sockaddr_in *to, uint32_t sid, const char *text);
// Прочитать одну ICMP-ошибку из очереди ошибок сокета (IP_RECVERR). 1 — прочитана, адрес
// назначения исходной датаграммы записан в *dest, *refused == 1, если порт/хост недоступен;
// 0 — очередь пуста.
int  net_read_error(int fd, struct sockaddr_in *dest, int *refused);
// Случайное 32-битное число (из /dev/urandom).
uint32_t net_random_u32(void);

#endif // NET_H
