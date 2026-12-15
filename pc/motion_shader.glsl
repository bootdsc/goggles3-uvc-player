#version 330
// 100 Hz motion test. Every element moves by a whole step per frame, so a panel that shows
// all 100 frames looks smooth and steady, and one that drops or repeats frames shows it.
// The sender passes t = frame / 100 exactly for this pattern.
uniform vec2 res;
uniform float t;
out vec4 o;

float box(vec2 p, vec2 a, vec2 b) { return step(a.x, p.x) * step(p.x, b.x) * step(a.y, p.y) * step(p.y, b.y); }

void main() {
    vec2 p = vec2(gl_FragCoord.x, res.y - gl_FragCoord.y);       // pixels, y down
    int k = int(floor(t * 100.0 + 0.5));                          // frame number
    vec3 c = vec3(0.04);                                          // dark background

    // 1. Flicker patches: bit 0, 1, 2 of the frame number (50, 25, 12.5 Hz). At 100 Hz the
    //    first one blends to an even grey; dropped or repeated frames make it beat and flash.
    for (int b = 0; b < 3; b++) {
        vec2 a = vec2(160.0 + 330.0 * float(b), 120.0);
        float on = float((k >> b) & 1);
        c = mix(c, vec3(on), box(p, a, a + vec2(260.0)));
    }

    // 2. Chase row: 10 cells, one lit per frame (each cell 10 times a second).
    for (int i = 0; i < 10; i++) {
        vec2 a = vec2(160.0 + 160.0 * float(i), 450.0);
        float lit = float(k % 10 == i);
        c = mix(c, mix(vec3(0.12), vec3(0.0, 1.0, 1.0), lit), box(p, a, a + vec2(140.0, 90.0)));
    }

    // 3. Second hand: 100 cells, one lit per frame, one sweep per second.
    for (int i = 0; i < 100; i++) {
        vec2 a = vec2(160.0 + 16.0 * float(i), 580.0);
        float lit = float(k % 100 == i);
        c = mix(c, mix(vec3(0.12), vec3(1.0, 0.1, 0.8), lit), box(p, a, a + vec2(12.0, 60.0)));
    }

    // 4. Moving bars: 10, 20 and 30 px per frame (1000, 2000, 3000 px a second), wrapping.
    for (int s = 0; s < 3; s++) {
        float y0 = 690.0 + 120.0 * float(s);
        float speed = 10.0 * float(s + 1);
        float x = mod(float(k) * speed, res.x + 200.0) - 100.0;
        float band = box(p, vec2(0.0, y0), vec2(res.x, y0 + 100.0));
        c = mix(c, vec3(0.08), band);
        c = mix(c, vec3(1.0), band * box(p, vec2(x, y0), vec2(x + 16.0, y0 + 100.0)));
    }
    o = vec4(c, 1.0);
}
