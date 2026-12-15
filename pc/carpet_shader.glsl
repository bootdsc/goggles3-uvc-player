#version 330
uniform vec2 res;
uniform float t;
out vec4 o;
// Neon cyberpunk chrome Sierpinski carpet, endless zoom (x3 every PERIOD s, seamless).
const float PERIOD = 7.0;
const float S = 0.95;                       // view radius in carpet units at the start of a cycle
vec3 neon(float x) {                        // cyan -> magenta -> violet -> cyan
    x = fract(x);
    vec3 a = vec3(0.0, 0.95, 1.0), b = vec3(1.0, 0.08, 0.72), c = vec3(0.5, 0.15, 1.0);
    return x < 1.0 / 3.0 ? mix(a, b, x * 3.0) : x < 2.0 / 3.0 ? mix(b, c, x * 3.0 - 1.0) : mix(c, a, x * 3.0 - 2.0);
}
void main() {
    float cyc = floor(t / PERIOD), ph = t / PERIOD - cyc;
    float zoom = pow(3.0, ph);
    float ang = 0.035 * t;
    vec2 uv = (gl_FragCoord.xy - 0.5 * res) / res.y;
    uv = mat2(cos(ang), sin(ang), -sin(ang), cos(ang)) * uv;
    vec2 q = uv * S / zoom;                 // |q| < 1: only digit cells 0 and 2 at the top: seamless loop
    float unitpx = zoom * res.y / S;        // pixels per carpet unit
    float hue = 0.035 * t;
    vec3 col = vec3(0.010, 0.011, 0.018) + vec3(0.012, 0.006, 0.024) * (0.5 + 0.5 * uv.y);   // gunmetal, very dark
    // two neon lights orbiting the view, for the chrome bevels
    vec2 l1 = vec2(cos(t * 0.7), sin(t * 0.9)) * 0.7, l2 = vec2(cos(t * 0.53 + 2.0), sin(t * 0.61 + 1.0)) * 0.7;
    vec3 lc1 = neon(hue), lc2 = neon(hue + 0.45);
    float cell = 1.0;                       // cell size at this level, carpet units
    bool inhole = false;
    for (int k = 1; k <= 10; k++) {
        float cpx = cell * unitpx;          // cell size in pixels
        float w = smoothstep(5.0, 16.0, cpx / 3.0);     // fade levels whose holes are small: dark metal between the neon
        if (w <= 0.0) break;
        vec2 fr = fract(q / cell) - 0.5;
        vec2 af = abs(fr);
        float sd = (max(af.x, af.y) - 1.0 / 6.0) * cpx;  // px to this cell's hole edge (<0 inside)
        float lvl = float(k) - cyc;                       // absolute level: same hole, same colour across the loop
        vec3 nc = neon(hue + 0.17 * lvl);
        float big = clamp(cpx / 400.0, 0.08, 1.0);        // bigger holes: wider glow, brighter
        // faint circuit grid on the metal: this level's cell borders
        float gd = (0.5 - max(af.x, af.y)) * cpx;
        col += nc * exp(-gd / 0.7) * 0.035 * w * big;
        if (sd < 0.0) {                                   // inside the hole: deep dark, neon light leaking in from the rim
            inhole = true;
            col = mix(col, vec3(0.004, 0.0, 0.012) + nc * 0.025, w);
            col += nc * exp(sd / (10.0 * big + 2.0)) * 0.55 * w;
            col += vec3(1.0) * exp(-abs(sd) / 0.9) * 0.6 * w;  // white-hot tube core
            break;
        }
        // chrome bevel just outside the rim: a tilted normal facing away from the hole
        float bev = 3.0 + 34.0 * big;
        if (sd < bev) {
            vec2 dir = af.x > af.y ? vec2(sign(fr.x), 0.0) : vec2(0.0, sign(fr.y));
            float s = 1.0 - sd / bev;
            vec3 n = normalize(vec3(dir * s * 1.4, 1.0));
            vec2 pc = uv;
            vec3 d1 = normalize(vec3(l1 - pc, 0.35)), d2 = normalize(vec3(l2 - pc, 0.35));
            vec3 h1 = normalize(d1 + vec3(0, 0, 1)), h2 = normalize(d2 + vec3(0, 0, 1));
            float sp1 = pow(max(dot(n, h1), 0.0), 60.0), sp2 = pow(max(dot(n, h2), 0.0), 60.0);
            vec3 r = reflect(vec3(0.0, 0.0, -1.0), n);           // chrome: the rim reflects a neon sky
            float band = 0.5 + 0.5 * sin(dot(r.xy, vec2(7.0, 4.0)) * 2.0 + t * 1.6);
            vec3 sky = neon(hue + 0.35 * r.x + 0.25 * r.y + 0.3) * (0.25 + 1.1 * band * band);
            vec3 chrome = mix(vec3(0.05, 0.055, 0.08), sky, smoothstep(0.05, 0.6, length(r.xy)))
                        + lc1 * sp1 * 1.4 + lc2 * sp2 * 1.4;
            col = mix(col, chrome, w * smoothstep(0.0, 1.0, s * 3.0) * (0.35 + 0.65 * big));
        }
        col += nc * exp(-sd / (6.0 * big + 1.5)) * 0.45 * w * (0.3 + 0.7 * big);   // neon halo outside the rim
        col += mix(nc, vec3(1.0), 0.6) * exp(-sd / 0.9) * 0.5 * w * (0.4 + 0.6 * big); // tube core, outer half
        cell /= 3.0;
    }
    // slow chrome sheen sweeping across the metal
    if (!inhole) col += vec3(0.05, 0.06, 0.09) * pow(max(0.0, sin(dot(uv, vec2(0.8, 0.6)) * 3.0 - t * 0.8)), 24.0);
    col *= 1.0 - 0.35 * dot(uv, uv);        // vignette
    o = vec4(clamp(col, 0.0, 1.0), 1.0);
}
