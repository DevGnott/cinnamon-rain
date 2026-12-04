// rainsim: the drops on the pane (CPU part of rainglass), apart from the
// GTK/GL renderer. One RainSim per pane; everything in device px, y down. rain_simulate() fills the bump lists (half-res height
// map coordinates) that the renderer draws.
#ifndef RAINSIM_H
#define RAINSIM_H

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef CLAMP
#define CLAMP(x, lo, hi) (((x) > (hi)) ? (hi) : (((x) < (lo)) ? (lo) : (x)))
#endif
#ifndef MIN
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#endif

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
    int z;                  // its window's place in wins (bottom to top); windows above hide it
} Roof;

#define GRID 64

typedef struct {
    // set by the renderer
    int W, H;                    // pane size, device px
    float px;                    // device px per logical px
    float rain, speed;           // amount 0..1 (more in storms), slide speed
    float windEff;               // current wind with gusts, -1..1
    float sun;                   // sunshine 0..1: dries resting drops
    double t;                    // seconds (drop wobble)
    Roof roofs[MAX_ROOFS]; int nroofs;
    float wins[MAX_WINS * 4]; int nwins;   // windows bottom to top: x y w h

    // result of rain_simulate
    int moving;                         // drops sliding
    Drop drops[MAX_DROPS]; int ndrops;
    Node nodes[MAX_NODES]; int nnodes;  // streams in heavy rain
    Inst addD[MAX_INST]; int naddD;     // new droplets for the persistent layer
    Inst erase[MAX_INST]; int nerase;   // wipe discs (sliding drops)
    Inst big[MAX_INST]; int nbig;
    Inst film[MAX_INST]; int nfilm;     // stream water: drawn flatter than drops

    // spatial hashes
    int grid_head[GRID * GRID], grid_next[MAX_DROPS];
    int node_head[GRID * GRID], node_next[MAX_NODES], node_grid_ok;
} RainSim;

static inline float frand(void) { return (float)rand() / (float)RAND_MAX; }

void rain_simulate(RainSim *s, float dt);
float rain_roof_film(RainSim *s, const Roof *r);   // a roof's water film, 0..1 for drawing

#endif
