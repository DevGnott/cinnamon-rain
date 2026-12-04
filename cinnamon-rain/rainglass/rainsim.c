// rainsim: see rainsim.h
#include "rainsim.h"

#define ROOF_H  (4.5f * s->px)   // keep in step with RH in FS_OVER
#define ROOF_OV (8.0f * s->px)

static float roof_top(RainSim *s, const Roof *r) { return r->y - ROOF_H; }
static float roof_x0(RainSim *s, const Roof *r) { return r->x - ROOF_OV; }
static float roof_x1(RainSim *s, const Roof *r) { return r->x + r->w + ROOF_OV; }

// the water film on a roof, 0..1 for drawing
float rain_roof_film(RainSim *s, const Roof *r) {
    float rest = (roof_x1(s, r) - roof_x0(s, r)) * s->px * 0.6f;
    return CLAMP(r->water / rest * 0.3f, 0.0f, 1.0f);
}

// is (x, y) covered by a window above stack place z?
static int in_front(RainSim *s, int z, float x, float y) {
    for (int j = MAX(z + 1, 0); j < s->nwins; j++) {
        float *w = &s->wins[j * 4];
        if (x >= w[0] && y >= w[1] && x < w[0] + w[2] && y < w[1] + w[3]) return 1;
    }
    return 0;
}

// the dry zone of a roof: from its top down to the window's bottom edge
static Roof *roof_covering(RainSim *s, float x, float y) {
    for (int i = 0; i < s->nroofs; i++) {
        Roof *r = &s->roofs[i];
        if (r->gone || r->appear < 0.3f) continue;
        if (x >= roof_x0(s, r) && x <= roof_x1(s, r) && y >= roof_top(s, r) && y <= r->y + r->h && !in_front(s, r->z, x, y)) return r;
    }
    return NULL;
}
// ------------------------------------------------------------ simulation --
static Drop *new_drop(RainSim *s, float x, float y, float r) {
    if (s->ndrops >= MAX_DROPS) return NULL;
    Drop *d = &s->drops[s->ndrops++];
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

// Streams (heavy rain). A sliding drop lays nodes behind it, as wide as
// itself. The water drains down the stream, so each node thins with age:
// the top (oldest) part goes first and the thinning runs downward. Below a
// minimum the film breaks into a row of small resting beads. Drops that
// cross a stream take its water up instead of wiping it, are drawn toward
// it and follow it; growing that way they speed up or split (see break).

static void lay_node(RainSim *s, float x, float y, float w, float T) {
    if (s->nnodes < MAX_NODES) s->nodes[s->nnodes++] = (Node){ x, y, w, w, w / T };
}

static void update_nodes(RainSim *s, float dt) {
    float P = s->px;
    int n = 0;
    for (int i = 0; i < s->nnodes; i++) {
        Node *k = &s->nodes[i];
        if (k->w0 < 0.0f) continue;                       // taken up by a drop
        k->w -= k->rate * dt;
        if (k->w < 0.35f * k->w0 || k->w < 1.2f * P) {
            if (frand() < 0.25f)                          // beads up: about one bead per four widths
                new_drop(s, k->x + (frand() - 0.5f) * k->w0 * 0.5f, k->y, MAX(1.2f * P, k->w0 * (0.2f + 0.25f * frand())));
            continue;
        }
        s->nodes[n++] = *k;
    }
    s->nnodes = n;
    float cw = s->W / (float)GRID, ch = s->H / (float)GRID;
    for (int i = 0; i < GRID * GRID; i++) s->node_head[i] = -1;
    for (int i = 0; i < n; i++) {
        int gx = CLAMP((int)(s->nodes[i].x / cw), 0, GRID - 1), gy = CLAMP((int)(s->nodes[i].y / ch), 0, GRID - 1);
        s->node_next[i] = s->node_head[gy * GRID + gx];
        s->node_head[gy * GRID + gx] = i;
    }
    s->node_grid_ok = 1;
    for (int i = 0; i < n; i++)
        add_inst(s->film, &s->nfilm, s->nodes[i].x, s->nodes[i].y, s->nodes[i].w, 0.6f, 0.0f);
}

// a sliding drop meets stream water ahead or beside it: takes it up, is
// pulled toward it; water a little further ahead draws it over
static void absorb_nodes(RainSim *s, Drop *d) {
    if (!s->node_grid_ok) return;
    float cw = s->W / (float)GRID, ch = s->H / (float)GRID, pull = 0.0f;
    int gx = CLAMP((int)(d->x / cw), 0, GRID - 1), gy = CLAMP((int)(d->y / ch), 0, GRID - 1);
    for (int oy = -1; oy <= 1; oy++) for (int ox = -1; ox <= 1; ox++) {
        int cx = gx + ox, cy = gy + oy;
        if (cx < 0 || cy < 0 || cx >= GRID || cy >= GRID) continue;
        for (int j = s->node_head[cy * GRID + cx]; j >= 0; j = s->node_next[j]) {
            Node *k = &s->nodes[j];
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

static void merge_pass(RainSim *s) {
    float cw = s->W / (float)GRID, ch = s->H / (float)GRID;
    for (int i = 0; i < GRID * GRID; i++) s->grid_head[i] = -1;
    for (int i = 0; i < s->ndrops; i++) {
        Drop *d = &s->drops[i];
        if (!d->alive) continue;
        int gx = CLAMP((int)(d->x / cw), 0, GRID - 1), gy = CLAMP((int)(d->y / ch), 0, GRID - 1);
        s->grid_next[i] = s->grid_head[gy * GRID + gx];
        s->grid_head[gy * GRID + gx] = i;
    }
    for (int i = 0; i < s->ndrops; i++) {
        Drop *a = &s->drops[i];
        if (!a->alive) continue;
        int gx = CLAMP((int)(a->x / cw), 0, GRID - 1), gy = CLAMP((int)(a->y / ch), 0, GRID - 1);
        for (int oy = -1; oy <= 1; oy++) for (int ox = -1; ox <= 1; ox++) {
            int cx = gx + ox, cy = gy + oy;
            if (cx < 0 || cy < 0 || cx >= GRID || cy >= GRID) continue;
            for (int j = s->grid_head[cy * GRID + cx]; j >= 0; j = s->grid_next[j]) {
                if (j == i) continue;
                Drop *b = &s->drops[j];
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
                if (big->vy > 0.0f) big->vy += s->px * 6.0f;      // a heavier drop speeds up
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

static void start_slide(RainSim *s, Drop *d, float budget) {
    d->vy = s->px * 8.0f;
    d->layX = d->x; d->layY = d->y;
    d->r0 = d->r;
    d->budget = budget;
    d->stick = 0.0f;
    d->drift = CLAMP(d->drift + (frand() - 0.5f) * 0.3f, -0.6f, 0.6f);
}

// Roofs: rain spreads into a flat film that slowly runs to both ends and
// from there down the window's sides like water down a wall; below the
// window it falls freely (drawn in the overlay shader).
static void roof_water(RainSim *s, float dt) {
    float P = s->px;
    for (int i = 0; i < s->nroofs; i++) {
        Roof *r = &s->roofs[i];
        if (r->gone) { r->water = 0.0f; continue; }
        float rest = (roof_x1(s, r) - roof_x0(s, r)) * P * 0.6f;   // a thin film just lies there
        r->water -= r->water * 0.04f * dt;                    // and dries off slowly
        float flow = MAX(r->water - rest, 0.0f) * 0.15f * dt;
        r->water -= flow;
        for (int e = 0; e < 2; e++) {
            // stream strength follows the flow; its front creeps downwards
            // 0..1 in normal rain; a storm floods the roof and it can double
            float amt = s->rain + 2.0f * s->rain * s->rain;
            float target = CLAMP(flow * 0.5f / MAX(dt, 1e-4f) / (40.0f * P * P), 0.0f, 1.0f) * (1.0f + CLAMP((amt - 3.0f) / 3.0f, 0.0f, 1.0f));
            r->wet[e] += (target - r->wet[e]) * MIN(1.0f, dt * (target > r->wet[e] ? 0.6f : 0.12f));
            if (r->wet[e] > 0.03f) r->front[e] = MIN(1.0f, r->front[e] + dt * P * (300.0f + 500.0f * r->wet[e]) / MAX(r->h, 1.0f));
            else if (r->wet[e] < 0.01f) r->front[e] = 0.0f;
        }
    }
}

void rain_simulate(RainSim *s, float dt) {
    float P = s->px;
    float area = (s->W * (float)s->H) / (3840.0f * 2160.0f);
    s->naddD = s->nerase = s->nbig = s->nfilm = 0;

    // rain hits the glass. Drops evaporate (see below), so how wet the glass
    // gets follows the amount setting instead of always filling up.
    // The slider is steeper at the top: 50 % is a good rain, 100 % half a storm.
    float amt = s->rain + 2.0f * s->rain * s->rain;
    float nDrops = amt * 75.0f * area * dt;
    for (float k = frand(); k < nDrops; k += 1.0f) {
        float rr = frand(), x = frand() * s->W, y = frand() * s->H, r = P * (2.2f + 5.0f * rr * rr);
        Roof *rf = roof_covering(s, x, y);
        if (rf) {
            if (frand() < 0.35f) rf->water += r * r;  // the roof is thin: only some hit its top
            continue;
        }
        new_drop(s, x, y, r);
    }
    float nTiny = amt * 700.0f * area * dt;
    for (float k = frand(); k < nTiny; k += 1.0f) {
        float rr = frand(), x = frand() * s->W, y = frand() * s->H;
        if (roof_covering(s, x, y)) continue;
        add_inst(s->addD, &s->naddD, x, y, P * (1.2f + 2.0f * rr * rr), 0, 0);
    }

    roof_water(s, dt);
    float g = s->speed;
    float heavy = 7.5f * P * (1.0f - 0.3f * fabsf(s->windEff));   // wind tears drops loose sooner
    for (int i = 0; i < s->ndrops; i++) {
        Drop *d = &s->drops[i];
        if (!d->alive) continue;
        if (d->vy <= 0.0f) {
            // a roof that appears over resting drops keeps that area dry
            Roof *cov = roof_covering(s, d->x, d->y);
            if (cov && d->y > roof_top(s, cov) + ROOF_H) { d->alive = 0; continue; }
            // resting: evaporates. Whether it lets go is pure chance, but the
            // chance grows with its size (and with wind): a small drop may
            // hang for ages, a big one rarely waits long. No fixed threshold,
            // no fixed waiting time.
            d->r -= P * 0.045f * (0.5f + d->seed) * (1.0f + 3.0f * s->sun) * dt;   // sunshine dries the pane
            float sz = smoothstep_f(3.5f * P, 12.0f * P, d->r);
            float go = sz * (0.15f + 1.0f * (1.0f - d->grip)) * (1.0f + fabsf(s->windEff));
            if (frand() < dt * go)
                start_slide(s, d, d->r < heavy && frand() < 0.6f ? d->r * (1.5f + 6.0f * frand()) : -1.0f);
            else if (d->r > 9.0f * P && frand() < dt * 0.02f) {
                // a big resting drop falls apart into two
                float r2 = d->r * (0.5f + 0.15f * frand());
                float side = frand() < 0.5f ? -1.0f : 1.0f;
                Drop *h = new_drop(s, d->x + side * d->r * 0.9f, d->y + d->r * 0.3f, r2);
                if (h && frand() < 0.6f) start_slide(s, h, r2 * (2.0f + 6.0f * frand()));
                d->r = sqrtf(MAX(d->r * d->r - r2 * r2, 0.0f));
                d->x -= side * d->r * 0.2f;
            }
            d->stretch *= 1.0f - MIN(1.0f, dt * d->relax);
        } else {
            // In heavy rain most sliding drops become streams: they draw a
            // water strand as wide as themselves and keep running until their
            // water is used up; they only stutter, never stop.
            int strand = d->r >= 3.5f * P && d->r0 >= 5.0f * P && fmodf(d->seed * 91.7f, 1.0f) < 0.55f * smoothstep_f(0.5f, 1.2f, s->rain);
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
                d->vy = MIN(d->vy, P * (70.0f + 25.0f * d->r / P) * s->speed);    // big drops run faster, but don't race
                // small and sticky drops brake often, big ones hardly ever
                float stopRate = (0.08f + 0.9f * d->grip) * (1.0f - smoothstep_f(5.0f * P, 13.0f * P, d->r));
                if (frand() < dt * stopRate) brake(d);
            }
            if (d->vy > 0.0f) {
                float dy = d->vy * dt;
                float yOld = d->y;
                d->y += dy;
                for (int k = 0; k < s->nroofs; k++) {
                    Roof *rf = &s->roofs[k];
                    if (rf->gone || rf->appear < 0.3f) continue;
                    float top = roof_top(s, rf);
                    if (d->x >= roof_x0(s, rf) && d->x <= roof_x1(s, rf) && yOld + d->r * 0.6f <= top + 1.0f && d->y + d->r * 0.6f > top) {
                        rf->water += d->r * d->r;     // runs into the water film
                        d->alive = 0;
                        break;
                    }
                }
                if (!d->alive) continue;
                float xOld = d->x;
                d->x += (d->drift * 0.25f + s->windEff * 0.55f) * dy + (frand() - 0.5f) * P * 0.5f;
                // streams meander: they change course more often
                if (frand() < dt * (strand ? 4.0f : 1.5f)) d->drift = CLAMP(d->drift + (frand() - 0.5f) * (strand ? 0.8f : 0.5f), -0.6f, 0.6f);
                d->trail += dy;
                // wipe the whole way it moved this frame, not just where it is
                // now: fast drops would otherwise leave a row of circles
                float seg = hypotf(d->x - xOld, d->y - yOld);
                int ns = MIN(16, 1 + (int)(seg / (d->r * 0.3f)));
                for (int k = 1; k <= ns; k++) {
                    float f = (float)k / ns;
                    add_inst(s->erase, &s->nerase, xOld + (d->x - xOld) * f, yOld + (d->y - yOld) * f, d->r * 0.72f, 0, 0);
                }
                // a stream drop lays its stream (nodes) one radius behind itself
                if (strand) {
                    float ey = yOld - d->r * 0.9f, len = ey - d->layY;
                    if (len > 6.0f * d->r || len < -d->r) { d->layX = xOld; d->layY = ey; }   // jumped (merge): start anew
                    else if (len > 0.0f) {
                        float rs = d->r * 0.9f;                       // as wide as the drop
                        int nk = MIN(24, 1 + (int)(len / rs));
                        // drains in a few seconds; slower when rain keeps feeding it
                        float T = (2.5f + 4.0f * fmodf(d->seed * 17.3f, 1.0f)) * (1.0f + s->rain);
                        for (int k = 1; k <= nk; k++) {
                            float f = (float)k / nk;
                            lay_node(s, d->layX + (xOld - d->layX) * f, d->layY + len * f, rs * (0.75f + 0.4f * frand()), T);
                        }
                        d->layX = xOld; d->layY = ey;
                        d->r = sqrtf(MAX(d->r * d->r - 0.01f * d->r * len, 0.0f));
                    }
                }
                absorb_nodes(s, d);
                // leaves small drops behind and loses water doing so
                if (d->trail > d->r * (1.0f + frand() * 1.5f)) {
                    d->trail = 0.0f;
                    if (frand() < 0.8f) {
                        float tr = d->r * (0.12f + 0.25f * frand());
                        Drop *t = new_drop(s, d->x + (frand() - 0.5f) * d->r * 0.5f, d->y - d->r * 0.9f, tr);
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
                    Drop *h = new_drop(s, d->x + side * d->r * 0.8f, d->y - d->r * 0.4f, r2);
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
            float dr = CLAMP(d->drift + s->windEff * 2.2f, -1.5f, 1.5f);
            d->bend += ((dr * 0.8f) - d->bend) * MIN(1.0f, dt * 4.0f);
        }
        if (d->r < 1.0f * P || d->y - d->r * 4.0f > s->H) d->alive = 0;
    }
    merge_pass(s);
    update_nodes(s, dt);

    // compact and build the height bumps. Several bumps per drop: they sum
    // up into one organic water body instead of a perfect circle/teardrop.
    int n = 0;
    float tt = (float)s->t;
    s->moving = 0;
    for (int i = 0; i < s->ndrops; i++) {
        if (!s->drops[i].alive) continue;
        s->drops[n] = s->drops[i];
        Drop *d = &s->drops[n++];
        float a = d->seed * 6.2832f;
        float s2 = fmodf(d->seed * 13.71f, 1.0f), s3 = fmodf(d->seed * 71.37f, 1.0f);
        d->lobeK *= 1.0f - MIN(1.0f, dt * (0.3f + 0.8f * s3));
        if (d->vy > 0.0f || d->stretch > 0.15f) {
            s->moving++;
            // sliding: rounded head, water dragging behind, wobbling while it moves
            float mv = MIN(1.0f, d->vy / (P * 40.0f));
            float wob = sinf(tt * (5.0f + 4.0f * d->seed) + a) * d->r * 0.12f * mv;
            float dr = CLAMP(d->drift + s->windEff * 2.2f, -1.5f, 1.5f);
            // head, then a chain of overlapping bumps that merge into one
            // tapering body. Length, taper, curve and wobble differ per drop.
            // the bigger it is, the less it is a ball and the more a flowing streak
            float fl = smoothstep_f(4.0f * P, 9.0f * P, d->r) * d->stretch;
            // Every drop its own build: head size and lean, how long the
            // tail is, how fast it thins out, whether it ends in a thread.
            // Bumps overlap closely so the tail is one body, never beads.
            float s4 = fmodf(d->seed * 37.13f, 1.0f), s5 = fmodf(d->seed * 5.91f, 1.0f);
            float hr = d->r * (0.82f + 0.3f * s4) * (1.0f - 0.3f * fl);
            add_inst(s->big, &s->nbig, d->x + d->bend * d->r * 0.15f * (s5 - 0.5f), d->y, hr,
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
                add_inst(s->big, &s->nbig, d->x + ox, d->y - sp * k, rk, d->stretch * 0.25f, d->bend);
            }
        } else {
            add_inst(s->big, &s->nbig, d->x, d->y, d->r, d->stretch, d->bend);
            // resting drops are never quite round, and no two alike:
            // 0..2 bulges, each its own size and side, sagging a little
            if (d->r > 4.0f * P) {
                int nl = s2 < 0.25f ? 0 : s2 < 0.75f ? 1 : 2;
                for (int k = 0; k < nl; k++) {
                    float b = a + k * (2.0f + 2.5f * s3);
                    float dist = d->r * (0.22f + 0.22f * fmodf(s3 * 3.1f + k * 0.37f, 1.0f));
                    add_inst(s->big, &s->nbig, d->x + cosf(b) * dist, d->y + sinf(b) * dist * 0.7f + d->r * 0.08f,
                             d->r * (0.4f + 0.35f * fmodf(s2 * 5.3f + k * 0.61f, 1.0f)), 0.0f, 0.0f);
                }
            }
        }
        if (d->lobeK > 0.05f && d->r > 3.0f * P)
            add_inst(s->big, &s->nbig, d->x + cosf(d->lobeA) * d->r * 0.55f * d->lobeK, d->y + sinf(d->lobeA) * d->r * 0.55f * d->lobeK,
                     d->r * (0.35f + 0.3f * d->lobeK), 0.0f, 0.0f);
    }
    s->ndrops = n;
}
