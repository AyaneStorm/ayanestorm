/**
 * asrProbes.glsl
 * Reflection probes' data, shared by the passes making them and the shading reading them.
 * Included after asrSceneCommon.glsl. Design: doc/ayanestorm-new-renderer-probes.md.
 *
 * A probe's surroundings (color, normal, distance) are kept in a buffer, six faces of
 * PROBE_FACE texels. Its light, made from them, is octahedral in its tile of one atlas:
 * level 0 on the left, the rougher levels down its right side, each with a border texel so
 * that filtering never crosses into a neighbor. Its diffuse light is harmonics.
 */
// As asrprobes.h.
const uint PROBE_SLOTS = 64u;
const uint PROBE_FACE = 64u;
const uint PROBE_LIST = 131072u;
const uint PROBE_DEPTH = 16u;        // texels across the blurred distances
const float PROBE_DEPTH_FAR = 32.0;  // metres they hold at most: past any point a probe lights
const uint PROBE_LEVELS = 5u;
const uint PROBE_LEVEL0 = 128u;
const uvec2 PROBE_TILE = uvec2(192u, 128u);
const uint PROBE_TILES_ACROSS = 8u;
const ivec3 PROBE_GRID = ivec3(16, 16, 8);
const float PROBE_CELL = 16.0;
const float PROBE_RADIUS = 16.0;
const uint PROBE_NONE = 0xFFu;
const float PROBE_FAR = 128.0;  // metres captured
const float PROBE_SPHERE = 1.0; // a manual probe's shape
const float PROBE_BOX = 2.0;

// GpuProbes
layout(buffer_reference, std430) readonly buffer ProbesRef
{
    vec4 gridOrigin;    // w: the planar reflection's water height
    vec4 capture;       // xyz: where the probe being captured stands; w: its near clip
    uint64_t work;      // ProbeWorkRef
    uint64_t planar;    // PlanarRef: the water's planar reflection this frame, 0 without one
    vec4 positions[PROBE_SLOTS];
    vec4 volumes[PROBE_SLOTS * 4u]; // manual probes: rows taking the world to the unit cube or sphere, then PROBE_SPHERE or PROBE_BOX, its ambient's scale, its radius
    uvec2 manual[16 * 16 * 8];      // a bit per slot whose manual probe reaches the cell
    uint grid[16 * 16 * 8];
};

layout(buffer_reference, std430) buffer ProbeWorkRef
{
    uint vertexCount; // the capture's indirect draw
    uint instanceCount;
    uint firstVertex;
    uint firstInstance;
    uvec2 harmonics[PROBE_SLOTS * 9u]; // rgb as half floats: every pixel reads them, so half the bytes
    vec2 depths[PROBE_SLOTS * PROBE_DEPTH * PROBE_DEPTH]; // octahedral, with a border: the blurred distance and its square's
    uvec2 list[PROBE_LIST]; // instance, its face at SHADOW_VIEW_SHIFT; cluster
    uint surfaces[];        // [slot][plane][face][y][x]: color (a: the sun's and moon's light reaching it, 4 bits each), normal (a: emissive), distance (0: nothing there)
};

// The water's planar reflection (doc/ayanestorm-new-renderer-water-planar.md): the main view
// mirrored by the water plane, drawn by the probes' passes at half the screen's size into set
// 1's 35 to 37 (asrProbeF.glsl: color, normal, distance from the mirrored eye, 0 for nothing
// there). Then its light, exposed, by lightReflection() in asrWater.glsl: a plane of words of
// two half floats, red and green, then one of blue and the cover.
layout(buffer_reference, std430) buffer PlanarRef
{
    uint words[];
};

const uint PROBE_CULL_PLANAR = 2u; // push.phase of the cull and the draw: the planar reflection

uvec2 planarSize(ViewRef view)
{
    return (uvec2(view.pixelSize.xy) + 1u) / 2u;
}

// The mirrored eye: the camera under the water plane.
vec3 planarEye(ViewRef view, float height)
{
    return vec3(view.camera.xy, 2.0 * height - view.camera.z);
}

vec3 probeAxis(uint i)
{
    return vec3(i % 3u == 0u, i % 3u == 1u, i % 3u == 2u);
}

// A direction's place on a face: xy from -1 to 1, z how far along the face's direction.
vec3 probeFacePlace(uint face, vec3 p)
{
    const uint axis = face >> 1;
    return vec3(p[(axis + 1u) % 3u], p[(axis + 2u) % 3u], (face & 1u) != 0u ? -p[axis] : p[axis]);
}

uint probeFaceOf(vec3 d)
{
    const vec3 a = abs(d);
    const uint axis = a.x >= a.y && a.x >= a.z ? 0u : a.y >= a.z ? 1u : 2u;
    return axis * 2u + (d[axis] < 0.0 ? 1u : 0u);
}

uint probeSurfaceWord(uint slot, uint plane, uint face, uvec2 texel)
{
    return ((slot * 3u + plane) * 6u + face) * PROBE_FACE * PROBE_FACE + texel.y * PROBE_FACE + texel.x;
}

// The capture's texel towards a direction: its word in the first plane; planes are
// 6 * PROBE_FACE^2 words apart.
uint probeSurfaceAt(uint slot, vec3 d)
{
    const uint face = probeFaceOf(d);
    const vec3 p = probeFacePlace(face, d);
    const uvec2 texel = uvec2(clamp((p.xy / p.z * 0.5 + 0.5) * float(PROBE_FACE), vec2(0.0), vec2(float(PROBE_FACE) - 1.0)));
    return probeSurfaceWord(slot, 0u, face, texel);
}

const uint PROBE_PLANE_WORDS = 6u * PROBE_FACE * PROBE_FACE;

// The sun's and the moon's shadow maps around the probe being captured, kept after every
// probe's surfaces: the sun's, then the moon's. What they tell goes into the surfaces' color
// words, so one pair serves every probe.
const uint PROBE_SHADOW_MAPS = 2u;
const uint PROBE_SHADOW_SIZE = 384u;     // as asrprobes.h
const float PROBE_SHADOW_REACH = 32.0;   // metres either side of the probe
const float PROBE_SHADOW_DEPTH = 192.0;  // metres towards the light and away from it
const uint PROBE_CULL_SHADOWS = 1u;      // push.phase of the cull and the draw: the maps, not the capture

vec3 probeShadowLight(uint map)
{
    ExposureRef e = ExposureRef(ViewRef(push.view).exposure);
    const vec3 light = map == 0u ? e.sunDirection : e.moonDirection;
    return dot(light, light) > 0.5 ? light : vec3(0.0, 0.0, -1.0); // a sky without it: below, so nothing is drawn
}

// A point (from the probe) on a map: xy from -1 to 1, z its depth, larger nearer the light.
vec3 probeShadowPlace(vec3 light, vec3 p)
{
    const vec3 side = normalize(cross(abs(light.z) < 0.9 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0), light));
    const vec3 up = cross(light, side);
    return vec3(vec2(dot(p, side), dot(p, up)) / PROBE_SHADOW_REACH, 0.5 + dot(p, light) / (2.0 * PROBE_SHADOW_DEPTH));
}

uint probeShadowWord(uint map, uvec2 texel)
{
    return PROBE_SLOTS * 3u * PROBE_PLANE_WORDS + (map * PROBE_SHADOW_SIZE + texel.y) * PROBE_SHADOW_SIZE + texel.x;
}

// Octahedral: the whole sphere on a square from -1 to 1.
vec2 probeOctahedral(vec3 d)
{
    const vec3 n = d / (abs(d.x) + abs(d.y) + abs(d.z));
    return n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
}

// A texel's direction; border texels continue over the edge, to the other half's.
vec3 probeTexelDirection(uvec2 texel, uint size)
{
    vec2 p = (vec2(texel) - 0.5) / float(size - 2u) * 2.0 - 1.0;
    if (abs(p.x) > 1.0)
    {
        p = vec2(sign(p.x) * (2.0 - abs(p.x)), -p.y);
    }
    if (abs(p.y) > 1.0)
    {
        p = vec2(-p.x, sign(p.y) * (2.0 - abs(p.y)));
    }
    return octahedralDecode(p.x, p.y);
}

uvec2 probeLevelOrigin(uint slot, uint level)
{
    const uvec2 tile = uvec2(slot % PROBE_TILES_ACROSS, slot / PROBE_TILES_ACROSS) * PROBE_TILE;
    // Levels 1, 2, 3, 4 are 64, 32, 16 and 8 across, stacked.
    return level == 0u ? tile : tile + uvec2(PROBE_LEVEL0, PROBE_LEVEL0 - (PROBE_LEVEL0 >> (level - 1u)));
}

// Where a level shows a direction, in atlas texels.
vec2 probeLevelPlace(uint slot, uint level, vec3 d)
{
    const float size = float(PROBE_LEVEL0 >> level);
    return vec2(probeLevelOrigin(slot, level)) + 1.0 + (probeOctahedral(d) * 0.5 + 0.5) * (size - 2.0);
}
