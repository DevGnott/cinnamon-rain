// rainglass: rain on a window pane, rendered as a desktop-level window that
// sits under the desktop icons (nemo-desktop windows are transparent).
//
// Simulation (CPU): rain hits the glass as tiny droplets and drops; drops that
// touch merge; heavy drops start to slide, stop now and then, break apart,
// pick up what is in their way, wipe a clear path and leave little drops.
// Rendering (GPU): drops are summed as height bumps into a half-resolution
// height map (so touching drops visibly flow together), then the final pass
// refracts the wallpaper through the water surface; dry glass shows a fogged
// (mipmap-blurred) wallpaper.
//
// With --above there is a second, transparent window above all normal
// windows: it shows the drops over windows (as glass, it cannot see what is
// behind) and draws "roofs" over chosen windows. Rain lands on a roof,
// collects and runs off its ends; the window below stays dry.
//
// Controlled over stdin by the cinnamon-rain Cinnamon extension:
//   CFG <rain 0..1> <speed> <fog 0..1> <fps> <px>
//   PAUSE <0|1>
//   FLASH <strength>
//   STORM <0|1> <dir -1|1>              storm clouds come in / move on
//   BOLT <strength> [visible] [x]        lightning: visible = a channel in view and a real flash, else a faint glow
//   LIGHT <day> <warm> <sun> <bow>       time of day, low warm sun, sunshine after rain, rainbow (0..1)
//   WINS <n> (<x> <y> <w> <h>)*          visible windows (device px), bottom to top
//   XIDS <n> (<xid> <cw> <ch>)*          the same windows' X ids and client sizes (for Ambilight)
//   ROOFS <n> (<id> <x> <y> <w> <h> <z>)* windows that get a roof; z = index of its window in WINS
// Exits when stdin closes, so it never outlives the extension.
//
// Build: see build.sh (gcc, gtk+-3.0, epoxy).

#include <gtk/gtk.h>
#include <gdk/gdkx.h>
#include <X11/extensions/Xrender.h>
#include <epoxy/gl.h>
#include <locale.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DROPS 16000
#define MAX_INST  (MAX_DROPS * 3)
#define MAX_ROOFS 16
#define MAX_WINS  16

typedef struct {
    float x, y, r;          // device px, y down
    float vy;               // slide speed px/s, 0 = resting
    float stretch;          // 0..1, teardrop elongation while sliding
    float bend;             // sideways lean of the tail
    float drift;            // sideways drift while sliding
    float trail;            // distance since the last left-behind drop
    float stick;            // seconds left of braking
    float bk;               // braking rate, 1/s
    float budget;           // distance left of a short slide, < 0 = until it stops by itself
    float seed;             // per-drop randomness for its shape
    float grip;             // 0..1 how sticky this drop is: stops and stutters more
    float relax;            // how fast it rounds off after stopping, 1/s
    float lobeA, lobeK;     // bulge left by the last drop it swallowed: direction, strength
    float layX, layY;       // its water strand is laid down up to here
    float r0;               // size when it started sliding: only big ones become streams
    int alive;
} Drop;

typedef struct { float x, y, r, stretch, bend; } Inst;

#define MAX_NODES 12000
typedef struct { float x, y, w, w0, rate; } Node;   // a point of a stream: width now, width laid (< 0 = taken up), thinning px/s

typedef struct {
    int id;
    float x, y, w, h;       // the window under the roof
    float appear;           // 0..1 extend animation
    int gone;               // removed: retracting, then deleted
    float water;            // water lying on the roof (sum of r^2)
    float wet[2];           // stream down the window's left/right side (0..1)
    float front[2];         // how far down the side it has run (0..1)
    int z;                  // its window's place in S.wins (bottom to top); windows above hide it
} Roof;

typedef struct {
    int overlay;
    GtkWidget *win, *area;
    GLuint quadVao, quadVbo, instVao, instVbo;
    GLuint progBump, progCopy, progScale, progFinal;
    GLuint texD, fboD, texH, fboH, texWall, texC, fboC, progCloud;
    int wallW, wallH;
    gboolean wallDirty, ready;
    unsigned simSeen;
    gint64 evapUs;
} View;

static struct {
    View views[2]; int nviews;
    int W, H;                    // device px of the window
    int hw, hh;                  // height map size (half res)
    float scale;                 // GDK scale factor
    float mon[16]; int nmon;     // monitor rects, device px, y down

    // settings
    float rain, speed, fog, px; int fps;
    float fogShown;              // fog glides to a new value instead of jumping
    unsigned frameNo;
    int curFps, moving;          // timer rate now (low when idle), drops sliding
    float idleT;                 // seconds nothing has moved
    float dryT;                  // seconds without rain (roofs fold away)
    float light[4], lightShown[4];   // daylight 0..1, warm low sun, sunshine, rainbow
    gboolean paused;
    float flash, flashT, flashShown, flashPeak;

    Drop drops[MAX_DROPS]; int ndrops;
    Node nodes[MAX_NODES]; int nnodes;  // streams in heavy rain
    Inst addD[MAX_INST]; int naddD;     // new droplets for the persistent layer
    Inst erase[MAX_INST]; int nerase;   // wipe discs (sliding drops)
    Inst big[MAX_INST]; int nbig;
    Inst film[MAX_INST]; int nfilm;     // stream water: drawn flatter than drops
    unsigned simFrame;

    Roof roofs[MAX_ROOFS]; int nroofs;
    float wins[MAX_WINS * 4]; int nwins;
    unsigned long xid[MAX_WINS]; int xw[MAX_WINS], xh[MAX_WINS];   // X window + client size per entry of wins
    unsigned ovSig;                     // fingerprint of the overlay as last drawn
    int skipViews;                      // debug: SKIP 1 = no overlay redraws, 2 = no desktop redraws
    int ambiOn, ambN;                   // ambilight: on, how many windows glow (max 2)
    float ambR[8], ambC[192], ambA[6], ambL[2];   // their rects, 4x8 edge colours, average, strength
    float wind, gust, windEff;   // -1..1 setting, gustiness 0..1, current wind with gusts
    // storm clouds: they come in from one side along the top edge.
    // lead/trail: front and back edge, px measured from the side they come from
    int storm, cdir; float cLead, cTrail, cDrift, cover;
    float bolt[4], boltVis;      // x, seed, age (s), strength; visible channel or only glow

    char *wallPath;
    gint64 lastUs;
    double t;
    guint timer;
    GSettings *bgSettings;
} S;

static float frand(void) { return (float)rand() / (float)RAND_MAX; }

#define ROOF_H  (4.5f * S.px)   // keep in step with RH in FS_OVER
#define ROOF_OV (8.0f * S.px)

static float roof_top(const Roof *r) { return r->y - ROOF_H; }
static float roof_x0(const Roof *r) { return r->x - ROOF_OV; }
static float roof_x1(const Roof *r) { return r->x + r->w + ROOF_OV; }

// the water film on a roof, 0..1 for drawing
static float roof_film(const Roof *r) {
    float rest = (roof_x1(r) - roof_x0(r)) * S.px * 0.6f;
    return CLAMP(r->water / rest * 0.3f, 0.0f, 1.0f);
}

// is (x, y) covered by a window above stack place z?
static int in_front(int z, float x, float y) {
    for (int j = MAX(z + 1, 0); j < S.nwins; j++) {
        float *w = &S.wins[j * 4];
        if (x >= w[0] && y >= w[1] && x < w[0] + w[2] && y < w[1] + w[3]) return 1;
    }
    return 0;
}

// the dry zone of a roof: from its top down to the window's bottom edge
static Roof *roof_covering(float x, float y) {
    for (int i = 0; i < S.nroofs; i++) {
        Roof *r = &S.roofs[i];
        if (r->gone || r->appear < 0.3f) continue;
        if (x >= roof_x0(r) && x <= roof_x1(r) && y >= roof_top(r) && y <= r->y + r->h && !in_front(r->z, x, y)) return r;
    }
    return NULL;
}
// ---------------------------------------------------------------- shaders --
static const char *VS_QUAD =
    "#version 330 core\n"
    "layout(location=0) in vec2 c;\n"
    "out vec2 uv;\n"
    "void main(){ uv = c*0.5+0.5; gl_Position = vec4(c,0.0,1.0); }\n";

// one quad per drop; positions in height-map px, y down
static const char *VS_BUMP =
    "#version 330 core\n"
    "layout(location=0) in vec2 c;\n"
    "layout(location=1) in vec4 inst;\n"      // x y r stretch
    "layout(location=2) in float bend;\n"
    "uniform vec2 hres;\n"
    "out vec2 local; out float vs; out float vb;\n"
    "void main(){\n"
    "  float r = inst.z / 0.776;\n"            // visible edge of the bump is at 0.776
    "  float s = inst.w;\n"
    "  vec2 off = vec2(c.x * r * 1.3, c.y < 0.0 ? c.y * r * (1.3 + 2.3 * s) : c.y * r * 1.3);\n"
    "  local = off / r; vs = s; vb = bend;\n"
    "  vec2 p = inst.xy + off;\n"
    "  gl_Position = vec4(p.x / hres.x * 2.0 - 1.0, 1.0 - p.y / hres.y * 2.0, 0.0, 1.0);\n"
    "}\n";

// mode 0: add height (red); mode 1: wipe disc (blend MIN rgb / MAX alpha)
static const char *FS_BUMP =
    "#version 330 core\n"
    "in vec2 local; in float vs; in float vb;\n"
    "uniform float mode, amp, film;\n"   // film 1: also into g, so shading knows the thin streams
    "out vec4 o;\n"
    "void main(){\n"
    "  float s = vs;\n"
    "  float vy = local.y < 0.0 ? local.y / (1.0 + 1.9 * s) : local.y / (1.0 + 0.12 * s);\n"
    "  float up = clamp(-vy, 0.0, 1.0);\n"
    "  float xs = (local.x - vb * up * up) / ((1.0 + 0.1 * s) * (1.0 - 0.5 * s * up));\n"
    "  float q = xs * xs + vy * vy;\n"
    "  if (mode > 0.5) { if (q > 0.85) discard; o = vec4(0.0, 0.0, 0.0, 1.0); return; }\n"
    "  if (q >= 1.0) discard;\n"
    "  float v = amp * pow(1.0 - q, 1.5);\n"
    "  o = vec4(v, film * v, 0.0, 0.0);\n"
    "}\n";

static const char *FS_COPY =
    "#version 330 core\n"
    "in vec2 uv; uniform sampler2D src; out vec4 o;\n"
    "void main(){ o = texture(src, uv); }\n";

// multiplies the persistent layer: droplets evaporate, fog creeps back
static const char *FS_SCALE =
    "#version 330 core\n"
    "uniform vec4 k; out vec4 o;\n"
    "void main(){ o = k; }\n";

// Storm clouds, drawn at 1/16 of the pixels into a small texture (they are
// soft, so it does not show) that the final pass lays over the scene:
// rgb = cloud colour * coverage, a = what is left of the scene behind them.
static const char *FS_CLOUD =
    "#version 330 core\n"
    "uniform vec2 res, csize;\n"
    "uniform vec4 cl, bolt;\n"
    "uniform float cover, t;\n"
    "out vec4 o;\n"
    // ponytail: noise helpers duplicated from FS_FINAL, share a string if they grow
    "float h1(vec2 p){ vec3 q = fract(vec3(p.xyx) * 0.1031); q += dot(q, q.yzx + 33.33); return fract((q.x + q.y) * q.z); }\n"
    "float vn(vec2 p){ vec2 i = floor(p), f = fract(p); f = f * f * (3.0 - 2.0 * f);\n"
    "  return mix(mix(h1(i), h1(i + vec2(1.0, 0.0)), f.x), mix(h1(i + vec2(0.0, 1.0)), h1(i + 1.0), f.x), f.y); }\n"
    "float fbm(vec2 p){ float a = 0.5, s = 0.0; mat2 m = mat2(1.6, 1.2, -1.2, 1.6);\n"
    "  for (int i = 0; i < 5; i++) { s += a * vn(p); p = m * p + 3.1; a *= 0.5; } return s; }\n"
    "vec4 cloud(vec2 p){\n"
    "  float H = res.y;\n"
    "  float u = cl.z > 0.0 ? p.x : res.x - p.x;\n"
    "  float ut = u - cl.w;\n"                                         // travels with the clouds
    "  float y = p.y / H;\n"
    "  const float K = 0.26;\n"                                      // how far down they reach (of the height)
    "  float ys = y * (0.42 / K);\n"
    "  vec2 q = vec2(ut / H * 1.7, ys * 4.2);\n"
    // a billowed, rounded side edge: lumps of cloud, not a smear
    "  float nf = (fbm(vec2(ut / H * 2.6, ys * 2.6) + 4.0) - 0.5) * 0.35 * H + (vn(vec2(ys * 5.0, ut / H)) - 0.5) * 0.12 * H;\n"
    "  float m = clamp((cl.x - u + nf) / (0.7 * H), 0.0, 1.0) * clamp((u - cl.y + nf) / (0.7 * H), 0.0, 1.0);\n"
    "  m = m * (2.0 - m);\n"
    "  float age = bolt.z, s = bolt.w;\n"
    "  float fl = s * (step(age, 0.05) + 0.7 * step(0.09, age) * step(age, 0.13) + 0.5 * step(0.19, age) * step(age, 0.24) + 0.25 * exp(-age * 9.0));\n"
    "  if (m <= 0.001 || y > K * 1.7) return vec4(0.0, 0.0, 0.0, 1.0 - 0.3 * cover * (1.0 - 0.5 * smoothstep(0.0, 0.8, y)));\n"
    "  float back = smoothstep(0.0, 0.9 * H, cl.x - u) * smoothstep(0.0, 0.9 * H, u - cl.y);\n"
    "  vec2 w = vec2(fbm(q + vec2(0.0, t * 0.004)), fbm(q + vec2(5.2, 1.3) - vec2(t * 0.003, 0.0)));\n"
    "  float n = fbm(q + 1.8 * w);\n"                                   // warped: billows and torn bits
    "  float th = m * (0.6 + 0.4 * back) * (0.6 + 0.55 * fbm(vec2(ut / H * 0.6, 3.0)));\n"
    "  float d = th - y / K + 0.85 * (n - 0.5);\n"
    // fine billows and torn bits wherever the cloud ends (below and at its front)
    "  float fine = fbm(vec2(ut / H * 9.0, ys * 11.0) + 3.0 * w);\n"
    "  d += 0.4 * (fine - 0.5) * (1.0 - smoothstep(0.0, 0.45, d)) - 0.25 * (1.0 - m);\n"   // torn, ragged underside
    "  float a = smoothstep(0.0, 0.12, d) * (0.75 + 0.25 * smoothstep(0.0, 0.3, d));\n"
    "  float dens = smoothstep(0.0, 0.6, d);\n"
    // layered striations along the base, lumps hanging below it
    "  float str = vn(vec2(ut / H * 0.8, ys * 26.0 + 3.0 * w.x));\n"
    "  float roll = fbm(vec2(ut / H * 0.45 + 0.4 * w.y, ys * 7.0 - 0.6 * th));\n"         // broad rolls along the base
    "  vec3 thin = vec3(0.4, 0.42, 0.47), deep = vec3(0.07, 0.08, 0.1);\n"
    "  vec3 cc = mix(thin, deep, dens * (0.55 + 0.6 * roll)) * (0.6 + 0.8 * n) * (0.8 + 0.4 * fine) * (0.88 + 0.24 * str);\n"
    "  cc *= 0.8 + 0.45 * smoothstep(0.35, 0.75, roll) * (1.0 - smoothstep(0.0, 0.45, ys));\n"
    "  cc += vec3(0.05, 0.05, 0.04) * (1.0 - dens) * smoothstep(0.4, 0.8, w.y);\n"      // a little light through thin parts
    // lightning inside: thin parts light up most
    "  float gx = (p.x - bolt.x) / (0.22 * H * (1.0 + h1(vec2(bolt.y, 1.0))));\n"
    "  float glow = fl * exp(-gx * gx) * (1.0 - 0.55 * dens) * (0.6 + 0.8 * n);\n"
    "  cc = cc * (1.0 + 2.6 * glow * vec3(0.9, 0.95, 1.1)) + vec3(0.6, 0.65, 0.85) * glow * 0.18;\n"   // lit from inside: keeps its texture
    "  float G = 1.0 - 0.3 * cover * (1.0 - 0.5 * smoothstep(0.0, 0.8, y)) - 0.25 * m * (1.0 - smoothstep(0.0, 0.5, y));\n"     // gloom below them
    "  return vec4(cc * a, (1.0 - a) * G);\n"
    "}\n"
    "void main(){ o = cloud(vec2(gl_FragCoord.x / csize.x * res.x, gl_FragCoord.y / csize.y * 0.5 * res.y)); }\n";

static const char *FS_FINAL =
    "#version 330 core\n"
    "uniform sampler2D texH;\n"
    "uniform sampler2D wall;\n"
    "uniform vec2 res;\n"
    "uniform vec2 wsize;\n"
    "uniform vec4 mon[4];\n"
    "uniform int nmon;\n"
    "uniform float fog, flash, t, rain, px, slant;\n"
    "uniform vec4 cl;\n"            // cloud lead, trail (px from their side), dir, drift (px)
    "uniform float cover;\n"        // 0..1 how much of the sky they cover
    "uniform vec4 bolt;\n"          // x, seed, age, strength
    "uniform float boltVis;\n"
    "uniform sampler2D cloudTex;\n"
    "uniform vec4 ambR[2]; uniform vec3 ambC[64]; uniform vec3 ambA[2]; uniform float ambL[2]; uniform int ambN;\n"
    "uniform vec4 light;\n"         // daylight, warm low sun, sunshine, rainbow
    "out vec4 o;\n"
    "float h1(vec2 p){ vec3 q = fract(vec3(p.xyx) * 0.1031); q += dot(q, q.yzx + 33.33); return fract((q.x + q.y) * q.z); }\n"
    "vec3 h3(vec2 p){ vec3 q = fract(vec3(p.xyx) * vec3(0.1031, 0.1030, 0.0973)); q += dot(q, q.yxz + 33.33); return fract((q.xxy + q.yzz) * q.zyx); }\n"
    // Cinnamon 'zoom': every monitor shows the picture scaled to cover it
    "vec2 wallUV(vec2 p){\n"
    "  vec4 m = mon[0];\n"
    "  for (int i = 0; i < 4; i++) if (i < nmon && p.x >= mon[i].x && p.x < mon[i].x + mon[i].z) m = mon[i];\n"
    "  vec2 f = (p - m.xy) / m.zw;\n"
    "  float ia = wsize.x / wsize.y, ma = m.z / m.w;\n"
    "  if (ia > ma) f.x = 0.5 + (f.x - 0.5) * ma / ia; else f.y = 0.5 + (f.y - 0.5) * ia / ma;\n"
    "  return clamp(f, vec2(0.0), vec2(1.0));\n"
    "}\n"
    // rain falling behind the glass
    "float streak(vec2 p, float sc, float seed, float dens){\n"
    "  vec2 q = vec2(p.x + p.y * slant, p.y);\n"
    "  float cw = 7.0 * px * sc; float col = floor(q.x / cw);\n"
    "  vec3 r = h3(vec2(col, seed));\n"
    "  if (r.x > dens) return 0.0;\n"
    "  float len = (60.0 + 110.0 * r.y) * px * sc;\n"
    "  float cyc = len + res.y * (0.5 + r.z) / (0.6 + 0.8 * rain);\n"
    "  float u = mod(r.z * cyc * 7.0 + (1100.0 + 700.0 * r.y) * px * sc * t - q.y, cyc);\n"
    "  if (u > len) return 0.0;\n"
    "  float dx = abs(q.x - (col + 0.3 + 0.4 * r.z) * cw); float w = 0.35 * px * sc;\n"
    "  return (1.0 - smoothstep(w, w + px * 0.9, dx)) * (1.0 - u / len) * (0.4 + 0.6 * r.y);\n"
    "}\n"
    "float vn(vec2 p){ vec2 i = floor(p), f = fract(p); f = f * f * (3.0 - 2.0 * f);\n"
    "  return mix(mix(h1(i), h1(i + vec2(1.0, 0.0)), f.x), mix(h1(i + vec2(0.0, 1.0)), h1(i + 1.0), f.x), f.y); }\n"
    "float fbm(vec2 p){ float a = 0.5, s = 0.0; mat2 m = mat2(1.6, 1.2, -1.2, 1.6);\n"
    "  for (int i = 0; i < 5; i++) { s += a * vn(p); p = m * p + 3.1; a *= 0.5; } return s; }\n"
    // jagged lightning channel: x of the channel at height y (px), three scales of zigzag
    "float chan(float y, float s){ float H = res.y;\n"
    "  return H * (0.07 * (vn(vec2(y / H * 5.0, s)) - 0.5) + 0.03 * (vn(vec2(y / H * 22.0, s + 7.0)) - 0.5) + 0.012 * (vn(vec2(y / H * 80.0, s + 13.0)) - 0.5)); }\n"
    "float bline(vec2 p, float x0, float y0, float y1, float s, float lean){\n"
    "  if (p.y < y0 || p.y > y1) return 0.0;\n"
    "  float d = p.y - y0;\n"
    "  float x = x0 + chan(p.y, s) - chan(y0, s) + d * lean;\n"
    "  float sl = (chan(p.y + 2.0, s) - chan(p.y - 2.0, s)) / 4.0 + lean;\n"
    "  float dx = abs(p.x - x) / sqrt(1.0 + sl * sl);\n"
    "  float fade = 1.0 - smoothstep(0.6, 1.0, d / (y1 - y0));\n"
    "  return (exp(-dx / (0.9 * px)) + 0.25 * exp(-dx / (9.0 * px))) * fade;\n"
    "}\n"
    // storm clouds seen from below at the top of the view: a dark, layered base
    // with a ragged underside, thin and high at the front, thick behind it
    // Ambilight: light from the edges of a window showing video falls on the
    // wall behind it, in the colours at the picture's edges; soft and wide,
    // mixing towards the picture's average further out
    "vec3 ambSide(int i, int s, float t){ float f = clamp(t, 0.0, 1.0) * 7.0; int a = int(f); int b = min(a + 1, 7);\n"
    "  return mix(ambC[i * 32 + s * 8 + a], ambC[i * 32 + s * 8 + b], f - float(a)); }\n"
    "vec3 ambi(vec2 p){\n"
    "  vec3 L = vec3(0.0);\n"
    "  for (int i = 0; i < ambN; i++) {\n"
    "    vec4 r = ambR[i];\n"
    "    vec2 q = clamp(p, r.xy, r.xy + r.zw), o = p - q;\n"
    "    float d = length(o);\n"
    "    if (d < 0.5) continue;\n"
    "    float S = 0.2 * min(r.z, r.w);\n"
    "    float I = 0.8 / (1.0 + (d / S) * (d / S)) + 0.2 * exp(-d / (3.0 * S));\n"
    "    vec2 u = (q - r.xy) / r.zw;\n"
    "    float wt = max(-o.y, 0.0), wb = max(o.y, 0.0), wl = max(-o.x, 0.0), wr = max(o.x, 0.0);\n"
    "    vec3 col = (ambSide(i, 0, u.x) * wt + ambSide(i, 1, u.x) * wb + ambSide(i, 2, u.y) * wl + ambSide(i, 3, u.y) * wr) / (wt + wb + wl + wr);\n"
    "    L += mix(col, ambA[i], smoothstep(0.0, 3.0 * S, d)) * I * ambL[i];\n"
    "  }\n"
    "  return L;\n"
    "}\n"
    "vec3 storm(vec2 p, vec3 c){\n"
    "  float H = res.y;\n"
    "  if (cl.x <= -0.5 * H) return c;\n"
    // bolt below the cloud base (drawn first, the cloud hides where it starts)
    "  float age = bolt.z, s = bolt.w;\n"
    "  float fl = s * (step(age, 0.05) + 0.7 * step(0.09, age) * step(age, 0.13) + 0.5 * step(0.19, age) * step(age, 0.24) + 0.25 * exp(-age * 9.0));\n"
    "  if (boltVis > 0.5 && fl > 0.01) {\n"
    "    float y1 = H * (0.62 + 0.38 * h1(vec2(bolt.y, 2.0)));\n"
    "    float b = bline(p, bolt.x, 0.0, y1, bolt.y, 0.0);\n"
    "    float yb = y1 * (0.25 + 0.25 * h1(vec2(bolt.y, 5.0)));\n"
    "    float xb = bolt.x + chan(yb, bolt.y) - chan(0.0, bolt.y);\n"
    "    float side = h1(vec2(bolt.y, 9.0)) < 0.5 ? -1.0 : 1.0;\n"
    "    b += 0.55 * bline(p, xb, yb, yb + H * (0.12 + 0.15 * h1(vec2(bolt.y, 3.0))), bolt.y + 31.0, side * 0.45);\n"
    "    c += vec3(0.85, 0.88, 1.0) * b * fl * 1.6;\n"
    "  }\n"
    "  float y = p.y / H;\n"
    "  if (y < 0.5) { vec4 k = texture(cloudTex, vec2(p.x / res.x, y / 0.5)); return c * k.a + k.rgb; }\n"
    "  return c * (1.0 - 0.3 * cover * (1.0 - 0.5 * smoothstep(0.0, 0.8, y)));\n"
    "}\n"
    // Time of day: at night the world outside is dark and bluish (lightning
    // then stands out all the more), a low sun turns it warm. Sunshine after
    // rain: brighter, more contrast. Now and then a rainbow over the middle screen.
    "vec3 bowcol(float x){ return clamp(vec3(abs(x * 6.0 - 3.0) - 1.0, 2.0 - abs(x * 6.0 - 2.0), 2.0 - abs(x * 6.0 - 4.0)), 0.0, 1.0); }\n"
    "vec3 daylight(vec2 p, vec3 c){\n"
    "  float lum = dot(c, vec3(0.3, 0.59, 0.11));\n"
    "  vec3 night = mix(vec3(lum), c, 0.45) * vec3(0.55, 0.66, 1.0) * 0.38;\n"
    "  c = mix(night, c, light.x);\n"
    "  c *= mix(vec3(1.0), vec3(1.2, 0.97, 0.76), light.y * 0.65);\n"
    "  c = mix(c, pow(max(c, 0.0), vec3(0.88)) * 1.1 + vec3(0.025, 0.018, 0.0), light.z);\n"
    "  if (light.w > 0.0) {\n"
    "    vec4 m = mon[0];\n"                                           // the monitor in the middle
    "    for (int i = 0; i < 4; i++) if (i < nmon && res.x * 0.5 >= mon[i].x && res.x * 0.5 < mon[i].x + mon[i].z) m = mon[i];\n"
    "    vec2 ctr = vec2(m.x + m.z * 0.5, m.y + m.w * 1.35);\n"
    "    float d = length(p - ctr) / (m.w * 1.05);\n"
    "    float x = (d - 0.935) / 0.085;\n"                                 // 0 violet (inside) .. 1 red (outside)
    "    float band = (1.0 - smoothstep(0.0, 0.2, -x)) * (1.0 - smoothstep(1.0, 1.2, x));\n"
    "    float low = 1.0 - smoothstep(0.55, 0.95, (p.y - m.y) / m.w);\n"     // fades towards the horizon
    "    c += mix(bowcol(1.0 - clamp(x, 0.0, 1.0)), vec3(0.8), 0.3) * band * low * light.w * 0.15;\n"
    "    c += vec3(0.04) * (1.0 - smoothstep(0.9, 0.95, d)) * low * light.w;\n"   // brighter sky inside the bow
    "  }\n"
    "  return c;\n"
    "}\n"
    "vec3 scene(vec2 p, float lod){\n"
    // fogged: a soft 5-tap blur one mip level finer, so the blur grows smoothly
    // instead of in visible steps from one mip level to the next
    "  vec3 c;\n"
    "  if (lod < 0.6) c = textureLod(wall, wallUV(p), lod).rgb;\n"
    "  else { float l = lod - 1.0, r = 0.75 * exp2(lod) * res.y / wsize.y;\n"
    "    c = 0.36 * textureLod(wall, wallUV(p), l).rgb\n"
    "      + 0.16 * (textureLod(wall, wallUV(p + vec2(r, 0.3 * r)), l).rgb + textureLod(wall, wallUV(p - vec2(r, 0.3 * r)), l).rgb\n"
    "              + textureLod(wall, wallUV(p + vec2(-0.3 * r, r)), l).rgb + textureLod(wall, wallUV(p + vec2(0.3 * r, -r)), l).rgb); }\n"
    // rain = amount curve (0..3): more, denser streaks, a far layer in heavy rain
    "  float dn = min(rain * 0.45, 0.85);\n"
    "  float st = streak(p, 0.6, 1.0, dn) * 0.35 + streak(p, 1.25, 2.0, dn) * 0.6 + streak(p, 0.4, 3.0, clamp((rain - 0.8) * 0.4, 0.0, 0.8)) * 0.25;\n"
    "  st += streak(p, 1.9, 4.0, clamp((rain - 2.5) * 0.25, 0.0, 0.7)) * 0.7;\n"          // a storm: big close streaks
    "  c = storm(p, c);\n"
    // sheets of rain sweeping across in a downpour
    "  float veil = clamp((rain - 3.0) * 0.07, 0.0, 0.22) * (0.5 + 0.8 * vn(vec2((p.x + p.y * slant) / res.y * 2.5 - t * 0.6, t * 0.05)));\n"
    "  c = mix(c, vec3(0.4, 0.43, 0.48) * (0.6 + 0.4 * dot(c, vec3(0.33))), veil);\n"
    "  c += vec3(0.55, 0.62, 0.72) * st * 0.22;\n"
    "  vec3 A = ambN > 0 ? ambi(p) : vec3(0.0);\n"     // the lit wall (also what drops show)
    "  return daylight(p, c) + c * A * 1.5 + A * 0.1;\n"
    "}\n"
    "void main(){\n"
    "  vec2 p = vec2(gl_FragCoord.x, res.y - gl_FragCoord.y);\n"
    "  vec2 uvH = gl_FragCoord.xy / res;\n"
    "  vec4 hc = texture(texH, uvH);\n"
    "  float h = max(hc.r, 0.0);\n"
    "  vec2 e = 1.0 / vec2(textureSize(texH, 0));\n"
    "  float hx = max(texture(texH, uvH + vec2(e.x, 0.0)).r, 0.0) - max(texture(texH, uvH - vec2(e.x, 0.0)).r, 0.0);\n"
    "  float hy = max(texture(texH, uvH - vec2(0.0, e.y)).r, 0.0) - max(texture(texH, uvH + vec2(0.0, e.y)).r, 0.0);\n"
    "  vec2 g = vec2(hx, hy);\n"                                        // gradient, y down
    "  float thr = 0.25;\n"
    "  float water = smoothstep(thr, thr + 0.05, h);\n"
    "  float fs = clamp(hc.g / max(h, 1e-4), 0.0, 1.0);\n"         // share of thin stream film: drawn flatter, no dark rim
    "  float clear = clamp(hc.a, 0.0, 1.0);\n"
    "  float f = fog * (1.0 - 0.85 * clear);\n"
    // blur doubles with every mip level and the first ones barely show:
    // a steep start makes each 10 % of the setting look like a step
    "  vec3 bg = scene(p, 7.0 * pow(f, 0.6));\n"
    "  float fh = pow(f, 0.7);\n"
    "  bg = mix(bg, vec3(dot(bg, vec3(0.3, 0.59, 0.11))), 0.25 * fh) * (1.0 - 0.12 * fh) + 0.05 * fh;\n"
    "  vec3 col = bg;\n"
    "  if (water > 0.0) {\n"
    "    float edge = 1.0 - smoothstep(0.0, 0.45, h - thr);\n"          // 1 at the rim, 0 on a thick top
    "    vec2 n = normalize(g + 1e-6) * edge;\n"
    // a drop is a lens: sample the sharp scene from the opposite side, further out near the rim
        // Seen from inside: the drops hang on the OUTER side of the pane and are
    // lit from behind by the outdoors. No glossy highlight facing us (our
    // side is flat glass); each drop is a lens showing the outside sharp and
    // upside down, with a dark rim where light is reflected away inside it,
    // and light from the sky above gathering towards its lower edge.
    "    vec2 off = (-n * px * (10.0 + 36.0 * edge) - g * px * 30.0) * (1.0 - 0.7 * fs);\n"
    "    vec3 inside = scene(p + off, 0.0);\n"
    "    inside = mix(vec3(dot(inside, vec3(0.3, 0.59, 0.11))), inside, 1.15) * 1.12;\n"
    "    inside *= 1.0 - 0.6 * (1.0 - 0.85 * fs) * smoothstep(0.78, 1.0, edge);\n"
    "    inside += vec3(0.75, 0.8, 0.88) * 0.12 * smoothstep(0.3, 0.75, edge) * (1.0 - smoothstep(0.85, 1.0, edge)) * clamp(n.y, 0.0, 1.0);\n"
    // sunshine: a small bright glint on the sun's side of every drop
    "    inside += vec3(1.0, 0.96, 0.86) * light.z * light.x * 0.9 * pow(max(dot(n, vec2(-0.55, -0.83)), 0.0), 6.0) * smoothstep(0.55, 0.9, edge);\n"
"    col = mix(bg, inside, water);\n"
    "  }\n"
    "  if (ambN > 0) col += ambi(p) * f * 0.35;\n"       // fog on the pane scatters the light
    "  col += flash * 0.6;\n"
    "  o = vec4(col, 1.0);\n"
    "}\n";

// Overlay (above all windows): drops as glass over the windows, plus roofs.
// It cannot see the windows behind it, so drops show their rim, a little
// tint and the light gathering at the bottom. Output is premultiplied alpha.
static const char *FS_OVER =
    "#version 330 core\n"
    "uniform sampler2D texH;\n"
    "uniform vec2 res;\n"
    "uniform float px, flash;\n"
    "uniform vec4 wins[16];\n"
    "uniform int nwins;\n"
    "uniform vec4 roofs[16];\n"       // window rect under each roof
    "uniform float roofA[16];\n"      // extend animation 0..1
    "uniform int nroofs;\n"
    "uniform vec4 roofX[16];\n"      // film 0..1, left/right side wetness
    "uniform vec2 roofF[16];\n"
    "uniform float roofZ[16];\n"      // its window's place in wins[] (bottom to top)      // how far the side streams have run down
    "uniform float t, wind;\n"
    "out vec4 o;\n"
    "float sdBox(vec2 p, vec2 c, vec2 hs, float r){ vec2 q = abs(p - c) - hs + r; return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r; }\n"
    "void over(inout vec4 dst, vec3 c, float a){ dst.rgb = c * a + dst.rgb * (1.0 - a); dst.a = a + dst.a * (1.0 - a); }\n"
    // 1D hash and smooth noise for the rivulets
    "float hsh(float n){ return fract(sin(n * 127.1) * 43758.5453); }\n"
    "float vn(float x){ float i = floor(x), f = fract(x); f = f * f * (3.0 - 2.0 * f); return mix(hsh(i), hsh(i + 1.0), f); }\n"
    // One layer of water slugs travelling down a rivulet at v px/s. Every
    // slug has its own length, thickness, place and shape: a tapering tail
    // above, a rounded front below, the thickest point somewhere between.
    "float slugs(float y, float v, float L, float sd){\n"
    "  float q = y - v * t;\n"
    "  float c = floor(q / L);\n"
    "  float r1 = hsh(c + sd), r2 = hsh(c * 1.31 + sd * 2.7), r3 = hsh(c * 0.77 + sd * 5.1);\n"
    "  if (r1 < 0.45) return 0.0;\n"
    "  float len = L * (0.15 + 0.4 * r2);\n"
    "  float z = (q - c * L - (L - len) * r3) / len;\n"
    "  if (z < 0.0 || z > 1.0) return 0.0;\n"
    "  float hp = 0.55 + 0.35 * r2;\n"
    "  float sh = z < hp ? pow(z / hp, 0.8 + 1.6 * r3) : sqrt(max(0.0, 1.0 - pow((z - hp) / (1.0 - hp), 2.0)));\n"
    "  return sh * (0.4 + 1.1 * (r1 - 0.45) / 0.55);\n"
    "}\n"
    "void main(){\n"
    "  vec2 p = vec2(gl_FragCoord.x, res.y - gl_FragCoord.y);\n"
    "  bool show = false;\n"
    "  for (int i = 0; i < 16; i++) if (i < nwins) { vec4 w = wins[i]; if (p.x >= w.x && p.y >= w.y && p.x < w.x + w.z && p.y < w.y + w.w) show = true; }\n"
    "  vec4 acc = vec4(0.0);\n"
    "  float RH = 4.5 * px, OV = 8.0 * px;\n"   // RH = ROOF_H
    "  for (int i = 0; i < 16; i++) {\n"
    "    if (i >= nroofs) break;\n"
    "    vec4 w = roofs[i]; float a = roofA[i];\n"
    "    if (a <= 0.0) continue;\n"
    "    vec2 hs = vec2((w.z * 0.5 + OV) * a, RH * 0.5);\n"
    "    vec2 c = vec2(w.x + w.z * 0.5, w.y - RH * 0.5);\n"
    // a window in front of this one hides its roof and water, pixel by pixel
    "    bool hid = false;\n"
    "    for (int j = 0; j < 16; j++) if (j < nwins && float(j) > roofZ[i]) { vec4 o = wins[j]; if (p.x >= o.x && p.y >= o.y && p.x < o.x + o.z && p.y < o.y + o.w) hid = true; }\n"
    "    if (hid) continue;\n"
    // soft shadow on the window below
    "    float ds = sdBox(p, c + vec2(0.0, RH * 0.9), hs, RH * 0.5);\n"
    "    if (p.y > w.y) over(acc, vec3(0.0), 0.22 * a * (1.0 - smoothstep(0.0, 9.0 * px, ds)));\n"
    // the roof: a slim frosted bar with a bright top edge
    "    float d = sdBox(p, c, hs, RH * 0.5);\n"
    "    float m = 1.0 - smoothstep(-0.6, 0.6, d);\n"
    "    float v = clamp((p.y - (w.y - RH)) / RH, 0.0, 1.0);\n"
    "    vec3 col = mix(vec3(0.92, 0.95, 0.98), vec3(0.62, 0.68, 0.76), v);\n"
    "    col += vec3(0.25) * (1.0 - smoothstep(0.0, 1.6 * px, p.y - (w.y - RH)));\n"
    "    over(acc, col, m * 0.62 * a);\n"
    // the water film on top, rippling as it runs towards both ends
    "    vec4 rx = roofX[i];\n"
    "    float top = w.y - RH, dxe = abs(p.x - c.x);\n"
    "    if (rx.x > 0.0 && dxe < hs.x) {\n"
    "      float rip = 0.75 + 0.25 * sin(dxe / px * 0.09 - t * 5.0 + float(i)) * sin(dxe / px * 0.023 + t * 1.3);\n"
    "      float fh = px * (0.6 + 3.2 * rx.x) * rip * smoothstep(0.0, 6.0 * px, hs.x - dxe + 3.0 * px);\n"
    "      float dy = top - p.y;\n"
    "      float fm = smoothstep(-1.0 * px, 0.0, dy) * (1.0 - smoothstep(fh - 0.7, fh + 0.7, dy));\n"
    "      float k = min(1.0, rx.x * 3.0) * a;\n"
    "      over(acc, vec3(0.5, 0.6, 0.72), fm * 0.45 * k);\n"
    "      over(acc, vec3(1.0), (1.0 - smoothstep(0.0, 1.1 * px, abs(dy - fh + 0.7 * px))) * 0.5 * k);\n"
    "    }\n"
    // Water down both sides of the window, like down the edge of a wall: a
    // narrow rivulet on a fixed, gently curving path. It runs fast: you see
    // that by small swellings and glints racing down, not by big lumps.
    "    float wb = w.y + w.w;\n"
    "    if (p.y > w.y && p.y < wb) {\n"
    "      float yy = p.y - w.y;\n"
    "      for (int s = 0; s < 2; s++) {\n"
    "        float wet = s == 0 ? rx.y : rx.z;\n"
    "        float fr = (s == 0 ? roofF[i].x : roofF[i].y) * w.w;\n"
    "        if (wet < 0.01 || yy > fr + 8.0 * px) continue;\n"
    "        float sd = float(s * 7 + i * 3) + 0.37;\n"
    "        float Y = yy / px;\n"
    "        float ex = (s == 0 ? w.x - px : w.x + w.z + px) + ((vn(Y * 0.004 + sd) - 0.5) * 2.2 + (vn(Y * 0.02 + sd * 3.0) - 0.5) * 0.6) * px;\n"
    "        float pk = slugs(Y, 520.0 + 220.0 * hsh(sd), 200.0, sd);\n"
    "        float wv = 0.5 + 0.5 * sin(Y * 0.11 - t * 70.0 + sd);\n"
    "        float head = fr < w.w - 1.0 ? 1.0 - smoothstep(0.0, 10.0 * px, fr - yy) : 0.0;\n"
    "        float hw = px * ((0.8 + 1.1 * wet) * (0.85 + 0.3 * vn(Y * 0.01 + sd * 9.0)) + (0.6 + 1.0 * wet) * pk + 0.2 * wv * wet + 1.2 * head);\n"
    "        if (abs(p.x - ex) > hw + 2.0) continue;\n"
    "        float u = (p.x - ex) / hw;\n"
    "        float m = (1.0 - smoothstep(1.0 - 0.7 / hw, 1.0 + 0.7 / hw, abs(u))) * min(1.0, wet * 2.5) * (1.0 - smoothstep(fr - 3.0 * px, fr + 3.0 * px, yy - head * 4.0 * px)) * a;\n"
    "        if (m <= 0.0) continue;\n"
    "        float rim = smoothstep(0.5, 1.0, abs(u));\n"
    "        over(acc, vec3(0.03, 0.04, 0.06), m * (0.1 + 0.4 * rim));\n"
    "        over(acc, vec3(0.8, 0.87, 0.95), m * 0.25 * smoothstep(0.0, 0.7, u) * (1.0 - rim));\n"
    "        over(acc, vec3(1.0), m * (0.35 + 0.35 * max(pk, wv * 0.6)) * (1.0 - smoothstep(0.0, 0.25, abs(u + 0.4))));\n"
    "      }\n"
    "    }\n"
    // Below the window there is nothing to run down: the water falls. A short
    // neck at the corner, then it tears into drops that speed up, seen as
    // short streaks (motion blur), drifting with the wind.
    "    if (p.y >= wb) {\n"
    "      float yb = p.y - wb;\n"
    "      for (int s = 0; s < 2; s++) {\n"
    "        float wet = s == 0 ? rx.y : rx.z;\n"
    "        if (wet < 0.03 || (s == 0 ? roofF[i].x : roofF[i].y) < 1.0) continue;\n"
    "        float sd = float(s * 7 + i * 3) + 0.37;\n"
    "        float x0 = (s == 0 ? w.x - px : w.x + w.z + px) + ((vn(w.w / px * 0.004 + sd) - 0.5) * 2.2 + (vn(w.w / px * 0.02 + sd * 3.0) - 0.5) * 0.6) * px;\n"
    "        if (abs(p.x - x0) > 6.0 * px + abs(wind) * 260.0 * px) continue;\n"
    "        float k = min(1.0, wet * 3.0) * a;\n"
    "        float nl = px * (4.0 + 10.0 * wet);\n"
    "        if (yb < nl) {\n"
    "          float hw = px * (0.8 + 1.1 * wet) * (1.0 - 0.7 * yb / nl);\n"
    "          float dx = abs(p.x - x0);\n"
    "          float m = (1.0 - smoothstep(hw - 0.6, hw + 0.6, dx)) * k;\n"
    "          over(acc, vec3(0.03, 0.04, 0.06), m * 0.3);\n"
    "          over(acc, vec3(1.0), m * 0.4 * (1.0 - smoothstep(0.0, 0.8 * px, abs(p.x - x0 + hw * 0.4))));\n"
    "        }\n"
    "        float G = 2600.0 * px, iv = wet < 1.0 ? mix(0.3, 0.05, wet) : mix(0.05, 0.022, min(wet - 1.0, 1.0));\n"
    "        float base = floor(t / iv);\n"
    "        for (int j = 0; j < 40; j++) {\n"
    "          float id = base - float(j);\n"
    "          float age = t - (id + 0.8 * hsh(id * 1.7 + sd)) * iv;\n"
    "          if (age < 0.0) continue;\n"
    "          float y = nl + 30.0 * px * age + 0.5 * G * age * age;\n"
    "          float v = 30.0 * px + G * age;\n"
    "          float len = clamp(v * 0.014, 2.0 * px, 70.0 * px);\n"
    "          if (y - len > res.y - wb) break;\n"
    "          float r = px * (0.5 + 1.0 * hsh(id * 3.1 + sd)) * (0.7 + 0.6 * wet);\n"
    "          float xd = x0 + wind * 120.0 * px * age * age + (hsh(id * 5.3 + sd) - 0.5) * 18.0 * px * age;\n"
    "          vec2 q = vec2(p.x - xd, yb - y);\n"
    "          if (abs(q.x) > r + 2.0 || q.y > r + 1.0 || q.y < -len - r) continue;\n"
    "          float sg = clamp(-q.y, 0.0, len);\n"
    "          float rr = r * (1.0 - 0.55 * sg / len);\n"
    "          float d = length(vec2(q.x, q.y + sg)) - rr;\n"
    "          float m = (1.0 - smoothstep(-0.6, 0.6, d)) * k;\n"
    "          over(acc, vec3(0.03, 0.04, 0.06), m * 0.22);\n"
    "          over(acc, vec3(0.92, 0.96, 1.0), m * 0.55 * (1.0 - smoothstep(0.0, rr * 0.8 + 0.5, abs(q.x + rr * 0.3))));\n"
    "        }\n"
    "      }\n"
    "    }"
    // drops sitting on top of the roof are shown too
    "    if (p.x > c.x - hs.x && p.x < c.x + hs.x && p.y > w.y - RH - 45.0 * px && p.y < w.y) show = true;\n"
    "  }\n"
    "  if (show) {\n"
    "    vec2 uvH = gl_FragCoord.xy / res;\n"
    "    vec4 hc = texture(texH, uvH);\n"
    "    float h = max(hc.r, 0.0), fs = clamp(hc.g / max(h, 1e-4), 0.0, 1.0);\n"
    "    vec2 e = 1.0 / vec2(textureSize(texH, 0));\n"
    "    float hx = max(texture(texH, uvH + vec2(e.x, 0.0)).r, 0.0) - max(texture(texH, uvH - vec2(e.x, 0.0)).r, 0.0);\n"
    "    float hy = max(texture(texH, uvH - vec2(0.0, e.y)).r, 0.0) - max(texture(texH, uvH + vec2(0.0, e.y)).r, 0.0);\n"
    "    float thr = 0.25;\n"
    "    float water = smoothstep(thr, thr + 0.05, h);\n"
    "    if (water > 0.0) {\n"
    "      float edge = 1.0 - smoothstep(0.0, 0.45, h - thr);\n"
    "      vec2 n = normalize(vec2(hx, hy) + 1e-6) * edge;\n"
    "      float rim = smoothstep(0.72, 1.0, edge);\n"
    "      float caus = smoothstep(0.3, 0.75, edge) * (1.0 - smoothstep(0.85, 1.0, edge)) * clamp(n.y, 0.0, 1.0);\n"
    "      over(acc, vec3(0.03, 0.04, 0.06), water * (0.10 + 0.55 * rim) * (1.0 - 0.8 * fs));\n"
    "      over(acc, vec3(0.85, 0.9, 0.97), water * 0.35 * caus);\n"
    "    }\n"
    "  }\n"
    "  if (flash > 0.0) over(acc, vec3(1.0), flash * 0.25);\n"
    "  o = acc;\n"
    "}\n";
static GLuint compile(GLenum type, const char *src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) { char log[4096]; glGetShaderInfoLog(s, sizeof log, NULL, log); g_printerr("shader: %s\n", log); }
    return s;
}

static GLuint program(const char *vs, const char *fs) {
    GLuint p = glCreateProgram();
    glAttachShader(p, compile(GL_VERTEX_SHADER, vs));
    glAttachShader(p, compile(GL_FRAGMENT_SHADER, fs));
    glLinkProgram(p);
    GLint ok; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) { char log[4096]; glGetProgramInfoLog(p, sizeof log, NULL, log); g_printerr("link: %s\n", log); }
    return p;
}

static void make_target(GLuint *tex, GLuint *fbo, int w, int h) {
    glGenTextures(1, tex);
    glBindTexture(GL_TEXTURE_2D, *tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, w, h, 0, GL_RGBA, GL_FLOAT, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, *fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *tex, 0);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
}

// ------------------------------------------------------------ simulation --
static Drop *new_drop(float x, float y, float r) {
    if (S.ndrops >= MAX_DROPS) return NULL;
    Drop *d = &S.drops[S.ndrops++];
    memset(d, 0, sizeof *d);
    d->x = x; d->y = y; d->r = r; d->alive = 1;
    d->layX = x; d->layY = y;
    d->drift = (frand() - 0.5f) * 0.4f;
    d->budget = -1.0f;
    d->seed = frand();
    d->grip = frand();
    d->relax = 0.4f + 3.0f * frand() * frand();
    d->lobeA = frand() * 6.2832f;
    return d;
}

static void add_inst(Inst *arr, int *n, float x, float y, float r, float s, float b) {
    if (*n >= MAX_INST) return;
    arr[*n] = (Inst){ x * 0.5f, y * 0.5f, r * 0.5f, s, b };   // to half-res height map
    (*n)++;
}

// merge drops that touch (spatial hash on a coarse grid)
#define GRID 64
static int grid_head[GRID * GRID], grid_next[MAX_DROPS];

// Streams (heavy rain). A sliding drop lays nodes behind it, as wide as
// itself. The water drains down the stream, so each node thins with age:
// the top (oldest) part goes first and the thinning runs downward. Below a
// minimum the film breaks into a row of small resting beads. Drops that
// cross a stream take its water up instead of wiping it, are drawn toward
// it and follow it; growing that way they speed up or split (see break).
static int node_head[GRID * GRID], node_next[MAX_NODES], node_grid_ok;

static void lay_node(float x, float y, float w, float T) {
    if (S.nnodes < MAX_NODES) S.nodes[S.nnodes++] = (Node){ x, y, w, w, w / T };
}

static void update_nodes(float dt) {
    float P = S.px;
    int n = 0;
    for (int i = 0; i < S.nnodes; i++) {
        Node *k = &S.nodes[i];
        if (k->w0 < 0.0f) continue;                       // taken up by a drop
        k->w -= k->rate * dt;
        if (k->w < 0.35f * k->w0 || k->w < 1.2f * P) {
            if (frand() < 0.25f)                          // beads up: about one bead per four widths
                new_drop(k->x + (frand() - 0.5f) * k->w0 * 0.5f, k->y, MAX(1.2f * P, k->w0 * (0.2f + 0.25f * frand())));
            continue;
        }
        S.nodes[n++] = *k;
    }
    S.nnodes = n;
    float cw = S.W / (float)GRID, ch = S.H / (float)GRID;
    for (int i = 0; i < GRID * GRID; i++) node_head[i] = -1;
    for (int i = 0; i < n; i++) {
        int gx = CLAMP((int)(S.nodes[i].x / cw), 0, GRID - 1), gy = CLAMP((int)(S.nodes[i].y / ch), 0, GRID - 1);
        node_next[i] = node_head[gy * GRID + gx];
        node_head[gy * GRID + gx] = i;
    }
    node_grid_ok = 1;
    for (int i = 0; i < n; i++)
        add_inst(S.film, &S.nfilm, S.nodes[i].x, S.nodes[i].y, S.nodes[i].w, 0.6f, 0.0f);
}

// a sliding drop meets stream water ahead or beside it: takes it up, is
// pulled toward it; water a little further ahead draws it over
static void absorb_nodes(Drop *d) {
    if (!node_grid_ok) return;
    float cw = S.W / (float)GRID, ch = S.H / (float)GRID, pull = 0.0f;
    int gx = CLAMP((int)(d->x / cw), 0, GRID - 1), gy = CLAMP((int)(d->y / ch), 0, GRID - 1);
    for (int oy = -1; oy <= 1; oy++) for (int ox = -1; ox <= 1; ox++) {
        int cx = gx + ox, cy = gy + oy;
        if (cx < 0 || cy < 0 || cx >= GRID || cy >= GRID) continue;
        for (int j = node_head[cy * GRID + cx]; j >= 0; j = node_next[j]) {
            Node *k = &S.nodes[j];
            if (k->w0 < 0.0f || k->y < d->y - d->r * 0.5f) continue;   // gone, or behind it (its own stream)
            float dx = k->x - d->x, dy = k->y - d->y, reach = d->r + k->w * 0.5f;
            if (dx * dx + dy * dy < reach * reach) {
                d->r = sqrtf(d->r * d->r + 0.1f * k->w * k->w);
                d->x += dx * 0.25f;
                k->w0 = -1.0f;
            } else if (fabsf(dx) < 3.0f * d->r && dy < 4.0f * d->r)
                pull += dx / (fabsf(dx) + d->r);
        }
    }
    if (pull != 0.0f) d->drift = CLAMP(d->drift + CLAMP(pull, -1.0f, 1.0f) * 0.15f, -0.6f, 0.6f);
}

static void merge_pass(void) {
    float cw = S.W / (float)GRID, ch = S.H / (float)GRID;
    for (int i = 0; i < GRID * GRID; i++) grid_head[i] = -1;
    for (int i = 0; i < S.ndrops; i++) {
        Drop *d = &S.drops[i];
        if (!d->alive) continue;
        int gx = CLAMP((int)(d->x / cw), 0, GRID - 1), gy = CLAMP((int)(d->y / ch), 0, GRID - 1);
        grid_next[i] = grid_head[gy * GRID + gx];
        grid_head[gy * GRID + gx] = i;
    }
    for (int i = 0; i < S.ndrops; i++) {
        Drop *a = &S.drops[i];
        if (!a->alive) continue;
        int gx = CLAMP((int)(a->x / cw), 0, GRID - 1), gy = CLAMP((int)(a->y / ch), 0, GRID - 1);
        for (int oy = -1; oy <= 1; oy++) for (int ox = -1; ox <= 1; ox++) {
            int cx = gx + ox, cy = gy + oy;
            if (cx < 0 || cy < 0 || cx >= GRID || cy >= GRID) continue;
            for (int j = grid_head[cy * GRID + cx]; j >= 0; j = grid_next[j]) {
                if (j == i) continue;
                Drop *b = &S.drops[j];
                if (!b->alive || !a->alive) continue;
                float dx = a->x - b->x, dy = a->y - b->y;
                float lim = (a->r + b->r) * 0.62f;
                if (dx * dx + dy * dy > lim * lim) continue;
                Drop *big = a->r >= b->r ? a : b, *small = big == a ? b : a;
                float ab = big->r * big->r, as = small->r * small->r;
                big->x = (big->x * ab + small->x * as) / (ab + as);
                if (big->vy <= 0.0f) big->y = (big->y * ab + small->y * as) / (ab + as);
                big->r = sqrtf(ab + as * 0.9f);
                // it bulges towards where the swallowed drop was, then rounds off
                big->lobeA = atan2f(small->y - big->y, small->x - big->x);
                big->lobeK = MIN(1.0f, big->lobeK * 0.5f + as / ab * 2.0f);
                if (small->vy > big->vy) big->vy = small->vy;
                if (big->vy > 0.0f) big->vy += S.px * 6.0f;      // a heavier drop speeds up
                if (big->vy > 0.0f)                                // and is pulled toward what it swallowed
                    big->drift = CLAMP(big->drift + CLAMP((small->x - big->x) / MAX(big->r, 1.0f), -1.0f, 1.0f) * 0.35f, -0.6f, 0.6f);
                small->alive = 0;
            }
        }
    }
}

static float smoothstep_f(float a, float b, float x) {
    float t = CLAMP((x - a) / (b - a), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static void brake(Drop *d) {
    d->stick = 0.1f + frand() * frand() * 1.6f;   // how long it slows down
    d->bk = 1.5f + frand() * 8.0f;                // how hard
}

static void start_slide(Drop *d, float budget) {
    d->vy = S.px * 8.0f;
    d->layX = d->x; d->layY = d->y;
    d->r0 = d->r;
    d->budget = budget;
    d->stick = 0.0f;
    d->drift = CLAMP(d->drift + (frand() - 0.5f) * 0.3f, -0.6f, 0.6f);
}

// Roofs: rain spreads into a flat film that slowly runs to both ends and
// from there down the window's sides like water down a wall; below the
// window it falls freely (drawn in the overlay shader).
static void roof_water(float dt) {
    float P = S.px;
    for (int i = 0; i < S.nroofs; i++) {
        Roof *r = &S.roofs[i];
        if (r->gone) { r->water = 0.0f; continue; }
        float rest = (roof_x1(r) - roof_x0(r)) * P * 0.6f;   // a thin film just lies there
        r->water -= r->water * 0.04f * dt;                    // and dries off slowly
        float flow = MAX(r->water - rest, 0.0f) * 0.15f * dt;
        r->water -= flow;
        for (int e = 0; e < 2; e++) {
            // stream strength follows the flow; its front creeps downwards
            // 0..1 in normal rain; a storm floods the roof and it can double
            float amt = S.rain + 2.0f * S.rain * S.rain;
            float target = CLAMP(flow * 0.5f / MAX(dt, 1e-4f) / (40.0f * P * P), 0.0f, 1.0f) * (1.0f + CLAMP((amt - 3.0f) / 3.0f, 0.0f, 1.0f));
            r->wet[e] += (target - r->wet[e]) * MIN(1.0f, dt * (target > r->wet[e] ? 0.6f : 0.12f));
            if (r->wet[e] > 0.03f) r->front[e] = MIN(1.0f, r->front[e] + dt * P * (300.0f + 500.0f * r->wet[e]) / MAX(r->h, 1.0f));
            else if (r->wet[e] < 0.01f) r->front[e] = 0.0f;
        }
    }
}

static void simulate(float dt) {
    float P = S.px;
    float area = (S.W * (float)S.H) / (3840.0f * 2160.0f);
    S.naddD = S.nerase = S.nbig = S.nfilm = 0;

    // rain hits the glass. Drops evaporate (see below), so how wet the glass
    // gets follows the amount setting instead of always filling up.
    // The slider is steeper at the top: 50 % is a good rain, 100 % half a storm.
    float amt = S.rain + 2.0f * S.rain * S.rain;
    float nDrops = amt * 75.0f * area * dt;
    for (float k = frand(); k < nDrops; k += 1.0f) {
        float rr = frand(), x = frand() * S.W, y = frand() * S.H, r = P * (2.2f + 5.0f * rr * rr);
        Roof *rf = roof_covering(x, y);
        if (rf) {
            if (frand() < 0.35f) rf->water += r * r;  // the roof is thin: only some hit its top
            continue;
        }
        new_drop(x, y, r);
    }
    float nTiny = amt * 700.0f * area * dt;
    for (float k = frand(); k < nTiny; k += 1.0f) {
        float rr = frand(), x = frand() * S.W, y = frand() * S.H;
        if (roof_covering(x, y)) continue;
        add_inst(S.addD, &S.naddD, x, y, P * (1.2f + 2.0f * rr * rr), 0, 0);
    }

    roof_water(dt);
    float g = S.speed;
    float heavy = 7.5f * P * (1.0f - 0.3f * fabsf(S.windEff));   // wind tears drops loose sooner
    for (int i = 0; i < S.ndrops; i++) {
        Drop *d = &S.drops[i];
        if (!d->alive) continue;
        if (d->vy <= 0.0f) {
            // a roof that appears over resting drops keeps that area dry
            Roof *cov = roof_covering(d->x, d->y);
            if (cov && d->y > roof_top(cov) + ROOF_H) { d->alive = 0; continue; }
            // resting: evaporates. Whether it lets go is pure chance, but the
            // chance grows with its size (and with wind): a small drop may
            // hang for ages, a big one rarely waits long. No fixed threshold,
            // no fixed waiting time.
            d->r -= P * 0.045f * (0.5f + d->seed) * (1.0f + 3.0f * S.lightShown[2]) * dt;   // sunshine dries the pane
            float sz = smoothstep_f(3.5f * P, 12.0f * P, d->r);
            float go = sz * (0.15f + 1.0f * (1.0f - d->grip)) * (1.0f + fabsf(S.windEff));
            if (frand() < dt * go)
                start_slide(d, d->r < heavy && frand() < 0.6f ? d->r * (1.5f + 6.0f * frand()) : -1.0f);
            else if (d->r > 9.0f * P && frand() < dt * 0.02f) {
                // a big resting drop falls apart into two
                float r2 = d->r * (0.5f + 0.15f * frand());
                float side = frand() < 0.5f ? -1.0f : 1.0f;
                Drop *h = new_drop(d->x + side * d->r * 0.9f, d->y + d->r * 0.3f, r2);
                if (h && frand() < 0.6f) start_slide(h, r2 * (2.0f + 6.0f * frand()));
                d->r = sqrtf(MAX(d->r * d->r - r2 * r2, 0.0f));
                d->x -= side * d->r * 0.2f;
            }
            d->stretch *= 1.0f - MIN(1.0f, dt * d->relax);
        } else {
            // In heavy rain most sliding drops become streams: they draw a
            // water strand as wide as themselves and keep running until their
            // water is used up; they only stutter, never stop.
            int strand = d->r >= 3.5f * P && d->r0 >= 5.0f * P && fmodf(d->seed * 91.7f, 1.0f) < 0.55f * smoothstep_f(0.5f, 1.2f, S.rain);
            if (strand) { d->budget = -1.0f; if (d->stick > 0.15f) d->stick = 0.04f + 0.1f * frand(); }
            // Braking: the drop runs onto drier glass and slows down over a
            // random time at a random rate. Sometimes it only hesitates and
            // picks up again, sometimes it comes to rest.
            if (d->stick > 0.0f) {
                d->stick -= dt;
                d->vy *= expf(-d->bk * dt);
                if (strand) d->vy = MAX(d->vy, P * 10.0f);
                else if (d->vy < P * 4.0f) { d->vy = 0.0f; d->stick = 0.0f; }
            } else {
                d->vy += g * (d->r / P) * P * 9.0f * dt;
                d->vy = MIN(d->vy, P * (70.0f + 25.0f * d->r / P) * S.speed);    // big drops run faster, but don't race
                // small and sticky drops brake often, big ones hardly ever
                float stopRate = (0.08f + 0.9f * d->grip) * (1.0f - smoothstep_f(5.0f * P, 13.0f * P, d->r));
                if (frand() < dt * stopRate) brake(d);
            }
            if (d->vy > 0.0f) {
                float dy = d->vy * dt;
                float yOld = d->y;
                d->y += dy;
                for (int k = 0; k < S.nroofs; k++) {
                    Roof *rf = &S.roofs[k];
                    if (rf->gone || rf->appear < 0.3f) continue;
                    float top = roof_top(rf);
                    if (d->x >= roof_x0(rf) && d->x <= roof_x1(rf) && yOld + d->r * 0.6f <= top + 1.0f && d->y + d->r * 0.6f > top) {
                        rf->water += d->r * d->r;     // runs into the water film
                        d->alive = 0;
                        break;
                    }
                }
                if (!d->alive) continue;
                float xOld = d->x;
                d->x += (d->drift * 0.25f + S.windEff * 0.55f) * dy + (frand() - 0.5f) * P * 0.5f;
                // streams meander: they change course more often
                if (frand() < dt * (strand ? 4.0f : 1.5f)) d->drift = CLAMP(d->drift + (frand() - 0.5f) * (strand ? 0.8f : 0.5f), -0.6f, 0.6f);
                d->trail += dy;
                // wipe the whole way it moved this frame, not just where it is
                // now: fast drops would otherwise leave a row of circles
                float seg = hypotf(d->x - xOld, d->y - yOld);
                int ns = MIN(16, 1 + (int)(seg / (d->r * 0.3f)));
                for (int k = 1; k <= ns; k++) {
                    float f = (float)k / ns;
                    add_inst(S.erase, &S.nerase, xOld + (d->x - xOld) * f, yOld + (d->y - yOld) * f, d->r * 0.72f, 0, 0);
                }
                // a stream drop lays its stream (nodes) one radius behind itself
                if (strand) {
                    float ey = yOld - d->r * 0.9f, len = ey - d->layY;
                    if (len > 6.0f * d->r || len < -d->r) { d->layX = xOld; d->layY = ey; }   // jumped (merge): start anew
                    else if (len > 0.0f) {
                        float rs = d->r * 0.9f;                       // as wide as the drop
                        int nk = MIN(24, 1 + (int)(len / rs));
                        // drains in a few seconds; slower when rain keeps feeding it
                        float T = (2.5f + 4.0f * fmodf(d->seed * 17.3f, 1.0f)) * (1.0f + S.rain);
                        for (int k = 1; k <= nk; k++) {
                            float f = (float)k / nk;
                            lay_node(d->layX + (xOld - d->layX) * f, d->layY + len * f, rs * (0.75f + 0.4f * frand()), T);
                        }
                        d->layX = xOld; d->layY = ey;
                        d->r = sqrtf(MAX(d->r * d->r - 0.01f * d->r * len, 0.0f));
                    }
                }
                absorb_nodes(d);
                // leaves small drops behind and loses water doing so
                if (d->trail > d->r * (1.0f + frand() * 1.5f)) {
                    d->trail = 0.0f;
                    if (frand() < 0.8f) {
                        float tr = d->r * (0.12f + 0.25f * frand());
                        Drop *t = new_drop(d->x + (frand() - 0.5f) * d->r * 0.5f, d->y - d->r * 0.9f, tr);
                        if (t) t->vy = 0.0f;
                        d->r = sqrtf(MAX(d->r * d->r - tr * tr * 0.7f, 0.0f));
                    }
                }
                // big drops sometimes break apart; both halves go their own way
                // real sliding drops stay smallish: big ones tear apart quickly
                float brk = (d->r - 6.0f * P) / P * 0.25f + d->vy / (P * 400.0f) * 0.4f;
                if (d->r > 6.0f * P && (frand() < dt * brk || d->r > 10.0f * P)) {
                    float r2 = d->r * (0.45f + 0.15f * frand());
                    float side = frand() < 0.5f ? -1.0f : 1.0f;
                    Drop *h = new_drop(d->x + side * d->r * 0.8f, d->y - d->r * 0.4f, r2);
                    if (h) {
                        h->vy = frand() < 0.5f ? 0.0f : d->vy * 0.5f;   // may stop right there
                        h->drift = CLAMP(side * (0.2f + 0.4f * frand()), -0.6f, 0.6f);
                        d->drift = CLAMP(-side * 0.2f + d->drift * 0.5f, -0.6f, 0.6f);
                        d->r = sqrtf(MAX(d->r * d->r - r2 * r2, 0.0f));
                    }
                }
                if (d->budget >= 0.0f) {
                    d->budget -= dy;
                    if (d->budget < 0.0f) { d->budget = -1.0f; brake(d); d->stick = 2.0f; }   // short slide over: runs out
                }
                if (d->r < 3.5f * P && d->stick <= 0.0f) { brake(d); d->stick = 2.0f; }   // too little water left
            }
            float target = CLAMP(d->vy / (P * 260.0f), 0.0f, 0.85f);
            d->stretch += (target - d->stretch) * MIN(1.0f, dt * 6.0f);
            float dr = CLAMP(d->drift + S.windEff * 2.2f, -1.5f, 1.5f);
            d->bend += ((dr * 0.8f) - d->bend) * MIN(1.0f, dt * 4.0f);
        }
        if (d->r < 1.0f * P || d->y - d->r * 4.0f > S.H) d->alive = 0;
    }
    merge_pass();
    update_nodes(dt);

    // compact and build the height bumps. Several bumps per drop: they sum
    // up into one organic water body instead of a perfect circle/teardrop.
    int n = 0;
    float tt = (float)S.t;
    S.moving = 0;
    for (int i = 0; i < S.ndrops; i++) {
        if (!S.drops[i].alive) continue;
        S.drops[n] = S.drops[i];
        Drop *d = &S.drops[n++];
        float a = d->seed * 6.2832f;
        float s2 = fmodf(d->seed * 13.71f, 1.0f), s3 = fmodf(d->seed * 71.37f, 1.0f);
        d->lobeK *= 1.0f - MIN(1.0f, dt * (0.3f + 0.8f * s3));
        if (d->vy > 0.0f || d->stretch > 0.15f) {
            S.moving++;
            // sliding: rounded head, water dragging behind, wobbling while it moves
            float mv = MIN(1.0f, d->vy / (P * 40.0f));
            float wob = sinf(tt * (5.0f + 4.0f * d->seed) + a) * d->r * 0.12f * mv;
            float dr = CLAMP(d->drift + S.windEff * 2.2f, -1.5f, 1.5f);
            // head, then a chain of overlapping bumps that merge into one
            // tapering body. Length, taper, curve and wobble differ per drop.
            // the bigger it is, the less it is a ball and the more a flowing streak
            float fl = smoothstep_f(4.0f * P, 9.0f * P, d->r) * d->stretch;
            // Every drop its own build: head size and lean, how long the
            // tail is, how fast it thins out, whether it ends in a thread.
            // Bumps overlap closely so the tail is one body, never beads.
            float s4 = fmodf(d->seed * 37.13f, 1.0f), s5 = fmodf(d->seed * 5.91f, 1.0f);
            float hr = d->r * (0.82f + 0.3f * s4) * (1.0f - 0.3f * fl);
            add_inst(S.big, &S.nbig, d->x + d->bend * d->r * 0.15f * (s5 - 0.5f), d->y, hr,
                     d->stretch * (0.15f + 0.5f * s3), d->bend * (0.3f + 0.6f * s5));
            float len = d->r * (0.3f + 2.0f * s3 * s3 + 2.5f * fl) * (0.35f + d->stretch);
            float endR = 0.12f + 0.35f * s4 * s4;          // thread or stubby end
            float pw = 0.5f + 1.6f * s2;                    // thins early or late
            float side = (s5 - 0.5f) * 0.6f;                // tail drawn out to one side a little
            int nt = (int)CLAMP(len / (d->r * 0.3f * (0.4f + endR)), 2.0f, 12.0f);
            float sp = len / nt;
            for (int k = 1; k <= nt; k++) {
                float f = (float)k / nt;
                float rk = hr * (0.85f - (0.85f - endR) * powf(f, pw)) * (0.92f + 0.16f * fmodf(s2 * 7.7f + k * 0.29f, 1.0f));
                float ox = -(dr * 0.4f) * sp * k + (side + (s3 - 0.5f) * 0.5f * f) * sp * k * 0.5f + wob * f;
                add_inst(S.big, &S.nbig, d->x + ox, d->y - sp * k, rk, d->stretch * 0.25f, d->bend);
            }
        } else {
            add_inst(S.big, &S.nbig, d->x, d->y, d->r, d->stretch, d->bend);
            // resting drops are never quite round, and no two alike:
            // 0..2 bulges, each its own size and side, sagging a little
            if (d->r > 4.0f * P) {
                int nl = s2 < 0.25f ? 0 : s2 < 0.75f ? 1 : 2;
                for (int k = 0; k < nl; k++) {
                    float b = a + k * (2.0f + 2.5f * s3);
                    float dist = d->r * (0.22f + 0.22f * fmodf(s3 * 3.1f + k * 0.37f, 1.0f));
                    add_inst(S.big, &S.nbig, d->x + cosf(b) * dist, d->y + sinf(b) * dist * 0.7f + d->r * 0.08f,
                             d->r * (0.4f + 0.35f * fmodf(s2 * 5.3f + k * 0.61f, 1.0f)), 0.0f, 0.0f);
                }
            }
        }
        if (d->lobeK > 0.05f && d->r > 3.0f * P)
            add_inst(S.big, &S.nbig, d->x + cosf(d->lobeA) * d->r * 0.55f * d->lobeK, d->y + sinf(d->lobeA) * d->r * 0.55f * d->lobeK,
                     d->r * (0.35f + 0.3f * d->lobeK), 0.0f, 0.0f);
    }
    S.ndrops = n;
}

// ------------------------------------------------------------- wallpaper --
static void load_wallpaper(View *v) {
    v->wallDirty = FALSE;
    if (!S.wallPath) return;
    GError *err = NULL;
    GdkPixbuf *pb = gdk_pixbuf_new_from_file(S.wallPath, &err);
    if (!pb) { g_printerr("wallpaper: %s\n", err ? err->message : "?"); g_clear_error(&err); return; }
    // big wallpapers: cap at 4096 so the mip chain stays cheap
    int w = gdk_pixbuf_get_width(pb), h = gdk_pixbuf_get_height(pb);
    if (w > 4096) {
        GdkPixbuf *sc = gdk_pixbuf_scale_simple(pb, 4096, (int)(4096.0 * h / w), GDK_INTERP_BILINEAR);
        g_object_unref(pb); pb = sc; w = gdk_pixbuf_get_width(pb); h = gdk_pixbuf_get_height(pb);
    }
    if (!gdk_pixbuf_get_has_alpha(pb)) {
        GdkPixbuf *a = gdk_pixbuf_add_alpha(pb, FALSE, 0, 0, 0);
        g_object_unref(pb); pb = a;
    }
    if (!v->texWall) glGenTextures(1, &v->texWall);
    glBindTexture(GL_TEXTURE_2D, v->texWall);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, gdk_pixbuf_get_rowstride(pb) / 4);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, gdk_pixbuf_get_pixels(pb));
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    v->wallW = w; v->wallH = h;
    g_object_unref(pb);
}

static void read_wall_setting(void) {
    char *uri = g_settings_get_string(S.bgSettings, "picture-uri");
    g_free(S.wallPath);
    S.wallPath = g_filename_from_uri(uri, NULL, NULL);
    g_free(uri);
    for (int i = 0; i < S.nviews; i++) S.views[i].wallDirty = TRUE;
}

static void on_wall_changed(GSettings *s, char *key, gpointer d) {
    read_wall_setting();
    for (int i = 0; i < S.nviews; i++)
        if (S.views[i].area) gtk_gl_area_queue_render(GTK_GL_AREA(S.views[i].area));
}

// ------------------------------------------------------------- rendering --
static void draw_insts(View *v, Inst *arr, int n) {
    if (n <= 0) return;
    glBindVertexArray(v->instVao);
    glBindBuffer(GL_ARRAY_BUFFER, v->instVbo);
    glBufferData(GL_ARRAY_BUFFER, n * sizeof(Inst), arr, GL_STREAM_DRAW);
    glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, n);
}

static void fullquad(View *v) {
    glBindVertexArray(v->quadVao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static gboolean on_render(GtkGLArea *area, GdkGLContext *ctx, gpointer data) {
    View *v = data;
    if (!v->ready) return TRUE;
    gint64 now = g_get_monotonic_time();
    gboolean fresh = v->simSeen != S.simFrame;   // apply each simulation step once
    v->simSeen = S.simFrame;

    glDisable(GL_DEPTH_TEST);
    glViewport(0, 0, S.hw, S.hh);
    glUseProgram(v->progBump);
    glUniform2f(glGetUniformLocation(v->progBump, "hres"), S.hw, S.hh);

    if (!v->overlay) {
        if (v->wallDirty) load_wallpaper(v);
        // persistent layer: evaporate a little, add new droplets, wipe paths
        glBindFramebuffer(GL_FRAMEBUFFER, v->fboD);
        glEnable(GL_BLEND);
        if (now - v->evapUs > 500000) {
            v->evapUs = now;
            glUseProgram(v->progScale);
            glUniform4f(glGetUniformLocation(v->progScale, "k"), powf(0.988f, 1.0f + 3.0f * S.lightShown[2]), 1.0f, 1.0f, 0.94f);
            glBlendEquation(GL_FUNC_ADD);
            glBlendFunc(GL_ZERO, GL_SRC_COLOR);
            fullquad(v);
        }
        if (fresh) {
            glUseProgram(v->progBump);
            glUniform1f(glGetUniformLocation(v->progBump, "amp"), 1.0f);
            glUniform1f(glGetUniformLocation(v->progBump, "film"), 0.0f);
            glUniform1f(glGetUniformLocation(v->progBump, "mode"), 0.0f);
            glBlendEquation(GL_FUNC_ADD);
            glBlendFunc(GL_ONE, GL_ONE);
            draw_insts(v, S.addD, S.naddD);
            glUniform1f(glGetUniformLocation(v->progBump, "mode"), 1.0f);
            glBlendEquationSeparate(GL_MIN, GL_MAX);
            draw_insts(v, S.erase, S.nerase);
        }
    }

    // height map = (persistent layer) + all drops
    glBindFramebuffer(GL_FRAMEBUFFER, v->fboH);
    glDisable(GL_BLEND);
    if (!v->overlay) {
        glUseProgram(v->progCopy);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, v->texD);
        glUniform1i(glGetUniformLocation(v->progCopy, "src"), 0);
        fullquad(v);
    } else {
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_ONE, GL_ONE);
    glUseProgram(v->progBump);
    glUniform1f(glGetUniformLocation(v->progBump, "mode"), 0.0f);
    glUniform1f(glGetUniformLocation(v->progBump, "amp"), 1.0f);
    glUniform1f(glGetUniformLocation(v->progBump, "film"), 0.0f);
    draw_insts(v, S.big, S.nbig);
    // a stream is a thin film, not a row of drops: low and wide, so it
    // doesn't bulge like jelly
    glUniform1f(glGetUniformLocation(v->progBump, "amp"), 0.35f);
    glUniform1f(glGetUniformLocation(v->progBump, "film"), 1.0f);
    draw_insts(v, S.film, S.nfilm);
    glDisable(GL_BLEND);

    // storm clouds into their small texture
    if (!v->overlay && S.cLead > -0.5f * S.H) {
        glBindFramebuffer(GL_FRAMEBUFFER, v->fboC);
        glViewport(0, 0, MAX(S.W / 4, 1), MAX(S.H / 8, 1));
        GLuint pc = v->progCloud;
        glUseProgram(pc);
        glUniform2f(glGetUniformLocation(pc, "res"), S.W, S.H);
        glUniform2f(glGetUniformLocation(pc, "csize"), MAX(S.W / 4, 1), MAX(S.H / 8, 1));
        glUniform4f(glGetUniformLocation(pc, "cl"), S.cLead, S.cTrail, (float)S.cdir, S.cDrift);
        glUniform4fv(glGetUniformLocation(pc, "bolt"), 1, S.bolt);
        glUniform1f(glGetUniformLocation(pc, "cover"), S.cover);
        glUniform1f(glGetUniformLocation(pc, "t"), (float)fmod(S.t, 10000.0));
        fullquad(v);
    }

    // final pass to the window
    gtk_gl_area_attach_buffers(area);
    glViewport(0, 0, S.W, S.H);
    GLuint p = v->progFinal;
    glUseProgram(p);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, v->texH);
    glUniform1i(glGetUniformLocation(p, "texH"), 0);
    glUniform2f(glGetUniformLocation(p, "res"), S.W, S.H);
    glUniform1f(glGetUniformLocation(p, "px"), S.px);
    glUniform1f(glGetUniformLocation(p, "flash"), S.flashShown);
    if (!v->overlay) {
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, v->texWall);
        glUniform1i(glGetUniformLocation(p, "wall"), 1);
        glUniform2f(glGetUniformLocation(p, "wsize"), MAX(v->wallW, 1), MAX(v->wallH, 1));
        glUniform4fv(glGetUniformLocation(p, "mon"), 4, S.mon);
        glUniform1i(glGetUniformLocation(p, "nmon"), S.nmon);
        glUniform1f(glGetUniformLocation(p, "fog"), S.fogShown);
        glUniform1f(glGetUniformLocation(p, "t"), (float)fmod(S.t, 10000.0));
        glUniform1f(glGetUniformLocation(p, "rain"), S.rain + 2.0f * S.rain * S.rain);
        glUniform1f(glGetUniformLocation(p, "slant"), -S.windEff * 0.6f);
        glUniform4f(glGetUniformLocation(p, "cl"), S.cLead, S.cTrail, (float)S.cdir, S.cDrift);
        glUniform1f(glGetUniformLocation(p, "cover"), S.cover);
        glUniform4fv(glGetUniformLocation(p, "bolt"), 1, S.bolt);
        glUniform1f(glGetUniformLocation(p, "boltVis"), S.boltVis);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, v->texC);
        glUniform1i(glGetUniformLocation(p, "cloudTex"), 2);
        glUniform4fv(glGetUniformLocation(p, "light"), 1, S.lightShown);
        glUniform1i(glGetUniformLocation(p, "ambN"), S.ambN);
        glUniform4fv(glGetUniformLocation(p, "ambR"), 2, S.ambR);
        glUniform3fv(glGetUniformLocation(p, "ambC"), 64, S.ambC);
        glUniform3fv(glGetUniformLocation(p, "ambA"), 2, S.ambA);
        glUniform1fv(glGetUniformLocation(p, "ambL"), 2, S.ambL);
    } else {
        float rr[MAX_ROOFS * 4], ra[MAX_ROOFS];
        int n = 0;
        for (int i = 0; i < S.nroofs && n < MAX_ROOFS; i++, n++) {
            Roof *r = &S.roofs[i];
            rr[n * 4] = r->x; rr[n * 4 + 1] = r->y; rr[n * 4 + 2] = r->w; rr[n * 4 + 3] = r->h;
            float a = CLAMP(r->appear, 0.0f, 1.0f);
            ra[n] = 1.0f - (1.0f - a) * (1.0f - a) * (1.0f - a);   // ease out
        }
        glUniform4fv(glGetUniformLocation(p, "roofs"), MAX(n, 1), rr);
        glUniform1fv(glGetUniformLocation(p, "roofA"), MAX(n, 1), ra);
        glUniform1i(glGetUniformLocation(p, "nroofs"), n);
        float rx[MAX_ROOFS * 4] = { 0 };
        for (int i = 0; i < n; i++) {
            Roof *r = &S.roofs[i];
            rx[i * 4] = roof_film(r);
            rx[i * 4 + 1] = r->wet[0];
            rx[i * 4 + 2] = r->wet[1];
        }
        glUniform4fv(glGetUniformLocation(p, "roofX"), MAX(n, 1), rx);
        float rf2[MAX_ROOFS * 2] = { 0 };
        for (int i = 0; i < n; i++) { rf2[i * 2] = S.roofs[i].front[0]; rf2[i * 2 + 1] = S.roofs[i].front[1]; }
        glUniform2fv(glGetUniformLocation(p, "roofF"), MAX(n, 1), rf2);
        float rz[MAX_ROOFS] = { 0 };
        for (int i = 0; i < n; i++) rz[i] = (float)S.roofs[i].z;
        glUniform1fv(glGetUniformLocation(p, "roofZ"), MAX(n, 1), rz);
        glUniform1f(glGetUniformLocation(p, "t"), (float)fmod(S.t, 10000.0));
        glUniform1f(glGetUniformLocation(p, "wind"), S.windEff);
        glUniform4fv(glGetUniformLocation(p, "wins"), MAX(S.nwins, 1), S.wins);
        glUniform1i(glGetUniformLocation(p, "nwins"), S.nwins);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    fullquad(v);
    glActiveTexture(GL_TEXTURE0);
    return TRUE;
}

static void on_realize(GtkGLArea *area, gpointer data) {
    View *v = data;
    gtk_gl_area_make_current(area);
    if (gtk_gl_area_get_error(area)) { g_printerr("rainglass: no GL context\n"); exit(1); }

    static const float quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
    glGenVertexArrays(1, &v->quadVao);
    glBindVertexArray(v->quadVao);
    glGenBuffers(1, &v->quadVbo);
    glBindBuffer(GL_ARRAY_BUFFER, v->quadVbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof quad, quad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);

    glGenVertexArrays(1, &v->instVao);
    glBindVertexArray(v->instVao);
    glBindBuffer(GL_ARRAY_BUFFER, v->quadVbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glGenBuffers(1, &v->instVbo);
    glBindBuffer(GL_ARRAY_BUFFER, v->instVbo);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(Inst), 0);
    glVertexAttribDivisor(1, 1);
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 1, GL_FLOAT, GL_FALSE, sizeof(Inst), (void *)(4 * sizeof(float)));
    glVertexAttribDivisor(2, 1);

    v->progBump = program(VS_BUMP, FS_BUMP);
    v->progCopy = program(VS_QUAD, FS_COPY);
    v->progScale = program(VS_QUAD, FS_SCALE);
    v->progFinal = program(VS_QUAD, v->overlay ? FS_OVER : FS_FINAL);

    make_target(&v->texH, &v->fboH, S.hw, S.hh);
    if (!v->overlay) {
        make_target(&v->texD, &v->fboD, S.hw, S.hh);
        make_target(&v->texC, &v->fboC, MAX(S.W / 4, 1), MAX(S.H / 8, 1));
        v->progCloud = program(VS_QUAD, FS_CLOUD);
        load_wallpaper(v);
    }
    v->ready = TRUE;
}

// ----------------------------------------------------------------- control --
// Roofs only while it rains: they come out with the rain and fold away a
// minute after it stopped, once their water has run off.
static void update_roofs(float dt) {
    S.dryT = S.rain > 0.005f ? 0.0f : S.dryT + dt;
    int n = 0;
    for (int i = 0; i < S.nroofs; i++) {
        Roof *r = &S.roofs[i];
        int show = !r->gone && (S.dryT < 60.0f || roof_film(r) > 0.05f || r->wet[0] > 0.02f || r->wet[1] > 0.02f);
        r->appear = CLAMP(r->appear + (show ? 2.5f : -4.0f) * dt, 0.0f, 1.0f);
        if (r->gone && r->appear <= 0.0f) continue;
        S.roofs[n++] = *r;
    }
    S.nroofs = n;
}

// Storm clouds come in with the wind: the front crosses the screen in about
// 2.5 minutes, then they keep drifting slowly; when the storm ends the back
// edge moves through the same way.
static void restart_timer(void);

static void update_clouds(float dt) {
    float off = -0.6f * S.H, far = S.W + 0.6f * S.H;
    float fast = (far - off) / 150.0f;
    float slow = S.px * (6.0f + 14.0f * fabsf(S.windEff));
    if (S.storm && S.cTrail > -1e5f) {          // storm back while they were leaving: they return
        S.cTrail -= fast * dt; S.cDrift += slow * dt;
        if (S.cTrail <= off) S.cTrail = -1e6f;
    } else if (S.storm && S.cLead < far) {
        if (S.cLead <= off) { S.cLead = off; S.cTrail = -1e6f; }
        S.cLead += fast * dt; S.cDrift += fast * dt;
    } else if (!S.storm && S.cLead > off) {
        if (S.cTrail < off) S.cTrail = off;
        S.cTrail += fast * dt; S.cDrift += fast * dt;
        if (S.cTrail >= far) S.cLead = S.cTrail = off - 1.0f;
    } else if (S.cLead > off) S.cDrift += slow * dt;
    if (S.cDrift > 1e5f) S.cDrift -= 1e5f;
    float l = MIN(S.cLead, (float)S.W), tr = MAX(S.cTrail, 0.0f);
    S.cover = S.cLead > off ? CLAMP((l - tr) / S.W, 0.0f, 1.0f) : 0.0f;
    S.bolt[2] += dt;
}

// ------------------------------------------------------------- ambilight --
// Windows showing video light up the wall around them like an Ambilight TV.
// Every big window is grabbed from the screen as a tiny thumbnail
// (XRender scales it down in the X server). Cells that keep changing are
// the video; their bounding box is the picture, and the colours along its
// edges light the wallpaper around the window. Paused video glows on for
// a while, then fades.
#define TW 48
#define TH 27
typedef struct {
    float x, y, w, h;
    unsigned char prev[TW * TH * 3];
    float motion[TW * TH];
    int have;
    float live, shown;                  // video detected 0..1, displayed glow
    float bx0, by0, bx1, by1;           // the picture inside the window, in cells
    float col[32][3], avg[3];           // top, bottom, left, right x 8 colours
} Ambi;
static Ambi amb[MAX_WINS], ambTmp[MAX_WINS];
static Display *xd;
static Picture smallPic;
static Pixmap smallPix;
static double ambLast;

// The window's own content (not the screen: our drops run over it there),
// scaled down by the X server to TW x TH.
static int ambi_grab(unsigned long win, int w, int h, unsigned char *rgb) {
    if (!xd) {
        GdkDisplay *gd = gdk_display_get_default();
        if (!GDK_IS_X11_DISPLAY(gd)) return 0;
        xd = gdk_x11_display_get_xdisplay(gd);
        int scr = DefaultScreen(xd);
        Window root = RootWindow(xd, scr);
        XRenderPictFormat *fmt = XRenderFindVisualFormat(xd, DefaultVisual(xd, scr));
        smallPix = XCreatePixmap(xd, root, TW, TH, DefaultDepth(xd, scr));
        smallPic = XRenderCreatePicture(xd, smallPix, fmt, 0, NULL);
    }
    XWindowAttributes wa;
    if (!win || !XGetWindowAttributes(xd, win, &wa) || wa.map_state != IsViewable) return 0;
    XRenderPictFormat *wf = XRenderFindVisualFormat(xd, wa.visual);
    if (!wf) return 0;
    XRenderPictureAttributes pa;
    pa.subwindow_mode = IncludeInferiors;
    Picture src = XRenderCreatePicture(xd, win, wf, CPSubwindowMode, &pa);
    XRenderSetPictureFilter(xd, src, FilterBilinear, NULL, 0);
    XTransform t = {{{ XDoubleToFixed((double)w / TW), 0, 0 },
                     { 0, XDoubleToFixed((double)h / TH), 0 },
                     { 0, 0, XDoubleToFixed(1.0) }}};
    XRenderSetPictureTransform(xd, src, &t);
    XRenderComposite(xd, PictOpSrc, src, None, smallPic, 0, 0, 0, 0, 0, 0, TW, TH);
    XRenderFreePicture(xd, src);
    XImage *im = XGetImage(xd, smallPix, 0, 0, TW, TH, AllPlanes, ZPixmap);
    if (!im) return 0;
    for (int j = 0; j < TH; j++) for (int i = 0; i < TW; i++) {
        unsigned long px = XGetPixel(im, i, j);
        unsigned char *o = rgb + (j * TW + i) * 3;
        o[0] = (px >> 16) & 255; o[1] = (px >> 8) & 255; o[2] = px & 255;
    }
    XDestroyImage(im);
    return 1;
}

// average colour of cells [x0,x1) x [y0,y1)
static void ambi_avg(const unsigned char *rgb, int x0, int x1, int y0, int y1, float *out) {
    float s[3] = { 0, 0, 0 }; int n = 0;
    for (int j = MAX(y0, 0); j < MIN(y1, TH); j++) for (int i = MAX(x0, 0); i < MIN(x1, TW); i++, n++)
        for (int c = 0; c < 3; c++) s[c] += rgb[(j * TW + i) * 3 + c];
    for (int c = 0; c < 3; c++) out[c] = n ? s[c] / n / 255.0f : 0.0f;
}

static void update_ambi(float dt) {
    // video detection runs ~6x/s (its thresholds are tuned to that); the
    // colours of a glowing window are grabbed every frame so the light keeps
    // up with the picture
    int detect = S.ambiOn && S.t - ambLast > 0.16;
    if (detect) ambLast = S.t;
    float follow = 1.0f - expf(-dt / 0.1f);
    for (int i = 0; i < S.nwins; i++) {
        Ambi *a = &amb[i];
        float *wr = &S.wins[i * 4];
        unsigned char cur[TW * TH * 3];
        if (!S.ambiOn) a->live = 0.0f;
        else if ((detect || a->live > 0.0f) && wr[2] >= 320.0f && wr[3] >= 200.0f) {
            GdkDisplay *gd = gdk_display_get_default();
            gdk_x11_display_error_trap_push(gd);
            int ok = ambi_grab(S.xid[i], S.xw[i], S.xh[i], cur);
            if (gdk_x11_display_error_trap_pop(gd)) ok = 0;
            if (ok && detect) {
                int cnt = 0, x0 = TW, y0 = TH, x1 = -1, y1 = -1;
                for (int c = 0; c < TW * TH; c++) {
                    int d = abs(cur[c * 3] - a->prev[c * 3]) + abs(cur[c * 3 + 1] - a->prev[c * 3 + 1]) + abs(cur[c * 3 + 2] - a->prev[c * 3 + 2]);
                    a->motion[c] = a->motion[c] * 0.85f + (a->have && d > 30 ? 0.15f : 0.0f);
                    if (a->motion[c] > 0.45f) {        // keeps changing (~1 s): not a single scroll
                        cnt++;
                        x0 = MIN(x0, c % TW); x1 = MAX(x1, c % TW); y0 = MIN(y0, c / TW); y1 = MAX(y1, c / TW);
                    }
                }
                memcpy(a->prev, cur, sizeof cur);
                a->have = 1;
                int video = cnt > TW * TH * 0.06f && (x1 - x0 + 1) * (y1 - y0 + 1) > TW * TH * 0.1f;
                if (video) {
                    float k = a->live > 0.0f ? 0.3f : 1.0f;
                    a->bx0 += (x0 - a->bx0) * k; a->bx1 += (x1 + 1 - a->bx1) * k;
                    a->by0 += (y0 - a->by0) * k; a->by1 += (y1 + 1 - a->by1) * k;
                }
                a->live = video ? MIN(1.0f, a->live + 0.16f / 3.0f) : MAX(0.0f, a->live - 0.16f / 20.0f);
            }
            if (ok && a->live > 0.0f) {
                int X0 = (int)(a->bx0 + 0.5f), X1 = (int)(a->bx1 + 0.5f), Y0 = (int)(a->by0 + 0.5f), Y1 = (int)(a->by1 + 0.5f);
                float nc[3];
                for (int k = 0; k < 8; k++) {
                    int cx0 = X0 + (X1 - X0) * k / 8, cx1 = MAX(cx0 + 1, X0 + (X1 - X0) * (k + 1) / 8);
                    int cy0 = Y0 + (Y1 - Y0) * k / 8, cy1 = MAX(cy0 + 1, Y0 + (Y1 - Y0) * (k + 1) / 8);
                    float *dst[4] = { a->col[k], a->col[8 + k], a->col[16 + k], a->col[24 + k] };
                    int box[4][4] = { { cx0, cx1, Y0, Y0 + 2 }, { cx0, cx1, Y1 - 2, Y1 }, { X0, X0 + 2, cy0, cy1 }, { X1 - 2, X1, cy0, cy1 } };
                    for (int sd = 0; sd < 4; sd++) {
                        ambi_avg(cur, box[sd][0], box[sd][1], box[sd][2], box[sd][3], nc);
                        for (int c = 0; c < 3; c++) dst[sd][c] += (nc[c] - dst[sd][c]) * follow;
                    }
                }
                ambi_avg(cur, X0, X1, Y0, Y1, nc);
                for (int c = 0; c < 3; c++) a->avg[c] += (nc[c] - a->avg[c]) * follow;
            }
        }
        a->shown += (a->live - a->shown) * MIN(1.0f, dt * 2.0f);
    }
    // the two brightest go to the shader
    S.ambN = 0;
    int first = -1;
    for (int pick = 0; pick < 2; pick++) {
        int best = -1;
        for (int i = 0; i < S.nwins; i++)
            if (i != first && amb[i].shown > 0.01f && (best < 0 || amb[i].shown > amb[best].shown))
                best = i;
        if (best < 0) break;
        first = best;
        int n = S.ambN++;
        Ambi *a = &amb[best];
        memcpy(&S.ambR[n * 4], &S.wins[best * 4], 4 * sizeof(float));
        memcpy(&S.ambC[n * 96], a->col, sizeof a->col);
        memcpy(&S.ambA[n * 3], a->avg, sizeof a->avg);
        S.ambL[n] = a->shown;
    }
}

// a fingerprint of everything the overlay shows: same value = same picture
static unsigned fnv(unsigned h, const void *p, size_t n) {
    const unsigned char *b = p;
    while (n--) h = (h ^ *b++) * 16777619u;
    return h;
}
static unsigned overlay_sig(void) {
    unsigned h = 2166136261u;
    h = fnv(h, S.big, S.nbig * sizeof(Inst));
    h = fnv(h, S.film, S.nfilm * sizeof(Inst));
    h = fnv(h, &S.flashShown, sizeof S.flashShown);
    h = fnv(h, S.wins, S.nwins * 4 * sizeof(float));
    for (int i = 0; i < S.nroofs; i++) {
        Roof *r = &S.roofs[i];
        h = fnv(h, r, sizeof *r);
        if (r->wet[0] > 0.01f || r->wet[1] > 0.01f || roof_film(r) > 0.02f)
            h = fnv(h, &S.t, sizeof S.t);      // water running off it: moves every frame
    }
    return h;
}

static gboolean tick(gpointer d) {
    gint64 now = g_get_monotonic_time();
    float dt = S.lastUs ? (now - S.lastUs) / 1e6f : 0.016f;
    S.lastUs = now;
    if (dt > 0.1f) dt = 0.1f;
    if (S.paused && S.flashT <= 0.0f) return G_SOURCE_CONTINUE;
    if (!S.paused) {
        S.t += dt;
        // gusts: wind swells and drops back, a little different every time
        float tt = (float)S.t;
        float g = 0.5f * sinf(tt * 0.37f) + 0.3f * sinf(tt * 1.13f + 1.0f) + 0.2f * sinf(tt * 2.9f + 2.0f);
        S.windEff = S.wind * (1.0f + S.gust * 0.7f * g);
        update_roofs(dt);
        update_clouds(dt);
        update_ambi(dt);
        S.fogShown += (S.fog - S.fogShown) * MIN(1.0f, dt * 1.2f);
        for (int i = 0; i < 4; i++) S.lightShown[i] += (S.light[i] - S.lightShown[i]) * MIN(1.0f, dt * 0.25f);
        simulate(dt);
        S.simFrame++;
    }
    if (S.flashT > 0.0f) {
        S.flashT -= dt;
        // re-strokes: a bolt in view makes the whole screen flicker, an
        // unseen one (peak below 0.1) only pulses faintly
        S.flash = S.flashT <= 0.0f ? 0.0f : S.flash * 0.8f + (fmodf(S.flashT, 0.22f) > 0.15f ? (S.flashPeak >= 0.1f ? 0.2f : 0.5f * S.flashPeak) : 0.0f);
    }
    // the whole screen jumping to bright in one frame shows the compositor's
    // tear line on the monitors it doesn't sync to: ease in over ~2 frames
    S.flashShown += (S.flash - S.flashShown) * (S.flash > S.flashShown ? 0.6f : 0.8f);
    if (S.flashShown < 0.002f) S.flashShown = 0.0f;
    // Power: the overlay over all windows makes the compositor redraw every
    // window below it, so above 20 fps it is drawn every second frame only.
    // When nothing moves (no rain, nothing sliding, no clouds, flashes, fades,
    // flowing roofs) the whole thing idles at 4 fps.
    int busy = S.rain > 0.004f || S.moving > 0 || S.cLead > -0.6f * S.H || S.bolt[2] < 1.5f || S.flashT > 0.0f || S.flashShown > 0.0f || S.nnodes > 0 || S.ambN > 0
        || fabsf(S.fog - S.fogShown) > 0.003f;
    for (int i = 0; i < 4; i++) busy |= fabsf(S.light[i] - S.lightShown[i]) > 0.003f;
    for (int i = 0; i < S.nroofs; i++) {
        Roof *r = &S.roofs[i];
        busy |= r->gone || (r->appear > 0.0f && r->appear < 1.0f) || r->wet[0] > 0.01f || r->wet[1] > 0.01f || roof_film(r) > 0.02f;
    }
    S.idleT = busy ? 0.0f : S.idleT + dt;
    int want = S.idleT > 2.0f ? 4 : S.fps;
    if (S.ambN > 0) want = MAX(want, 40);   // glowing video: the wall at 40 fps (the overlay stays at 20)
    if (want != S.curFps) { S.curFps = want; restart_timer(); }
    S.frameNo++;
    // The overlay is what makes the desktop stutter: every redraw of it makes
    // Cinnamon recomposite all windows under it, on the same thread that
    // handles clicks. So it is only redrawn when something on it changed
    // (above 20 fps every second frame, as before).
    int ovDiv = S.curFps > 20 ? 2 : 1;
    unsigned ovSig = overlay_sig();
    int ovDraw = S.frameNo % ovDiv == 0 && ovSig != S.ovSig;
    if (ovDraw) S.ovSig = ovSig;
    for (int i = 0; i < S.nviews; i++)
        if (!(S.skipViews & (S.views[i].overlay ? 1 : 2)) && (!S.views[i].overlay || ovDraw))
            gtk_gl_area_queue_render(GTK_GL_AREA(S.views[i].area));
    return G_SOURCE_CONTINUE;
}

static void restart_timer(void) {
    if (S.timer) g_source_remove(S.timer);
    S.timer = g_timeout_add(1000 / CLAMP(S.curFps ? S.curFps : S.fps, 2, 60), tick, NULL);
}

// something to show: back to the full frame rate right away
static void wake(void) {
    S.idleT = 0.0f;
    if (S.curFps != S.fps) { S.curFps = S.fps; restart_timer(); }
}

static void parse_wins(char **tok) {
    float old[MAX_WINS * 4]; int oldn = S.nwins;
    memcpy(old, S.wins, sizeof old);
    int n = MIN(atoi(tok[1] ? tok[1] : "0"), MAX_WINS);
    int k = 2;
    S.nwins = 0;
    for (int i = 0; i < n; i++, k += 4) {
        if (!tok[k] || !tok[k + 1] || !tok[k + 2] || !tok[k + 3]) break;
        for (int j = 0; j < 4; j++) S.wins[i * 4 + j] = (float)g_ascii_strtod(tok[k + j], NULL);
        S.nwins++;
    }
    // ambilight state follows its window (moved or resized a little)
    int used[MAX_WINS] = { 0 };
    for (int i = 0; i < S.nwins; i++) {
        float *w = &S.wins[i * 4];
        int best = -1; float bs = 1e9f;
        for (int j = 0; j < oldn; j++) {
            float *o = &old[j * 4];
            float dp = fabsf(w[0] - o[0]) + fabsf(w[1] - o[1]), ds = fabsf(w[2] - o[2]) + fabsf(w[3] - o[3]);
            if (!used[j] && (ds < 8.0f || dp + ds < 60.0f) && dp + 4.0f * ds < bs) { bs = dp + 4.0f * ds; best = j; }
        }
        if (best >= 0) { used[best] = 1; ambTmp[i] = amb[best]; if (bs > 0.0f) ambTmp[i].have = 0; }
        else memset(&ambTmp[i], 0, sizeof ambTmp[i]);
    }
    memcpy(amb, ambTmp, sizeof amb);
    if (oldn != S.nwins || memcmp(old, S.wins, sizeof old)) wake();   // a window moved: the overlay follows
}

static void parse_roofs(char **tok) {
    int n = MIN(atoi(tok[1] ? tok[1] : "0"), MAX_ROOFS);
    for (int i = 0; i < S.nroofs; i++) S.roofs[i].gone = 1;   // whatever isn't listed retracts
    int k = 2;
    for (int i = 0; i < n; i++, k += 6) {
        if (!tok[k] || !tok[k + 1] || !tok[k + 2] || !tok[k + 3] || !tok[k + 4] || !tok[k + 5]) break;
        int id = atoi(tok[k]);
        Roof *r = NULL;
        for (int j = 0; j < S.nroofs; j++) if (S.roofs[j].id == id) r = &S.roofs[j];
        if (!r) {
            if (S.nroofs >= MAX_ROOFS) continue;
            r = &S.roofs[S.nroofs++];
            memset(r, 0, sizeof *r);
            r->id = id;
            wake();
        }
        r->gone = 0;
        r->x = (float)g_ascii_strtod(tok[k + 1], NULL);
        r->y = (float)g_ascii_strtod(tok[k + 2], NULL);
        r->w = (float)g_ascii_strtod(tok[k + 3], NULL);
        r->h = (float)g_ascii_strtod(tok[k + 4], NULL);
        r->z = atoi(tok[k + 5]);
    }
}

static gboolean on_stdin(GIOChannel *ch, GIOCondition cond, gpointer d) {
    char *line = NULL; gsize len;
    GIOStatus st = g_io_channel_read_line(ch, &line, &len, NULL, NULL);
    if (st == G_IO_STATUS_EOF || st == G_IO_STATUS_ERROR || (!line && (cond & (G_IO_HUP | G_IO_ERR)))) {
        g_free(line);
        gtk_main_quit();
        return G_SOURCE_REMOVE;
    }
    if (!line) return G_SOURCE_CONTINUE;
    g_strstrip(line);
    char **tok = g_strsplit(line, " ", -1);
    if (tok[0] && !strcmp(tok[0], "CFG") && g_strv_length(tok) >= 6) {
        S.rain = CLAMP((float)g_ascii_strtod(tok[1], NULL), 0.0f, 2.0f);
        S.speed = MAX((float)g_ascii_strtod(tok[2], NULL), 0.05f);
        S.fog = CLAMP((float)g_ascii_strtod(tok[3], NULL), 0.0f, 1.0f);
        if (S.fogShown < 0.0f) S.fogShown = S.fog;
        int f = atoi(tok[4]);
        S.px = MAX((float)g_ascii_strtod(tok[5], NULL), 1.0f);
        if (tok[6]) S.wind = CLAMP((float)g_ascii_strtod(tok[6], NULL), -1.0f, 1.0f);
        if (tok[6] && tok[7]) S.gust = CLAMP((float)g_ascii_strtod(tok[7], NULL), 0.0f, 1.0f);
        if (f != S.fps) {
            S.fps = f; S.curFps = f; S.idleT = 0.0f; restart_timer();
            g_printerr("rainglass: rain=%.2f speed=%.2f fog=%.2f fps=%d wind=%.2f\n", S.rain, S.speed, S.fog, S.fps, S.wind);
        }
    } else if (tok[0] && !strcmp(tok[0], "PAUSE") && tok[1]) {
        S.paused = atoi(tok[1]) != 0;
        S.lastUs = 0;
    } else if (tok[0] && !strcmp(tok[0], "FLASH") && tok[1]) {
        float s = CLAMP((float)g_ascii_strtod(tok[1], NULL), 0.0f, 1.0f);
        S.flash = S.flashPeak = 0.05f + 0.35f * s * s;
        S.flashT = 0.45f;
        wake();
    } else if (tok[0] && !strcmp(tok[0], "STORM") && tok[1]) {
        int on = atoi(tok[1]) != 0;
        if (atoi(tok[1]) == 2) { S.cLead = tok[2] && tok[3] ? (float)g_ascii_strtod(tok[3], NULL) : S.W + 0.6f * S.H; S.cTrail = -1e6f; }   // test: front at px
        int dir = tok[2] && atoi(tok[2]) < 0 ? -1 : 1;
        if (on && !S.storm && S.cLead <= -0.5f * S.H) S.cdir = dir;   // new clouds: from the wind's side
        S.storm = on;
    } else if (tok[0] && !strcmp(tok[0], "BOLT") && tok[1]) {
        float s = CLAMP((float)g_ascii_strtod(tok[1], NULL), 0.0f, 1.0f);
        // somewhere under the clouds, not right at their ragged front
        float a = MAX(S.cTrail, 0.0f) + 0.1f * S.W, b = MIN(S.cLead, (float)S.W) - 0.15f * S.W;
        float u = b > a ? a + frand() * (b - a) : CLAMP(S.cLead - 0.3f * S.H, 0.0f, (float)S.W);
        S.bolt[0] = S.cdir > 0 ? u : S.W - u;
        int vis = tok[2] ? atoi(tok[2]) : frand() < 0.45f + 0.5f * s;
        if (tok[2] && tok[3]) { S.bolt[0] = (float)g_ascii_strtod(tok[3], NULL); b = a + 1.0f; }   // test: at this x
        S.bolt[1] = floorf(frand() * 997.0f);
        S.bolt[2] = 0.0f;
        S.bolt[3] = 0.5f + 0.5f * s;
        S.boltVis = (b > a && vis) ? 1.0f : 0.0f;
        wake();
        // seen: the whole screen flashes and flickers with the re-strokes;
        // unseen (behind the clouds / far off): only a faint glow
        S.flash = S.flashPeak = S.boltVis > 0.5f ? 0.1f + 0.3f * s : 0.03f + 0.04f * s;
        S.flashT = 0.45f;
    } else if (tok[0] && !strcmp(tok[0], "LIGHT") && g_strv_length(tok) >= 5) {
        for (int i = 0; i < 4; i++) S.light[i] = CLAMP((float)g_ascii_strtod(tok[i + 1], NULL), 0.0f, 1.0f);
    } else if (tok[0] && !strcmp(tok[0], "SKIP") && tok[1]) {
        S.skipViews = atoi(tok[1]);
    } else if (tok[0] && !strcmp(tok[0], "AMBI") && tok[1]) {
        S.ambiOn = atoi(tok[1]);
    } else if (tok[0] && !strcmp(tok[0], "XIDS")) {
        int n = MIN(atoi(tok[1] ? tok[1] : "0"), MAX_WINS);
        memset(S.xid, 0, sizeof S.xid);
        for (int i = 0, k = 2; i < n && tok[k] && tok[k + 1] && tok[k + 2]; i++, k += 3) {
            S.xid[i] = strtoul(tok[k], NULL, 10); S.xw[i] = atoi(tok[k + 1]); S.xh[i] = atoi(tok[k + 2]);
        }
    } else if (tok[0] && !strcmp(tok[0], "WINS")) {
        parse_wins(tok);
    } else if (tok[0] && !strcmp(tok[0], "ROOFS")) {
        parse_roofs(tok);
    }
    g_strfreev(tok);
    g_free(line);
    return G_SOURCE_CONTINUE;
}

// desktop level: keep below nemo's (transparent) icon windows
static gboolean keep_low(gpointer d) {
    GdkWindow *gw = gtk_widget_get_window(S.views[0].win);
    if (gw) gdk_window_lower(gw);
    return G_SOURCE_CONTINUE;
}

static void on_map(GtkWidget *w, gpointer data) {
    View *v = data;
    GdkWindow *gw = gtk_widget_get_window(w);
    cairo_region_t *empty = cairo_region_create();
    gdk_window_input_shape_combine_region(gw, empty, 0, 0);   // never take clicks
    cairo_region_destroy(empty);
    if (!v->overlay) gdk_window_lower(gw);
}

static void make_view(View *v, int overlay, GdkRectangle *all) {
    v->overlay = overlay;
    v->win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    GtkWindow *w = GTK_WINDOW(v->win);
    gtk_window_set_decorated(w, FALSE);
    gtk_window_set_skip_taskbar_hint(w, TRUE);
    gtk_window_set_skip_pager_hint(w, TRUE);
    gtk_window_set_accept_focus(w, FALSE);
    gtk_window_set_focus_on_map(w, FALSE);
    gtk_window_set_title(w, overlay ? "rainglass-over" : "rainglass");
    gtk_window_stick(w);
    if (overlay) {
        // transparent, above normal windows (fullscreen windows stay above it)
        GdkScreen *scr = gtk_widget_get_screen(v->win);
        GdkVisual *vis = gdk_screen_get_rgba_visual(scr);
        if (vis) gtk_widget_set_visual(v->win, vis);
        gtk_widget_set_app_paintable(v->win, TRUE);
        gtk_window_set_type_hint(w, GDK_WINDOW_TYPE_HINT_UTILITY);
        gtk_window_set_keep_above(w, TRUE);
    } else {
        gtk_window_set_type_hint(w, GDK_WINDOW_TYPE_HINT_DESKTOP);
    }
    gtk_window_move(w, all->x, all->y);
    gtk_window_set_default_size(w, all->width, all->height);

    v->area = gtk_gl_area_new();
    gtk_gl_area_set_required_version(GTK_GL_AREA(v->area), 3, 3);
    gtk_gl_area_set_has_alpha(GTK_GL_AREA(v->area), overlay);
    gtk_gl_area_set_auto_render(GTK_GL_AREA(v->area), FALSE);
    g_signal_connect(v->area, "realize", G_CALLBACK(on_realize), v);
    g_signal_connect(v->area, "render", G_CALLBACK(on_render), v);
    gtk_container_add(GTK_CONTAINER(v->win), v->area);
    g_signal_connect(v->win, "map", G_CALLBACK(on_map), v);
    g_signal_connect(v->win, "destroy", G_CALLBACK(gtk_main_quit), NULL);
    gtk_widget_show_all(v->win);
}

int main(int argc, char **argv) {
    g_set_prgname("rainglass");
    gtk_init(&argc, &argv);
    // gtk_init applies the user's locale; German LC_NUMERIC made sscanf read
    // "0.83" as 0 and drop every non-integer setting from the extension
    setlocale(LC_NUMERIC, "C");
    srand((unsigned)g_get_monotonic_time());
    S.cdir = 1; S.cLead = S.cTrail = -1e6f; S.bolt[2] = 99.0f;
    S.fogShown = -1.0f;
    S.light[0] = S.lightShown[0] = 1.0f;
    S.rain = 0.6f; S.speed = 1.0f; S.fog = 0.5f; S.fps = 30; S.px = 2.0f;
    gboolean above = argc > 1 && !strcmp(argv[1], "--above");

    GdkDisplay *disp = gdk_display_get_default();
    int n = gdk_display_get_n_monitors(disp);
    GdkRectangle all = {0};
    for (int i = 0; i < n; i++) {
        GdkRectangle r;
        gdk_monitor_get_geometry(gdk_display_get_monitor(disp, i), &r);
        if (i == 0) all = r; else gdk_rectangle_union(&all, &r, &all);
    }
    S.scale = gdk_monitor_get_scale_factor(gdk_display_get_monitor(disp, 0));
    S.nmon = MIN(n, 4);
    for (int i = 0; i < S.nmon; i++) {
        GdkRectangle r;
        gdk_monitor_get_geometry(gdk_display_get_monitor(disp, i), &r);
        S.mon[i * 4 + 0] = (r.x - all.x) * S.scale; S.mon[i * 4 + 1] = (r.y - all.y) * S.scale;
        S.mon[i * 4 + 2] = r.width * S.scale;      S.mon[i * 4 + 3] = r.height * S.scale;
    }
    S.W = all.width * S.scale; S.H = all.height * S.scale;
    S.hw = S.W / 2; S.hh = S.H / 2;

    S.bgSettings = g_settings_new("org.cinnamon.desktop.background");
    g_signal_connect(S.bgSettings, "changed::picture-uri", G_CALLBACK(on_wall_changed), NULL);
    read_wall_setting();

    S.nviews = above ? 2 : 1;
    make_view(&S.views[0], 0, &all);
    if (above) make_view(&S.views[1], 1, &all);
    for (int i = 0; i < S.nviews; i++) S.views[i].wallDirty = TRUE;

    GIOChannel *ch = g_io_channel_unix_new(0);
    g_io_add_watch(ch, G_IO_IN | G_IO_HUP | G_IO_ERR, on_stdin, NULL);

    restart_timer();
    g_timeout_add_seconds(3, keep_low, NULL);
    gtk_main();
    return 0;
}
