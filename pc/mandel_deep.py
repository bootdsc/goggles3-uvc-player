"""mandel_deep.py: GLSL source for a live, one-way, endless Mandelbrot zoom (perturbation).

The zoom heads for a Misiurewicz point c0 (preperiod K, period P) in the Seahorse Valley. Near
such a point the set is self-similar: zooming in by |LAM| and turning by arg(LAM) gives the same
picture again (LAM = multiplier of the point's repelling P-cycle). So after an opening dive from
the whole set, the view loops over one such step forever with no seam and never ends in black.

Perturbation: the reference orbit of c0 is exactly periodic after K steps, so it is K + P
numbers, computed here at high precision (decimal) and baked into the shader as float32. Each
pixel iterates only its difference from that orbit in float32 (relative error ~1e-7, any
depth), and rebases onto the orbit start when the difference outgrows the orbit (Zhuoran).
"""
import cmath
import decimal as D

D.getcontext().prec = 80

# k=19 p=3 point found by find_mis.py (double precision), refined below.
C0_GUESS = complex(-0.747519232972, 0.145879486296)
K, P = 19, 3
SEC_PER_DOUBLING = 1.6       # zoom speed
S_START = 1.6                # opening view: the whole set (half height, c units)
S_LOOP = 1.0e-5              # the endless part zooms from here, |LAM| deeper, then repeats
N_ITER = 1400


class Cx:                    # complex number on decimal.Decimal
    def __init__(s, re, im): s.re, s.im = D.Decimal(re), D.Decimal(im)
    def __add__(s, o): return Cx(s.re + o.re, s.im + o.im)
    def __sub__(s, o): return Cx(s.re - o.re, s.im - o.im)
    def __mul__(s, o): return Cx(s.re * o.re - s.im * o.im, s.re * o.im + s.im * o.re)
    def __truediv__(s, o):
        d = o.re * o.re + o.im * o.im
        return Cx((s.re * o.re + s.im * o.im) / d, (s.im * o.re - s.re * o.im) / d)
    def c(s): return complex(float(s.re), float(s.im))


def configure(c0, k, p, s_loop=None):
    """pick another Misiurewicz point (from find_mis.py)"""
    global C0_GUESS, K, P, S_LOOP
    C0_GUESS, K, P = c0, k, p
    if s_loop: S_LOOP = s_loop


def refine(c):
    """Newton on f^(K+P)(0) - f^K(0) = 0, in 80 digits."""
    for _ in range(40):
        z, dz, zs = Cx(0, 0), Cx(0, 0), []
        for _n in range(K + P):
            dz = Cx(2, 0) * z * dz + Cx(1, 0)
            z = z * z + c
            zs.append((z, dz))
        g = zs[K + P - 1][0] - zs[K - 1][0]
        dg = zs[K + P - 1][1] - zs[K - 1][1]
        step = g / dg
        c = c - step
        if abs(step.c()) < 1e-60:
            break
    return c


def setup():
    c = refine(Cx(repr(C0_GUESS.real), repr(C0_GUESS.imag)))
    z, orbit = Cx(0, 0), [Cx(0, 0)]
    for _ in range(K + P):
        z = z * z + c
        orbit.append(z)
    # periodic from K on: orbit[K + P] == orbit[K]
    assert abs((orbit[K + P] - orbit[K]).c()) < 1e-40, "not a (K,P) Misiurewicz point"
    lam = Cx(1, 0)
    for j in range(P):
        lam = lam * Cx(2, 0) * orbit[K + j]
    return c, orbit[:K + P], lam.c()


def glsl():
    c, orbit, lam = setup()
    lam_abs, lam_arg = abs(lam), cmath.phase(lam)
    loop_s = SEC_PER_DOUBLING * cmath.log(lam_abs).real / cmath.log(2).real
    intro_s = SEC_PER_DOUBLING * cmath.log(S_START / S_LOOP).real / cmath.log(2).real
    zs = ",\n    ".join(f"vec2({o.c().real:.9e}, {o.c().imag:.9e})" for o in orbit)
    return f"""#version 330
uniform vec2 res;
uniform float t;
out vec4 o;
// Misiurewicz point c0 = {c.c().real:.15f} {c.c().imag:+.15f}i, preperiod {K}, period {P},
// loop step |lam| = {lam_abs:.6f}, turn {lam_arg * 180 / cmath.pi:.4f} deg.
const int K = {K}, P = {P}, NREF = {K + P}, N = {N_ITER};
const vec2 ZREF[NREF] = vec2[](
    {zs});
const float LAM_ABS = {lam_abs:.9f}, LAM_ARG = {lam_arg:.9f};
const float INTRO_S = {intro_s:.6f}, LOOP_S = {loop_s:.6f};
const float S_START = {S_START:.6e}, S_LOOP = {S_LOOP:.6e};

vec2 cmul(vec2 a, vec2 b) {{ return vec2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x); }}
vec2 cdiv(vec2 a, vec2 b) {{ return vec2(a.x * b.x + a.y * b.y, a.y * b.x - a.x * b.y) / dot(b, b); }}
vec2 zref(int n) {{ return n < NREF ? ZREF[n] : ZREF[K + (n - K) % P]; }}
vec3 pal(float x) {{ return 0.5 + 0.5 * cos(6.2831853 * (x + vec3(0.0, 0.33, 0.67))); }}
vec3 env(vec3 r, float hue, float tt) {{        // chrome: what the surface reflects
    float h = r.y * 0.8 + r.z * 0.6;
    vec3 sky = mix(vec3(1.0), pal(hue), 0.45) * (0.65 + 0.35 * h);
    vec3 gnd = pal(hue + 0.5) * (0.18 + 0.25 * max(h + 1.0, 0.0));
    vec3 c = h > 0.0 ? sky : gnd;
    c += vec3(1.0) * exp(-abs(h) * 28.0) * 0.9;
    float a = atan(r.x, r.y);
    c += vec3(1.0) * pow(max(0.0, cos(a * 4.0 + tt * 1.7)), 60.0) * 0.8;
    return c;
}}

void main() {{
    // view: scale (half height, c units), turn, and the loop phase used by the colours
    float scale, ang, phase = 0.0;
    float spin = 0.04 * t;
    if (t < INTRO_S) {{
        scale = S_START * exp2(-t / {SEC_PER_DOUBLING:.6f});
        ang = spin;
    }} else {{
        phase = fract((t - INTRO_S) / LOOP_S);
        scale = S_LOOP * pow(LAM_ABS, -phase);
        ang = spin - LAM_ARG * phase;   // one step deeper and turned back = the same picture
    }}
    vec2 uv = (2.0 * gl_FragCoord.xy - res) / res.y;
    vec2 rot = vec2(cos(ang), sin(ang));
    vec2 dc = cmul(rot, uv) * scale;    // offset from c0

    vec2 dl = vec2(0.0), z = vec2(0.0), d = vec2(0.0);
    int n = 0, i = 0;
    float m2 = 0.0;
    for (i = 0; i < N; i++) {{
        vec2 Z = zref(n);
        d = 2.0 * cmul(z, d) + vec2(1.0, 0.0);      // dz/dc on the full z
        dl = cmul(2.0 * Z + dl, dl) + dc;           // delta: 2 Z dl + dl^2 + dc
        n++;
        z = zref(n) + dl;
        m2 = dot(z, z);
        if (m2 > 1e4) break;
        if (m2 < dot(dl, dl) || n >= 100000) {{ dl = z; n = 0; }}   // rebase
    }}
    float hue = 0.05 * t;
    vec3 col;
    if (i >= N) {{
        col = pal(hue + 0.6) * 0.07;
    }} else {{
        float mu = float(i) + 1.0 - log2(0.5 * log2(m2));
        float x = 0.035 * (mu - float(P) * phase);  // one loop step adds P iterations: no seam
        vec2 u = cdiv(z, d);
        u = normalize(cmul(u, vec2(rot.x, -rot.y)));   // c-plane direction to screen direction
        vec3 nn = normalize(vec3(u, 1.1));
        vec3 r = reflect(vec3(0.0, 0.0, -1.0), nn);
        vec3 ch = env(r, hue + 0.43 * x, t);
        vec3 tint = pal(hue + x);
        col = mix(ch, ch * tint * 1.6, 0.45);
        float de = sqrt(m2) * 0.5 * log(m2) / length(d);     // distance to the set, c units
        float px = de / (2.0 * scale / res.y);                // ... in pixels
        col *= 0.55 + 0.45 * smoothstep(0.0, 2.0, px);
        col += tint * exp(-px * 0.6) * 0.5;
    }}
    o = vec4(clamp(col, 0.0, 1.0), 1.0);
}}
"""


if __name__ == "__main__":
    c, orbit, lam = setup()
    print("c0 =", c.re, c.im)
    print("lam =", lam, "|lam| =", abs(lam), "arg deg =", cmath.phase(lam) * 180 / cmath.pi)
    src = glsl()
    print(src.split("void main")[0][-600:])
