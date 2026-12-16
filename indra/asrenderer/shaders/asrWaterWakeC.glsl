/**
 * @author chanayane@firestorm
 * Wake, pressure and aeration adapted from Sierra Water (MIT), wake.js and
 * wake-bed.js. Copyright (c) 2026 Rehan and Sierra Water contributors.
 * The MIT notice is in asrWater.glsl.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"
layout(set = 0, binding = 1) uniform sampler samplers[4];
#include "asrAtmosphere.glsl"

layout(local_size_x = 8, local_size_y = 8) in;
// Height, vertical velocity times dt, foam and entrained air. Even steps finish in A.
layout(set = 1, binding = 30, rgba32f) uniform image3D ripples;
const float DX = 0.25;
const float DT = 1.0 / 120.0;
const float C2 = 3.55 * 3.55;
const float SHORT = 1.8 / C2;
const float COURANT2 = C2 * DT * DT / (DX * DX);
// Opposite pairs, in grid cells. A longer reach than Sierra's 1.25 m separates
// the phase and group speeds at the wavelengths shed by a 3 m/s hull.
const ivec2 HOPS[4] = ivec2[4](ivec2(9, 0), ivec2(0, 9), ivec2(6, 6), ivec2(-6, 6));

float bedNode(AtmosphereRef w, ivec2 node)
{
    node = clamp(node, ivec2(0), ivec2(31));
    const uint word = w.rippleDepths[node.y * 8 + node.x / 4];
    return float((word >> uint(8 * (node.x & 3))) & 255u);
}

float columnDepth(AtmosphereRef w, vec2 p)
{
    const vec2 g = (p - w.rippleBedOrigin) * 0.5;
    const ivec2 i = ivec2(floor(g));
    const vec2 f = fract(g);
    const float d = mix(mix(bedNode(w, i), bedNode(w, i + ivec2(1, 0)), f.x),
                        mix(bedNode(w, i + ivec2(0, 1)), bedNode(w, i + 1), f.x), f.y);
    return max(0.0, (d - 32.0) / 64.0);
}

// Each end of a face computes the same flux. A dry neighbour blocks it.
float conductance(float h, float other, bool wide)
{
    if (other < 0.03)
    {
        return 0.0;
    }
    const float face = 2.0 * h * other / (h + other);
    const float k = 9.81 / C2;
    const float total = min(1.0, tanh(k * face) / tanh(k * 2.5));
    const float share = (1.0 - SHORT) * smoothstep(0.26, 1.54, face);
    return wide ? share : max(0.0, total - share);
}

// World cells are addressed modulo 256. Guard the old window even for the wide pair.
vec4 prior(ivec2 cell, ivec2 centre, int layer)
{
    if (any(greaterThanEqual(uvec2(cell - centre + 128), uvec2(256))))
    {
        return vec4(0.0);
    }
    return imageLoad(ripples, ivec3(cell & 255, layer));
}

// Laplacian of an elliptical Gaussian. The two coefficients sum to two so
// each lobe moves water out of its centre without adding volume.
float pressure(vec2 q, vec2 radius)
{
    const vec2 r2 = radius * radius;
    const vec2 p2 = q * q / r2;
    return (2.0 * dot(p2, r2.yx) / (r2.x + r2.y) - 1.0) * exp(-p2.x - p2.y);
}

void main()
{
    AtmosphereRef w = AtmosphereRef(ViewRef(push.view).atmosphere);
    const uint stepIndex = push.phase;
    const int layer = int(stepIndex & 1u);
    const ivec2 centre = ivec2(w.rippleCells.xy);
    const ivec2 old = stepIndex == 0u ? ivec2(w.rippleCells.zw) : centre;
    const ivec2 offset = ivec2(gl_GlobalInvocationID.xy) - 128;
    const ivec2 cell = centre + offset;
    const ivec3 dst = ivec3(cell & 255, 1 - layer);
    const vec2 p = (vec2(cell) + 0.5) * DX;
    const vec2 edge = abs(vec2(offset) + 0.5) / 256.0;
    const float rim = 1.0 - smoothstep(0.395, 0.498, max(edge.x, edge.y));
    const bool bed = w.rippleActive == 2u;
    const float h = bed ? columnDepth(w, p) : 3.0;
    if (rim <= 0.0 || h < 0.03)
    {
        imageStore(ripples, dst, vec4(0.0));
        return;
    }

    const vec4 state = prior(cell, old, layer);
    const ivec2 hop = HOPS[(w.rippleBand + stepIndex) & 3u];
    vec3 neighbours = vec3(0.0);
    float flux = 0.0;
    for (int j = 0; j < 4; ++j)
    {
        const ivec2 d = ivec2(j == 0 ? 1 : j == 1 ? -1 : 0, j == 2 ? 1 : j == 3 ? -1 : 0);
        const vec3 n = prior(cell + d, old, layer).xyz;
        neighbours += n;
        if (bed && h < 3.0)
        {
            flux += conductance(h, columnDepth(w, p + DX * vec2(d)), false) * (n.x - state.x);
        }
    }
    const vec3 lap = neighbours - 4.0 * state.xyz;
    if (!bed || h >= 3.0)
    {
        flux = SHORT * lap.x;
    }
    float broad = 0.0;
    for (int signIndex = -1; signIndex <= 1; signIndex += 2)
    {
        const ivec2 d = signIndex * hop;
        float weight = 1.0 - SHORT;
        if (bed)
        {
            const vec2 reach = DX * vec2(d);
            weight = conductance(h, columnDepth(w, p + reach), true);
            // Do not jump a dry bank with the long stencil.
            weight *= smoothstep(0.03, 0.26, columnDepth(w, p + 0.5 * reach));
        }
        broad += weight * (prior(cell + d, old, layer).x - state.x);
    }
    const float shoal = 1.0 - smoothstep(0.46, 1.96, h);
    const float drag = 1.0 - smoothstep(0.13, 0.68, h);
    // Sierra's 60 Hz damping and diffusion converted to 120 Hz.
    float velocity = (0.9927 - 0.0035 * shoal - 0.048 * drag * drag) * state.y + 0.005 * lap.y
                   + COURANT2 * (flux + 2.0 * broad / dot(vec2(hop), vec2(hop)));
    // Scale diffusion with inverse cell area to keep the narrow trails distinct.
    float foam = state.b + 0.005 * lap.z;
    float air = state.a;
    const float lag = w.rippleLag + float(w.rippleSteps - stepIndex - 1u) * DT;
    const float time = w.spectrumClock - lag;
    for (uint i = 0u; i < w.rippleSourceCount; ++i)
    {
        const vec4 motion = w.rippleSources[i].motion;
        const vec2 delta = p - motion.xy + lag * motion.zw;
        const vec4 hull = w.rippleSources[i].hull;
        const float reach = 2.5 * hull.z + 1.0;
        if (dot(delta, delta) > reach * reach)
        {
            continue;
        }
        const vec4 load = w.rippleSources[i].load;
        const float speed = load.z;
        const float moving = speed / (speed + 0.38);
        const float draft = min(load.x, h);
        const vec2 right = vec2(hull.y, -hull.x);
        const vec2 q = vec2(dot(delta, right), dot(delta, hull.xy));
        if (load.w > 0.5)
        {
            // Leave headroom above the viewer's 3.2 m/s walk. Fast strokes
            // churn small patches of surface froth without a propeller plume.
            const float r2 = dot(q, q) / (hull.w * hull.w);
            const float stroke = 1.0 + 0.46 * sin(8.4 * time + float(i));
            const float body = exp(-r2);
            const float contact = min(draft / 0.35, 1.0) * stroke * body;
            const float stride = mix(0.5, 1.0, smoothstep(3.2, 4.5, speed));
            velocity += 0.0015 * stride * moving * (r2 - 1.0) * contact;
            foam += 0.085 * smoothstep(3.5, 5.5, speed) * contact * (1.0 - foam);
            continue;
        }
        const float lengthHalf = hull.z;
        const float beam = hull.w;
        const float x = abs(q.x) / beam;
        const float y = q.y / lengthHalf;
        if (x > 3.5 || y > 1.8 || y < -2.5)
        {
            continue;
        }
        // Length Froude response peaks near hull speed. Keep a low-speed displacement
        // term so slow paddling and drifting objects shed small waves too.
        const float head = speed * speed / 9.81;
        const float f2 = head / (2.0 * lengthHalf);
        const float critical = head / h - 1.0;
        const float response = moving * (0.32 + 0.68 / (1.0 + 24.0 * (f2 - 0.16) * (f2 - 0.16)))
                             * (1.0 + 0.026 * shoal / (1.0 + 5.0 * critical * critical));
        const float trim = load.y / max(load.x, 0.05);
        const vec2 ratios = clamp(vec2(1.0 - 0.5 * trim, 1.0 + 0.8 * trim), vec2(0.4, 0.52), vec2(1.4, 1.45));
        const vec2 bow = max(vec2(0.30), vec2(0.66 * beam, 0.36 * lengthHalf));
        const vec2 stern = max(vec2(0.30), vec2(0.87 * beam, 0.23 * lengthHalf));
        const float fore = pressure(q - vec2(0.0, 0.585 * lengthHalf), bow);
        const float aft = pressure(q + vec2(0.0, 0.88 * lengthHalf), stern);
        velocity += min(draft / 0.28, 2.0) * response * (0.00104 * ratios.x * fore + 0.00096 * ratios.y * aft);

        // Backtrace only the local stern jet and outward sheets, leaving the old trail fixed.
        const float drive = smoothstep(0.25, 3.0, speed);
        const float astern = -y - 1.0;
        const float jet = drive * exp(-3.0 * x * x) * smoothstep(-0.3, 0.1, astern) * (1.0 - smoothstep(0.1, 1.5, astern));
        const float sheet = drive * smoothstep(0.3, 0.9, x) * (1.0 - smoothstep(1.25, 3.5, x))
                          * smoothstep(-0.4, 0.2, astern) * (1.0 - smoothstep(0.5, 1.5, astern));
        if (jet + sheet > 0.003)
        {
            const vec2 from = (2.93 * jet * hull.xy - sign(q.x) * (1.92 * sheet + 0.68 * jet) * right) * (DT / DX);
            const ivec2 d = ivec2(sign(from));
            const vec2 ax = prior(cell + ivec2(d.x, 0), old, layer).ba;
            const vec2 ay = prior(cell + ivec2(0, d.y), old, layer).ba;
            const vec2 carried = state.ba + abs(from.x) * (ax - state.ba) + abs(from.y) * (ay - state.ba);
            foam = mix(foam, carried.x, 0.9);
            air = carried.y;
        }
        const vec2 rail = vec2((x - 0.92) * 3.0, (y - 0.24) * 2.74);
        const vec2 screw = vec2(1.61 * x, (y + 1.14) * 3.17);
        const float pulse = sin(7.9 * time + 2.3 * q.x);
        foam += 0.092 * drive * exp(-dot(rail, rail)) * (1.0 + 0.18 * pulse) * (1.0 - foam);
        air += drive * exp(-dot(screw, screw)) * (0.084 + 0.04 * pulse) * (1.0 - air);
    }
    const float wet = rim * smoothstep(0.03, 0.16, h);
    velocity = clamp(velocity * wet, -0.02, 0.02);
    const float amplitude = min(0.195, 0.34 * h);
    const float height = clamp(state.x + velocity, -amplitude, amplitude);
    const float breaker = smoothstep(0.005, 0.021, -lap.x) * smoothstep(0.012, 0.084, height);
    // Crests only surface air already entrained by hulls.
    const float rising = (0.014 + 0.003 * shoal + 0.0045 * breaker) * air;
    foam += rising * (1.0 - foam);
    imageStore(ripples, dst, wet * vec4(height, velocity, clamp(foam * 0.983, 0.0, 1.0), air * 0.977));
}
