/*
 * ptz_test.c — ptz.c at work on a PC: instead of motors a model with backlash and end stops. Run — make check-ptz.
 *
 * Axis model: the motor first takes up the slack, then drives the head; at the end stop steps count idly. It checks that
 * the position from ptz_pos always equals the head position however it was approached — including after a stop on the move and
 * after a stream restart without homing.
 */
#define PTZ_TEST 1
#include "../src/core/ptz.c"

#define STEP_US 20                      /* µs per step: 1100 steps — 22 ms */

struct sim { int c, max, head, top, gap, play, left, dir; double t; };
static struct sim m[2];
static pthread_mutex_t mm = PTHREAD_MUTEX_INITIALIZER;
static int needs_home = 1, homings;

static void run(struct sim *s)          /* steps passed since the previous call */
{
    int n = (int)((now_sec() - s->t) * 1e6 / STEP_US);

    if (!s->left) {
        s->t = now_sec();
        return;
    }
    s->t += n * STEP_US * 1e-6;
    for (; n > 0 && s->left; n--, s->left--) {
        if (s->dir < 0 ? s->c <= 0 : s->c >= s->max) {          /* driver limit */
            s->left = 0;
            break;
        }
        s->c += s->dir;
        if (s->dir > 0) {
            if (s->gap)
                s->gap--;
            else if (s->head < s->top)
                s->head++;
        } else {
            if (s->gap < s->play)
                s->gap++;
            else if (s->head > 0)
                s->head--;
        }
    }
}

int hal_ptz_init(const struct hal_ptz_cfg *c) { m[0].max = c->pan_steps; m[1].max = c->tilt_steps; return 0; }
void hal_ptz_deinit(void) {}
int hal_ptz_needs_homing(void) { return needs_home; }
int hal_ptz_move(int i, int n)
{
    pthread_mutex_lock(&mm);
    m[i].left = abs(n); m[i].dir = n < 0 ? -1 : 1; m[i].t = now_sec();
    pthread_mutex_unlock(&mm);
    return 0;
}
int hal_ptz_stop(int i) { pthread_mutex_lock(&mm); run(&m[i]); m[i].left = 0; pthread_mutex_unlock(&mm); return 0; }
int hal_ptz_moving(int i) { int r; pthread_mutex_lock(&mm); run(&m[i]); r = m[i].left > 0; pthread_mutex_unlock(&mm); return r; }
int hal_ptz_pos(int i, int *p) { pthread_mutex_lock(&mm); run(&m[i]); *p = m[i].c; pthread_mutex_unlock(&mm); return 0; }
int hal_ptz_set_pos(int i, int p) { m[i].c = p; if (p > m[i].max) homings++; return 0; }

static int fails, checks;
static void cmd(const char *s)
{
    FILE *f = fopen(PTZ_CMD ".t", "w");

    fputs(s, f);
    fclose(f);
    rename(PTZ_CMD ".t", PTZ_CMD);
}
static void settle(void)                /* command accepted, head stopped */
{
    int p, t;

    for (int i = 0; i < 1000 && access(PTZ_CMD, F_OK) == 0; i++)
        usleep(2000);
    usleep(2 * POLL_US + 5000);
    for (int i = 0; i < 2000 && !ptz_pos(&p, &t); i++)
        usleep(2000);
}
static void same_pan(const char *what, int want)
{
    int p, t;

    checks++;
    if (!ptz_pos(&p, &t) || p != want) {
        fails++;
        printf("FAIL %s: pan %d, ждали %d\n", what, p, want);
    }
}
static void same(const char *what, int want)
{
    int p, t, ok = ptz_pos(&p, &t);

    checks++;
    if (!ok || t != m[TILT].head + m[TILT].play || p != m[PAN].head + m[PAN].play || (want >= 0 && t != want)) {
        fails++;
        printf("FAIL %s: ok %d, pan %d (голова %d + %d), tilt %d (голова %d + %d), ждали %d\n", what, ok, p, m[PAN].head,
               m[PAN].play, t, m[TILT].head, m[TILT].play, want);
    }
}

static void suite(int pan_play, int play)
{
    struct ptz_cfg c = { .pan_steps = 2000, .tilt_steps = 1100, .pan_deg = 350, .tilt_deg = 92, .period = 20,
                         .pan_backlash = pan_play, .tilt_backlash = play, .home_pan = -1, .home_tilt = 700 };
    char s[64];
    int h0;

    memset(&st, 0, sizeof(st));
    st.state = "off";
    m[PAN] = (struct sim){ .head = 900, .top = 2050 - pan_play, .play = pan_play, .gap = pan_play / 3 };
    m[TILT] = (struct sim){ .head = 500, .top = 1115 - play, .play = play, .gap = play / 2 };
    unlink(PTZ_POS);
    needs_home = 1;
    ptz_start(&c);
    settle();
    same("после хоминга", 700);
    needs_home = 0;
    cmd("goto 1000 800"); settle(); same("снизу", 800);
    cmd("goto 1000 600"); settle(); same("вниз", 600);
    cmd("goto 1000 800"); settle(); same("снова вверх", 800);
    cmd("goto 1000 1000"); settle();
    cmd("goto 1000 800"); settle(); same("та же точка сверху", 800);
    cmd("goto 1300 800"); settle(); same("вправо", 800); same_pan("вправо", 1300);
    cmd("goto 1000 800"); settle(); same("влево", 800); same_pan("влево", 1000);
    cmd("step -1 0"); settle(); same("шаг влево", 800); same_pan("шаг влево", 999);
    cmd("step 1 0"); settle(); same("шаг вправо", 800); same_pan("шаг вправо", 1000);
    cmd("step 0 -1"); settle(); same("шаг вниз", 799);
    cmd("step 0 1"); settle(); same("шаг вверх", 800);
    cmd("goto 0 0"); settle(); same("нижний предел", play + MARGIN);
    same_pan("левый предел", pan_play + MARGIN);
    cmd("goto 1000 5000"); settle(); same("верхний предел", 1100 - MARGIN);
    srand(1);
    for (int i = 0; i < 40; i++) {      /* stops at a random moment, including in the middle of the backlash */
        snprintf(s, sizeof(s), "goto %d %d", rand() % 2000, rand() % 1100);
        cmd(s);
        usleep(rand() % 40000);
        if (i & 1)
            cmd("stop");
        settle();
        same(s, -1);
    }
    cmd("goto 1000 900"); settle();
    cmd("goto 1000 650"); settle();
    h0 = homings;
    for (int i = 0; i < 2; i++) {       /* restart: backlash is taken up downwards, there must be no homing */
        ptz_stop();
        memset(st.ax, 0, sizeof(st.ax));
        ptz_start(&c);
        settle();
        same("перезапуск", 650);
    }
    cmd("goto 1000 700"); settle(); same("вверх после перезапуска", 700);
    checks++;
    if (homings != h0) { fails++; printf("FAIL лишний хоминг\n"); }
    ptz_stop();
    c.tilt_backlash = play + 5;         /* backlash changed in the settings: the old file cannot be trusted */
    ptz_start(&c);
    settle();
    checks++;
    if (homings == h0) { fails++; printf("FAIL люфт сменился, а хоминга нет\n"); }
    ptz_stop();
    unlink(PTZ_POS);
    unlink(PTZ_JSON);
}

int main(void)
{
    suite(18, 36);
    suite(0, 36);
    suite(0, 0);
    printf("%s  ptz: проверок %d, сбоев %d\n", fails ? "FAIL" : "ok", checks, fails);
    return fails != 0;
}
