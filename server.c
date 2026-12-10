/*
 * Linux Batting 서버
 *
 * 아두이노(시리얼)와 브라우저(HTTP) 사이를 잇는 작은 서버.
 *   - 아두이노가 "HIT"을 보내면 연결된 브라우저 전부에 즉시 전달 (Server-Sent Events)
 *   - 아두이노가 보낸 조이스틱 위치(JOY)도 그대로 브라우저로 전달
 *   - 브라우저가 보낸 LED·점수 명령(/cmd)을 검사해서 아두이노로 전달
 *   - 브라우저가 보낸 판정 결과(/result)를 batting.log 에 기록
 *   - 아두이노가 뽑혀도 서버는 계속 돌고, 2초마다 다시 연결을 시도 (핫플러그)
 *
 * 스레드 없이 select() 하나로 시리얼, 서버 소켓, 브라우저 연결을 모두 처리한다.
 *
 * 빌드: make server     실행: ./server -d /dev/ttyACM0 -p 8080
 */
#define _DEFAULT_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define MAX_CLIENTS 16
#define REQ_MAX 4096
#define RECONNECT_MS 2000
#define KEEPALIVE_MS 15000

typedef struct {
    int fd;
    int is_sse;           /* 이벤트 스트림으로 열려 있는 브라우저 */
    char req[REQ_MAX];
    size_t len;
} Client;

static Client clients[MAX_CLIENTS];
static int serial_fd = -1;
static char serial_line[128];
static size_t serial_len = 0;
static const char *device = "/dev/ttyACM0";
static const char *web_root = "web";
static int keyboard_only = 0;
static FILE *logf;
static volatile sig_atomic_t g_quit = 0;

static void on_signal(int s) { (void)s; g_quit = 1; }

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* 서버 자신의 동작 기록 (화면 출력) */
static void say(const char *fmt, ...) {
    char ts[16];
    time_t t = time(NULL);
    strftime(ts, sizeof ts, "%H:%M:%S", localtime(&t));
    printf("[%s] ", ts);
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

/* ---------- 브라우저로 보내기 ---------- */

static void send_all(int fd, const char *buf, size_t n) {
    while (n > 0) {
        ssize_t w = send(fd, buf, n, MSG_NOSIGNAL);
        if (w <= 0) return; /* 느린 클라이언트는 이번 메시지를 놓친다 */
        buf += w;
        n -= (size_t)w;
    }
}

static void close_client(Client *c) {
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->is_sse = 0;
    c->len = 0;
}

static void broadcast(const char *event, const char *data) {
    char msg[256];
    int n = snprintf(msg, sizeof msg, "event: %s\ndata: %s\n\n", event, data);
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0 && clients[i].is_sse) send_all(clients[i].fd, msg, (size_t)n);
}

static void broadcast_status(void) {
    char data[96];
    snprintf(data, sizeof data, "{\"controller\":%s,\"device\":\"%s\"}",
             serial_fd >= 0 ? "true" : "false", keyboard_only ? "keyboard" : device);
    broadcast("status", data);
}

/* ---------- 시리얼 (아두이노) ---------- */

static int serial_open(const char *path) {
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) return -1;
    struct termios tio;
    if (tcgetattr(fd, &tio) < 0) { close(fd); return -1; }
    cfmakeraw(&tio);
    cfsetispeed(&tio, B115200);
    cfsetospeed(&tio, B115200);
    tio.c_cflag |= (CLOCAL | CREAD);
    if (tcsetattr(fd, TCSANOW, &tio) < 0) { close(fd); return -1; }
    tcflush(fd, TCIOFLUSH);
    return fd;
}

static void serial_try_connect(void) {
    if (keyboard_only || serial_fd >= 0) return;
    int fd = serial_open(device);
    if (fd < 0) return;
    serial_fd = fd;
    serial_len = 0;
    say("컨트롤러 연결됨: %s", device);
    if (logf) { fprintf(logf, "# serial connected: %s\n", device); fflush(logf); }
    broadcast_status();
}

static void serial_lost(const char *why) {
    close(serial_fd);
    serial_fd = -1;
    say("컨트롤러 연결 끊김 (%s) - %dms마다 다시 연결 시도", why, RECONNECT_MS);
    if (logf) { fprintf(logf, "# serial lost: %s\n", why); fflush(logf); }
    broadcast_status();
}

/* 아두이노로 명령 한 줄을 보낸다 (예: "B2", "R5") */
static void serial_send_line(const char *cmd) {
    if (serial_fd < 0) return;
    char line[16];
    int n = snprintf(line, sizeof line, "%s\n", cmd);
    if (write(serial_fd, line, (size_t)n) < 0 && errno != EAGAIN) serial_lost(strerror(errno));
}

static void serial_handle_line(const char *line) {
    if (strncmp(line, "HIT", 3) == 0) {
        char data[64];
        unsigned long ms = line[3] ? strtoul(line + 4, NULL, 10) : 0; /* 숫자만 꺼낸다 */
        snprintf(data, sizeof data, "{\"arduino_ms\":%lu}", ms);
        broadcast("hit", data);
    } else if (strncmp(line, "JOY ", 4) == 0) {
        int x = 0, y = 0;
        if (sscanf(line + 4, "%d %d", &x, &y) == 2) {
            x = x < -100 ? -100 : (x > 100 ? 100 : x);
            y = y < -100 ? -100 : (y > 100 ? 100 : y);
            char data[48];
            snprintf(data, sizeof data, "{\"x\":%d,\"y\":%d}", x, y);
            broadcast("joy", data);
        }
    } else if (strncmp(line, "READY", 5) == 0) {
        say("아두이노 준비 완료");
        broadcast_status();
    }
}

static void serial_read(void) {
    char buf[64];
    ssize_t n = read(serial_fd, buf, sizeof buf);
    if (n == 0) { serial_lost("EOF"); return; }
    if (n < 0) {
        if (errno != EAGAIN && errno != EINTR) serial_lost(strerror(errno));
        return;
    }
    for (ssize_t i = 0; i < n; i++) {
        char c = buf[i];
        if (c == '\r') continue;
        if (c == '\n') {
            serial_line[serial_len] = '\0';
            serial_handle_line(serial_line);
            serial_len = 0;
        } else if (serial_len < sizeof serial_line - 1) {
            serial_line[serial_len++] = c;
        } else {
            serial_len = 0;
        }
    }
}

/* ---------- HTTP ---------- */

static void reply(Client *c, const char *status, const char *type, const char *body, size_t blen) {
    char head[256];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                     status, type, blen);
    send_all(c->fd, head, (size_t)n);
    if (blen) send_all(c->fd, body, blen);
    close_client(c);
}

static void serve_file(Client *c, const char *name, const char *type) {
    char path[512];
    snprintf(path, sizeof path, "%s/%s", web_root, name);
    FILE *f = fopen(path, "rb");
    if (!f) { reply(c, "404 Not Found", "text/plain", "not found", 9); return; }
    struct stat st;
    fstat(fileno(f), &st);
    char *buf = malloc((size_t)st.st_size);
    size_t n = buf ? fread(buf, 1, (size_t)st.st_size, f) : 0;
    fclose(f);
    reply(c, "200 OK", type, buf, n);
    free(buf);
}

/* "?r=HIT&d=-12.3" 같은 쿼리에서 key의 값을 꺼낸다 */
static int query_get(const char *q, const char *key, char *out, size_t outlen) {
    size_t kl = strlen(key);
    while (q && *q) {
        if (strncmp(q, key, kl) == 0 && q[kl] == '=') {
            q += kl + 1;
            size_t i = 0;
            while (*q && *q != '&' && i < outlen - 1) {
                char ch = *q++;
                /* 로그 파일이 깨지지 않도록 영문, 숫자, 일부 기호만 허용 */
                if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                    ch == '-' || ch == '.' || ch == '_')
                    out[i++] = ch;
            }
            out[i] = '\0';
            return 1;
        }
        q = strchr(q, '&');
        if (q) q++;
    }
    out[0] = '\0';
    return 0;
}

static void handle_result(Client *c, const char *query) {
    char r[16], d[16], p[16], t[16], n[16], src[16], z[8], m[16];
    query_get(query, "r", r, sizeof r);     /* 판정 */
    query_get(query, "d", d, sizeof d);     /* 타이밍 차이 ms (+ 늦음) */
    query_get(query, "p", p, sizeof p);     /* 구종 */
    query_get(query, "t", t, sizeof t);     /* 공 비행 시간 ms */
    query_get(query, "n", n, sizeof n);     /* 투구 번호 */
    query_get(query, "s", src, sizeof src); /* 입력 장치 */
    query_get(query, "z", z, sizeof z);     /* 스트라이크 존 안(in)/밖(out) */
    query_get(query, "m", m, sizeof m);     /* 배트 중심과 공 사이 거리 */
    if (!r[0]) { reply(c, "400 Bad Request", "text/plain", "bad result", 10); return; }

    if (logf) {
        time_t now = time(NULL);
        char ts[32];
        strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%S", localtime(&now));
        fprintf(logf, "%s,%s,%s,%s,%s,%s,%s,%s,%s\n", ts, n, p, t, d, r, src[0] ? src : "-", z, m);
        fflush(logf);
    }
    say("투구 %s: %-10s %-8s 존 %-3s 타이밍 %sms 거리 %s", n, r, p, z, d[0] ? d : "-", m[0] ? m : "-");
    reply(c, "204 No Content", "text/plain", NULL, 0);
}

/* /cmd?c=B2 : 브라우저가 보낸 LED·점수 명령을 검사한 뒤 아두이노로 전달 */
static void handle_cmd(Client *c, const char *query) {
    char cmd[8];
    query_get(query, "c", cmd, sizeof cmd);
    int ok = cmd[0] && strchr("PBSOHR", cmd[0]) != NULL && strlen(cmd) <= 5;
    for (size_t i = 1; ok && cmd[i]; i++)
        if (cmd[i] < '0' || cmd[i] > '9') ok = 0;
    if (!ok) { reply(c, "400 Bad Request", "text/plain", "bad cmd", 7); return; }
    serial_send_line(cmd);
    reply(c, "204 No Content", "text/plain", NULL, 0);
}

static void handle_request(Client *c) {
    char method[8], target[512];
    if (sscanf(c->req, "%7s %511s", method, target) != 2) {
        reply(c, "400 Bad Request", "text/plain", "bad request", 11);
        return;
    }
    char *query = strchr(target, '?');
    if (query) *query++ = '\0';

    if (!strcmp(target, "/") || !strcmp(target, "/index.html")) {
        serve_file(c, "index.html", "text/html; charset=utf-8");
    } else if (!strcmp(target, "/events")) {
        const char *head = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                           "Cache-Control: no-store\r\nConnection: keep-alive\r\n\r\n";
        send_all(c->fd, head, strlen(head));
        c->is_sse = 1;
        c->len = 0;
        broadcast_status();
    } else if (!strcmp(target, "/favicon.ico")) {
        reply(c, "204 No Content", "text/plain", NULL, 0);
    } else if (!strcmp(target, "/cmd")) {
        handle_cmd(c, query);
    } else if (!strcmp(target, "/result")) {
        handle_result(c, query);
    } else {
        reply(c, "404 Not Found", "text/plain", "not found", 9);
    }
}

static void client_read(Client *c) {
    ssize_t n = recv(c->fd, c->req + c->len, REQ_MAX - 1 - c->len, 0);
    if (n <= 0) { close_client(c); return; }
    if (c->is_sse) { c->len = 0; return; } /* 스트림 연결에서 온 데이터는 무시 */
    c->len += (size_t)n;
    c->req[c->len] = '\0';
    if (strstr(c->req, "\r\n\r\n")) handle_request(c);
    else if (c->len >= REQ_MAX - 1) reply(c, "413 Payload Too Large", "text/plain", "too large", 9);
}

/* ---------- main ---------- */

int main(int argc, char **argv) {
    int port = 8080;
    const char *log_path = "batting.log";
    int opt;
    while ((opt = getopt(argc, argv, "d:p:l:w:kh")) != -1) {
        switch (opt) {
        case 'd': device = optarg; break;
        case 'p': port = atoi(optarg); break;
        case 'l': log_path = optarg; break;
        case 'w': web_root = optarg; break;
        case 'k': keyboard_only = 1; break;
        default:
            fprintf(stderr, "사용법: %s [-d /dev/ttyACM0] [-p 8080] [-l batting.log] [-w web] [-k]\n", argv[0]);
            return opt == 'h' ? 0 : 1;
        }
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    for (int i = 0; i < MAX_CLIENTS; i++) clients[i].fd = -1;

    int new_file = access(log_path, F_OK) != 0;
    logf = fopen(log_path, "a");
    if (logf && new_file) fprintf(logf, "time,pitch_no,type,travel_ms,delta_ms,result,source,zone,miss\n");

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((unsigned short)port);
    if (bind(lfd, (struct sockaddr *)&addr, sizeof addr) < 0 || listen(lfd, 16) < 0) {
        perror("서버 시작 실패");
        return 1;
    }
    fcntl(lfd, F_SETFL, O_NONBLOCK);

    say("Linux Batting 서버 시작: http://<이 Linux의 IP>:%d  (IP 확인: hostname -I)", port);
    if (keyboard_only) say("키보드 모드 (아두이노 없이 스페이스바로 스윙)");
    serial_try_connect();
    if (!keyboard_only && serial_fd < 0) say("%s 없음 - 아두이노를 연결하면 자동으로 붙어요", device);

    double last_try = now_ms(), last_ping = now_ms();
    while (!g_quit) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(lfd, &rfds);
        int maxfd = lfd;
        if (serial_fd >= 0) { FD_SET(serial_fd, &rfds); if (serial_fd > maxfd) maxfd = serial_fd; }
        for (int i = 0; i < MAX_CLIENTS; i++)
            if (clients[i].fd >= 0) { FD_SET(clients[i].fd, &rfds); if (clients[i].fd > maxfd) maxfd = clients[i].fd; }

        struct timeval tv = {0, 200000};
        int rc = select(maxfd + 1, &rfds, NULL, NULL, &tv);
        if (rc < 0) { if (errno == EINTR) continue; perror("select"); break; }

        if (serial_fd >= 0 && FD_ISSET(serial_fd, &rfds)) serial_read();

        if (FD_ISSET(lfd, &rfds)) {
            int cfd;
            while ((cfd = accept(lfd, NULL, NULL)) >= 0) {
                int slot = -1;
                for (int i = 0; i < MAX_CLIENTS; i++) if (clients[i].fd < 0) { slot = i; break; }
                if (slot < 0) { close(cfd); continue; }
                int flag = 1;
                setsockopt(cfd, IPPROTO_TCP, 1 /* TCP_NODELAY */, &flag, sizeof flag);
                clients[slot].fd = cfd;
                clients[slot].len = 0;
                clients[slot].is_sse = 0;
            }
        }

        for (int i = 0; i < MAX_CLIENTS; i++)
            if (clients[i].fd >= 0 && FD_ISSET(clients[i].fd, &rfds)) client_read(&clients[i]);

        double t = now_ms();
        if (!keyboard_only && serial_fd < 0 && t - last_try >= RECONNECT_MS) {
            last_try = t;
            serial_try_connect();
        }
        if (t - last_ping >= KEEPALIVE_MS) { /* 브라우저 연결이 끊기지 않게 주기적으로 신호 */
            last_ping = t;
            for (int i = 0; i < MAX_CLIENTS; i++)
                if (clients[i].fd >= 0 && clients[i].is_sse) send_all(clients[i].fd, ": ping\n\n", 8);
        }
    }

    say("서버 종료");
    for (int i = 0; i < MAX_CLIENTS; i++) close_client(&clients[i]);
    if (serial_fd >= 0) close(serial_fd);
    close(lfd);
    if (logf) fclose(logf);
    return 0;
}
