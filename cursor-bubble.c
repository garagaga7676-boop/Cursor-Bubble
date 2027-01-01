// A liquid bubble around the mouse cursor, for Hyprland. All settings are in config.h.
// The head follows the cursor and pulls the tail in with gravity. The tail keeps its momentum: it speeds up on
// the way in, or swings around if it comes in sideways. The head lets it in freely and stops it past the middle.
// The CPU draws the few pixels involved. On battery a laptop's graphics chip is too slow to do this and
// Hyprland's own work within one refresh, and frames get dropped.
#define _GNU_SOURCE
#include <complex.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stddef.h>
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
#include "ext-idle-notify-v1.h"
#include "viewporter.h"
#include "wlr-layer-shell-unstable-v1.h"
#include "xdg-output-unstable-v1.h"
#define MIX(solid, bouncy) ((solid) + ((bouncy) - (solid)) * BOUNCE)
#include "config.h"

typedef double complex vec;                                // x + iy; y counts down from the top
typedef struct { vec head, tail, v, give, gv; } Sim;       // v: speed of the tail, give: how far the head is pushed off the cursor, gv: its speed
typedef struct { float x, y, ux, uy, a, b, r; } Blob;      // a circle stretched along u; a, b: 1 / its radius along and across u, r: the longer one
typedef struct { int x0, y0, x1, y1; } Box;
typedef struct { Box b[2]; } Ink;                          // the pixels in use: a box per blob, or a single one when they are close

static void die(const char *m) { fprintf(stderr, "cursor-bubble: %s\n", m); exit(1); }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static double smooth(double a, double b, double x) { x = fmin(fmax((x - a) / (b - a), 0), 1); return x * x * (3 - 2 * x); }

// ------------------------------------------------------------ Physics

// Moves everything forward by dt. Returns 1 when it has come to rest.
static int step(Sim *s, vec at, double dt) {
  int n = ceil(dt / STEP); double h = dt / n;
  while (n--) {
    vec hv = (at - s->head) * FOLLOW; s->head += hv * h;
    vec d = s->tail - s->head - s->give, rel = s->v - hv - s->gv; double r = cabs(d), g = cabs(s->give);
    vec u = r > 1e-6 ? d / r : 1, v = s->v * conj(u), w = rel * conj(u);   // real part: linear speed away from the head, imaginary: angular speed * r
    double touch = 1 - smooth(REACH * .72, REACH, r);
    double hit = touch * smooth(.55, 1.05, (cabs(s->v) + 20) / (cabs(hv) + 20));   // 1: the tail ran into the head, 0: the head runs away from it
    double e = (r * r + g * g + (creal(rel * conj(rel)) + creal(s->gv * conj(s->gv))) / 900) / (SETTLE * SETTLE), calm = hit / (1 + e * e);
    double pull = GRAVITY * r / hypot(r, CORE) * (1 + GRAVITY_NEAR * 90 / (90 + r)) + TENSION * (.25 * touch + .75 * hit) * r / hypot(r, 25);
    vec stop = CATCH * hit * fmax(creal(w), 0) + 30 * calm * creal(w) + I * (RUB + 30 * calm) * hit * cimag(w);   // only on the way out
    s->v += (-pull - AIR * creal(v) - I * SPIN_LOSS * (1 - touch) * cimag(v) - stop) * u * h; s->tail += s->v * h;
    s->gv += (HIT * stop * u - HEAD_SPRING * HEAD_SPRING * (1 + 3 * g * g / (HEAD_GIVE * HEAD_GIVE)) * s->give - 2 * (DAMPING + .6 * calm) * HEAD_SPRING * s->gv) * h;
    s->give += s->gv * h;
  }
  if (cabs(at - s->head) > .05 || cabs(at - s->tail) > .12 || cabs(s->give) > .1 || cabs(s->v) > 4 || cabs(s->gv) > 4) return 0;
  *s = (Sim){at, at}; return 1;
}

// ------------------------------------------------------------ Drawing

static Blob blob(vec c, double r, vec dir, double stretch) {
  double l = cabs(dir); vec u = l > 1e-4 ? dir / l : 1; return (Blob){creal(c), cimag(c), creal(u), cimag(u), 1 / (r * stretch), stretch / r, r * stretch};
}
static Box box(double x0, double y0, double x1, double y1, int w, int h) {
  return (Box){fmin(fmax(x0, 0), w), fmin(fmax(y0, 0), h), fmin(fmax(ceil(x1), 0), w), fmin(fmax(ceil(y1), 0), h)};
}
static int used(Box b) { return b.x1 > b.x0 && b.y1 > b.y0; }
// Small boxes, so that Hyprland has little to redraw behind them.
static Ink bounds(Blob h, Blob t, double px, int w, int ht) {
  int near = hypot(h.x - t.x, h.y - t.y) < h.r + t.r + MELT; double m = LINE / 2 + 1 + near * MELT / 4, a = h.r + m, b = t.r + m;
  if (near) return (Ink){{box(fmin(h.x - a, t.x - b) * px, fmin(h.y - a, t.y - b) * px, fmax(h.x + a, t.x + b) * px, fmax(h.y + a, t.y + b) * px, w, ht)}};
  return (Ink){{box((h.x - a) * px, (h.y - a) * px, (h.x + a) * px, (h.y + a) * px, w, ht), box((t.x - b) * px, (t.y - b) * px, (t.x + b) * px, (t.y + b) * px, w, ht)}};
}
static inline float edge(float x, float y, Blob b) {   // distance from the outline of a blob, negative inside
  x -= b.x; y -= b.y; float u = (x * b.ux + y * b.uy) * b.a, v = (y * b.ux - x * b.uy) * b.b, k = sqrtf(u * u + v * v);
  return (k - 1) * (k + 1e-6f) / (sqrtf(u * u * b.a * b.a + v * v * b.b * b.b) + 1e-6f * b.a);
}
// Distance from the middle of the line that runs around both blobs, melted together. mix: 0 at the head, 1 at the tail.
static inline float outline(float x, float y, Blob head, Blob tail, float *mix) {
  float a = edge(x, y, head), b = edge(x, y, tail), h = fmaxf((float)MELT - fabsf(a - b), 0) / (float)MELT;
  *mix = fminf(fmaxf(.5f + .5f * (a - b) / (float)MELT, 0), 1); return fabsf(fminf(a, b) - h * h * (float)(MELT / 4));
}
// s: size of a pixel. No branches in the inner loop, so the compiler can do 8 pixels at once.
static void tile(uint32_t *restrict out, int w, int x, int y, int nx, int ny, float s, Blob head, Blob tail, float alpha) {
  for (int j = 0; j < ny; j++, out += w) for (int i = 0; i < nx; i++) {
    float m, c = outline((x + i + .5f) * s, (y + j + .5f) * s, head, tail, &m);
    c = fminf(fmaxf((c - (float)(LINE / 2)) / (1.2f * s) + .5f, 0), 1); c = (1 - c * c * (3 - 2 * c)) * alpha;
#define CHANNEL(k) (uint32_t)(int)(((HEAD_COLOR >> k & 255) + ((TAIL_COLOR >> k & 255) - (HEAD_COLOR >> k & 255)) * m) * c + .5f) << k
    out[i] = (uint32_t)(int)(255 * c + .5f) << 24 | CHANNEL(16) | CHANNEL(8) | CHANNEL(0);
  }
}
static void paint(uint32_t *px, int w, Ink ink, Blob head, Blob tail, float s, float alpha) {
  for (Box *b = ink.b; b < ink.b + 2; b++) for (int y = b->y0; y < b->y1; y += 8) for (int x = b->x0; x < b->x1; x += 8) {
    float m; if (outline((x + 4) * s, (y + 4) * s, head, tail, &m) > LINE / 2 + 9 * s) continue;   // most tiles are empty
    tile(px + (size_t)y * w + x, w, x, y, fmin(b->x1 - x, 8), fmin(b->y1 - y, 8), s, head, tail, alpha);
  }
}
static void wipe(uint32_t *px, int w, Ink ink) {
  for (Box *b = ink.b; b < ink.b + 2; b++) for (int y = b->y0; y < b->y1; y++) memset(px + (size_t)y * w + b->x0, 0, (b->x1 - b->x0) * 4);
}

// ------------------------------------------------------------ Hyprland

static int hypr(const char *name) {
  struct sockaddr_un a = {.sun_family = AF_UNIX}; int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  snprintf(a.sun_path, sizeof a.sun_path, "%s/hypr/%s/%s", getenv("XDG_RUNTIME_DIR"), getenv("HYPRLAND_INSTANCE_SIGNATURE"), name);
  if (connect(fd, (void *)&a, sizeof a)) { close(fd); return -1; }
  return fd;
}
static char *ask(const char *cmd) {
  static char buf[32768]; size_t got = 0; ssize_t r; int fd = hypr(".socket.sock"); struct timeval tv = {0, 200000};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv); send(fd, cmd, strlen(cmd), MSG_NOSIGNAL);
  while (got < sizeof buf - 1 && (r = read(fd, buf + got, sizeof buf - 1 - got)) > 0) got += r;
  buf[got] = 0; if (fd >= 0) close(fd);
  return buf;
}
static vec cursor(vec old) { double x, y; return sscanf(ask("cursorpos"), "%lf, %lf", &x, &y) == 2 ? x + I * y : old; }
static int fullscreen(void) {   // 0: no (maximized counts as no), 1: an ordinary window, 2: a game
  static const char *games[] = {GAMES}; char *b = ask("j/activewindow"), *m = strstr(b, "\"fullscreen\": "), *c = strstr(b, "\"class\": \"");
  if (!m || !(atoi(m + 14) & 2)) return 0;
  for (size_t i = 0; c && i < sizeof games / sizeof *games; i++) if (!strncmp(c + 10, games[i], strlen(games[i]))) return 2;
  return strstr(b, "\"contentType\": \"game") ? 2 : 1;
}

// ------------------------------------------------------------ Wayland

typedef struct { struct wl_buffer *b; uint32_t *px; int busy; Ink has; } Buf;   // has: what is drawn in it
typedef struct Out {   // a monitor
  struct Out *next; uint32_t id; struct wl_output *o; struct zxdg_output_v1 *x; int lx, ly, mw, mh, turned;
  struct wl_surface *s; struct zwlr_layer_surface_v1 *l; struct wp_viewport *vp; struct wl_callback *cb; Buf buf[2];   // cb: waiting for the next frame
  int w, h, pw, ph, shown; Ink last;   // last: what is on screen. Everything from s on is cleared when the bubble hides
} Out;
static Out *outs; static struct wl_compositor *comp; static struct wl_shm *shm; static struct zwlr_layer_shell_v1 *shell; static struct wp_viewporter *vper;
static struct zxdg_output_manager_v1 *xman; static struct ext_idle_notifier_v1 *idler; static struct wl_seat *seat;
static int idle; static double look;   // look: when to check the cursor next

static void nop() {}
static void freed(void *d, struct wl_buffer *b) { ((Buf *)d)->busy = 0; }
static void drop(Out *o) {
  for (Buf *b = o->buf; b < o->buf + 2; b++) if (b->b) { wl_buffer_destroy(b->b); munmap(b->px, (size_t)o->pw * o->ph * 4); *b = (Buf){0}; }
}
static void hide(Out *o) {
  if (!o->s) return;
  if (o->cb) wl_callback_destroy(o->cb);
  wp_viewport_destroy(o->vp); zwlr_layer_surface_v1_destroy(o->l); wl_surface_destroy(o->s); drop(o); memset(&o->s, 0, sizeof *o - offsetof(Out, s));
}
static void conf(void *d, struct zwlr_layer_surface_v1 *l, uint32_t n, uint32_t w, uint32_t h) { ((Out *)d)->w = w; ((Out *)d)->h = h; zwlr_layer_surface_v1_ack_configure(l, n); }
static void closed(void *d, struct zwlr_layer_surface_v1 *l) { hide(d); }
static void place(void *d, struct zxdg_output_v1 *x, int lx, int ly) { ((Out *)d)->lx = lx; ((Out *)d)->ly = ly; }
static void show(Out *o) {
  static const struct zwlr_layer_surface_v1_listener ll = {conf, closed}; static const struct zxdg_output_v1_listener xl = {place, nop, nop, nop, nop};
  if (!o->x) { o->x = zxdg_output_manager_v1_get_xdg_output(xman, o->o); zxdg_output_v1_add_listener(o->x, &xl, o); }
  o->s = wl_compositor_create_surface(comp); o->vp = wp_viewporter_get_viewport(vper, o->s);
  struct wl_region *none = wl_compositor_create_region(comp); wl_surface_set_input_region(o->s, none); wl_region_destroy(none);   // clicks pass through
  o->l = zwlr_layer_shell_v1_get_layer_surface(shell, o->s, o->o, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "cursor-bubble");
  zwlr_layer_surface_v1_add_listener(o->l, &ll, o); zwlr_layer_surface_v1_set_anchor(o->l, 15); zwlr_layer_surface_v1_set_exclusive_zone(o->l, -1); wl_surface_commit(o->s);
}
static void frame(void *d, struct wl_callback *c, uint32_t t) { wl_callback_destroy(c); ((Out *)d)->cb = 0; }

// Returns 0 if it has to be tried again.
static int draw(Out *o, Blob h, Blob t, float alpha) {
  static const struct wl_buffer_listener bl = {freed}; static const struct wl_callback_listener fl = {frame};
  if (!o->w || o->cb) return 0;
  int pw = o->turned ? o->mh : o->mw, ph = o->turned ? o->mw : o->mh; double px = (double)pw / o->w;
  h.x -= o->lx; h.y -= o->ly; t.x -= o->lx; t.y -= o->ly;
  Ink ink = bounds(h, t, px, pw, ph); Box dirty[4] = {ink.b[0], ink.b[1], o->last.b[0], o->last.b[1]};
  if (pw != o->pw || ph != o->ph) { drop(o); o->pw = pw; o->ph = ph; o->shown = 0; }
  if (!o->shown) dirty[0] = (Box){0, 0, pw, ph};
  if (!used(dirty[0]) && !used(dirty[1]) && !used(dirty[2]) && !used(dirty[3])) return 1;   // the bubble is on another monitor
  Buf *b = o->buf + o->buf[0].busy; if (b->busy) return 0;
  if (!b->b) {
    size_t n = (size_t)pw * ph * 4; int fd = memfd_create("cursor-bubble", MFD_CLOEXEC);
    if (ftruncate(fd, n) || (b->px = mmap(0, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED) die("out of memory");
    struct wl_shm_pool *p = wl_shm_create_pool(shm, fd, n); b->b = wl_shm_pool_create_buffer(p, 0, pw, ph, pw * 4, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(p); close(fd); wl_buffer_add_listener(b->b, &bl, b);
  }
  wipe(b->px, pw, b->has); paint(b->px, pw, ink, h, t, 1 / px, alpha); b->has = o->last = ink; b->busy = o->shown = 1;
  wl_surface_attach(o->s, b->b, 0, 0); wp_viewport_set_destination(o->vp, o->w, o->h);
  for (Box *d = dirty; d < dirty + 4; d++) if (used(*d)) wl_surface_damage_buffer(o->s, d->x0, d->y0, d->x1 - d->x0, d->y1 - d->y0);
  o->cb = wl_surface_frame(o->s); wl_callback_add_listener(o->cb, &fl, o); wl_surface_commit(o->s); return 1;
}

static void geometry(void *d, struct wl_output *o, int x, int y, int a, int b, int s, const char *m, const char *n, int t) { ((Out *)d)->turned = t & 1; }
static void mode(void *d, struct wl_output *o, uint32_t f, int w, int h, int r) { if (f & WL_OUTPUT_MODE_CURRENT) { ((Out *)d)->mw = w; ((Out *)d)->mh = h; } }
static void idled(void *d, struct ext_idle_notification_v1 *n) { idle = 1; }
static void resumed(void *d, struct ext_idle_notification_v1 *n) { idle = 0; look = 0; }
static void add(void *d, struct wl_registry *r, uint32_t id, const char *name, uint32_t v) {
  static const struct wl_output_listener ol = {geometry, mode, nop, nop};
#define BIND(var, type, ver) if (!var && v >= ver && !strcmp(name, type##_interface.name)) var = wl_registry_bind(r, id, &type##_interface, ver)
  BIND(comp, wl_compositor, 4); BIND(shm, wl_shm, 1); BIND(seat, wl_seat, 1); BIND(shell, zwlr_layer_shell_v1, 1);
  BIND(vper, wp_viewporter, 1); BIND(xman, zxdg_output_manager_v1, 2); BIND(idler, ext_idle_notifier_v1, 2);
  struct wl_output *o = 0; BIND(o, wl_output, 2);
  if (o) { Out *n = calloc(1, sizeof *n); *n = (Out){.next = outs, .id = id, .o = o}; outs = n; wl_output_add_listener(o, &ol, n); }
}
static void del(void *d, struct wl_registry *r, uint32_t id) {
  for (Out **p = &outs, *o; (o = *p); p = &o->next) if (o->id == id) {
    *p = o->next; hide(o); if (o->x) zxdg_output_v1_destroy(o->x);
    wl_output_destroy(o->o); free(o); return;
  }
}

int main(void) {
  static const struct wl_registry_listener rl = {add, del}; static const struct ext_idle_notification_v1_listener il = {idled, resumed};
  char path[256]; snprintf(path, sizeof path, "%s/cursor-bubble.lock", getenv("XDG_RUNTIME_DIR"));
  if (flock(open(path, O_CREAT | O_RDWR | O_CLOEXEC, 0600), LOCK_EX | LOCK_NB)) die("already running");
  struct wl_display *wl = wl_display_connect(0); int ev = hypr(".socket2.sock"); if (!wl || ev < 0) die("Hyprland is not running");
  wl_registry_add_listener(wl_display_get_registry(wl), &rl, 0); wl_display_roundtrip(wl);
  if (!comp || !shm || !shell || !vper || !xman || !idler || !seat) die("this Hyprland version lacks something the bubble needs");
  ext_idle_notification_v1_add_listener(ext_idle_notifier_v1_get_input_idle_notification(idler, 1500, seat), &il, 0); wl_display_roundtrip(wl);

  vec at = cursor(0); Sim s = {at, at}; int fs = fullscreen(), moving = 0; double last = 0, check = 0, seen = 0, vis = 0;   // vis: 0 hidden, 1 visible
  for (;;) {
    double n = now(); vec was = at; int ready = 0;
    if (check && n >= check) { fs = fullscreen(); check = 0; }
    for (Out *o = outs; o; o = o->next) ready |= o->w && !o->cb;
    if (fs != 2 && ((moving && ready) || n >= look)) { at = cursor(at); if (at != was) seen = n; look = n + (idle ? 1 : n - seen > 1 ? 1 / 30. : 1 / 60.); }
    int want = !fs || (fs == 1 && n - seen < FADE_AFTER), gone = !want && (fs == 2 || vis <= 0), go = at != was || vis != want;
    for (Out *o = outs; o; o = o->next) if (gone) hide(o); else if (!o->s) { show(o); go = 1; }
    if (gone) { s = (Sim){at, at}; vis = moving = 0; }   // no surface at all, so games and videos keep the direct path to the screen
    else if (go && !moving) { moving = 1; last = n - .007; }
    if (moving && ready) {
      double dt = fmin(n - last, .05); last = n; moving = !step(&s, at, dt); vis = want ? fmin(1, vis + dt * 6) : fmax(0, vis - dt * 4);
      Blob h = blob(s.head + s.give, HEAD_SIZE, s.give, 1 + HEAD_STRETCH * fmin(cabs(s.give) / HEAD_GIVE, 1));
      Blob t = blob(s.tail, TAIL_SIZE, s.v, 1 + TAIL_STRETCH * cabs(s.v) / (cabs(s.v) + 900));
      for (Out *o = outs; o; o = o->next) moving |= !draw(o, h, t, OPACITY * smooth(0, 1, vis));
      moving |= vis != want;
    }
    while (wl_display_prepare_read(wl)) wl_display_dispatch_pending(wl);
    wl_display_flush(wl);
    // While moving, Hyprland's frame signal wakes us. Otherwise look at the cursor now and then.
    double wait = fs == 2 ? 3600 : moving ? .25 : look - now(); if (check) wait = fmin(wait, check - now());
    struct pollfd p[] = {{wl_display_get_fd(wl), POLLIN}, {ev, POLLIN}}; poll(p, 2, fmax(ceil(wait * 1000), 0));
    if (p[0].revents) wl_display_read_events(wl); else wl_display_cancel_read(wl);
    if (wl_display_dispatch_pending(wl) < 0) return 0;   // Hyprland is gone
    if (p[1].revents) {   // a window or workspace changed; several events come together, so look once, a little later
      char junk[4096]; if (read(ev, junk, sizeof junk) <= 0) { close(ev); ev = hypr(".socket2.sock"); }
      if (!check) check = now() + .05;
    }
  }
}
