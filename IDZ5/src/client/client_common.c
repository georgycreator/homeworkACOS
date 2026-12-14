#define _POSIX_C_SOURCE 200809L
#include "client_common.h"
#include "log.h"
#include "proto.h"
#include "signals.h"
#include "util.h"

#include <errno.h>
#include <getopt.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *g_log_path = NULL;

int client_send(client_app_t *app, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const int r = conn_vsend(&app->conn, fmt, ap);
    va_end(ap);
    return r;
}

int client_parse_common(client_app_t *app, int argc, char **argv,
                        const char *extra_short, int (*extra)(int opt, const char *arg),
                        const struct option *extra_long) {
    app->host = "127.0.0.1";
    app->port = 5000;
    app->retries = 20;
    app->retry_ms = 250;
    app->rto_ms = 100;
    app->server_timeout_ms = 5000;

    // Общие длинные ключи + ключи конкретного клиента.
    struct option opts[24];
    int n = 0;
    static const struct option common[] = {
        {"server", required_argument, 0, 's'}, {"port", required_argument, 0, 'p'},
        {"retries", required_argument, 0, 2000}, {"retry-ms", required_argument, 0, 2001},
        {"log", required_argument, 0, 2002}, {"quiet", no_argument, 0, 2003},
        {"rto", required_argument, 0, 2004}, {"server-timeout", required_argument, 0, 2005},
        {"help", no_argument, 0, 'h'},
    };
    for (size_t i = 0; i < sizeof(common) / sizeof(common[0]); i++) opts[n++] = common[i];
    for (const struct option *o = extra_long; o && o->name; o++) opts[n++] = *o;
    opts[n] = (struct option){0, 0, 0, 0};

    char shortopts[64];
    snprintf(shortopts, sizeof(shortopts), "s:p:h%s", extra_short ? extra_short : "");

    optind = 1;
    long v;
    int opt;
    while ((opt = getopt_long(argc, argv, shortopts, opts, NULL)) != -1) {
        switch (opt) {
            case 's': app->host = optarg; break;
            case 'p':
                if (util_parse_long(optarg, 1, 65535, &v) < 0) { fprintf(stderr, "Неверный порт: %s\n", optarg); return -1; }
                app->port = (int)v;
                break;
            case 2000:
                if (util_parse_long(optarg, 0, 100000, &v) < 0) { fprintf(stderr, "Неверное --retries\n"); return -1; }
                app->retries = (int)v;
                break;
            case 2001:
                if (util_parse_long(optarg, 10, 60000, &v) < 0) { fprintf(stderr, "Неверное --retry-ms\n"); return -1; }
                app->retry_ms = (int)v;
                break;
            case 2002: g_log_path = optarg; break;
            case 2003: log_set_console(0); break;
            case 2004:
                if (util_parse_long(optarg, 5, 5000, &v) < 0) { fprintf(stderr, "Неверное --rto (5..5000 мс)\n"); return -1; }
                app->rto_ms = (int)v;
                break;
            case 2005:
                if (util_parse_long(optarg, 1500, 600000, &v) < 0) { fprintf(stderr, "Неверное --server-timeout (1500..600000 мс)\n"); return -1; }
                app->server_timeout_ms = (int)v;
                break;
            case 'h': return 1;
            case '?': return -1;
            default:
                if (!extra || extra(opt, optarg) < 0) return -1;
        }
    }
    if (optind < argc) { fprintf(stderr, "Лишние аргументы: %s\n", argv[optind]); return -1; }
    return 0;
}

// Разобрать готовые строки канала и передать их приложению. 1 — работа завершена.
static int pump_lines(client_app_t *app) {
    char line[PROTO_MAX_LINE];
    int lr;
    while ((lr = conn_getline(&app->conn, line, sizeof(line))) != 0) {
        if (lr < 0) { log_printf("[КЛИЕНТ] Нарушение протокола: слишком длинная строка\n"); app->exit_code = 2; return 1; }
        char *rest = strchr(line, ' ');
        if (rest) *rest++ = '\0'; else rest = line + strlen(line);
        if (strcmp(line, "PING") == 0) {                 // проверка «живости» от сервера
            client_send(app, "PONG");
            continue;
        }
        if (strcmp(line, "ERR") == 0) {
            log_printf("[СЕРВЕР] Отказ: %s\n", rest);
            app->exit_code = 1;
            return 1;
        }
        if (app->on_line(app, line, rest)) return 1;
    }
    return 0;
}

// Принять всё, что накопилось в сокете. Каждая датаграмма: проверка отправителя →
// транспортный слой → разбор готовых строк. Возвращает 1, если работа завершена.
static int pump_socket(client_app_t *app, long now, const struct sockaddr_in *srv) {
    for (int guard = 0; guard < 4096; guard++) {
        uint8_t buf[NET_MAX_DGRAM + 64];
        struct sockaddr_in from;
        const ssize_t n = net_recv(app->fd, buf, sizeof(buf), &from);
        if (n < 0) break;
        pkt_hdr_t h;
        if (!net_pkt_parse(buf, (size_t)n, &h)) continue;               // мусор
        // До первого ответа принимаем пакет с порта сервера с любого его адреса (сервер мог
        // ответить с другого интерфейса); после — только от запомненного собеседника.
        if (!app->conn.established) {
            if (from.sin_port != srv->sin_port) continue;
            app->conn.peer = from;
        } else if (!net_addr_eq(&from, &app->conn.peer)) {
            continue;
        }
        if (!conn_on_packet(&app->conn, &h, now)) continue;
        if (pump_lines(app)) return 1;
        if (app->conn.reset) break;
    }
    return 0;
}

// Прочитать очередь ICMP-ошибок. Возвращает 1, если сервер недоступен («порт закрыт»).
static int server_refused(client_app_t *app) {
    int refused_any = 0;
    struct sockaddr_in dest;
    int refused;
    while (net_read_error(app->fd, &dest, &refused)) if (refused) refused_any = 1;
    return refused_any;
}

// Дослать накопленное и подождать подтверждений (но не дольше max_ms): после BYE и END
// сервер должен узнать, что мы получили его последнее сообщение. На повторные
// датаграммы сервера (если наш ACK потерялся) отвечаем ещё раз.
static void linger(client_app_t *app, long max_ms, int wait_for_ack, const struct sockaddr_in *srv) {
    const long start = now_ms();
    long quiet_since = start;
    for (;;) {
        const long now = now_ms();
        if (now - start >= max_ms) break;
        conn_flush(&app->conn, now);
        if (wait_for_ack && !conn_has_output(&app->conn)) break;
        if (!wait_for_ack && now - quiet_since >= app->rto_ms + 20) break;
        struct pollfd p = { app->fd, POLLIN, 0 };
        (void)poll(&p, 1, 10);
        const unsigned long before = app->conn.n_rx;
        (void)server_refused(app);
        // Входящие строки уже не интересны (работа завершена), но ACK нужно отправить.
        uint8_t buf[NET_MAX_DGRAM + 64];
        struct sockaddr_in from;
        ssize_t n;
        while ((n = net_recv(app->fd, buf, sizeof(buf), &from)) >= 0) {
            pkt_hdr_t h;
            if (net_pkt_parse(buf, (size_t)n, &h) && net_addr_eq(&from, &app->conn.peer))
                conn_on_packet(&app->conn, &h, now_ms());
            app->conn.rlen = 0;
        }
        if (app->conn.n_rx != before) quiet_since = now_ms();
        if (app->conn.reset) break;
    }
    (void)srv;
}

int client_run(client_app_t *app) {
    if (signals_install() < 0) { fprintf(stderr, "Не удалось установить обработчики сигналов\n"); return 1; }
    if (g_log_path && log_open(g_log_path) < 0) { fprintf(stderr, "Не удалось открыть лог: %s\n", g_log_path); return 1; }

    // 1. Разрешить адрес сервера (имя может стать доступным позже — повторяем).
    struct sockaddr_in srv;
    for (int attempt = 0; ; attempt++) {
        if (net_resolve(app->host, app->port, &srv) == 0) break;
        if (attempt >= app->retries || signals_stop_requested()) {
            log_printf("[КЛИЕНТ] Не удалось определить адрес сервера %s:%d\n", app->host, app->port);
            log_close();
            return 2;
        }
        sleep_ms(app->retry_ms);
    }

    app->fd = net_udp_open();
    if (app->fd < 0) {
        log_printf("[КЛИЕНТ] Не удалось создать UDP-сокет: %s\n", strerror(errno));
        log_close();
        return 2;
    }
    char sa[64];
    net_addr_str(&srv, sa, sizeof(sa));
    conn_init(&app->conn, app->fd, &srv, net_random_u32(), 4u * 1024u * 1024u, app->retry_ms);
    conn_set_rto(&app->conn, app->retry_ms, app->retry_ms);     // на время рукопожатия: без роста таймера
    client_send(app, "HELLO %s", app->role);

    // 2. Рукопожатие: повторяем HELLO каждые retry_ms, пока сервер не ответит.
    //    (UDP «подключения» не имеет: сервер может быть ещё не запущен — ICMP-отказы игнорируем.)
    const long t0 = now_ms();
    const long limit = (long)(app->retries + 1) * app->retry_ms;
    int announced = 0;
    while (!app->conn.established && !app->conn.reset) {
        const long now = now_ms();
        if (signals_stop_requested() || now - t0 >= limit) {
            log_printf("[КЛИЕНТ] Не удалось связаться с сервером %s\n", sa);
            conn_free(&app->conn); close(app->fd); log_close();
            return 2;
        }
        if (now - t0 >= app->retry_ms && !announced) {
            log_printf("[КЛИЕНТ] Сервер %s пока не отвечает, повторяю попытки...\n", sa);
            announced = 1;
        }
        conn_flush(&app->conn, now);
        struct pollfd p = { app->fd, POLLIN, 0 };
        (void)poll(&p, 1, 20);
        (void)server_refused(app);
        // Приём без разбора строк: первое же сообщение сервера разберёт основной цикл.
        uint8_t buf[NET_MAX_DGRAM + 64];
        struct sockaddr_in from;
        ssize_t n;
        while (!app->conn.established && !app->conn.reset && (n = net_recv(app->fd, buf, sizeof(buf), &from)) >= 0) {
            pkt_hdr_t h;
            if (!net_pkt_parse(buf, (size_t)n, &h) || from.sin_port != srv.sin_port) continue;
            if (h.type != PKT_RST) app->conn.peer = from;
            conn_on_packet(&app->conn, &h, now_ms());
        }
    }
    conn_set_rto(&app->conn, app->rto_ms, NET_RTO_CAP_MS);
    app->conn.rto = app->rto_ms;
    log_printf("[КЛИЕНТ] Сеанс с сервером %s установлен (UDP), роль %s\n", sa, app->role);

    int finished = 0;
    app->exit_code = 0;
    if (app->conn.reset) {                                       // сервер ответил отказом сразу
        log_printf("[СЕРВЕР] Отказ: %s\n", app->conn.reset_text);
        app->exit_code = 1;
        finished = 1;
    }
    app->conn.last_rx_ms = now_ms();
    int said_bye = 0;
    long refused_since = 0;                                      // момент первого ICMP-отказа

    // 3. Основной цикл.
    while (!finished) {
        if (signals_stop_requested()) {
            log_printf("[КЛИЕНТ] Получен сигнал завершения, отключаюсь от сервера\n");
            client_send(app, "BYE");
            said_bye = 1;
            break;
        }
        // Строки, пришедшие вместе с ответом на HELLO, ждут разбора в буфере канала.
        if (app->conn.rlen > 0 && pump_lines(app)) { finished = 1; break; }
        long wait = app->timer_ms ? app->timer_ms(app) : -1;
        const long rt = conn_timer_ms(&app->conn, now_ms());
        if (wait < 0 || wait > 200) wait = 200;      // просыпаемся и для проверки сигналов
        if (rt >= 0 && rt < wait) wait = rt;
        if (refused_since && wait > 50) wait = 50;
        struct pollfd p = { app->fd, POLLIN, 0 };
        const int rc = poll(&p, 1, (int)wait);
        if (rc < 0 && errno != EINTR) { log_printf("[КЛИЕНТ] poll: %s\n", strerror(errno)); app->exit_code = 2; break; }

        long now = now_ms();
        if (rc > 0 && (p.revents & POLLIN)) finished = pump_socket(app, now, &srv);
        // ICMP «порт закрыт» сразу не приговор (мог относиться к старой датаграмме): сервер
        // считается недоступным, если после отказа от него ничего не пришло за 300 мс.
        if (server_refused(app) && !refused_since) refused_since = now_ms();
        if (refused_since && !finished) {
            if (app->conn.last_rx_ms > refused_since) refused_since = 0;
            else if (now_ms() - refused_since >= 300) {
                log_printf("[КЛИЕНТ] Сервер недоступен (порт закрыт): связь потеряна без сообщения о завершении\n");
                app->exit_code = 2;
                break;
            }
        }
        if (!finished && app->conn.reset) {
            log_printf("[КЛИЕНТ] Сервер разорвал сеанс (%s)\n", app->conn.reset_text[0] ? app->conn.reset_text : "RST");
            app->exit_code = 2;
            break;
        }
        if (!finished && app->on_timer && app->timer_ms && app->timer_ms(app) == 0) app->on_timer(app);
        now = now_ms();
        if (!finished) conn_flush(&app->conn, now);
        if (!finished && app->conn.dead) {
            log_printf("[КЛИЕНТ] Ошибка канала связи с сервером\n");
            app->exit_code = 2;
            break;
        }
        if (!finished && now - app->conn.last_rx_ms > app->server_timeout_ms) {
            log_printf("[КЛИЕНТ] Сервер не подаёт признаков жизни более %d мс — завершаю работу\n", app->server_timeout_ms);
            app->exit_code = 2;
            break;
        }
    }
    // 4. Прощание: BYE нужно донести (ждём ACK), после END — подтвердить его получение.
    if (said_bye) linger(app, 600, 1, &srv);
    else if (finished && app->exit_code == 0) linger(app, 400, 0, &srv);
    conn_free(&app->conn);
    close(app->fd);
    log_printf("[КЛИЕНТ] Работа завершена (код %d)\n", app->exit_code);
    log_close();
    return app->exit_code;
}
