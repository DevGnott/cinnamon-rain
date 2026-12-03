// Rain on a glass pane, applied to the wallpaper actor (Clutter.ShaderEffect).
// Layers (all procedural from time, no per-drop state):
//   - rain streaks falling behind the glass
//   - impacts: droplets that hit the glass at random times and places, sit,
//     and evaporate; each impact re-rolls its position/size, so no fixed grid
//   - big drops that form, slide down in stick-slip jerks and leave a wiped,
//     beaded trail
// Every drop refracts the (fogged) wallpaper: a small inverted wide-angle view.

uniform sampler2D tex;
uniform float t;       // seconds
uniform float resx;    // actor size in px (floats only: GJS can't pass vec2)
uniform float resy;
uniform float rain;    // 0..1 amount
uniform float speed;   // slide speed multiplier
uniform float fog;     // 0..1 fog of the glass
uniform float px;      // size unit (ui scale)
uniform float flash;   // 0..1 lightning
// up to 12 window rects (x, y, w, h in px): the wallpaper is hidden there,
// so skip all the work (and the glass counts as clean)
uniform float wn;
uniform float w0;
uniform float w1;
uniform float w2;
uniform float w3;
uniform float w4;
uniform float w5;
uniform float w6;
uniform float w7;
uniform float w8;
uniform float w9;
uniform float w10;
uniform float w11;
uniform float w12;
uniform float w13;
uniform float w14;
uniform float w15;
uniform float w16;
uniform float w17;
uniform float w18;
uniform float w19;
uniform float w20;
uniform float w21;
uniform float w22;
uniform float w23;
uniform float w24;
uniform float w25;
uniform float w26;
uniform float w27;
uniform float w28;
uniform float w29;
uniform float w30;
uniform float w31;
uniform float w32;
uniform float w33;
uniform float w34;
uniform float w35;
uniform float w36;
uniform float w37;
uniform float w38;
uniform float w39;
uniform float w40;
uniform float w41;
uniform float w42;
uniform float w43;
uniform float w44;
uniform float w45;
uniform float w46;
uniform float w47;

vec2 res;

// drop accumulator (strongest drop wins)
float gMask;   // coverage 0..1
vec2  gOff;    // refraction sample offset in px
vec2  gN;      // normalized position inside the drop (-1..1)
float gX;      // radial position 0 (center) .. 1 (edge)
float gWipe;   // 1 = glass wiped clean by a sliding drop
float gSplash; // impact splash ring brightness

// "Hash without Sine" (Dave Hoskins, MIT)
vec3 h3(vec2 p) {
    vec3 q = fract(vec3(p.xyx) * vec3(0.1031, 0.1030, 0.0973));
    q += dot(q, q.yxz + 33.33);
    return fract((q.xxy + q.yzz) * q.zyx);
}
float h1(vec2 p) {
    vec3 q = fract(vec3(p.xyx) * 0.1031);
    q += dot(q, q.yzx + 33.33);
    return fract((q.x + q.y) * q.z);
}

// d: pixel minus drop center (px), x: radial position 0..1, rr: radius
void commit(vec2 d, float x, float rr, float weight) {
    float m = smoothstep(1.0, 1.0 - 1.4 * px / rr, x) * weight;
    if (m > gMask) {
        gMask = m;
        gN = d / rr;
        gX = x;
        // inverted wide-angle view of what is behind, like a real lens
        gOff = -d * 2.4;
    }
}

// slightly irregular round droplet
void droplet(vec2 d, float r, float irr, float seed, float weight) {
    // random orientation and elongation, so no two look alike
    float an = seed * 9.7;
    vec2 dr = mat2(cos(an), sin(an), -sin(an), cos(an)) * d;
    dr.x *= 1.0 + irr * 1.6 * (fract(seed * 7.31) - 0.35);
    float l = length(dr);
    if (l > r * 1.4) return;
    vec2 n = dr / max(l, 0.001);
    float c2 = n.x * n.x - n.y * n.y, s2 = 2.0 * n.x * n.y;          // cos/sin 2a
    float s3 = n.y * (3.0 - 4.0 * n.y * n.y), c3 = n.x * (4.0 * n.x * n.x - 3.0);  // sin/cos 3a
    float ph = seed * 6.283;
    float rr = r * (1.0 + irr * (0.55 * (s2 * cos(ph) + c2 * sin(ph)) + 0.45 * (s3 * cos(ph * 3.0) + c3 * sin(ph * 3.0))));
    // gravity: a bit flatter on top
    rr *= 1.0 + 0.5 * irr * (d.y / max(length(d), 0.001));   // flatter on top, fuller at the bottom
    commit(d, l / rr, rr, weight);
}

// two merged balls (metaball) -> organic, non-identical big drops
void blob(vec2 p, vec2 c1, float r1, vec2 c2, float r2, float weight) {
    vec2 d1 = p - c1;
    vec2 d2 = p - c2;
    float q1 = dot(d1, d1) + 0.01;
    float q2 = dot(d2, d2) + 0.01;
    float w1 = r1 * r1 / q1;
    float w2 = r2 * r2 / q2;
    float f = w1 + w2;
    if (f < 0.6) return;
    float x = inversesqrt(f);                  // == l/r for a single ball
    vec2 c = (c1 * w1 + c2 * w2) / f;          // field-weighted center
    vec2 d = p - c;
    float rr = max(length(d) / max(x, 0.001), r2);
    commit(d, x, rr, weight);
}

// impacts: one possible droplet per cell and time slot, re-rolled every slot
void impacts(vec2 p, float cell, float dens, float rmin, float rmax, float irr, float bigBlob, float seed, float ang) {
    float cs = cos(ang), sn = sin(ang);
    mat2 R = mat2(cs, -sn, sn, cs);
    vec2 q = R * p + seed * 91.7;
    vec2 g = floor(q / cell);
    vec2 sd = step(0.5, fract(q / cell)) * 2.0 - 1.0;   // towards the nearer neighbours
    for (int j = 0; j <= 1; j++) {
        for (int i = 0; i <= 1; i++) {
            vec2 c = g + vec2(float(i), float(j)) * sd;
            vec3 r0 = h3(c + seed);
            float period = mix(7.0, 24.0, r0.x) / (0.35 + rain);
            float cyc = t / period + r0.y;
            float k = floor(cyc);
            float ph = fract(cyc);
            vec3 r1 = h3(c * 1.37 + k * 7.13 + seed);
            if (r1.z > dens) continue;
            vec3 r2 = h3(c * 2.11 + k * 3.71 + seed + 11.0);
            vec2 pos = (c + 0.08 + 0.84 * r1.xy) * cell;
            float rad = mix(rmin, rmax, r2.x * r2.x);
            // sits for a while, then evaporates (shrinks)
            float life = 1.0 - smoothstep(0.55, 1.0, ph);
            rad *= mix(0.25, 1.0, life) * mix(0.75, 1.0, smoothstep(0.0, 0.25, ph));
            vec2 d = (q - pos) * R;                 // back to screen orientation
            float weight = 1.0 - gWipe;
            // impact splash ring right after it hits
            float age = ph * period;
            if (age < 0.15) {
                float ring = abs(length(d) - rad * (1.0 + age * 9.0));
                gSplash = max(gSplash, (1.0 - smoothstep(0.0, 1.2 * px, ring)) * (1.0 - age / 0.15) * weight);
            }
            if (bigBlob > 0.0 && r2.y < bigBlob) {
                vec2 o = (r2.zy - 0.5) * rad * 0.9;
                blob(p, p - d, rad, p - d + o, rad * (0.45 + 0.4 * r2.z), weight);
            } else {
                droplet(d, rad, irr, r2.z, weight);
            }
        }
    }
}

float pathX(float y, float base, float colW, float s) {
    return base + sin(y * 0.0105 + s * 20.0) * colW * 0.09 + sin(y * 0.027 + s * 7.0) * colW * 0.035;
}

// smooth teardrop: round at rest, longer and narrower on top while sliding.
// s = stretch 0..1, bend = sideways lean of the tail (follows the path)
void tear(vec2 p, vec2 c, float R, float s, float bend, float weight) {
    vec2 d = p - c;
    if (abs(d.x) > R * 1.6 || d.y > R * 1.4 || d.y < -R * (1.5 + 2.5 * s)) return;
    float ys = d.y / R;
    float vy = ys < 0.0 ? ys / (1.0 + 1.9 * s) : ys / (1.0 + 0.12 * s);
    float up = clamp(-vy, 0.0, 1.0);
    float xs = (d.x / R - bend * up * up) / ((1.0 + 0.1 * s) * (1.0 - 0.5 * s * up));
    vec2 v = vec2(xs, vy);
    float x = length(v);
    float m = smoothstep(1.0, 1.0 - 1.4 * px / R, x) * weight;
    if (m > gMask) {
        gMask = m;
        gN = v;
        gX = x;
        gOff = -v * R * 2.4;
    }
}

// Big drops with a life: they collect water (neighbours drift in and merge,
// the drop grows in jumps), get heavy, start to creep, then slide down faster,
// stretched into a teardrop, leaving a wiped trail with beads that dries up.
void growers(vec2 p) {
    float colW = px * 110.0;
    float col0 = floor(p.x / colW);
    for (int k = -1; k <= 1; k++) {
        float col = col0 + float(k);
        vec3 r0 = h3(vec2(col, 0.5));
        if (r0.x > rain * 0.85 + 0.1) continue;
        float tg = mix(6.0, 16.0, r0.y) / (0.4 + rain);          // growing
        float ts = mix(3.0, 7.0, r0.z) / max(speed, 0.05);        // sliding
        float period = tg + ts + mix(3.0, 8.0, r0.x);             // + trail drying
        float cyc = t / period + r0.z * 3.7;
        float kk = floor(cyc);
        float lt = fract(cyc) * period;
        vec3 r1 = h3(vec2(col, kk) + 3.3);
        vec3 r2 = h3(vec2(col, kk) + 8.8);
        float x0 = (col + 0.2 + 0.6 * r1.z) * colW;
        float y0 = (0.04 + 0.62 * r1.x) * res.y;
        float Rmax = px * (6.5 + 7.5 * r1.y);

        // growth in merge jumps
        float g = clamp(lt / tg, 0.0, 1.0);
        float n = 5.0;
        float gs = g * n;
        float gstep = (floor(gs) + smoothstep(0.8, 1.0, fract(gs))) / n;
        float R = Rmax * sqrt(mix(0.1, 1.0, gstep));

        // neighbours that drift in and get swallowed at a jump
        if (g < 1.0) {
            for (int i = 0; i < 3; i++) {
                vec3 rs = h3(vec2(col * 5.0 + float(i), kk));
                float tm = (floor(rs.x * n) + 1.0) / n;
                float appear = tm - 0.2 - 0.2 * rs.y;
                if (g > appear && g < tm) {
                    float a = rs.z * 6.283;
                    float dist = mix(2.3, 0.9, smoothstep(tm - 0.07, tm, g));
                    vec2 sc = vec2(x0, y0) + vec2(cos(a), sin(a) * 0.8) * R * dist;
                    droplet(p - sc, Rmax * (0.2 + 0.15 * rs.y), 0.15, rs.y, 1.0);
                }
            }
        }

        // sliding: slow creep, then faster; loses a bit of water on the way
        float sl = clamp((lt - tg) / ts, 0.0, 1.0);
        float travel = res.y + 6.0 * Rmax - y0;
        float e = pow(sl, 1.7);
        float yD = y0 + travel * e;
        float xD = x0 + pathX(yD, 0.0, colW, r2.y) - pathX(y0, 0.0, colW, r2.y);
        float lean = (pathX(yD, 0.0, colW, r2.y) - pathX(yD - Rmax * 2.0, 0.0, colW, r2.y)) / Rmax;
        float stretch = smoothstep(0.0, 0.12, sl) * (0.3 + 0.45 * sl);
        float Rs = R * (1.0 - 0.22 * sl);
        tear(p, vec2(xD, yD), Rs, stretch, lean, 1.0);

        // trail: when did the drop pass this height? -> how dry is it now
        if (sl > 0.0) {
            float above = yD - p.y;
            if (above > 0.0 && p.y > y0 - Rmax) {
                float passSl = pow(clamp((p.y - y0) / travel, 0.0, 1.0), 1.0 / 1.7);
                float tPass = tg + passSl * ts;
                float dry = smoothstep(0.0, 1.0, (lt - tPass) / max(period - tPass, 0.5));
                float wet = 1.0 - dry;
                float xp = x0 + pathX(p.y, 0.0, colW, r2.y) - pathX(y0, 0.0, colW, r2.y);
                float wipe = (1.0 - smoothstep(Rmax * 0.4, Rmax * 0.75, abs(p.x - xp))) * wet;
                gWipe = max(gWipe, wipe);
                float seg = Rmax * 1.2;
                float idx = floor(p.y / seg);
                vec3 tr = h3(vec2(col * 13.0 + idx, kk));
                float yc = (idx + 0.5) * seg;
                if (tr.x > 0.4 && yc < yD - Rmax && yc > y0) {
                    float tR = Rmax * (0.12 + 0.2 * tr.y) * (0.35 + 0.65 * wet);
                    vec2 tc = vec2(x0 + pathX(yc, 0.0, colW, r2.y) - pathX(y0, 0.0, colW, r2.y) + (tr.z - 0.5) * Rmax * 0.7, yc);
                    droplet(p - tc, tR, 0.2, tr.z, 1.0);
                }
            }
        }
    }
}

// rain falling behind the glass
float streaks(vec2 p, float scale, float seed) {
    float slant = 0.08;
    vec2 q = vec2(p.x + p.y * slant, p.y);
    float colw = 7.0 * px * scale;
    float col = floor(q.x / colw);
    vec3 r = h3(vec2(col, seed));
    if (r.x > rain * 0.45) return 0.0;
    float len = (60.0 + 110.0 * r.y) * px * scale;
    float cycleLen = len + res.y * (0.5 + r.z);
    float v = (1100.0 + 700.0 * r.y) * px * scale;
    float u = mod(r.z * cycleLen * 7.0 + v * t - q.y, cycleLen);
    if (u > len) return 0.0;
    float dx = abs(q.x - (col + 0.3 + 0.4 * r.z) * colw);
    float w = 0.35 * px * scale;
    return (1.0 - smoothstep(w, w + px * 0.9, dx)) * (1.0 - u / len) * (0.4 + 0.6 * r.y);
}

vec3 bgAt(vec2 uv) {
    return texture2D(tex, clamp(uv, vec2(0.0), vec2(1.0))).rgb;
}

// The glass seen through fog: an out-of-focus (bokeh-like) blur from a
// golden-angle spiral, randomly rotated per pixel so it reads as frosted glass
// instead of banding, plus a light haze.
vec3 sceneAt(vec2 uv, float f) {
    vec2 p = uv * res;
    vec3 c;
    if (f < 0.02) {
        c = bgAt(uv);
    } else {
        float rad = px * (2.0 + 26.0 * f);
        float rot = h1(p) * 6.283;
        c = bgAt(uv) * 0.5;
        float wsum = 0.5;
        for (int i = 1; i <= 14; i++) {
            float fi = float(i);
            float a = fi * 2.39996 + rot;
            float r = rad * sqrt(fi / 14.0);
            c += bgAt(uv + vec2(cos(a), sin(a)) * r / res);
            wsum += 1.0;
        }
        c /= wsum;
        // condensation: tiny droplets scatter a little light
        c = mix(c, vec3(dot(c, vec3(0.3, 0.59, 0.11))), 0.25 * f);
        c = c * (1.0 - 0.12 * f) + 0.05 * f;
    }
    float st = streaks(p, 0.6, 1.0) * 0.35 + streaks(p, 1.25, 2.0) * 0.6;
    return c + vec3(0.55, 0.62, 0.72) * st * 0.22;
}

bool inRect(vec2 p, float x, float y, float w, float h) {
    return p.x >= x && p.y >= y && p.x < x + w && p.y < y + h;
}

bool covered(vec2 p) {
    if (wn > 0.5  && inRect(p, w0,  w1,  w2,  w3))  return true;
    if (wn > 1.5  && inRect(p, w4,  w5,  w6,  w7))  return true;
    if (wn > 2.5  && inRect(p, w8,  w9,  w10, w11)) return true;
    if (wn > 3.5  && inRect(p, w12, w13, w14, w15)) return true;
    if (wn > 4.5  && inRect(p, w16, w17, w18, w19)) return true;
    if (wn > 5.5  && inRect(p, w20, w21, w22, w23)) return true;
    if (wn > 6.5  && inRect(p, w24, w25, w26, w27)) return true;
    if (wn > 7.5  && inRect(p, w28, w29, w30, w31)) return true;
    if (wn > 8.5  && inRect(p, w32, w33, w34, w35)) return true;
    if (wn > 9.5  && inRect(p, w36, w37, w38, w39)) return true;
    if (wn > 10.5 && inRect(p, w40, w41, w42, w43)) return true;
    if (wn > 11.5 && inRect(p, w44, w45, w46, w47)) return true;
    return false;
}

void main() {
    res = vec2(resx, resy);
    vec2 uv = cogl_tex_coord_in[0].st;
    vec2 p = uv * res;
    if (covered(p)) {
        cogl_color_out = vec4(bgAt(uv), 1.0);
        return;
    }

    gMask = 0.0; gOff = vec2(0.0); gN = vec2(0.0); gX = 0.0; gWipe = 0.0; gSplash = 0.0;

    growers(p);
    //          cell        density       rmin       rmax     irr  blob  seed  angle
    impacts(p, px * 60.0, 0.45 * rain, px * 4.0, px * 12.0, 0.24, 0.45, 3.0, 0.37);
    impacts(p, px * 26.0, 0.30 * rain, px * 1.6, px * 4.5, 0.15, 0.0, 7.0, -0.61);
    impacts(p, px * 13.0, 0.16 * rain, px * 0.7, px * 1.6, 0.04, 0.0, 13.0, 1.13);

    // where a drop just ran down the glass is wet and clear, with a faint wobble
    float fogHere = fog * (1.0 - gWipe * 0.85);
    vec2 wob = gWipe > 0.0 ? vec2(sin(p.y * 0.09 / px + p.x * 0.02), cos(p.y * 0.05 / px)) * gWipe * px * 1.5 / res : vec2(0.0);
    vec3 col = gMask < 0.999 ? sceneAt(uv + wob, fogHere) : vec3(0.0);

    if (gMask > 0.0) {
        // a drop is a thick lens: it shows a sharp, upside-down, wide-angle
        // view of what is behind it (fisheye: stronger towards the edge)
        float x = gX;
        float dome = sqrt(max(1.0 - x * x, 0.0));
        vec2 dpx = gOff / -2.4;                       // pixel offset from the drop center
        vec2 ruv = uv + (-dpx * (3.2 + 4.0 * x * x)) / res;
        vec2 rp = ruv * res;
        vec3 inside = bgAt(ruv) * 1.08 + vec3(0.55, 0.62, 0.72) * 0.25 * (streaks(rp, 0.6, 1.0) * 0.35 + streaks(rp, 1.25, 2.0) * 0.6);
        // thin dark border (light is reflected away at the steep edge)
        inside *= 1.0 - 0.55 * smoothstep(0.82, 0.98, x) * (0.9 - 0.4 * clamp(gN.y, 0.0, 1.0));
        // light entering from above gathers in a bright crescent at the bottom
        inside += vec3(0.8, 0.85, 0.92) * 0.22 * smoothstep(0.55, 0.85, x) * (1.0 - smoothstep(0.9, 1.0, x)) * clamp(gN.y + 0.2, 0.0, 1.0);
        // crisp highlight top left, faint secondary reflection bottom right
        float hd = length(gN - vec2(-0.33, -0.45));
        inside += vec3(1.0) * pow(1.0 - smoothstep(0.0, 0.2, hd), 2.5) * (0.6 + 0.4 * dome);
        inside += vec3(0.25) * pow(1.0 - smoothstep(0.0, 0.18, length(gN - vec2(0.38, 0.5))), 2.0);
        col = mix(col, inside, gMask);
    }
    col += vec3(0.8, 0.85, 0.9) * gSplash * 0.14;
    col += flash * 0.6;
    cogl_color_out = vec4(col, 1.0);
}
