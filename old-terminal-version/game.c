/*
 * Linux Batting - 아두이노 버튼으로 치는 터미널 야구 게임
 *
 * 투수가 공을 던지면 공이 홈 플레이트로 날아온다.
 * 공이 플레이트에 닿는 순간에 맞춰 버튼(또는 스페이스바)을 누르면
 * 타이밍 차이에 따라 홈런 / 안타 / 파울 / 헛스윙으로 판정한다.
 *
 * 빌드: make            실행: ./batting -d /dev/ttyACM0
 * 키보드만으로 실행: ./batting -k
 */
#define _DEFAULT_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <ncurses.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

/* ---------- 판정 기준 (ms) ---------- */
#define WINDOW_HOMERUN 35
#define WINDOW_HIT 80
#define WINDOW_FOUL 130
#define LOOKING_GRACE 150 /* 공이 지나가고 이만큼 기다린 뒤 루킹 스트라이크 */

/* ---------- 화면 배치 ---------- */
#define LANE_Y 8
#define PITCHER_X 6
#define PLATE_X 62

typedef enum { ST_WINDUP, ST_FLIGHT, ST_RESULT, ST_GAMEOVER } State;
typedef enum { R_NONE, R_HOMERUN, R_HIT, R_FOUL, R_SWING_MISS, R_LOOKING, R_EARLY } Result;

typedef struct {
    const char *name;
    int min_ms, max_ms; /* 공이 날아가는 시간 범위 */
    int drop;           /* 커브처럼 떨어지는 정도 (줄 수) */
} PitchType;

static const PitchType PITCHES[] = {
    {"직구", 520, 680, 0},
    {"커브", 780, 950, 2},
    {"체인지업", 900, 1100, 1},
};
#define N_PITCHES (int)(sizeof(PITCHES) / sizeof(PITCHES[0]))

typedef struct {
    int serial_fd;        /* -1이면 키보드 전용 */
    char serial_buf[128]; /* 시리얼 한 줄을 모으는 버퍼 */
    size_t serial_len;
    const char *device;
    FILE *log;

    State state;
    double state_start;   /* 현재 상태가 시작된 시각 */
    double windup_ms;     /* 와인드업 시간 */
    double release_at;    /* 공을 놓은 시각 */
    double arrive_at;     /* 공이 플레이트에 닿는 시각 */
    int pitch_no;
    const PitchType *pitch;
    int travel_ms;

    int swung;            /* 이번 투구에서 이미 스윙했는지 */
    Result result;
    double delta_ms;      /* + 늦음, - 빠름 */
    const char *swing_src;

    int strikes, outs, runs, hits, homers;
    int bases;            /* 비트 0: 1루, 1: 2루, 2: 3루 */
    double sum_abs_delta;
    int timed_swings;
    char status[128];
} Game;

static volatile sig_atomic_t g_quit = 0;
static void on_signal(int sig) { (void)sig; g_quit = 1; }

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static int rand_between(int lo, int hi) { return lo + rand() % (hi - lo + 1); }

/* ---------- 시리얼 ---------- */

static int serial_open(const char *path) {
    int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (fd < 0) return -1;

    struct termios tio;
    if (tcgetattr(fd, &tio) < 0) { close(fd); return -1; }
    cfmakeraw(&tio);              /* 줄 단위 가공 없이 바이트 그대로 */
    cfsetispeed(&tio, B115200);
    cfsetospeed(&tio, B115200);
    tio.c_cflag |= (CLOCAL | CREAD);
    if (tcsetattr(fd, TCSANOW, &tio) < 0) { close(fd); return -1; }
    tcflush(fd, TCIOFLUSH);
    return fd;
}

static void serial_send(Game *g, char cmd) {
    if (g->serial_fd < 0) return;
    if (write(g->serial_fd, &cmd, 1) < 0 && errno != EAGAIN) {
        snprintf(g->status, sizeof g->status, "시리얼 쓰기 실패: %s", strerror(errno));
    }
}

static void serial_lost(Game *g, const char *why) {
    close(g->serial_fd);
    g->serial_fd = -1;
    snprintf(g->status, sizeof g->status, "컨트롤러 연결 끊김 (%s) - 스페이스바로 계속", why);
    if (g->log) fprintf(g->log, "# serial lost: %s\n", why);
}

/* ---------- 로그 ---------- */

static const char *result_name(Result r) {
    switch (r) {
    case R_HOMERUN: return "HOMERUN";
    case R_HIT: return "HIT";
    case R_FOUL: return "FOUL";
    case R_SWING_MISS: return "SWING_MISS";
    case R_LOOKING: return "LOOKING";
    case R_EARLY: return "EARLY";
    default: return "NONE";
    }
}

static void log_pitch(Game *g) {
    if (!g->log) return;
    time_t t = time(NULL);
    char ts[32];
    strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%S", localtime(&t));
    /* time,pitch_no,type,travel_ms,delta_ms,result,source */
    if (g->result == R_LOOKING || g->result == R_EARLY)
        fprintf(g->log, "%s,%d,%s,%d,,%s,%s\n", ts, g->pitch_no, g->pitch->name,
                g->travel_ms, result_name(g->result), g->swing_src ? g->swing_src : "-");
    else
        fprintf(g->log, "%s,%d,%s,%d,%.1f,%s,%s\n", ts, g->pitch_no, g->pitch->name,
                g->travel_ms, g->delta_ms, result_name(g->result), g->swing_src);
    fflush(g->log);
}

/* ---------- 게임 진행 ---------- */

static void new_pitch(Game *g) {
    g->state = ST_WINDUP;
    g->state_start = now_ms();
    g->windup_ms = rand_between(1000, 2400);
    g->pitch = &PITCHES[rand() % N_PITCHES];
    g->travel_ms = rand_between(g->pitch->min_ms, g->pitch->max_ms);
    g->swung = 0;
    g->result = R_NONE;
    g->swing_src = NULL;
    g->pitch_no++;
}

static void new_game(Game *g) {
    g->strikes = g->outs = g->runs = g->hits = g->homers = 0;
    g->bases = 0;
    g->sum_abs_delta = 0;
    g->timed_swings = 0;
    g->pitch_no = 0;
    new_pitch(g);
}

static void advance_runners(Game *g, int n) {
    /* 타자 포함 모든 주자를 n루씩 진루 */
    int b = (g->bases << 1) | 1; /* 타자를 0번 비트(홈)에 올리고 한 칸 민 상태 = 1루 */
    b <<= (n - 1);
    for (int i = 3; i < 8; i++)
        if (b & (1 << i)) g->runs++;
    g->bases = b & 0x7;
}

static void finish_pitch(Game *g, Result r, double delta, const char *src) {
    g->result = r;
    g->delta_ms = delta;
    g->swing_src = src;
    g->state = ST_RESULT;
    g->state_start = now_ms();

    if (r == R_HOMERUN || r == R_HIT || r == R_FOUL || r == R_SWING_MISS) {
        g->sum_abs_delta += delta < 0 ? -delta : delta;
        g->timed_swings++;
    }

    switch (r) {
    case R_HOMERUN:
        g->homers++;
        g->hits++;
        advance_runners(g, 4);
        g->strikes = 0;
        serial_send(g, '4');
        break;
    case R_HIT:
        g->hits++;
        advance_runners(g, 1);
        g->strikes = 0;
        serial_send(g, '1');
        break;
    case R_FOUL:
        if (g->strikes < 2) g->strikes++;
        serial_send(g, 'F');
        break;
    default: /* 헛스윙, 루킹, 너무 빠른 스윙 */
        g->strikes++;
        serial_send(g, 'S');
        break;
    }
    if (g->strikes >= 3) {
        g->outs++;
        g->strikes = 0;
    }
    log_pitch(g);
}

static void swing(Game *g, const char *src) {
    double t = now_ms();
    if (g->state == ST_GAMEOVER || g->state == ST_RESULT || g->swung) return;
    g->swung = 1;

    if (g->state == ST_WINDUP) { /* 공을 던지기도 전에 휘두름 */
        finish_pitch(g, R_EARLY, 0, src);
        return;
    }
    double delta = t - g->arrive_at; /* +면 늦음, -면 빠름 */
    double a = delta < 0 ? -delta : delta;
    Result r = a <= WINDOW_HOMERUN ? R_HOMERUN
             : a <= WINDOW_HIT     ? R_HIT
             : a <= WINDOW_FOUL    ? R_FOUL
                                   : R_SWING_MISS;
    finish_pitch(g, r, delta, src);
}

static void update(Game *g) {
    double t = now_ms();
    switch (g->state) {
    case ST_WINDUP:
        if (t - g->state_start >= g->windup_ms) {
            g->state = ST_FLIGHT;
            g->release_at = t;
            g->arrive_at = t + g->travel_ms;
            serial_send(g, 'P');
        }
        break;
    case ST_FLIGHT:
        if (t > g->arrive_at + LOOKING_GRACE) finish_pitch(g, R_LOOKING, 0, NULL);
        break;
    case ST_RESULT:
        if (t - g->state_start >= 1600) {
            if (g->outs >= 3) {
                g->state = ST_GAMEOVER;
            } else {
                new_pitch(g);
            }
        }
        break;
    case ST_GAMEOVER:
        break;
    }
}

/* ---------- 입력 ---------- */

static void handle_serial_line(Game *g, const char *line) {
    if (strncmp(line, "HIT", 3) == 0) {
        swing(g, "button");
    } else if (strncmp(line, "READY", 5) == 0) {
        snprintf(g->status, sizeof g->status, "컨트롤러 연결됨 (%s)", g->device);
    }
}

static void read_serial(Game *g) {
    char buf[64];
    ssize_t n = read(g->serial_fd, buf, sizeof buf);
    if (n == 0) { serial_lost(g, "EOF"); return; }
    if (n < 0) {
        if (errno != EAGAIN && errno != EINTR) serial_lost(g, strerror(errno));
        return;
    }
    for (ssize_t i = 0; i < n; i++) {
        char c = buf[i];
        if (c == '\r') continue;
        if (c == '\n') {
            g->serial_buf[g->serial_len] = '\0';
            handle_serial_line(g, g->serial_buf);
            g->serial_len = 0;
        } else if (g->serial_len < sizeof g->serial_buf - 1) {
            g->serial_buf[g->serial_len++] = c;
        } else {
            g->serial_len = 0; /* 너무 긴 줄은 버림 */
        }
    }
}

/* ---------- 화면 ---------- */

static void draw(Game *g) {
    erase();
    mvprintw(0, 2, "LINUX BATTING   %d회 투구   득점 %d   안타 %d (홈런 %d)",
             g->pitch_no, g->runs, g->hits, g->homers);
    mvprintw(1, 2, "S ");
    for (int i = 0; i < 2; i++) addstr(i < g->strikes ? "● " : "○ ");
    addstr("  O ");
    for (int i = 0; i < 2; i++) addstr(i < g->outs ? "● " : "○ ");
    mvprintw(1, 30, "주자 [%s][%s][%s]", g->bases & 1 ? "1" : " ", g->bases & 2 ? "2" : " ",
             g->bases & 4 ? "3" : " ");

    /* 투수, 타석, 홈 플레이트 */
    mvaddstr(LANE_Y - 1, PITCHER_X - 1, "투수");
    mvaddstr(LANE_Y, PITCHER_X, "P");
    mvaddstr(LANE_Y - 1, PLATE_X - 1, "타석");
    mvaddstr(LANE_Y + 1, PLATE_X, "^");
    for (int x = PITCHER_X + 2; x < PLATE_X; x += 4) mvaddstr(LANE_Y + 3, x, "-");

    double t = now_ms();
    if (g->state == ST_WINDUP) {
        mvaddstr(LANE_Y + 5, 2, "투수 와인드업... (공이 오기 전에 누르면 헛스윙)");
    } else if (g->state == ST_FLIGHT) {
        double p = (t - g->release_at) / g->travel_ms; /* 0 ~ 1 */
        if (p > 1.15) p = 1.15;
        int x = PITCHER_X + 1 + (int)((PLATE_X - PITCHER_X - 1) * p);
        int y = LANE_Y + (int)(g->pitch->drop * p * p); /* 끝으로 갈수록 떨어짐 */
        if (x < COLS) mvaddstr(y, x, "o");
        mvprintw(LANE_Y + 5, 2, "%s!", g->pitch->name);
    } else if (g->state == ST_RESULT || g->state == ST_GAMEOVER) {
        const char *msg = "";
        switch (g->result) {
        case R_HOMERUN: msg = "홈런!!!"; break;
        case R_HIT: msg = "안타!"; break;
        case R_FOUL: msg = "파울"; break;
        case R_SWING_MISS: msg = "헛스윙 스트라이크"; break;
        case R_LOOKING: msg = "루킹 스트라이크"; break;
        case R_EARLY: msg = "너무 빨라요 (공을 던지기 전)"; break;
        default: break;
        }
        mvprintw(LANE_Y + 5, 2, "%s  [%s %dms]", msg, g->pitch->name, g->travel_ms);
        if (g->result != R_LOOKING && g->result != R_EARLY)
            mvprintw(LANE_Y + 6, 2, "타이밍 %+.0fms (%s)", g->delta_ms,
                     g->delta_ms < 0 ? "빠름" : "늦음");
    }

    if (g->state == ST_GAMEOVER) {
        double avg = g->timed_swings ? g->sum_abs_delta / g->timed_swings : 0;
        mvprintw(LANE_Y + 8, 2, "경기 종료!  %d득점, 평균 타이밍 오차 %.0fms", g->runs, avg);
        mvaddstr(LANE_Y + 9, 2, "r: 다시 하기   q: 종료");
    }

    mvprintw(LINES - 2, 2, "입력: %s   스페이스: 스윙   q: 종료",
             g->serial_fd >= 0 ? "아두이노 버튼 + 키보드" : "키보드");
    if (g->status[0]) mvaddstr(LINES - 1, 2, g->status);
    refresh();
}

/* ---------- main ---------- */

static void usage(const char *prog) {
    fprintf(stderr, "사용법: %s [-d /dev/ttyACM0] [-k] [-l batting.log]\n"
                    "  -d  아두이노 시리얼 장치 (기본 /dev/ttyACM0)\n"
                    "  -k  아두이노 없이 키보드로만 실행\n"
                    "  -l  로그 파일 (기본 batting.log)\n", prog);
}

int main(int argc, char **argv) {
    Game g;
    memset(&g, 0, sizeof g);
    g.device = "/dev/ttyACM0";
    const char *log_path = "batting.log";
    int keyboard_only = 0;

    int opt;
    while ((opt = getopt(argc, argv, "d:kl:h")) != -1) {
        switch (opt) {
        case 'd': g.device = optarg; break;
        case 'k': keyboard_only = 1; break;
        case 'l': log_path = optarg; break;
        default: usage(argv[0]); return opt == 'h' ? 0 : 1;
        }
    }

    g.serial_fd = -1;
    if (!keyboard_only) {
        g.serial_fd = serial_open(g.device);
        if (g.serial_fd < 0) {
            fprintf(stderr, "%s 를 열 수 없음: %s\n", g.device, strerror(errno));
            if (errno == EACCES)
                fprintf(stderr, "권한 문제예요: sudo usermod -aG dialout $USER 실행 후 다시 로그인하세요.\n");
            fprintf(stderr, "아두이노 없이 하려면: %s -k\n", argv[0]);
            return 1;
        }
        snprintf(g.status, sizeof g.status, "%s 연결 중... (아두이노가 재시작되는 데 2초 정도 걸려요)", g.device);
    }

    int new_file = access(log_path, F_OK) != 0;
    g.log = fopen(log_path, "a");
    if (g.log && new_file) fprintf(g.log, "time,pitch_no,type,travel_ms,delta_ms,result,source\n");

    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    setlocale(LC_ALL, "");
    initscr();
    cbreak();
    noecho();
    nodelay(stdscr, TRUE);
    keypad(stdscr, TRUE);
    curs_set(0);

    new_game(&g);

    while (!g_quit) {
        /* 키보드와 시리얼을 동시에 기다린다. 10ms마다 화면을 다시 그린다. */
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(STDIN_FILENO, &rfds);
        int maxfd = STDIN_FILENO;
        if (g.serial_fd >= 0) {
            FD_SET(g.serial_fd, &rfds);
            if (g.serial_fd > maxfd) maxfd = g.serial_fd;
        }
        struct timeval tv = {0, 10000};
        int rc = select(maxfd + 1, &rfds, NULL, NULL, &tv);
        if (rc < 0 && errno != EINTR) break;

        if (rc > 0 && g.serial_fd >= 0 && FD_ISSET(g.serial_fd, &rfds)) read_serial(&g);

        int ch;
        while ((ch = getch()) != ERR) {
            if (ch == 'q' || ch == 'Q') g_quit = 1;
            else if (ch == ' ') swing(&g, "keyboard");
            else if ((ch == 'r' || ch == 'R') && g.state == ST_GAMEOVER) new_game(&g);
        }

        update(&g);
        draw(&g);
    }

    endwin();
    if (g.serial_fd >= 0) close(g.serial_fd);
    if (g.log) fclose(g.log);
    printf("기록은 %s 에 저장됐어요. ./stats.sh %s 로 분석해 보세요.\n", log_path, log_path);
    return 0;
}
