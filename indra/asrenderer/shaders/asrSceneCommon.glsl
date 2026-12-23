/**
 * asrSceneCommon.glsl
 * What every scene shader shares. The structs mirror the Gpu* structs of asrscene.h.
 * Everything is reached through device addresses given in push constants, so tables
 * and geometry chunks need no binding, and one source runs on Vulkan and Metal.
 */
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

const uint LISTS = 24;
const uint BLENDED_KIND = 4u;   // the first blended kind; see sceneKind()
const uint BLENDED_LISTS = 8u;
const uint PYRAMID_LEVELS = 16;

const uint INSTANCE_FLIPPED = 1u;
const uint INSTANCE_DOUBLE_SIDED = 2u;
const uint INSTANCE_MASKED = 4u;
const uint INSTANCE_SKINNED = 8u;
const uint INSTANCE_BOUND = 16u;
const uint INSTANCE_BLENDED = 32u;
const uint INSTANCE_HUD = 64u;
const uint INSTANCE_MOVING = 1u << 18;
const uint INSTANCE_FACE_SELECTED = 1u << 19;
const uint INSTANCE_SHADOW_TWIN = 1u << 24; // asrscene.h
const uint INSTANCE_OUTLINE_SHIFT = 20u; // 4 bits, SELECTION_COLOR_*, 0: not outlined
const uint INSTANCE_OUTLINE_MASK = 15u << INSTANCE_OUTLINE_SHIFT;
const uint INSTANCE_SELECTION = INSTANCE_OUTLINE_MASK | INSTANCE_FACE_SELECTED;
const uint SELECTION_COLOR_FACE = 0u; // GpuSceneView::selectionColors, see asrscene.h
const uint SELECTION_COLOR_TRANSIENT = 5u;
const uint INSTANCE_RANK_SHIFT = 8u;
const uint INSTANCE_RANK_MAX = 1023u;

struct Instance
{
    vec4 rows[3];
    vec4 lod; // xyz is what LOD measures from, and w the object's size
    uint geometry;
    uint material;
    uint flags;
    uint binding; // with INSTANCE_BOUND
    vec4 cull; // the draw distance's sphere, the whole linkset: w 0 means the instance's own
};

// Avatars: see asrscene.h and asrSceneSkinC.glsl.
const uint BINDING_ATTACHED = 1u;
const uint BINDING_SKINNED = 2u;
const uint SKIN_BLOCK = 64u; // vertices a skin workgroup deforms, SKIN_BLOCK in asrscene.h
const uint SKELETON_PARKED = 1u;
const uint SKELETON_FULL_DETAIL = 2u; // asrscene.h

struct Rows
{
    vec4 r[3]; // an affine matrix, three rows
};

struct Joint
{
    Rows newest;
    Rows previous;
    vec4 rotationDelta;
    Rows predicted;
    uint skeleton;
    uint unused[3];
};

struct Skeleton
{
    vec3 boxCenter; // the joints' cube: see bindingBox()
    float boxScale;
    uint firstJoint;
    uint jointCount;
    uint time;
    uint previousTime;
    float maxLead;
    float stretch;
    float minLead;
    uint flags;
};

struct PaletteJob
{
    uint joint;
    uint matrix;
    uint skeleton;
    uint unused;
};

struct Binding
{
    uint kind;
    uint instance;
    uint skeleton;
    uint palette;     // skinned: first palette entry; attached: its joint
    uint matrix;
    uint source;
    uint target;
    uint targetEntry;
    vec4 lod;
    vec4 sourceBox;
    uint positions;
    uint chosen;
    uint firstBlock;
    uint groupCapacity;
    uint64_t weights;
    uint morph;
    float reach;
    uint firstClusterBlock;
    uint skinDemand;
    uint twin;   // GpuBinding::twin
    uint twinOf; // GpuBinding::twinOf
    vec4 lodWidth; // GpuBinding::lodWidth
};

struct Morph
{
    uint firstVertex;
    uint vertexCount;
    uint weights;
    uint masks;
    uint outputIndex;
    float normalSoften;
    float bound;
    uint unused;
};

// GpuSceneView::skinTables, in SceneTable order.
const uint SKIN_TABLE_SKELETONS = 0u;
const uint SKIN_TABLE_JOINTS = 1u;
const uint SKIN_TABLE_MATRICES = 2u;
const uint SKIN_TABLE_PALETTE_JOBS = 3u;
const uint SKIN_TABLE_PALETTE = 4u;
const uint SKIN_TABLE_BINDINGS = 5u;
const uint SKIN_TABLE_BLOCKS = 6u;
const uint SKIN_TABLE_POSITIONS = 7u;
const uint SKIN_TABLE_MORPHS = 8u;
const uint SKIN_TABLE_MORPH_VERTICES = 9u;
const uint SKIN_TABLE_MORPH_DELTAS = 10u;
const uint SKIN_TABLE_MORPH_WEIGHTS = 11u;
const uint SKIN_TABLE_MORPHED_POSITIONS = 12u;
const uint SKIN_TABLE_MORPHED_ATTRIBUTES = 13u;
const uint SKIN_TABLE_MORPH_WORK = 14u;
const uint SKIN_TABLE_CLUSTER_BLOCKS = 15u;

struct Geometry
{
    uint firstGroup;
    uint groupCount; // 0 when its clusters are tested directly
    uint skinJoints;
    float radius;
    uint firstCluster;
    uint clusterCount;
    uint coarser;
    float coarserAt;
    uint buckets[4]; // GpuGeometry::buckets
};
const uint GEOMETRY_WORDS = 12u; // sizeof(GpuGeometry) / 4, for writers of single words
const uint GEOMETRY_RADIUS_WORD = 3u;

struct Cluster
{
    vec3 center;
    float radius;
    uint cone;
    uint triangles;
    uint64_t indices;
    uint64_t positions;
    uint64_t attributes;
};

// Stored in the cluster table, just before the clusters of its geometry.
struct ClusterGroup
{
    vec3 center;
    float radius;
    uint cone;
    uint firstCluster;
    uint clusterCount;
    uint unused[5];
};

struct MaterialMap
{
    vec3 uvRow0;
    uint texture;
    vec3 uvRow1;
    float unused;
};

struct Material
{
    vec4 color;
    vec3 uvRow0;
    uint texture;
    vec3 uvRow1;
    float alphaCutoff;
    vec3 planarScale;
    uint mapping; // MATERIAL_*
    vec3 planarOffset;
    uint flags;   // MATERIAL_FLAG_*
    MaterialMap maps[3]; // MATERIAL_MAP_*
    vec4 specular;       // legacy: sRGB colour and glossiness
    float envIntensity;  // legacy
    float glow;          // GpuMaterial::glow
    float metallic;  // MATERIAL_FLAG_PBR: glTF factors, times the ORM map's blue and green
    float roughness;
    vec4 emissive; // linear glTF emissive factor in RGB
};

const uint MATERIAL_MAP_NORMAL = 0u;
const uint MATERIAL_MAP_SPECULAR = 1u;
const uint MATERIAL_MAP_EMISSIVE = 2u;
const uint MATERIAL_FLAG_NORMAL_MAP = 1u;
const uint MATERIAL_FLAG_SPECULAR_MAP = 2u;
const uint MATERIAL_FLAG_FULLBRIGHT = 4u;
const uint MATERIAL_FLAG_EMISSIVE_ALPHA = 8u;
const uint MATERIAL_FLAG_BUMP_IMAGE = 16u;
const uint MATERIAL_FLAG_BUMP_BRIGHTNESS = 32u;
const uint MATERIAL_FLAG_BUMP_DARKNESS = 64u;
const uint MATERIAL_FLAG_LINEAR_COLOR = 128u; // asrscene.h
const uint MATERIAL_FLAG_ANIMATED_UV = 256u;
const uint MATERIAL_FLAG_PBR = 512u; // glTF metallic-roughness; maps[MATERIAL_MAP_SPECULAR] is ORM

const uint MATERIAL_FACE_UV = 0u;
const uint MATERIAL_PLANAR = 1u;
const uint MATERIAL_TERRAIN = 2u; // texture is a terrain's id

struct TerrainLayer
{
    vec3 uvRow0;
    uint texture;
    vec3 uvRow1;
    uint unused;
    vec4 color;
};

const uint TERRAIN_LAYERS = 4u;
const uint TERRAIN_TEXTURES = 0u;
const uint TERRAIN_MATERIALS = 1u;

struct Terrain
{
    TerrainLayer layers[TERRAIN_LAYERS];
    uint ramp;
    uint kind;
    uint planes;
    float sharpness;
};

struct ListEntry
{
    uint instance;
    uint cluster;
};

layout(buffer_reference, std430) readonly buffer ViewRef
{
    mat4 viewProjection;
    vec4 camera;
    vec4 planes[6];
    vec4 pixelSize;
    vec4 viewRows[3];
    vec4 previousRows[3];
    vec4 projection;
    vec4 previousProjection;
    uint listBase[LISTS];
    uint pyramidOffset[PYRAMID_LEVELS];
    uint instanceEnd;
    uint pyramidLevels;
    float farClip;
    uint feedback; // texture feedback: (window << 4) | the place sampled in each 4 by 4 block, 0 when off
    uint visibleEnd; // entries of the visible list and of the two tables, for the resolve's checks
    uint clusterEnd;
    uint materialEnd;
    uint groupEnd;   // entries of the group list; the retest list holds visibleEnd + groupEnd + instanceEnd
    uint64_t skinTables[16];
    uint64_t drawOnly; // not 0: a bit per skeleton, and only instances bound to one set are drawn
    uint time;
    uint paletteEnd;
    uint bindingEnd;
    uint blockEnd;
    uint morphWorkEnd;
    uint jointEnd;
    uint skinAudit;
    uint clusterBlockEnd;
    uint debugView; // DEBUG_VIEW_*
    uint selectionEnd; // GpuSceneView::selectionEnd
    uint64_t selection;
    uint hiddenSelections;
    float outlineWidth;
    vec4 selectionColors[9]; // SELECTION_COLOR_* in asrscene.h
    uint64_t atmosphere;     // AtmosphereRef in asrAtmosphere.glsl
    uint64_t exposure;       // ExposureRef below
    float userExposure;      // RenderExposure
    float toneMix;           // RenderTonemapMix
    uint toneMapper;         // TONE_MAPPER_*
    float bloomStrength;     // ASRendererBloomStrength
    float glowStrength;      // RenderGlowStrength, 0 with RenderGlow off
    float exposureAdaptation; // ASRendererExposureAdaptation
    uint64_t resolveTiles;   // ResolveTilesRef below
    uint shadowListEnd;      // the pool: GpuShadowViews::listStart places the lists in it
    uint shadowGroupEnd;
    uint shadowCascades;
    float shadowDistance;
    uint64_t shadowViews;    // ShadowViewsRef below
    uint64_t shadowLists;
    float shadowResolution;
    uint shadowDirtyCount;
    uint64_t shadowDirty;    // vec4 spheres: GpuSceneView::shadowDirty
    float shadowLightStep;
    uint shadowUpdate;       // GpuSceneView::shadowUpdate
    uint64_t instanceLods;   // see selectLod() in asrSceneCullC.glsl
    uint64_t lodProposals;   // GpuSceneView::lodProposals
    uint64_t shadowReach;    // GpuSceneView::shadowReach: see reachShadows() in asrSceneCullC.glsl
    uint64_t contactShadows; // ContactShadowsRef in asrContactShadows.glsl
    float anisotropy;        // GpuSceneView::anisotropy
    uint selectionStamp; // GpuSceneView::selectionStamp
    uint retestEnd;      // GpuSceneView::retestEnd
    float shadowLodTexels; // GpuSceneView::shadowLodTexels
    uint shadowDue;        // GpuSceneView::shadowDue
    float glowDelta;       // sample spacing for the SL glow kernel
    uint64_t probes;       // ProbesRef in asrProbes.glsl
    float aoRadius;        // GpuSceneView::aoRadius and the three after it
    float aoPower;
    float aoThickness;
    uint aoLayout;
    uint64_t lights;       // LightsRef in asrLights.glsl
    float cameraLodPixels; // GpuSceneView::cameraLodPixels: asrSceneSkinC.glsl's cameraLod()
    uint waterGate;        // WATER_GATE_* (asrscene.h)
    uint waterGatePad[2];
    vec4 centre;           // GpuSceneView::centre: where the view axis falls in ndc, then the pyramid's
    vec4 whole;            // GpuSceneView::whole: the whole picture's focal lengths and size
    vec4 cursor;           // GpuSceneView::cursor: the pixel under the mouse, then its place in the view
};

const uint AO_HALF = 1u << 24; // in aoLayout

// Shadow views, as GpuShadowViews: the shadow fit pass writes them, the cull, the shadow draw
// and every shadow reader read them.
const uint SHADOW_CASCADES = 5u;
const uint SHADOW_DEMAND_WORDS = (SHADOW_CASCADES + 1u) / 2u; // asrscene.h: a texture slot's words in ShadowViewsRef::demand
const uint SHADOW_VIEW_SHIFT = 26u;
const uint SHADOW_INSTANCE_MASK = (1u << SHADOW_VIEW_SHIFT) - 1u;
const uint SHADOW_LIGHT_NONE = 0u;
const uint SHADOW_LIGHT_SUN = 1u;
const uint SHADOW_LIGHT_MOON = 2u;
struct ShadowView
{
    mat4 viewProjection;  // camera-relative world to clip; depth 1 towards the light
    vec4 planes[6];       // camera-relative
    vec4 lightDirection;  // towards the light; w: metres per texel
    float depthRange;     // metres from depth 0 to depth 1
    uint layer;
    ivec2 origin;         // GpuShadowView: the static cache's window and state
    ivec2 previousOrigin;
    float depthOrigin;
    float lodScale;
    uint valid;
    uint rect[3];         // GpuShadowView::rect: a local map's corner and size in its layer; size 0: a cascade
};
const uint MAX_SHADOW_VIEWS = 32u;
const uint SHADOW_LOCAL_LAYERS = 4u;
const uint SHADOW_LAYERS = SHADOW_CASCADES + SHADOW_LOCAL_LAYERS;
const uint MAX_LOCAL_SHADOWS = MAX_SHADOW_VIEWS - SHADOW_CASCADES;
const uint SHADOW_LOCAL_CELLS = 8u;   // asrscene.h
const float SHADOW_LOCAL_NEAR = 0.1;
// Texels a local lookup reads around its point: asr_shadow_local()'s 2 texel box, its 1.5
// texel normal offset, and one to spare. The sun's SHADOW_RECEIVER_REACH (39) marked nearly
// a whole small square, so every avatar under a projector was drawn into it.
const float SHADOW_LOCAL_REACH = 4.5;

// Texels across a view's map: its square's, or a whole layer for a cascade.
float shadowViewSize(ShadowView shadow, float layerSize)
{
    return shadow.rect[2] != 0u ? float(shadow.rect[2]) : layerSize;
}

// A camera-relative point in a shadow view: xy in texels of its own map (0 to its size), z
// the metres a texel covers there, w its clip w (> 0 in front of a local light). Cascades are
// orthographic (w 1, so z is lightDirection.w), local views perspective.
vec4 shadowViewPoint(ShadowView shadow, vec3 relative, float size)
{
    const vec4 clip = shadow.viewProjection * vec4(relative, 1.0);
    const float w = max(clip.w, 1e-4);
    return vec4((clip.xy / w * 0.5 + 0.5) * size, shadow.lightDirection.w * w, clip.w);
}

// A local view's projection scales its axes apart (1 / tan of each half angle): its rows'
// lengths. lightDirection.w is the wider texel; a rectangular projector's other is narrower.
vec2 shadowLocalScales(ShadowView shadow)
{
    const mat4 m = shadow.viewProjection;
    return vec2(length(vec3(m[0][0], m[1][0], m[2][0])), length(vec3(m[0][1], m[1][1], m[2][1])));
}

// A sphere's bounds in a view's map, in texels: x low, x high, y low, y high. A cascade's are
// its centre +- radius over the texel. A local view's take each axis at its own scale, the box
// of the sphere (across +- radius, over depth -+ radius), so a rectangular projector's narrow
// side is covered too. Local views: only for spheres clear of the apex (w > radius).
vec4 shadowSphereTexels(ShadowView shadow, vec3 relative, float radius, float size)
{
    const vec4 clip = shadow.viewProjection * vec4(relative, 1.0);
    if (shadow.rect[2] == 0u)
    {
        const vec2 at = (clip.xy * 0.5 + 0.5) * size;
        const float reach = radius / shadow.lightDirection.w;
        return vec4(at.x - reach, at.x + reach, at.y - reach, at.y + reach);
    }
    const vec2 across = radius * shadowLocalScales(shadow);
    const float nearW = max(clip.w - radius, 1e-4);
    const float farW = clip.w + radius;
    const vec2 low = min((clip.xy - across) / nearW, (clip.xy - across) / farW);
    const vec2 high = max((clip.xy + across) / nearW, (clip.xy + across) / farW);
    return vec4((low.x * 0.5 + 0.5) * size, (high.x * 0.5 + 0.5) * size, (low.y * 0.5 + 0.5) * size, (high.y * 0.5 + 0.5) * size);
}

// A shadow twin's widest mean triangle, in texels of the view it casts into, at least
// (GpuSceneView::shadowLodTexels raises it): asrSceneSkinC.glsl's shadowLod().
const float SHADOW_LOD_TEXELS = 2.0;

// A view's narrowest texel at distance w along its light, metres: a cascade's texel, a local
// view's along its narrow axis.
float shadowNarrowTexel(ShadowView shadow, float w)
{
    if (shadow.rect[2] == 0u)
    {
        return shadow.lightDirection.w;
    }
    const vec2 scales = shadowLocalScales(shadow);
    return shadow.lightDirection.w * w * min(scales.x, scales.y) / max(scales.x, scales.y);
}
const uint SHADOW_TILES = 32u;
const uint SHADOW_DEMAND_SLOTS = 65536u; // GpuShadowViews::demand
const float SHADOW_FILTER_TEXELS = 24.0;  // asr_shadow_sun()'s widest search and filter radius, texels
const float SHADOW_MIN_RADIUS = 0.01;     // metres: the narrowest edge's filter radius (asrShadow.glsl)
const float SHADOW_MIN_RADIUS_TEXELS = 12.0; // at most, in texels: a short ASRendererShadowDistance gives finer texels
// At least, in texels: where a cascade's texels are wider than SHADOW_MIN_RADIUS (cascade 1 at
// 2 m: about 6 mm), a narrower filter shows the map's texel outline as stairs on every edge
// (viewer, zoomed out, 1 December 2026).
const float SHADOW_MIN_RADIUS_FLOOR = 2.0;
const float SHADOW_TENT_RADIUS = 3.0;     // texels: the widest tent asr_shadow_sun()'s 4 by 4 gathers hold
// Texels a receiver moves along its normal at most: the minimum filter radius and one more,
// times the sine of the light's angle to the normal (asrShadow.glsl's shadowPlace()).
const float SHADOW_NORMAL_OFFSET = SHADOW_MIN_RADIUS_TEXELS + 1.0;
const float SHADOW_FILTER_MARGIN = SHADOW_FILTER_TEXELS + 2.0; // what a point's filter reads around it, texels
const float SUN_SHADOW_BLUR_MAX = 8.0; // pixels: the screen blur's widest radius (asrSunShadowBlurC.glsl)
const float SUN_SHADOW_BLUR_MIN = 4.0; // pixels: the narrowest, every edge (asrSceneResolve.glsl's storeSunShadow())
const float SHADOW_SPLIT_BLEND = 0.1; // the share of a view slice, at its far end, blended into the next cascade (asr_shadow_sun())
const float SHADOW_RECEIVER_REACH = SHADOW_FILTER_MARGIN + SHADOW_NORMAL_OFFSET; // texels a lookup reads around its point, with the normal offset
const uint SHADOW_DRAW_STATIC = 0u;
const uint SHADOW_DRAW_MOVING = 1u;
layout(buffer_reference, std430) buffer ShadowViewsRef
{
    float splits[8];
    uint count;
    uint light;
    uint keep;            // GpuShadowViews::keep: a bit per cascade whose demand bits stay
    uint forcedDue;       // GpuShadowViews::forcedDue: every cascade, the frame the casting light changes
    vec4 cachedLight;
    ShadowView views[MAX_SHADOW_VIEWS];
    uint dirty[MAX_SHADOW_VIEWS * SHADOW_TILES]; // [view * SHADOW_TILES + tile row], a bit per tile
    uint receivers[MAX_SHADOW_VIEWS * SHADOW_TILES]; // the same layout: tiles a visible pixel reads this frame
    ShadowView previous[SHADOW_CASCADES]; // GpuShadowViews::previous
    uint listStart[2 * LISTS]; // GpuShadowViews::listStart, [moving * LISTS + list]
    uint listRoom[2 * LISTS];
    uint drawn[2];        // GpuShadowViews::drawn: static views updated, moving views drawn
    uint redraw;          // GpuShadowViews::redraw
    uint localCount;      // GpuShadowViews::localCount: local maps, views SHADOW_CASCADES on
    uint movingViews;     // GpuShadowViews::movingViews: views with moving casters drawn last
    uint movingPad[3];
    uint demand[];        // GpuShadowViews::demand, [slot * SHADOW_DEMAND_WORDS + cascade / 2]: words, as Metal has no atomics on a vector's element
};
// The cascades redrawn this frame: by their rates (view.shadowDue), and all of them when the
// casting light changes (sun, moon or none), so no cascade keeps the other light's map.
const uint LOD_UNKNOWN = 0xFFFFFFFFu; // a new instance index, or a new LOD table
layout(buffer_reference, std430) buffer LodsRef { uint items[]; };

// After shadowReach, six more words per instance: where a worn or rigged face's origin was when
// each of the slower cascades, the last SHADOW_SLOW_CASCADES, was last drawn (world, floats).
const uint SHADOW_SLOW_CASCADES = 2u;
LodsRef shadowOrigins(ViewRef view)
{
    return LodsRef(view.shadowReach + (view.shadowReach - view.lodProposals)); // the tables are the same size
}

uint shadowOriginAt(uint instanceIndex, uint slowCascade)
{
    return (instanceIndex * SHADOW_SLOW_CASCADES + slowCascade) * 3u;
}

uint shadowDueOf(ViewRef view)
{
    return view.shadowDue | ShadowViewsRef(view.shadowViews).forcedDue;
}

// A bit for each of the first `count` views: the cascades, then the local maps.
uint shadowViewsMask(uint count)
{
    return count >= 32u ? 0xFFFFFFFFu : (1u << count) - 1u;
}

// Every view filled this frame: the cascades (none without a sun or moon) and the local maps.
uint shadowViewSet(ShadowViewsRef shadows)
{
    return shadowViewsMask(min(shadows.count, SHADOW_CASCADES)) | (shadowViewsMask(min(shadows.localCount, MAX_LOCAL_SHADOWS)) << SHADOW_CASCADES);
}

layout(buffer_reference, std430) readonly buffer SpheresRef { vec4 items[]; };

// The dirty tiles a texel range [low, high) of a shadow map's window covers, as row bits.
uint shadowTileBits(float low, float high, float tileTexels)
{
    const int first = max(int(floor(low / tileTexels)), 0);
    const int last = min(int(ceil(high / tileTexels)) - 1, int(SHADOW_TILES) - 1);
    if (last < first)
    {
        return 0u;
    }
    const uint count = uint(last - first + 1);
    return (count >= 32u ? 0xFFFFFFFFu : (1u << count) - 1u) << uint(first);
}

// The resolve's tiles by material kind (asrSceneClassifyC.glsl), as GpuResolveTiles: a
// dispatch per kind, then each kind's list of tiles, x | y << 16, tileCapacity() apart.
const uint RESOLVE_KIND_SKY = 0u;     // nothing drawn: the sky
const uint RESOLVE_KIND_SURFACE = 1u; // face UV and planar surfaces
const uint RESOLVE_KIND_TERRAIN = 2u;
const uint RESOLVE_KINDS = 3u;
const uint RESOLVE_KIND_SLOTS = 4u;   // dispatches the header holds
const uint RESOLVE_GROUP_SIZE = 8u;   // a tile's side, as asrscene.h
// A kind's groups fill rows of this many: one row of a 4K sky's 129,600 tiles would pass
// the 65,535 groups a device may allow along x.
const uint RESOLVE_DISPATCH_WIDTH = 256u;
layout(buffer_reference, std430) buffer ResolveTilesRef
{
    // Per kind, 4 words: groups along x, rows, 1 once there is a tile, then the tile count.
    // Plain words, as Metal has no atomics on a vector's element.
    uint dispatches[RESOLVE_KIND_SLOTS * 4u];
    uint tiles[];
};

uint tileCapacity(ViewRef view)
{
    const uvec2 tiles = (uvec2(view.pixelSize.xy) + RESOLVE_GROUP_SIZE - 1u) / RESOLVE_GROUP_SIZE;
    return tiles.x * tiles.y;
}

const uint TONE_MAPPER_PBR_NEUTRAL = 0u; // see asrscene.h
const uint TONE_MAPPER_ACES = 1u;
const uint TONE_MAPPER_AGX = 2u;

// GpuExposure: written by asrAtmosphereExposureC.glsl from the frame's sky.
layout(buffer_reference, std430) buffer ExposureRef
{
    float exposure;
    float illuminance;
    vec3 skyIrradiance; // the sky alone, rgb (offset 16, as GpuExposure)
    vec3 twilightBand;  // the twilight arch's source, rgb (offset 32, as GpuExposure)
    vec3 sunLight;      // offset 48
    vec3 sunDirection;  // offset 64, world
    vec3 moonLight;     // offset 80
    vec3 moonDirection; // offset 96, world
    vec4 ambient[9];    // offset 112
    vec4 cloudAxes[4];  // offset 256: GpuExposure::cloudAxes, two for the sun and two for the moon
    uint cloudLights;   // offset 320
    float cloudDiffused; // of the light a cloud keeps from the direct beam, the share that still comes down, scattered
    uint cloudPad[2];
    uint cloudShade[];  // offset 336: asrCloudShadeC.glsl's map, the sun's share and the moon's
};
const uint CLOUD_SHADE_SIZE = 128u;   // cells a side, as asrscene.h
const float CLOUD_SHADE_CELL = 16.0;  // metres


// Texture and vertex colours are sRGB; light works on linear values.
vec3 srgbToLinear(vec3 c)
{
    return mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), greaterThan(c, vec3(0.04045)));
}

vec3 linearToSrgb(vec3 c)
{
    c = clamp(c, 0.0, 1.0);
    return mix(c * 12.92, 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055, greaterThan(c, vec3(0.0031308)));
}

// A base colour factor on an encoded texel, kept encoded for shadeLegacy()'s decode. A
// legacy face's colour tints the encoded texel, as OpenGL does; a glTF factor is linear, so
// it multiplies the decoded texel (white at factor 0.5 was 0.214 instead of 0.5, audit M1).
// Alpha is linear either way.
vec4 tintBaseColor(vec4 texel, vec4 factor, bool linearFactor)
{
    if (linearFactor && any(lessThan(factor.rgb, vec3(1.0))))
    {
        return vec4(linearToSrgb(srgbToLinear(texel.rgb) * factor.rgb), texel.a * factor.a);
    }
    return texel * factor;
}

const uint DEBUG_VIEW_NORMALS = 1u;
const uint DEBUG_VIEW_ALBEDO = 2u;
const uint DEBUG_VIEW_ALPHA_MODE = 3u;
const uint DEBUG_VIEW_CLUSTERS = 4u;
const uint DEBUG_VIEW_NO_OCCLUSION = 5u;
const uint DEBUG_VIEW_NO_ENVIRONMENT = 6u; // legacy shading without its environment terms
const uint DEBUG_VIEW_NO_HIGHLIGHT = 7u;   // legacy shading without sun and moon highlights
const uint DEBUG_VIEW_SHADOW_CASCADES = 8u;
const uint DEBUG_VIEW_NO_CONTACT = 9u;
const uint DEBUG_VIEW_SHADOW_CAUSE = 10u;
const uint DEBUG_VIEW_SHADOW_PATH = 11u;
const uint DEBUG_VIEW_CONTACT_MASK = 12u; // the contact shadow mask, white lit
const uint DEBUG_VIEW_NO_PROBES = 13u;    // ambient and reflections from the sky alone
const uint DEBUG_VIEW_NO_PROBE_AMBIENT = 14u;    // ambient from the sky alone
const uint DEBUG_VIEW_NO_PROBE_REFLECTION = 15u; // reflections from the sky alone
const uint DEBUG_VIEW_AMBIENT_OCCLUSION = 16u; // the ambient's share past what is near, white all of it
const uint DEBUG_VIEW_LOCAL_LIGHTS = 17u; // red: lights listed for the pixel's cell, green: those reaching it, an eighth per light

// The sphere touches the view frustum, whatever its distance.
bool insideFrustum(ViewRef view, vec3 center, float radius)
{
    for (int i = 0; i < 6; ++i)
    {
        if (dot(view.planes[i], vec4(center, 1.0)) < -radius)
        {
            return false;
        }
    }
    return true;
}

// The sphere touches the view frustum and is nearer than the far clip. Objects only: an object
// that starts inside the draw distance is drawn whole (user), so its clusters and groups test
// insideFrustum() alone; cutting them there left pieces of buildings at the limit.
bool insideView(ViewRef view, vec3 center, float radius)
{
    return insideFrustum(view, center, radius) && (view.farClip <= 0.0 || distance(center, view.camera.xyz) - radius <= view.farClip);
}

// Past the draw distance: the whole linkset's sphere when it has one, so a house that starts
// inside the distance is drawn whole, not cut prim by prim.
bool beyondDraw(ViewRef view, Instance instance, vec3 center, float radius)
{
    if (instance.cull.w > 0.0)
    {
        center = instance.cull.xyz;
        radius = instance.cull.w;
    }
    return view.farClip > 0.0 && distance(center, view.camera.xyz) - radius > view.farClip;
}

layout(buffer_reference, std430) readonly buffer InstancesRef { Instance items[]; };
layout(buffer_reference, std430) readonly buffer GeometriesRef { Geometry items[]; };
layout(buffer_reference, std430) readonly buffer ClustersRef { Cluster items[]; };
layout(buffer_reference, std430) readonly buffer ClusterGroupsRef { ClusterGroup items[]; }; // the cluster table too
layout(buffer_reference, std430) readonly buffer MaterialsRef { Material items[]; };
layout(buffer_reference, std430) readonly buffer TerrainsRef { Terrain items[]; };
layout(buffer_reference, std430) readonly buffer ListRef { ListEntry items[]; };
layout(buffer_reference, std430) readonly buffer WordsRef { uint words[]; };
layout(buffer_reference, std430) buffer FeedbackRef { uint words[]; };
layout(buffer_reference, std430) readonly buffer BindingsRef { Binding items[]; };
layout(buffer_reference, std430) readonly buffer RowsRef { Rows items[]; };

// A point or a direction through an affine matrix of three rows.
vec3 rowsPoint(Rows m, vec3 p)
{
    return vec3(dot(m.r[0], vec4(p, 1.0)), dot(m.r[1], vec4(p, 1.0)), dot(m.r[2], vec4(p, 1.0)));
}

vec3 rowsDirection(Rows m, vec3 d)
{
    return vec3(dot(m.r[0].xyz, d), dot(m.r[1].xyz, d), dot(m.r[2].xyz, d));
}

// A skinned vertex's palette entries and weights, from its three words of SkinWeights.
void skinWeights(uint64_t weights, uint vertex, out uvec4 joints, out vec4 amounts)
{
    WordsRef words = WordsRef(weights);
    const uint packedJoints = words.words[vertex * 3u];
    const uint low = words.words[vertex * 3u + 1u];
    const uint high = words.words[vertex * 3u + 2u];
    joints = uvec4(packedJoints & 0xFFu, (packedJoints >> 8) & 0xFFu, (packedJoints >> 16) & 0xFFu, packedJoints >> 24);
    amounts = vec4(float(low & 0xFFFFu), float(low >> 16), float(high & 0xFFFFu), float(high >> 16)) / 65535.0;
}

const uint FEEDBACK_LEVEL_BITS = 8;
const uint FEEDBACK_MAX_LEVEL = 15;

layout(push_constant) uniform ScenePush
{
    uint64_t view;
    uint64_t instances;
    uint64_t geometries;
    uint64_t clusters;
    uint64_t materials;
    uint64_t visible;
    uint64_t output_counts; // the indirect draws
    uint64_t retest;
    uint64_t pyramid;
    uint64_t groups; // the group list
    uint64_t feedback; // a word per texture slot
    uint64_t terrains;
    uint64_t macoit; // Mac OIT's per-pixel state: see macoitBytes() in asrscene.h
    uint64_t skinWork; // vertex blocks to deform, three runs of view.blockEnd words: see requestSkinAs()
    uint list;
    uint phase;
} push;

// One 16-bit value of a cluster's index data, read through 32-bit words.
uint clusterIndex(uint64_t indices, uint index)
{
    const uint word = WordsRef(indices).words[index >> 1];
    return (word >> ((index & 1u) * 16u)) & 0xFFFFu;
}

// A cluster's index data (buildGeometry() in asrscene.cpp): a byte per corner into the
// cluster's own vertex list, padded to 16 bits; the list's length; the list of geometry
// vertices (at most CLUSTER_MAX_VERTICES); for a skinned source, its joint list after that.
const uint CLUSTER_MAX_VERTICES = 64u;

// Where the list's length sits, in 16-bit values.
uint clusterListAt(uint triangles)
{
    return (triangles * 3u + 1u) >> 1;
}

// The cluster-local vertex of a corner (triangle * 3 + corner).
uint clusterLocal(uint64_t indices, uint corner)
{
    return (WordsRef(indices).words[corner >> 2] >> ((corner & 3u) * 8u)) & 0xFFu;
}

uint clusterVertexCount(uint64_t indices, uint triangles)
{
    return clusterIndex(indices, clusterListAt(triangles));
}

// The geometry vertex of a cluster-local one.
uint clusterListed(uint64_t indices, uint triangles, uint local)
{
    return clusterIndex(indices, clusterListAt(triangles) + 1u + local);
}

// The geometry vertex of a corner (triangle * 3 + corner).
uint clusterVertex(uint64_t indices, uint triangles, uint corner)
{
    return clusterListed(indices, triangles, clusterLocal(indices, corner));
}

// A cluster's geometry's vertices: the positions run up to the attributes.
uint vertexCountOf(uint64_t positions, uint64_t attributes)
{
    return uint((attributes - (positions & ~1ul)) / ((positions & 1ul) != 0ul ? 16ul : 8ul));
}

vec3 packedPosition(uint64_t positions, uint vertex)
{
    // Source geometry is SNORM16, skinned source geometry float4. Deformed geometry keeps
    // float4 positions relative to its skeleton. Float4 is tagged in the otherwise-zero
    // low address bit on both APIs.
    if ((positions & 1ul) != 0ul)
    {
        WordsRef floatWords = WordsRef(positions & ~1ul);
        const uint at = vertex * 4u;
        return vec3(uintBitsToFloat(floatWords.words[at]), uintBitsToFloat(floatWords.words[at + 1u]), uintBitsToFloat(floatWords.words[at + 2u]));
    }
    WordsRef words = WordsRef(positions);
    const uint xy = words.words[vertex * 2u];
    const uint z = words.words[vertex * 2u + 1u];
    return vec3(float(int(xy << 16) >> 16), float(int(xy) >> 16), float(int(z << 16) >> 16)) / 32767.0;
}

// Terrain geomorphing (asr::buildTerrainLod()): a point of LOD k rises to the next coarser
// LOD's surface over the last 30% before the patch's switch, as the cull measures it
// (geometryAtDistance(): the main camera to the LOD centre, over its size), so the switch
// moves nothing. The switch for LOD k is 2^(k+1) / 0.15 (LLSurfacePatch::updateVisibility(),
// TERRAIN_COARSER_AT in newview/asrworld.cpp). Every other geometry stores 0 and is unchanged.
vec3 terrainMorphed(uint64_t positions, uint vertex, vec3 packed, ViewRef view, Instance instance)
{
    if ((positions & 1ul) != 0ul || instance.lod.w <= 0.0)
    {
        return packed;
    }
    const int spare = int(WordsRef(positions).words[vertex * 2u + 1u]) >> 16;
    const int code = spare & 3;
    if (code == 0)
    {
        return packed;
    }
    const float switchAt = exp2(float(code)) / 0.15;
    const float ratio = distance(instance.lod.xyz, view.camera.xyz) * view.projection.w / instance.lod.w;
    const float t = clamp((ratio / switchAt - 0.7) / 0.3, 0.0, 1.0);
    packed.z += t * float(spare >> 2) / 8191.0;
    return packed;
}

vec3 octahedralDecode(float x, float y)
{
    vec3 n = vec3(x, y, 1.0 - abs(x) - abs(y));
    if (n.z < 0.0)
    {
        const vec2 wrapped = (1.0 - abs(n.yx)) * vec2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
        n.x = wrapped.x;
        n.y = wrapped.y;
    }
    return normalize(n);
}

// The order-2 spherical harmonics basis, in the order the exposure pass stores them.
void shBasis(vec3 n, out float y[9])
{
    y[0] = 0.282095;
    y[1] = 0.488603 * n.y;
    y[2] = 0.488603 * n.z;
    y[3] = 0.488603 * n.x;
    y[4] = 1.092548 * n.x * n.y;
    y[5] = 1.092548 * n.y * n.z;
    y[6] = 0.315392 * (3.0 * n.z * n.z - 1.0);
    y[7] = 1.092548 * n.x * n.z;
    y[8] = 0.546274 * (n.x * n.x - n.y * n.y);
}

// The sky and the ground around, as irradiance on a surface of this normal, in the sun's units
// (the exposure pass's harmonics, Ramamoorthi and Hanrahan 2001). No sun or moon.
vec3 ambientIrradiance(vec3 normal)
{
    ExposureRef e = ExposureRef(ViewRef(push.view).exposure);
    float y[9];
    shBasis(normal, y);
    vec3 ambient = vec3(0.0);
    for (int i = 0; i < 9; ++i)
    {
        ambient += e.ambient[i].rgb * y[i];
    }
    return max(ambient, vec3(0.0));
}

// The share of the sun's and the moon's light the clouds let through to a point, metres from
// the camera (asrCloudShadeC.glsl). Multiplies sunMoonShadow(), after its filter and blur.
// The light the clouds scatter there instead goes to gCloudDiffused, for surfaceIrradiance().
vec2 gCloudDiffused = vec2(0.0); // the sun's and the moon's share coming down from the whole cloud
float gSkyOpenness = 1.0;        // how much of the open sky's light the point receives: set by probeAmbient()
vec2 cloudShade(vec3 relative)
{
    ExposureRef e = ExposureRef(ViewRef(push.view).exposure);
    const uint lights = e.cloudLights;
    vec2 shade = vec2(1.0);
    for (uint i = 0u; i < 2u; ++i)
    {
        if ((lights & (1u << i)) == 0u)
        {
            continue;
        }
        const vec4 across = e.cloudAxes[i * 2u];
        const vec4 up = e.cloudAxes[i * 2u + 1u];
        const vec2 at = clamp(vec2(dot(relative, across.xyz), dot(relative, up.xyz)) / CLOUD_SHADE_CELL + vec2(across.w, up.w) +
                              float(CLOUD_SHADE_SIZE / 2u), 0.0, float(CLOUD_SHADE_SIZE) - 1.001);
        const uvec2 cell = uvec2(at);
        const vec2 f = at - vec2(cell);
        const uint word = cell.y * CLOUD_SHADE_SIZE + cell.x;
        const vec4 corners = vec4(unpackUnorm2x16(e.cloudShade[word])[i], unpackUnorm2x16(e.cloudShade[word + 1u])[i],
                                  unpackUnorm2x16(e.cloudShade[word + CLOUD_SHADE_SIZE])[i], unpackUnorm2x16(e.cloudShade[word + CLOUD_SHADE_SIZE + 1u])[i]);
        const vec2 rows = mix(corners.xz, corners.yw, f.x);
        shade[i] = mix(rows.x, rows.y, f.y);
    }
    gCloudDiffused = lights == 0u ? vec2(0.0) : (1.0 - shade) * e.cloudDiffused;
    return shade;
}

// The light on a surface of this normal, in the sun's units: the sun and moon after the air,
// and the ambient, raised to its set share of the sunlight (ambient[0].w, see the exposure pass).
// Opaque surfaces and every Mac OIT layer take this one function, so a blended layer is lit
// as what it covers. `shadow` is the sun's and the moon's share reaching the surface
// (sunMoonShadow() in asrShadow.glsl), `ambient` probeAmbient() or the sky's ambientIrradiance().
// Under a cloud, what it scatters comes from the whole sky: no direction, so no shadow from
// the maps, but as little of it indoors and in creases as of the sky's own light.
vec3 surfaceIrradiance(vec3 ambient, vec3 normal, vec2 shadow)
{
    ExposureRef e = ExposureRef(ViewRef(push.view).exposure);
    const vec3 diffused = e.sunLight * (max(e.sunDirection.z, 0.0) * gCloudDiffused.x)
                        + e.moonLight * (max(e.moonDirection.z, 0.0) * gCloudDiffused.y);
    return ambient * e.ambient[0].w
         + diffused * ((0.5 + 0.5 * normal.z) * gSkyOpenness)
         + e.sunLight * (max(dot(normal, e.sunDirection), 0.0) * shadow.x)
         + e.moonLight * (max(dot(normal, e.moonDirection), 0.0) * shadow.y);
}

// A palette entry holds the bind shape, which can scale unevenly, so a normal follows its
// inverse transpose, as the viewer turns rigged normals by the bind shape's on the CPU. The
// cofactor matrix is that up to the determinant: its sign is put back so a mirrored entry
// keeps the normal outward, and each joint's share is normalized before the weighted sum.
vec3 skinNormal(ViewRef view, Binding binding, uint vertex, vec3 normal)
{
    uvec4 joints;
    vec4 amounts;
    skinWeights(binding.weights, vertex, joints, amounts);
    RowsRef palette = RowsRef(view.skinTables[SKIN_TABLE_PALETTE]);
    vec3 turned = vec3(0.0);
    for (int i = 0; i < 4; ++i)
    {
        if (amounts[i] > 0.0)
        {
            const Rows rows = palette.items[binding.palette + joints[i]];
            const vec3 a = rows.r[0].xyz;
            const vec3 b = rows.r[1].xyz;
            const vec3 c = rows.r[2].xyz;
            const vec3 bc = cross(b, c);
            // Rows bc, ca, ab: the cofactor matrix, so the normal goes on the left.
            vec3 joint = normal * mat3(bc, cross(c, a), cross(a, b));
            joint *= dot(a, bc) < 0.0 ? -1.0 : 1.0;
            if (dot(joint, joint) > 0.0)
            {
                turned += amounts[i] * normalize(joint);
            }
        }
    }
    return dot(turned, turned) > 0.0 ? normalize(turned) : normal;
}

// A tangent lies in the surface, so it follows the deformation itself, not its inverse
// transpose: under a joint stretched (2, 1, 1) a diagonal tangent becomes (2, 1, 0), where
// skinNormal() gave (0.5, 1, 0), off the surface (audit M4). Each share normalized as there.
// w: -1 when the joint with the largest share mirrors, which swaps the bitangent as an
// INSTANCE_FLIPPED instance does.
vec4 skinTangent(ViewRef view, Binding binding, uint vertex, vec3 tangent)
{
    uvec4 joints;
    vec4 amounts;
    skinWeights(binding.weights, vertex, joints, amounts);
    RowsRef palette = RowsRef(view.skinTables[SKIN_TABLE_PALETTE]);
    vec3 turned = vec3(0.0);
    float side = 1.0;
    float largest = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        if (amounts[i] > 0.0)
        {
            const Rows rows = palette.items[binding.palette + joints[i]];
            const vec3 a = rows.r[0].xyz;
            const vec3 b = rows.r[1].xyz;
            const vec3 c = rows.r[2].xyz;
            const vec3 joint = vec3(dot(a, tangent), dot(b, tangent), dot(c, tangent));
            if (dot(joint, joint) > 0.0)
            {
                turned += amounts[i] * normalize(joint);
            }
            if (amounts[i] > largest)
            {
                largest = amounts[i];
                side = dot(a, cross(b, c)) < 0.0 ? -1.0 : 1.0;
            }
        }
    }
    return vec4(dot(turned, turned) > 0.0 ? normalize(turned) : tangent, side);
}

// An object normal in the world: the cofactor of the instance rows, which stays right
// under any stretch. GLSL's mat3() takes columns, so the normal goes on the left.
vec3 worldNormalOf(Instance instance, vec3 objectNormal)
{
    const vec3 row0 = instance.rows[0].xyz;
    const vec3 row1 = instance.rows[1].xyz;
    const vec3 row2 = instance.rows[2].xyz;
    const vec3 cofactor0 = cross(row1, row2);
    // The cofactor is the inverse transpose times the determinant: a mirrored instance
    // (INSTANCE_FLIPPED, its winding swapped) would turn every normal inward (audit M4).
    const float side = dot(row0, cofactor0) < 0.0 ? -1.0 : 1.0;
    return side * normalize(objectNormal * mat3(cofactor0, cross(row2, row0), cross(row0, row1)));
}

vec3 attributeNormal(uint word)
{
    return octahedralDecode(float(int(word << 16) >> 16) / 32767.0, float(int(word) >> 16) / 32767.0);
}

// The viewer's planar mapping: the texture lies flat on the surface, at a size that
// follows the object's scale, not stretched over the face. position is scaled.
vec2 planarUV(vec3 normal, vec3 position)
{
    vec3 binormal;
    if (abs(normal.x) >= 0.5)
    {
        binormal = vec3(0.0, normal.x < 0.0 ? -1.0 : 1.0, 0.0);
    }
    else
    {
        binormal = vec3(normal.y > 0.0 ? -1.0 : 1.0, 0.0, 0.0);
    }
    const vec3 tangent = cross(binormal, normal);
    return vec2(1.0 + dot(binormal, position) * 2.0 - 0.5, -(dot(tangent, position) * 2.0 - 0.5));
}

// A vertex's face UV, before the material's transform: the stored one, or for a planar face
// the one from its packed position and stored normal, as the resolve finds it. Every pass
// that samples the colour texture takes it from here, so cutout holes, shadows and outlines
// match the shaded texture (audit M2).
vec2 vertexFaceUV(Material material, WordsRef attributes, uint vertex, vec3 packed)
{
    if (material.mapping == MATERIAL_PLANAR)
    {
        return planarUV(attributeNormal(attributes.words[vertex * 4u]), packed * material.planarScale + material.planarOffset);
    }
    return vec2(uintBitsToFloat(attributes.words[vertex * 4u + 2u]), uintBitsToFloat(attributes.words[vertex * 4u + 3u]));
}

vec3 transformPoint(vec4 rows[3], vec3 p)
{
    return vec3(dot(rows[0], vec4(p, 1.0)), dot(rows[1], vec4(p, 1.0)), dot(rows[2], vec4(p, 1.0)));
}

// Where every scene pass puts a vertex: the visibility, masked and Mac OIT passes must give
// equal surfaces bit-equal depths, so one rank step settles their ties as the viewer's pass
// order does. Each of their vertex shaders declares gl_Position invariant and calls this,
// so no compiler fuses the arithmetic differently in one of them.
// Reversed depth, so a larger z is nearer, and depth is near / distance, so the rank moves a
// surface by the same share of its distance everywhere. One rank is a few steps of the
// depth buffer.
// The vertex is never made a world position: at region coordinates a float steps in microns,
// which would round each layer of a skin separately. It is placed relative to the camera, the
// instance's own offset from the camera rounded once for all its vertices, and the camera's
// clip position added last, one value for the whole view.
vec4 scenePosition(ViewRef view, Instance instance, vec3 packed)
{
    const vec3 offset = vec3(instance.rows[0].w, instance.rows[1].w, instance.rows[2].w) - view.camera.xyz;
    const vec3 relative = vec3(dot(instance.rows[0].xyz, packed), dot(instance.rows[1].xyz, packed), dot(instance.rows[2].xyz, packed)) + offset;
    vec4 position = view.viewProjection * vec4(relative, 0.0) + view.viewProjection * vec4(view.camera.xyz, 1.0);
    const uint rank = (instance.flags >> INSTANCE_RANK_SHIFT) & INSTANCE_RANK_MAX;
    position.z *= 1.0 + float(rank) / 4194304.0;
    return position;
}

// A shadow view's vertex: placed relative to the camera as scenePosition() does, through the
// view's camera-relative matrix (GpuShadowView). No rank: depth bias settles shadow ties.
vec4 shadowPosition(ViewRef view, mat4 viewProjection, Instance instance, vec3 packed)
{
    const vec3 offset = vec3(instance.rows[0].w, instance.rows[1].w, instance.rows[2].w) - view.camera.xyz;
    const vec3 relative = vec3(dot(instance.rows[0].xyz, packed), dot(instance.rows[1].xyz, packed), dot(instance.rows[2].xyz, packed)) + offset;
    return viewProjection * vec4(relative, 1.0);
}

uint pyramidLevelSize(uint pixels, uint level)
{
    return (pixels + (1u << level) - 1u) >> level;
}

// Texture feedback, from one pixel of each 4 by 4 block, at a place that moves every frame.
// The samplers are not anisotropic, so the GPU picks its mip from the longer of the two
// steps: the texels across that step makes one per pixel are what this pixel really needs.
// Most pixels find a word already as large, and skip the atomic. The resolve and Mac OIT's
// colour pass both report through here.
void giveFeedback(ivec2 pixel, uint slot, vec2 uvDx, vec2 uvDy)
{
    const uint feedback = ViewRef(push.view).feedback;
    if (feedback != 0u && slot != 0u && ((uint(pixel.x) & 3u) | ((uint(pixel.y) & 3u) << 2)) == (feedback & 15u))
    {
        // The mip an anisotropic sampler reads: the longer axis over the anisotropy, but no
        // coarser than the shorter axis. The longer one alone streamed a grazing floor too
        // coarse across its narrow footprint (audit M5).
        const float longest = max(dot(uvDx, uvDx), dot(uvDy, uvDy));
        const float shortest = min(dot(uvDx, uvDx), dot(uvDy, uvDy));
        const float anisotropy = max(ViewRef(push.view).anisotropy, 1.0);
        const float step = max(max(longest / (anisotropy * anisotropy), shortest), 1e-30);
        const uint level = uint(clamp(ceil(-0.5 * log2(step)), 0.0, float(FEEDBACK_MAX_LEVEL)));
        const uint word = ((feedback >> 4) << FEEDBACK_LEVEL_BITS) | (level + 1u);
        FeedbackRef seen = FeedbackRef(push.feedback);
        if (seen.words[slot] < word)
        {
            atomicMax(seen.words[slot], word);
        }
    }
}

// Mac OIT, shared by its passes and its resolve. See asrscene.h for the state's layout.
const uint MACOIT_LAYERS = 4u;
const uint MACOIT_EMPTY_KEY = 0xFFFFFFFFu;
const uint MACOIT_KEY_BIAS = 0x00800000u;
const float MACOIT_DEPTH_SCALE = 4194303.0;
const float MACOIT_MIN_LAYER_ALPHA = 1.0 / 255.0;

layout(buffer_reference, std430) buffer MacOITStateRef { uint words[]; };

uint macoitPixels()
{
    ViewRef view = ViewRef(push.view);
    return uint(view.pixelSize.x) * uint(view.pixelSize.y);
}

uint macoitKeyWord(uint pixel, uint layer)
{
    return pixel * MACOIT_LAYERS + layer;
}

uint macoitFarthestWord(uint pixel)
{
    return macoitPixels() * MACOIT_LAYERS + pixel;
}

uint macoitCountWord(uint pixel)
{
    return macoitPixels() * (MACOIT_LAYERS + 1u) + pixel;
}

// The touched tiles, after the counts: the resolve's dispatch arguments, the tiles listed this
// frame, a flag per tile, then the list.
uint macoitTilesAcross()
{
    return (uint(ViewRef(push.view).pixelSize.x) + RESOLVE_GROUP_SIZE - 1u) / RESOLVE_GROUP_SIZE;
}

uint macoitTileCount()
{
    return macoitTilesAcross() * ((uint(ViewRef(push.view).pixelSize.y) + RESOLVE_GROUP_SIZE - 1u) / RESOLVE_GROUP_SIZE);
}

uint macoitArgumentsWord()
{
    return macoitPixels() * (MACOIT_LAYERS + 2u);
}

uint macoitListedWord()
{
    return macoitArgumentsWord() + 3u;
}

uint macoitDispatchCountWord()
{
    return macoitArgumentsWord() + 4u;
}

uint macoitTileFlagWord(uint tile)
{
    return macoitArgumentsWord() + 5u + tile;
}

uint macoitTileListWord(uint index)
{
    return macoitTileFlagWord(macoitTileCount()) + index;
}

bool macoitDispatchTile(MacOITStateRef state, uvec2 group, out uint tile)
{
    const uint index = group.y * RESOLVE_DISPATCH_WIDTH + group.x;
    if (index >= state.words[macoitDispatchCountWord()])
    {
        return false; // padding at the end of the last row
    }
    tile = state.words[macoitTileListWord(index)];
    return true;
}

uint macoitKeyDepth(uint key)
{
    return (key - MACOIT_KEY_BIAS) >> 8u;
}

float macoitKeyDepth01(uint key)
{
    return float(macoitKeyDepth(key)) / MACOIT_DEPTH_SCALE;
}

float macoitKeyTransmittance(uint key)
{
    return 1.0 - float((key - MACOIT_KEY_BIAS) & 255u) / 255.0;
}

// The same effective-opaque end point as the resolve's total opacity.
float macoitOpticalDepth(float alpha)
{
    return -log(max(1.0 - alpha, 1.0 / 65536.0));
}
