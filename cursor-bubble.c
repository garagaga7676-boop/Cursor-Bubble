// A liquid bubble around the mouse cursor (Hyprland).
//   cursor-bubble                                  run
//   cursor-bubble --demo <seconds>                 follow a made-up cursor path, print frame timing
// The head sits on the cursor and pulls the tail in with gravity. The tail keeps its momentum, so it
// speeds up on the way in, or swings around if it comes in sideways. The head is a trampoline:
// it only catches the tail once it is past the middle, bulges out on that side and springs back.
// It draws only while something moves. Over a fullscreen window it shows only while the mouse
// moves, so it never sits on a video, and over a fullscreen game it stays away completely.
// The CPU draws the few pixels involved: on battery the graphics chip is too slow to do
// this program's work and Hyprland's within one 144 Hz refresh, and frames get dropped.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "idle.h"
#include "layer.h"
#include "present.h"
#include "viewporter.h"
#include "xdgout.h"

// ---------------------------------------------------------------- the look (sizes in screen pixels before scaling)
#define LEAD_R     17.0f   // head, on the cursor
#define TAIL_R     14.0f   // tail
#define MELT       26.0f   // how eagerly they flow together
#define LINE        2.4f   // thickness of the outline
static const float RGB[3] = {.863f, .737f, .549f};   // dcbc8c, the desktop's gold

// ---------------------------------------------------------------- the physics (pixels and seconds)
#define HEAD_SPEED  26.0   // how tightly the head follows the cursor
#define GRAVITY   4200.0   // pull of the head on the tail
#define GRAVITY_NEAR 0.6   // how much stronger it gets close by
#define CORE        12.0   // softens the pull at the very middle
#define AIR          0.15  // loss of linear speed in flight, per second
#define SPIN_LOSS    3.5   // loss of angular speed in flight, per second; lower = longer orbits
#define REACH       46.0   // distance at which the two let go of each other
#define TENSION  15000.0   // surface tension while they touch; a flick harder than this tears the tail off
#define CATCH       70.0   // how hard the trampoline brakes the tail
#define RUB          7.0   // the same for sideways motion inside the head
#define TAIL_MASS    0.60  // how much of a hit the head feels
#define HEAD_SPRING 30.0   // the head springs back this fast...
#define HEAD_DAMP    0.24  // ...and wobbles this little (1 = not at all)
#define HEAD_GIVE   26.0   // the furthest it bulges
#define SETTLE       3.0   // wobbles smaller than about this many pixels die out quickly, so the screen can rest
#define STEP     (1/1000.)

typedef struct { double x, y; } P;
typedef struct { int x0, y0, x1, y1; } Box;   // y counts down from the top
typedef struct { Box b[2]; } Ink;            // one box per blob, or a single one when they touch
typedef struct { P c; float r, ux, uy, k; } Blob;   // a circle stretched k times along the direction u, same area
typedef struct { P head, tail, v, give, gv; double linear, angular; } Sim;   // give: how far the head is pushed off the cursor

static void die(const char *m) { fprintf(stderr, "cursor-bubble: %s\n", m); exit(1); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static int empty(Box b) { return b.x0 >= b.x1 || b.y0 >= b.y1; }
static Box join(Box a, Box b) {
  if (empty(a)) return b;
  if (empty(b)) return a;
  return (Box){a.x0 < b.x0 ? a.x0 : b.x0, a.y0 < b.y0 ? a.y0 : b.y0, a.x1 > b.x1 ? a.x1 : b.x1, a.y1 > b.y1 ? a.y1 : b.y1};
}
static Box around(P c, double r, double px, int w, int h) {
  Box b = {(int)floor((c.x - r) * px), (int)floor((c.y - r) * px), (int)ceil((c.x + r) * px), (int)ceil((c.y + r) * px)};
  if (b.x0 < 0) b.x0 = 0;
  if (b.y0 < 0) b.y0 = 0;
  if (b.x1 > w) b.x1 = w;
  if (b.y1 > h) b.y1 = h;
  return empty(b) ? (Box){0, 0, 0, 0} : b;
}
static double smooth(double a, double b, double x) { x = (x - a) / (b - a); x = x < 0 ? 0 : x > 1 ? 1 : x; return x * x * (3 - 2 * x); }

// Moves everything forward by dt. Returns 1 when it has come to rest.
static int step(Sim *s, P at, double dt) {
  int n = (int)ceil(dt / STEP); double h = dt / (n ? n : 1);
  for (int i = 0; i < n; i++) {
    P hv = {(at.x - s->head.x) * HEAD_SPEED, (at.y - s->head.y) * HEAD_SPEED};
    s->head.x += hv.x * h; s->head.y += hv.y * h;
    double dx = s->tail.x - s->head.x - s->give.x, dy = s->tail.y - s->head.y - s->give.y, r = hypot(dx, dy);
    double ux = r > 1e-6 ? dx / r : 1, uy = r > 1e-6 ? dy / r : 0;             // outward, and sideways is (-uy, ux)
    double out = s->v.x * ux + s->v.y * uy, side = s->v.y * ux - s->v.x * uy;   // the two speeds: linear, and angular times r
    double touch = 1 - smooth(REACH * .72, REACH, r);
    // Did the tail run into the head (1), or does the head run away from the tail (0)?
    double rx = s->v.x - hv.x - s->gv.x, ry = s->v.y - hv.y - s->gv.y, rout = rx * ux + ry * uy, rside = ry * ux - rx * uy;
    double vt = hypot(s->v.x, s->v.y), vh = hypot(hv.x, hv.y), hit = touch * smooth(.55, 1.05, (vt + 20) / (vh + 20));
    double g = hypot(s->give.x, s->give.y), e = (r * r + g * g + (rx * rx + ry * ry + s->gv.x * s->gv.x + s->gv.y * s->gv.y) / 900) / (SETTLE * SETTLE), calm = hit / (1 + e * e);
    // Flight: gravity, and next to no drag. Touching: surface tension as well.
    double pull = GRAVITY * r / sqrt(r * r + CORE * CORE) * (1 + GRAVITY_NEAR * 90 / (90 + r)) + TENSION * (.25 * touch + .75 * hit) * r / sqrt(r * r + 625);
    double aout = -pull - AIR * out, aside = -SPIN_LOSS * (1 - touch) * side;
    // Trampoline: it lets the tail in freely and catches it only on the way out, on the far side.
    double brake = CATCH * hit * fmax(rout, 0) + 30 * calm * rout, rub = (RUB + 30 * calm) * hit * rside; aout -= brake; aside -= rub;
    double ax = aout * ux - aside * uy, ay = aout * uy + aside * ux;
    s->v.x += ax * h; s->v.y += ay * h; s->tail.x += s->v.x * h; s->tail.y += s->v.y * h;
    // The head takes the hit and wobbles back; the spring stiffens toward its limit.
    double k = HEAD_SPRING * HEAD_SPRING * (1 + 3 * (g / HEAD_GIVE) * (g / HEAD_GIVE)), c = 2 * (HEAD_DAMP + .6 * calm) * HEAD_SPRING;
    s->gv.x += (TAIL_MASS * (brake * ux - rub * uy) - k * s->give.x - c * s->gv.x) * h; s->gv.y += (TAIL_MASS * (brake * uy + rub * ux) - k * s->give.y - c * s->gv.y) * h;
    s->give.x += s->gv.x * h; s->give.y += s->gv.y * h;
    s->linear = out; s->angular = side / fmax(r, 1);
  }
  int still = hypot(at.x - s->head.x, at.y - s->head.y) < .05 && hypot(at.x - s->tail.x, at.y - s->tail.y) < .12 && hypot(s->give.x, s->give.y) < .1 &&
              hypot(s->v.x, s->v.y) < 4 && hypot(s->gv.x, s->gv.y) < 4;
  if (still) { Sim rest = {.head = at, .tail = at}; *s = rest; }
  return still;
}
// The head stretches toward where it was hit, the tail stretches along its flight.
static Blob headBlob(const Sim *s) {
  double g = hypot(s->give.x, s->give.y); P c = {s->head.x + s->give.x, s->head.y + s->give.y};
  return (Blob){c, LEAD_R, g > 1e-4 ? s->give.x / g : 1, g > 1e-4 ? s->give.y / g : 0, 1 + .30 * fmin(g / HEAD_GIVE, 1)};
}
static Blob tailBlob(const Sim *s) {
  double v = hypot(s->v.x, s->v.y); return (Blob){s->tail, TAIL_R, v > 1e-4 ? s->v.x / v : 1, v > 1e-4 ? s->v.y / v : 0, 1 + .26 * v / (v + 900)};
}

// The pixels the blobs can touch. Two small boxes instead of one big one, so Hyprland has little to redo behind them.
static Ink bounds(Blob l, Blob t, double px, int w, int h) {
  double m = MELT / 4 + LINE + 2; Ink i = {{around(l.c, l.r * l.k + m, px, w, h), around(t.c, t.r * t.k + m, px, w, h)}}; Box a = i.b[0], b = i.b[1];
  if (!empty(a) && !empty(b) && a.x0 < b.x1 && b.x0 < a.x1 && a.y0 < b.y1 && b.y0 < a.y1) i = (Ink){{join(a, b), {0, 0, 0, 0}}};
  return i;
}
static void wipe(uint32_t *px, int w, Ink ink) {
  for (int i = 0; i < 2; i++) for (int y = ink.b[i].y0; y < ink.b[i].y1; y++) memset(px + (size_t)y * w + ink.b[i].x0, 0, (ink.b[i].x1 - ink.b[i].x0) * 4);
}
// Plain arithmetic without branches, so the compiler can do 4 or 8 pixels at once.
__attribute__((target_clones("avx2,fma", "default")))
static void row(uint32_t *restrict out, int n, float x0, float y, float s, Blob l, Blob t, float ly, float lx, float ty, float tx, float alpha) {
  float la = 1 / (l.r * l.k), lb = l.k / l.r, ta = 1 / (t.r * t.k), tb = t.k / t.r, e = 1 / (1.2f * s);
  float A0 = 255 * alpha, R0 = RGB[0] * A0, G0 = RGB[1] * A0, B0 = RGB[2] * A0; ly = y - ly; ty = y - ty;
  for (int i = 0; i < n; i++) {
    float x = x0 + i * s, ax = x - lx, bx = x - tx;
    // Distance to each stretched circle's outline.
    float u = (ax * l.ux + ly * l.uy) * la, v = (ly * l.ux - ax * l.uy) * lb, k = sqrtf(u * u + v * v), a = (k - 1) * (k + 1e-6f) / (sqrtf(u * u * la * la + v * v * lb * lb) + 1e-6f * la);
    float p = (bx * t.ux + ty * t.uy) * ta, q = (ty * t.ux - bx * t.uy) * tb, m = sqrtf(p * p + q * q), b = (m - 1) * (m + 1e-6f) / (sqrtf(p * p * ta * ta + q * q * tb * tb) + 1e-6f * ta);
    float h = MELT - fabsf(a - b); h = h > 0 ? h * (1 / MELT) : 0;
    float d = fabsf((a < b ? a : b) - h * h * (MELT * .25f));   // melted together
    float c = (d - LINE * .5f) * e + .5f; c = c > 0 ? c : 0; c = c < 1 ? c : 1; c = 1 - c * c * (3 - 2 * c);
    out[i] = (uint32_t)(int)(A0 * c + .5f) << 24 | (uint32_t)(int)(R0 * c + .5f) << 16 | (uint32_t)(int)(G0 * c + .5f) << 8 | (uint32_t)(int)(B0 * c + .5f);
  }
}
static void paint(uint32_t *px, int w, Ink ink, Blob l, Blob t, double scale, float alpha) {
  float s = 1 / scale;
  for (int i = 0; i < 2; i++) for (int y = ink.b[i].y0; y < ink.b[i].y1; y++)
    row(px + (size_t)y * w + ink.b[i].x0, ink.b[i].x1 - ink.b[i].x0, (ink.b[i].x0 + .5f) * s, (y + .5f) * s, s, l, t, l.c.y, l.c.x, t.c.y, t.c.x, alpha);
}

// ---------------------------------------------------------------- Hyprland

static int hypr(const char *name) {
  const char *run = getenv("XDG_RUNTIME_DIR"), *sig = getenv("HYPRLAND_INSTANCE_SIGNATURE");
  struct sockaddr_un a = {.sun_family = AF_UNIX};
  if (!run || !sig || snprintf(a.sun_path, sizeof a.sun_path, "%s/hypr/%s/%s", run, sig, name) >= (int)sizeof a.sun_path) return -1;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd >= 0 && connect(fd, (void *)&a, sizeof a)) { close(fd); fd = -1; }
  return fd;
}
static int ask(const char *cmd, char *buf, size_t n) {
  int fd = hypr(".socket.sock"); size_t got = 0; ssize_t r; buf[0] = 0;
  if (fd < 0) return 0;
  struct timeval tv = {0, 200000}; setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  if (write(fd, cmd, strlen(cmd)) < 0) { close(fd); return 0; }
  while (got < n - 1 && (r = read(fd, buf + got, n - 1 - got)) > 0) got += r;
  buf[got] = 0; close(fd); return got > 0;
}
static double demo, demoStart;
static int cursor(P *p) {
  if (demo) {   // quick flicks with pauses, like the hand in the original video
    static const P at[] = {{300,200},{420,420},{420,420},{900,180},{900,180},{860,420},{640,200},{640,200}}; enum { N = sizeof at / sizeof *at };
    double s = (now() - demoStart) / .45; int i = (int)s % N; double u = fmin(1, (s - floor(s)) * 1.8); u = u * u * (3 - 2 * u);
    P a = at[i], b = at[(i + 1) % N]; *p = (P){round(a.x + (b.x - a.x) * u), round(a.y + (b.y - a.y) * u)}; return 1;
  }
  char b[64]; return ask("cursorpos", b, sizeof b) && sscanf(b, "%lf, %lf", &p->x, &p->y) == 2;
}
static int fullscreen(void) {   // 0 no (a maximized window counts as no), 1 an ordinary app, 2 a game
  static char b[32768]; if (demo || !ask("j/activewindow", b, sizeof b)) return 0;
  char *m = strstr(b, "\"fullscreen\":"); if (!m || !(atoi(m + 13) & 2)) return 0;
  return strstr(b, "\"class\": \"steam_app") || strstr(b, "\"class\": \"gamescope") || strstr(b, "\"contentType\": \"game") ? 2 : 1;
}

// ---------------------------------------------------------------- Wayland

typedef struct { struct wl_buffer *b; uint32_t *px; int busy; Ink has; } Buf;   // has: what is drawn in it now
typedef struct Out {
  struct Out *next; uint32_t id; struct wl_output *o; struct zxdg_output_v1 *x; int lx, ly, mw, mh, mhz, turned;
  struct wl_surface *s; struct zwlr_layer_surface_v1 *l; struct wp_viewport *vp; struct wl_callback *cb; Buf buf[3];
  int w, h, pw, ph, ready, dead, shown; Ink last;   // last: what is on screen now
} Out;
static Out *outs;
static struct wl_display *wl; static struct wl_compositor *comp; static struct wl_shm *shm; static struct zwlr_layer_shell_v1 *shell; static struct wp_viewporter *vper;
static struct zxdg_output_manager_v1 *xman; static struct ext_idle_notifier_v1 *idler; static struct wl_seat *seat;
static struct wp_presentation *pres; static double shownAt, gaps[20000]; static int ng, lost;   // when the last picture reached the screen
static int idle; static volatile sig_atomic_t stop;

static void drop(Out *o) {
  for (int i = 0; i < 3; i++) { if (o->buf[i].b) { wl_buffer_destroy(o->buf[i].b); munmap(o->buf[i].px, (size_t)o->pw * o->ph * 4); } o->buf[i] = (Buf){0}; }
}
static void freed(void *d, struct wl_buffer *b) { ((Buf *)d)->busy = 0; }
static const struct wl_buffer_listener bufL = {freed};
static Buf *spare(Out *o) {
  Buf *b = 0; for (int i = 0; i < 3 && !b; i++) if (!o->buf[i].busy) b = &o->buf[i];
  if (!b || b->b) return b;
  size_t n = (size_t)o->pw * o->ph * 4; int fd = memfd_create("cursor-bubble", MFD_CLOEXEC);
  if (fd < 0 || ftruncate(fd, n) || (b->px = mmap(0, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED) die("out of memory");
  struct wl_shm_pool *p = wl_shm_create_pool(shm, fd, n);
  b->b = wl_shm_pool_create_buffer(p, 0, o->pw, o->ph, o->pw * 4, WL_SHM_FORMAT_ARGB8888); wl_shm_pool_destroy(p); close(fd);
  wl_buffer_add_listener(b->b, &bufL, b); return b;
}
static void unmap(Out *o) {
  if (o->cb) wl_callback_destroy(o->cb);
  if (o->vp) wp_viewport_destroy(o->vp);
  if (o->l) zwlr_layer_surface_v1_destroy(o->l);
  if (o->s) wl_surface_destroy(o->s);
  drop(o); o->cb = 0; o->vp = 0; o->l = 0; o->s = 0; o->w = o->h = o->dead = o->shown = 0; o->last = (Ink){0};
}
static void conf(void *d, struct zwlr_layer_surface_v1 *l, uint32_t s, uint32_t w, uint32_t h) { Out *o = d; o->w = w; o->h = h; zwlr_layer_surface_v1_ack_configure(l, s); }
static void closed(void *d, struct zwlr_layer_surface_v1 *l) { ((Out *)d)->dead = 1; }
static const struct zwlr_layer_surface_v1_listener layL = {conf, closed};
static void map(Out *o) {
  o->s = wl_compositor_create_surface(comp);
  struct wl_region *none = wl_compositor_create_region(comp); wl_surface_set_input_region(o->s, none); wl_region_destroy(none);   // clicks pass through
  o->l = zwlr_layer_shell_v1_get_layer_surface(shell, o->s, o->o, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "cursor-bubble");
  zwlr_layer_surface_v1_add_listener(o->l, &layL, o); zwlr_layer_surface_v1_set_anchor(o->l, 15); zwlr_layer_surface_v1_set_exclusive_zone(o->l, -1);
  o->vp = wp_viewporter_get_viewport(vper, o->s); o->ready = 1; wl_surface_commit(o->s);
}
static void frame(void *d, struct wl_callback *c, uint32_t t) { Out *o = d; wl_callback_destroy(c); o->cb = 0; o->ready = 1; }
static const struct wl_callback_listener frL = {frame};

static void fbSync(void *d, struct wp_presentation_feedback *f, struct wl_output *o) {}
static void fbShown(void *d, struct wp_presentation_feedback *f, uint32_t hi, uint32_t lo, uint32_t ns, uint32_t r, uint32_t a, uint32_t b, uint32_t fl) {
  double t = (((uint64_t)hi << 32) | lo) + ns / 1e9; if (shownAt && ng < 20000) gaps[ng++] = t - shownAt;
  shownAt = t; wp_presentation_feedback_destroy(f);
}
static void fbLost(void *d, struct wp_presentation_feedback *f) { lost++; wp_presentation_feedback_destroy(f); }
static const struct wp_presentation_feedback_listener fbL = {fbSync, fbShown, fbLost};

// Returns 0 if it has to be tried again.
static int draw(Out *o, Blob l, Blob t, float alpha) {
  if (!o->w || !o->h || !o->mw) return 0;
  int pw = o->turned ? o->mh : o->mw, ph = o->turned ? o->mw : o->mh;
  double px = (double)pw / o->w; l.c.x -= o->lx; l.c.y -= o->ly; t.c.x -= o->lx; t.c.y -= o->ly;
  Ink ink = bounds(l, t, px, pw, ph); Box *was = o->last.b;
  if (o->shown && empty(ink.b[0]) && empty(ink.b[1]) && empty(was[0]) && empty(was[1])) return 1;   // nothing here, nothing to wipe
  if (pw != o->pw || ph != o->ph) { drop(o); o->pw = pw; o->ph = ph; o->shown = 0; }
  Buf *b = spare(o); if (!b) return 0;
  wipe(b->px, pw, b->has); paint(b->px, pw, ink, l, t, px, alpha); b->has = ink; b->busy = 1;
  Box dmg[4] = {ink.b[0], ink.b[1], was[0], was[1]};
  if (!o->shown) dmg[0] = (Box){0, 0, pw, ph};
  wl_surface_attach(o->s, b->b, 0, 0);
  for (int i = 0; i < 4; i++) if (!empty(dmg[i])) wl_surface_damage_buffer(o->s, dmg[i].x0, dmg[i].y0, dmg[i].x1 - dmg[i].x0, dmg[i].y1 - dmg[i].y0);
  wp_viewport_set_destination(o->vp, o->w, o->h); o->last = ink; o->shown = 1;
  o->ready = 0; if (o->cb) wl_callback_destroy(o->cb);
  o->cb = wl_surface_frame(o->s); wl_callback_add_listener(o->cb, &frL, o);
  if (pres) wp_presentation_feedback_add_listener(wp_presentation_feedback(pres, o->s), &fbL, o);
  wl_surface_commit(o->s);
  return 1;
}

static void oGeo(void *d, struct wl_output *o, int x, int y, int a, int b, int s, const char *m, const char *n, int t) { ((Out *)d)->turned = t & 1; }
static void oMode(void *d, struct wl_output *o, uint32_t f, int w, int h, int r) { if (f & WL_OUTPUT_MODE_CURRENT) { ((Out *)d)->mw = w; ((Out *)d)->mh = h; ((Out *)d)->mhz = r; } }
static void oDone(void *d, struct wl_output *o) {}
static void oScale(void *d, struct wl_output *o, int s) {}
static const struct wl_output_listener outL = {.geometry = oGeo, .mode = oMode, .done = oDone, .scale = oScale};
static void xPos(void *d, struct zxdg_output_v1 *x, int a, int b) { ((Out *)d)->lx = a; ((Out *)d)->ly = b; }
static void xSize(void *d, struct zxdg_output_v1 *x, int a, int b) {}
static void xDone(void *d, struct zxdg_output_v1 *x) {}
static void xName(void *d, struct zxdg_output_v1 *x, const char *n) {}
static const struct zxdg_output_v1_listener xL = {xPos, xSize, xDone, xName, xName};
static void idled(void *d, struct ext_idle_notification_v1 *n) { idle = 1; }
static void resumed(void *d, struct ext_idle_notification_v1 *n) { idle = 0; }
static const struct ext_idle_notification_v1_listener idL = {idled, resumed};

static void position(Out *o) { if (xman && !o->x) { o->x = zxdg_output_manager_v1_get_xdg_output(xman, o->o); zxdg_output_v1_add_listener(o->x, &xL, o); } }
static void add(void *d, struct wl_registry *r, uint32_t id, const char *i, uint32_t v) {
  if (!strcmp(i, wl_compositor_interface.name)) comp = wl_registry_bind(r, id, &wl_compositor_interface, 4);
  else if (!strcmp(i, wp_presentation_interface.name) && demo) pres = wl_registry_bind(r, id, &wp_presentation_interface, 1);
  else if (!strcmp(i, wl_shm_interface.name)) shm = wl_registry_bind(r, id, &wl_shm_interface, 1);
  else if (!strcmp(i, zwlr_layer_shell_v1_interface.name)) shell = wl_registry_bind(r, id, &zwlr_layer_shell_v1_interface, 1);
  else if (!strcmp(i, wp_viewporter_interface.name)) vper = wl_registry_bind(r, id, &wp_viewporter_interface, 1);
  else if (!strcmp(i, zxdg_output_manager_v1_interface.name)) xman = wl_registry_bind(r, id, &zxdg_output_manager_v1_interface, 2);
  else if (!strcmp(i, ext_idle_notifier_v1_interface.name) && v >= 2) idler = wl_registry_bind(r, id, &ext_idle_notifier_v1_interface, 2);
  else if (!strcmp(i, wl_seat_interface.name) && !seat) seat = wl_registry_bind(r, id, &wl_seat_interface, 1);
  else if (!strcmp(i, wl_output_interface.name)) {
    Out *o = calloc(1, sizeof *o); o->id = id; o->o = wl_registry_bind(r, id, &wl_output_interface, 2);
    wl_output_add_listener(o->o, &outL, o); position(o); o->next = outs; outs = o;
  }
}
static void del(void *d, struct wl_registry *r, uint32_t id) {
  for (Out **p = &outs; *p; p = &(*p)->next) if ((*p)->id == id) {
    Out *o = *p; *p = o->next; unmap(o); if (o->x) zxdg_output_v1_destroy(o->x); wl_output_destroy(o->o); free(o); return;
  }
}
static const struct wl_registry_listener regL = {add, del};
static void onsig(int s) { stop = 1; }

int main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "--demo")) demo = atof(argv[2]);
  else if (argc != 1) die("usage: cursor-bubble [--demo <seconds>]");
  char lock[256]; snprintf(lock, sizeof lock, "%s/cursor-bubble.lock", getenv("XDG_RUNTIME_DIR") ?: "/tmp");
  int lk = open(lock, O_CREAT | O_RDWR | O_CLOEXEC, 0600); if (lk >= 0 && flock(lk, LOCK_EX | LOCK_NB)) die("already running");
  signal(SIGTERM, onsig); signal(SIGINT, onsig); signal(SIGPIPE, SIG_IGN);
  if (!(wl = wl_display_connect(0))) die("no Wayland display");
  wl_registry_add_listener(wl_display_get_registry(wl), &regL, 0); wl_display_roundtrip(wl);
  if (!comp || !shm || !shell || !vper || !xman) die("the compositor lacks something this needs");
  for (Out *o = outs; o; o = o->next) position(o);
  if (idler && seat) ext_idle_notification_v1_add_listener(ext_idle_notifier_v1_get_input_idle_notification(idler, 1500, seat), &idL, 0);
  wl_display_roundtrip(wl);

  P at = {0, 0}; demoStart = now(); if (!cursor(&at)) die("cannot read the cursor position from Hyprland");
  Sim sim = {.head = at, .tail = at};
  int ev = hypr(".socket2.sock"), fs = fullscreen(), moving = 1; double last = now(), check = 0, look = 0, seen = 0, show = 0;
  while (!stop && !(demo && now() - demoStart > demo)) {
    double n = now(); int ready = 0;
    if (check && n >= check) { fs = fullscreen(); check = 0; }
    for (Out *o = outs; o; o = o->next) ready |= o->s && o->w && o->ready;
    if (fs != 2 && ((moving && ready) || n >= look)) {
      P was = at; cursor(&at); look = n + (idle ? 1 : 1 / 60.);
      if (at.x != was.x || at.y != was.y) { seen = n; if (!moving) { moving = 1; last = n - 1 / 144.; } }
    }
    int want = fs == 0 || (fs == 1 && n - seen < 1.2), hide = fs == 2 || (!want && show <= 0);
    if (!moving && !hide && show != want) { moving = 1; last = n - 1 / 144.; }
    for (Out *o = outs; o; o = o->next) {
      if (o->s && (hide || o->dead)) unmap(o);
      if (!o->s && !hide) { map(o); moving = 1; }
    }
    if (hide) { show = 0; sim = (Sim){.head = at, .tail = at}; moving = 0; }   // no surface at all, so games and videos keep the direct path to the screen
    else if (moving && ready) {
      double dt = fmin(n - last, .05); last = n; int still = step(&sim, at, dt);
      show = want ? fmin(1, show + dt * 6) : fmax(0, show - dt * 4);
      int again = 0; for (Out *o = outs; o; o = o->next) if (o->s && !(o->ready && draw(o, headBlob(&sim), tailBlob(&sim), show * show * (3 - 2 * show)))) again = 1;
      moving = !still || again || show != want;
    }
    while (wl_display_prepare_read(wl)) wl_display_dispatch_pending(wl);
    wl_display_flush(wl);
    // While moving, the compositor's frame signal wakes us; otherwise glance at the cursor now and then.
    double until = fs == 2 ? 1e9 : moving ? .25 : look - now(); if (check) until = fmin(until, check - now());
    struct pollfd p[2] = {{wl_display_get_fd(wl), POLLIN, 0}, {ev, POLLIN, 0}};
    until = fmax(until, 0); struct timespec ts = {(time_t)until, (long)((until - floor(until)) * 1e9)};
    int r = ppoll(p, 2, until > 1e6 ? 0 : &ts, 0);
    if (r > 0 && p[0].revents & POLLIN) wl_display_read_events(wl); else wl_display_cancel_read(wl);
    if (wl_display_dispatch_pending(wl) < 0 || (r > 0 && p[0].revents & (POLLHUP | POLLERR))) break;
    if (r > 0 && ev >= 0 && p[1].revents) {
      char junk[4096]; ssize_t g = read(ev, junk, sizeof junk);
      if (g <= 0 && errno != EINTR) { close(ev); ev = -1; fs = 0; }
      else if (!check) check = now() + .05;   // several events arrive together; look once
    }
  }
  if (demo && ng) {
    double T = 1e3 / (outs && outs->mhz ? outs->mhz : 60000), sum = 0; int n[4] = {0};
    for (int i = 0; i < ng; i++) { int k = lround(gaps[i] / T); sum += gaps[i]; n[k > 3 ? 3 : k < 1 ? 0 : k]++; }
    printf("%d pictures shown, %.1f per second, %d never shown; gaps of 1/2/3+ refreshes: %d/%d/%d\n", ng, ng / sum, lost, n[1], n[2], n[3]);
  }
  return 0;
}
