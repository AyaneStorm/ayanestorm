/**
 * @file asrscene.h
 * asrscene.h
 * The persistent GPU scene of section 4 of the renderer plan, as seen by the threads
 * that feed it. Nothing here touches a GPU API.
 *
 * Geometry is cut into clusters of at most 64 triangles, and clusters are what the
 * GPU culls and draws. A geometry is one face of one volume at one LOD, and is shared
 * by every instance that shows it, so a moved object updates one transform and nothing
 * else. Ids exist at once, as with textures, and the render thread does the real work.
 * Each geometry can name a coarser one, and the GPU walks that chain to pick an LOD.
 *
 * The Gpu* structs and the constants are mirrored in shaders/asrSceneCommon.glsl.
 * @author chanayane@ayanestorm
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * AyaneStorm Viewer Source Code
 * Copyright (C) 2026, Ayane Lyla
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * $/LicenseInfo$
 */
#pragma once

#include "asrprobes.h"
#include "asrlights.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace asr
{

constexpr uint32_t CLUSTER_MAX_TRIANGLES = 64;

// Clusters near each other form a group, with bounds and a normal cone of its own, so one
// test can drop them all. Culling tests an instance's groups, then gives every group that
// passes one thread per cluster, so a dense mesh is not walked by a single thread. A face
// is at most 65,535 vertices, so groups of an instance's geometry never number more than a
// few dozen. A geometry this small or smaller has its clusters tested directly.
constexpr uint32_t CLUSTER_GROUP_SIZE = 32;
constexpr uint32_t CLUSTERS_WITHOUT_GROUPS = 4;

// Clusters are drawn in instanced draws of a fixed size, which needs no index buffer,
// no per-object draw and no command list, on either API. A cluster goes in the smallest
// size that holds it, so a two-triangle prim face does not pay for 64.
constexpr uint32_t CLUSTER_BUCKETS = 4;
constexpr uint32_t CLUSTER_BUCKET_TRIANGLES[CLUSTER_BUCKETS] = { 2, 8, 32, 64 };

// A pixel of the visibility buffer is (visible cluster << 6) | triangle.
constexpr uint32_t MAX_VISIBLE_CLUSTERS = 1u << 26;
constexpr uint32_t VISIBILITY_EMPTY = 0xFFFFFFFFu;

constexpr uint32_t INSTANCE_FLIPPED = 1u;      // a negative scale: winding is reversed
constexpr uint32_t INSTANCE_DOUBLE_SIDED = 2u; // drawn from both sides
constexpr uint32_t INSTANCE_MASKED = 4u;       // holes, from the texture's alpha
constexpr uint32_t INSTANCE_SKINNED = 8u;      // set by the store: its positions follow joints, see GpuBinding
constexpr uint32_t INSTANCE_BOUND = 16u;       // set by the store: on a skeleton, and GpuInstance::binding names how
constexpr uint32_t INSTANCE_BLENDED = 32u;     // alpha blended: drawn by the transparency passes, never into depth
constexpr uint32_t INSTANCE_HUD = 64u;         // a HUD object, in HUD space: only the HUD pass draws it
constexpr uint32_t INSTANCE_MOVING = 1u << 18; // set by the store: its transform changed lately, so its shadow is not cached
constexpr uint32_t INSTANCE_FACE_SELECTED = 1u << 19;  // a face the face tool selected: tinted
constexpr uint32_t INSTANCE_SHADOW_TWIN = 1u << 24;    // set by the store: a skinned instance's coarser LOD, cast into the shadows only (GpuBinding::twin)
// Outlined, in a colour of GpuSceneView::selectionColors (SELECTION_COLOR_*, 0: not outlined).
constexpr uint32_t INSTANCE_OUTLINE_SHIFT = 20;
constexpr uint32_t INSTANCE_OUTLINE_MASK = 15u << INSTANCE_OUTLINE_SHIFT;
constexpr uint32_t instanceOutline(uint32_t colour) { return (colour << INSTANCE_OUTLINE_SHIFT) & INSTANCE_OUTLINE_MASK; }
constexpr uint32_t INSTANCE_SELECTION = INSTANCE_OUTLINE_MASK | INSTANCE_FACE_SELECTED;

// Surfaces in the same plane would tie in depth, and the order of a list changes from frame
// to frame, so which one shows would flicker. Each rank sits a fixed share of its distance
// nearer, see the vertex shader, so the higher one always wins, at any camera position.
constexpr uint32_t INSTANCE_RANK_SHIFT = 8;
constexpr uint32_t INSTANCE_RANK_MAX = 1023;
constexpr uint32_t INSTANCE_DESC_FLAGS = INSTANCE_DOUBLE_SIDED | INSTANCE_MASKED | INSTANCE_BLENDED | INSTANCE_HUD | INSTANCE_SELECTION | (INSTANCE_RANK_MAX << INSTANCE_RANK_SHIFT);

// Each kind of surface has its own draw state, so each has its own lists. The opaque kinds
// come first: double-sided is bit 0, and masked is bit 1. Blended surfaces have two kinds
// after them, one- and two-sided; a blended surface is never masked, as its alpha is kept.
// The list a cluster goes in comes from its instance's kind and its own size.
constexpr uint32_t SCENE_OPAQUE_KINDS = 4;
constexpr uint32_t SCENE_BLENDED_KIND = 4;
constexpr uint32_t SCENE_KINDS = 6;
constexpr uint32_t SCENE_LISTS = SCENE_KINDS * CLUSTER_BUCKETS;
constexpr uint32_t SCENE_BLENDED_LISTS = (SCENE_KINDS - SCENE_BLENDED_KIND) * CLUSTER_BUCKETS;

constexpr uint32_t sceneKind(uint32_t instanceFlags)
{
    return (instanceFlags & INSTANCE_BLENDED) != 0 ? SCENE_BLENDED_KIND + ((instanceFlags >> 1) & 1) : (instanceFlags >> 1) & 3;
}

constexpr uint32_t sceneList(uint32_t kind, uint32_t bucket)
{
    return kind * CLUSTER_BUCKETS + bucket;
}

constexpr uint32_t MAX_LODS = 4;           // the longest chain of coarser geometries the GPU walks
constexpr uint32_t PYRAMID_MAX_LEVELS = 16;
constexpr uint32_t RETEST_WHOLE_INSTANCE = 0xFFFFFFFFu; // in GpuListEntry::cluster
constexpr uint32_t RETEST_GROUP = 0x80000000u;          // in GpuListEntry::cluster: the rest is a group

constexpr uint32_t CULL_GROUP_SIZE = 64;
constexpr uint32_t PYRAMID_GROUP_SIZE = 16;
constexpr uint32_t PYRAMID_LEVELS_PER_DISPATCH = 3;
constexpr uint32_t PYRAMID_FINAL = 1; // ScenePush::list of the final pyramid: it skips itself when nothing was drawn late (F5)
constexpr uint32_t RESOLVE_GROUP_SIZE = 8;

// Bloom (asrSceneBloomC.glsl): BLOOM_LEVELS halvings of the scene colour, from half its size,
// in one atlas: level 0 on the left, the others stacked down a column to its right, as
// asrBloom.glsl places them. ScenePush::phase is the level written, BLOOM_UP added when the
// pass adds the level below back into it.
constexpr uint32_t BLOOM_LEVELS = 6;
constexpr uint32_t BLOOM_UP = 0x100;
// After bloom only level zero is live. Reuse the column on its right for SL glow.
constexpr uint32_t GLOW_EXTRACT = 0x200;
constexpr uint32_t GLOW_HORIZONTAL = 0x400;
constexpr uint32_t GLOW_VERTICAL = 0x800;
constexpr uint32_t GLOW_HDR = 0x1000;

// asrSceneCompositeF.glsl's ScenePush::phase: the scene colour holds display values already
// (asrAntialias.glsl), to sharpen by the 8 bits from COMPOSITE_SHARPNESS_SHIFT.
constexpr uint32_t COMPOSITE_DISPLAYED = 1;
constexpr uint32_t COMPOSITE_SHARPNESS_SHIFT = 8;

constexpr uint32_t bloomLevelSize(uint32_t scene, uint32_t level)
{
    const uint32_t divisor = 2u << level;
    const uint32_t size = (scene + divisor - 1) / divisor;
    return size > 0 ? size : 1;
}

// The atlas's width and height for a scene of this size.
constexpr uint32_t bloomAtlasWidth(uint32_t sceneWidth)
{
    return bloomLevelSize(sceneWidth, 0) + bloomLevelSize(sceneWidth, 1);
}

constexpr uint32_t bloomAtlasHeight(uint32_t sceneHeight)
{
    uint32_t column = 0;
    for (uint32_t level = 1; level < BLOOM_LEVELS; ++level)
    {
        column += bloomLevelSize(sceneHeight, level);
    }
    // Two quarter-size images, rounded up separately for odd viewport sizes.
    const uint32_t glow = 2 * bloomLevelSize(sceneHeight, 1);
    return glow > column ? glow : column;
}

// Texture feedback: the resolve pass records, for each texture slot, the sharpest size a
// sampled pixel needed, as the GPU really sampled it: after occlusion, repeats and every
// UV transform. It looks at one pixel in each block of 4 by 4, at a place that moves every
// frame, so a window of 16 frames or more sees every pixel. A slot's word is
// (window << FEEDBACK_LEVEL_BITS) | (level + 1): atomicMax makes a newer window win, so the
// buffer is never cleared, and level is log2 of the texels across the texture needs. The
// window number in GpuSceneView::feedback is (window << 4) | the place in the block, and
// 0 there turns feedback off.
constexpr uint32_t FEEDBACK_SAMPLES = 16;
constexpr uint32_t FEEDBACK_LEVEL_BITS = 8;
constexpr uint32_t FEEDBACK_WINDOW_LIMIT = 1u << (32 - FEEDBACK_LEVEL_BITS); // windows wrap here, and the buffer is cleared
constexpr uint32_t FEEDBACK_MAX_LEVEL = 15; // 32,768 texels across

// Which job the cull shader does. The first three cull instances, or retest entries; the
// others test the clusters of the groups those passed, one thread per cluster.
constexpr uint32_t CULL_EARLY = 0;
constexpr uint32_t CULL_LATE = 1;
constexpr uint32_t CULL_AUDIT = 2; // everything in view, with no occlusion test
constexpr uint32_t CULL_GROUPS_EARLY = 3;
constexpr uint32_t CULL_GROUPS_LATE = 4;
constexpr uint32_t CULL_GROUPS_AUDIT = 5;
constexpr uint32_t CULL_GROUPS_SHADOW = 7; // the shadow views' groups; 6 is MACOIT_GATE
constexpr uint32_t CULL_LOD = 8;           // first: each instance's one LOD, for every view (selectLod())
constexpr uint32_t CULL_MOVING = 9;        // after the final depth: moving casters, where a visible surface reads their shadow
constexpr uint32_t CULL_GROUPS_MOVING = 10; // their groups
// Shadow list placement (asrSceneCullC.glsl): per instance, the views each caster reaches and
// a bound on its entries per view and list; then one workgroup places the lists in the pool.
// Static at updates, after the LOD job; moving every frame, after the shadow store.
constexpr uint32_t CULL_REACH_STATIC = 11;
constexpr uint32_t CULL_LAYOUT_STATIC = 12;
constexpr uint32_t CULL_REACH_MOVING = 13;
constexpr uint32_t CULL_LAYOUT_MOVING = 14;
constexpr uint32_t LOD_UNKNOWN = 0xFFFFFFFFu;
// Words per instance after GpuSceneView::instanceLods: the LOD, its proposal, the shadow reach, and
// where it stood when each of the two slower cascades was drawn (shadowOrigins() in asrSceneCommon.glsl).
constexpr uint32_t INSTANCE_TABLE_WORDS = 9;
constexpr uint32_t CULL_GROUPS_PER_WORKGROUP = CULL_GROUP_SIZE / CLUSTER_GROUP_SIZE;

// Sun and moon shadows (doc/ayanestorm-new-renderer-shadows.md). The shadow views are one
// array, filled on the GPU by the shadow fit pass: the cascades now, local light maps later.
// The early cull tests every instance against the main view and then each shadow view, so an
// instance is loaded, sized and given its LOD once for all of them. A shadow list entry's
// instance carries its view above SHADOW_VIEW_SHIFT, and one draw sends each cluster to its
// view's layer.
constexpr uint32_t SHADOW_CASCADES = 5;
constexpr uint32_t MAX_SHADOW_VIEWS = 32;
// Local light maps (doc/ayanestorm-new-renderer-local-lights.md, batch B): views from
// SHADOW_CASCADES up, each in a square of the local layers that follow the cascades' (the atlas).
constexpr uint32_t SHADOW_LOCAL_LAYERS = 4;
constexpr uint32_t SHADOW_LAYERS = SHADOW_CASCADES + SHADOW_LOCAL_LAYERS;
constexpr uint32_t MAX_LOCAL_SHADOWS = MAX_SHADOW_VIEWS - SHADOW_CASCADES;
constexpr uint32_t SHADOW_LOCAL_CELLS = 8; // a local layer's squares, across: rectangles are 1, 2 or 4 cells wide
constexpr float SHADOW_LOCAL_NEAR = 0.1f;  // metres: a projector's near plane at least (reversed depth, near / distance)
constexpr uint32_t SHADOW_VIEW_SHIFT = 26; // instances stay below 1 << 26
// The static cache (doc/ayanestorm-new-renderer-shadows.md, The design, item 2).
constexpr uint32_t SHADOW_DEMAND_SLOTS = 65536; // MAX_TEXTURES (asruilist.h): GpuShadowViews::demand
constexpr uint32_t SHADOW_DEMAND_WORDS = (SHADOW_CASCADES + 1) / 2; // a slot's words there, 16 bits a cascade
constexpr uint32_t SHADOW_TILES = 32;          // dirty tiles across a map, a bit each in a row word
constexpr uint32_t SHADOW_SETTLE_FRAMES = 30;  // frames a moved instance stays moving content
constexpr uint32_t SHADOW_MAX_DIRTY = 4096;    // world spheres a frame can report; past it, everything is redrawn
constexpr float SHADOW_LIGHT_STEP = 0.25f;     // ASRendererShadowSunStep's default, degrees: 0 follows the light every frame
constexpr float SHADOW_SLOPE_BIAS = 1.5f;      // casters' hardware depth bias, times their depth slope (asrShadow.glsl)
constexpr uint32_t SHADOW_DRAW_STATIC = 0;     // ScenePush::phase of the shadow draws
constexpr uint32_t SHADOW_DRAW_MOVING = 1;
constexpr uint32_t SHADOW_INSTANCE_MASK = (1u << SHADOW_VIEW_SHIFT) - 1;
// Texels across a cascade: the tier's size times RenderShadowResolutionScale. OpenGL sizes
// its cascades to the screen times that scale; ours are square, from the VRAM tier.
constexpr uint32_t SHADOW_MAP_SIZE = 2048;              // default tier: 4 x 2048^2 x 2 bytes = 32 MB
constexpr uint32_t SHADOW_MAP_SIZE_LOW = 1024;          // budgets under SHADOW_LOW_TIER_BUDGET: 8 MB
constexpr uint64_t SHADOW_LOW_TIER_BUDGET = 6ull << 30; // 4 GB cards and the GT 1030
constexpr uint32_t SHADOW_MAP_MIN = 512;
constexpr uint32_t SHADOW_MAP_MAX = 4096;
inline uint32_t shadowMapSize(uint64_t budget, float resolutionScale)
{
    const float base = float(budget < SHADOW_LOW_TIER_BUDGET ? SHADOW_MAP_SIZE_LOW : SHADOW_MAP_SIZE);
    const float size = base * (resolutionScale > 0.f ? resolutionScale : 1.f);
    // A whole number of 64 texel steps, so every dirty tile (SHADOW_TILES across) is whole texels.
    return size <= float(SHADOW_MAP_MIN) ? SHADOW_MAP_MIN : size >= float(SHADOW_MAP_MAX) ? SHADOW_MAP_MAX : (uint32_t(size + 32.f) / 64u) * 64u;
}
constexpr float SHADOW_DISTANCE_MAX = 512.f; // metres ASRendererShadowDistance may ask for, as OpenGL's reach
// Each cascade at its own rate, static and moving casters alike. All but the last two (to about
// 11 m at 128 m of shadows) every frame, so a moving avatar's own shadow never lags it (shadow
// rebuild, 1 December 2026; to 5 m until 22 December 2026, when a walking avatar's shadow
// jumped as soon as the camera backed off); the last but one (to about 23 m, where crowds
// stand) by its load (ShadowRate), at the slowest every SHADOW_SECOND_FACTOR times
// ASRendererShadowInterval (10 a second by default, the user's crowd rate of 30 November
// 2026); the farthest once a second, together with the others, as static LOD changes need
// every view redrawn at once (takeLod() in asrSceneCullC.glsl). An interval of 0: every frame.
constexpr uint32_t SHADOW_CROWD_CASCADE = SHADOW_CASCADES - 2;
constexpr float SHADOW_SECOND_FACTOR = 1.5f;
constexpr float SHADOW_FAR_INTERVAL = 1000.f; // milliseconds
inline uint32_t shadowCascadesDue(float interval, const float since[SHADOW_CASCADES])
{
    const uint32_t all = (1u << SHADOW_CASCADES) - 1u;
    if (interval <= 0.f || since[SHADOW_CASCADES - 1] >= SHADOW_FAR_INTERVAL)
    {
        return all;
    }
    const uint32_t always = (1u << SHADOW_CROWD_CASCADE) - 1u; // not `near`: windows.h defines it
    return since[SHADOW_CROWD_CASCADE] >= SHADOW_SECOND_FACTOR * interval ? always | (1u << SHADOW_CROWD_CASCADE) : always;
}
constexpr uint32_t SHADOW_GROUP_ENTRY_BYTES = 12; // instance, group, and a bit per shadow view it passed
constexpr uint32_t SHADOW_LIGHT_NONE = 0;   // GpuShadowViews::light
constexpr uint32_t SHADOW_LIGHT_SUN = 1;
constexpr uint32_t SHADOW_LIGHT_MOON = 2;

// What a volume face provides.
struct SceneVertex
{
    float position[3];
    float normal[3];
    float tangent[4]; // w is the handedness
    float uv[2];
};

struct PackedPosition
{
    int16_t xyz[3]; // inside the geometry's bounds, see GeometryData::scale
    int16_t unused;
};
static_assert(sizeof(PackedPosition) == 8, "shaders read this layout");

// Skinned geometry's positions: full floats, same packed units. The cluster's positions
// address carries 1 in its low bit for these, as for deformed copies.
struct FloatPosition
{
    float xyz[3];
    float unused;
};
static_assert(sizeof(FloatPosition) == 16, "shaders read this layout");

struct PackedAttributes
{
    int16_t normal[2];  // octahedral
    int16_t tangent[2]; // octahedral; the lowest bit of tangent[1] is the handedness
    float uv[2];
};
static_assert(sizeof(PackedAttributes) == 16, "shaders read this layout");

struct GpuCluster
{
    float center[3];     // bounding sphere, in the positions' own scale
    float radius;
    uint32_t cone;       // normals: axis and cutoff as four signed bytes
    uint32_t triangles;
    uint64_t indices;    // device addresses
    uint64_t positions;
    uint64_t attributes;
};
static_assert(sizeof(GpuCluster) == 48, "shaders read this layout");

// A geometry's groups sit in the cluster table just before its clusters, so they come and
// go with them as one range.
struct GpuClusterGroup
{
    float center[3]; // bounding sphere of its clusters, in the positions' own scale
    float radius;
    uint32_t cone;   // as a cluster's, holding the normals of all its triangles
    uint32_t firstCluster;
    uint32_t clusterCount;
    uint32_t unused[5];
};
static_assert(sizeof(GpuClusterGroup) == sizeof(GpuCluster), "shares the cluster table");

// A skinned vertex's joints and weights. Weights add up to 65535. The blob keeps them right
// after the attributes, so a shader finds them from a cluster's two addresses alone.
struct SkinWeights
{
    uint8_t joints[4];   // of the skin, not of the skeleton
    uint16_t weights[4];
};
static_assert(sizeof(SkinWeights) == 12, "shaders read this layout");

struct GpuGeometry
{
    uint32_t firstGroup;
    uint32_t groupCount;   // 0 when its clusters are few enough to test directly
    uint32_t skinJoints;   // highest weighted palette index + 1; 0 without weights
    float radius;          // bounding sphere around the packed origin
    uint32_t firstCluster;
    uint32_t clusterCount; // 0 until its data has reached the GPU
    uint32_t coarser;      // the next LOD, or 0
    float coarserAt;       // distance / object size from which that LOD is used
    uint32_t buckets[CLUSTER_BUCKETS]; // clusters per triangle bucket: what one view of it can add to each list
};
static_assert(sizeof(GpuGeometry) == 48, "shaders read this layout, and GEOMETRY_WORDS in asrSceneCommon.glsl");
static_assert(offsetof(GpuGeometry, radius) == 12, "GEOMETRY_RADIUS_WORD in asrSceneCommon.glsl");

struct GpuInstance
{
    float rows[3][4]; // three rows of the matrix from packed positions to world
    float lodCenter[3]; // what LOD measures from: the same for every face of an object
    float lodSize;      // 0 means this instance's own bounding sphere
    uint32_t geometry;
    uint32_t material;
    uint32_t flags;
    uint32_t binding; // with INSTANCE_BOUND: its GpuBinding
    float cullCenter[3]; // the draw distance tests this sphere: a whole linkset, drawn whole
    float cullRadius;    // 0 means this instance's own bounding sphere
};
static_assert(sizeof(GpuInstance) == 96, "shaders read this layout");

// Avatars. A skeleton's joints carry the two newest poses the main thread gave, and the GPU
// carries the motion on from them to the frame's own time, so avatars move at render rate.
// A skin's palette is its joints' poses times their inverse bind matrices, made once per
// frame per skeleton and skin, and shared by every face and every view. A skinned instance
// draws through a geometry of its own, whose positions and bounds the skin passes rewrite
// each frame, in float metres relative to its skeleton's centre, so the other passes treat it as
// any other. An attached instance follows one joint. See asrSceneSkinC.glsl.
constexpr uint32_t SKIN_BLOCK = 64;          // vertices or clusters per workgroup of the skin passes
constexpr uint32_t SKIN_POSE = 0;            // the skin passes, in order
constexpr uint32_t SKIN_PALETTE = 1;
constexpr uint32_t SKIN_BIND = 2;
constexpr uint32_t SKIN_MORPH = 3;
constexpr uint32_t SKIN_VERTICES = 4;
constexpr uint32_t SKIN_CLUSTERS = 5;
constexpr uint32_t SKIN_GROUPS = 6;
constexpr uint32_t SKIN_VERTICES_LATE = 7; // same-frame recovery after current-depth culling
constexpr uint32_t SKIN_AUDIT = 8;         // position checks, after deformation
constexpr uint32_t SKIN_VERTICES_SHADOW = 9; // casters only a shadow asked for, after the moving cull
constexpr uint32_t SKIN_PHASES = 10;
// The GpuSceneCounts::skinWork dispatch of a skin vertex phase, or -1 for a direct one over
// every block: other phases, and audit mode, which deforms all chosen bindings early.
constexpr int32_t skinWorkOf(uint32_t phase, bool audit)
{
    return audit ? -1 : phase == SKIN_VERTICES ? 0 : phase == SKIN_VERTICES_LATE ? 1 : phase == SKIN_VERTICES_SHADOW ? 2 : -1;
}
constexpr uint32_t MORPH_NO_MASK = 0xFFFFFFFFu;
constexpr uint32_t BINDING_ATTACHED = 1;
constexpr uint32_t BINDING_SKINNED = 2;
constexpr uint32_t SKELETON_PARKED = 1;
constexpr uint32_t SKELETON_FULL_DETAIL = 2; // its shadow casts the visible LOD: no coarser twin
constexpr float SKELETON_MAX_LEAD = 1.1f;    // main-thread steps the motion is carried on, at most
constexpr float SKELETON_MAX_LEAD_SECONDS = 0.25f;

struct GpuJoint
{
    float rows[3][4];     // the newest pose, in render space
    float previous[3][4]; // the one before
    float rotationDelta[4]; // xyzw: shortest rotation between poses, with scale/shear removed
    float predicted[3][4]; // written once per joint per GPU frame, reused by every skin
    uint32_t skeleton;
    uint32_t unused[3];
};
static_assert(sizeof(GpuJoint) == 176, "shaders read this layout");

struct GpuSkeleton
{
    // Its joints' places at any permitted lead, as a cube. The centre is the common
    // origin of float skinned positions; size/stretch provide conservative LOD bounds.
    float boxCenter[3];
    float boxScale;
    uint32_t firstJoint;
    uint32_t jointCount;
    uint32_t time;         // of the newest pose, and of the one before: microseconds, wrapping
    uint32_t previousTime;
    float maxLead;         // steps of motion carried on past the newest pose, at most
    float stretch;         // newest affine Frobenius norm; predicted rotation preserves it
    float minLead;         // 0 to carry motion on; -1 to blend from the pose before, one gap late
    uint32_t flags;        // SKELETON_PARKED: no resident skinned consumers need palettes
};
static_assert(sizeof(GpuSkeleton) == 48, "shaders read this layout");
static_assert(offsetof(GpuSkeleton, flags) == 44, "shader skeleton flags offset");

struct GpuPaletteJob
{
    uint32_t joint;    // in the joint table
    uint32_t matrix;   // in the skin matrix table
    uint32_t skeleton;
    uint32_t unused;
};
static_assert(sizeof(GpuPaletteJob) == 16, "shaders read this layout");

struct GpuBinding
{
    uint32_t kind;        // 0 for a free entry, BINDING_ATTACHED or BINDING_SKINNED
    uint32_t instance;
    uint32_t skeleton;
    uint32_t palette;     // skinned: its first palette entry; attached: its joint, in the joint table
    uint32_t matrix;      // attached: skin matrix index; skinned: number of palette entries
    uint32_t source;      // skinned: the finest geometry of the chain it draws from
    uint32_t target;      // skinned: its own geometry
    uint32_t targetEntry; // skinned: its first entry in the cluster table: groups, then clusters
    float lod[4];         // what LOD measures from, in joint space for an attachment, and the object's size
    float sourceBox[4];   // skinned: the chain's packing box, centre and scale
    uint32_t positions;   // skinned: its first entry in the skinned position table
    uint32_t chosen;      // skinned, written by the GPU: the LOD drawn this frame
    uint32_t firstBlock;  // in the skin block table: its vertex blocks
    uint32_t groupCapacity; // groups room before its clusters
    uint64_t weights;     // skinned, written by the GPU: the chosen LOD's SkinWeights
    uint32_t morph;       // skinned: the GpuMorph its vertices start from, 0 for the geometry's own
    float reach;          // skinned: how far its vertices can be from their joints, before joint stretch
    uint32_t firstClusterBlock; // in the cluster block table
    uint32_t skinDemand;  // GPU: first culling phase that admitted this binding this frame
    // Shadow LOD: a skinned binding's shadow twin, a second binding of the same chain at the
    // coarser LOD its cascade's texel needs, drawn into the shadows only (INSTANCE_SHADOW_TWIN).
    uint32_t twin;        // the main binding: its twin, 0 for none
    uint32_t twinOf;      // the twin: its main binding; 0 for every other binding
    float lodWidth[4];    // skinned: each LOD's mean triangle width (GeometryData::triangleWidth) along the chain from source, 0 unknown
};
static_assert(sizeof(GpuBinding) == 128, "shaders read this layout");
static_assert(offsetof(GpuBinding, skinDemand) == 100, "shader deformation demand offset");

// System avatar morphs. A morph set is a mesh's base vertices and the sparse deltas of its
// targets, sorted by vertex, stored once and shared by every avatar wearing that mesh. A
// morph is one avatar's use of a set: a weight per target, and masks for targets that have
// them. The GPU rebuilds its vertices from the base, as the viewer's sums give them, only
// in a frame where its weights or masks changed, and skinning starts from them.
struct GpuMorphVertex
{
    float position[3];
    uint32_t firstDelta;
    float normal[3];
    uint32_t deltaCount;
    float binormal[3];
    float uv[2];
    uint32_t unused[3];
};
static_assert(sizeof(GpuMorphVertex) == 64, "shaders read this layout");

struct GpuMorphDelta
{
    float position[3];
    uint32_t target;
    float normal[3];
    uint32_t mask;     // its place in the morph's masks, or MORPH_NO_MASK
    float binormal[3];
    float uv[2];
    uint32_t unused[3];
};
static_assert(sizeof(GpuMorphDelta) == 64, "shaders read this layout");

struct GpuMorph
{
    uint32_t firstVertex; // of its set, in the morph vertex table
    uint32_t vertexCount;
    uint32_t weights;     // in the morph weight table: a weight per target, then the masks
    uint32_t masks;
    uint32_t output;      // in the morphed position and attribute tables
    float normalSoften;
    float bound;          // no morphed vertex moves further than this: the clusters' spheres widen by it
    uint32_t unused;
};
static_assert(sizeof(GpuMorph) == 32, "shaders read this layout");

struct GpuMorphWork
{
    uint32_t morph;
    uint32_t firstVertex;
};
static_assert(sizeof(GpuMorphWork) == 8, "shaders read this layout");

struct GpuMaterial
{
    float color[4];
    float uvRow0[3];  // 2x3 matrix from face UVs to texture UVs
    uint32_t texture; // see uiTextureBits()
    float uvRow1[3];
    float alphaCutoff; // masked instances keep pixels at or above this alpha
    float planarScale[3];  // planar mapping: packed position to scaled object position; terrain: to region metres
    uint32_t mapping;      // MATERIAL_*: where UVs come from
    float planarOffset[3];
    uint32_t flags;        // MATERIAL_FLAG_*
    // The other maps, MATERIAL_MAP_*: each its own texture and UV transform from face UVs.
    struct Map
    {
        float uvRow0[3];
        uint32_t texture; // see uiTextureBits(); used only with its MATERIAL_FLAG_*
        float uvRow1[3];
        float unused;
    } maps[3];
    float specular[4]; // legacy: specular colour, sRGB, and glossiness (exponent / 255)
    float envIntensity; // legacy: environment reflection, 0 to 1
    float glow;         // MaterialDesc::glow
    float metallic;     // MATERIAL_FLAG_PBR: glTF factors, times the ORM map's blue and green
    float roughness;
    float emissive[4];  // linear glTF emission RGB, padded for std430
};
static_assert(sizeof(GpuMaterial) == 224, "shaders read this layout");

constexpr uint32_t MATERIAL_MAP_NORMAL = 0;
constexpr uint32_t MATERIAL_MAP_SPECULAR = 1; // legacy specular; PBR's ORM
constexpr uint32_t MATERIAL_MAP_EMISSIVE = 2; // PBR
constexpr uint32_t MATERIAL_EXTRA_MAPS = 3;

constexpr uint32_t MATERIAL_FLAG_NORMAL_MAP = 1;
constexpr uint32_t MATERIAL_FLAG_SPECULAR_MAP = 2;
constexpr uint32_t MATERIAL_FLAG_FULLBRIGHT = 4;     // shown as its colour, unlit
constexpr uint32_t MATERIAL_FLAG_EMISSIVE_ALPHA = 8; // legacy: the diffuse alpha is an emissive mask
constexpr uint32_t MATERIAL_FLAG_BUMP_IMAGE = 16;     // the normal map is an LL built-in bump image: its alpha is not glossiness
constexpr uint32_t MATERIAL_FLAG_BUMP_BRIGHTNESS = 32; // LL's brightness bump: a normal map from the colour texture's luminance
constexpr uint32_t MATERIAL_FLAG_BUMP_DARKNESS = 64;   // the same, from its inverse
constexpr uint32_t MATERIAL_FLAG_LINEAR_COLOR = 128;   // glTF: the colour factor is linear, applied to the decoded texture
constexpr uint32_t MATERIAL_FLAG_ANIMATED_UV = 256;    // its UVs animate: masked and blended users cast as moving casters
constexpr uint32_t MATERIAL_FLAG_PBR = 512;            // glTF metallic-roughness; maps[MATERIAL_MAP_SPECULAR] is ORM

// MaterialDesc::legacyBump: LL's built-in bump maps (the edit window's Bumpiness).
constexpr uint32_t LEGACY_BUMP_NONE = 0;
constexpr uint32_t LEGACY_BUMP_IMAGE = 1;      // a standard bump image, in maps[MATERIAL_MAP_NORMAL]
constexpr uint32_t LEGACY_BUMP_BRIGHTNESS = 2; // from the colour texture, made in the shader
constexpr uint32_t LEGACY_BUMP_DARKNESS = 3;

constexpr uint32_t MATERIAL_FACE_UV = 0; // the face's own UVs
constexpr uint32_t MATERIAL_PLANAR = 1;  // from position and normal, as the viewer's planar mapping
constexpr uint32_t MATERIAL_TERRAIN = 2; // texture is a terrain's id: its layers blend, from region metres

// Ground blends four layers, as the viewer's terrain shaders do. A layer's UVs come from the
// position in region metres, through its 2x3 matrix: from x and y, or with three planes also
// from y and z and from x and z, weighted by the normal.
constexpr uint32_t TERRAIN_LAYERS = 4;
constexpr uint32_t TERRAIN_TEXTURES = 0;  // four detail textures, mixed through the alpha ramp
constexpr uint32_t TERRAIN_MATERIALS = 1; // four PBR materials, weighted from the same ramp

struct GpuTerrainLayer
{
    float uvRow0[3];
    uint32_t texture; // see uiTextureBits()
    float uvRow1[3];
    uint32_t unused;
    float color[4];   // the material's base colour factor; white for a texture
};
static_assert(sizeof(GpuTerrainLayer) == 48, "shaders read this layout");

struct GpuTerrain
{
    GpuTerrainLayer layers[TERRAIN_LAYERS];
    uint32_t ramp;    // the alpha ramp's texture bits, read at the composition and its noise
    uint32_t kind;    // TERRAIN_TEXTURES or TERRAIN_MATERIALS
    uint32_t planes;  // 1, or 3 for triplanar
    float sharpness;  // triplanar: how sharply the planes give way to each other
};
static_assert(sizeof(GpuTerrain) == 208, "shaders read this layout");

// A VkDrawIndirectCommand, and also Metal's MTLDrawPrimitivesIndirectArguments.
struct GpuDrawArguments
{
    uint32_t vertexCount;
    uint32_t instanceCount;
    uint32_t firstVertex;
    uint32_t firstInstance;
};
static_assert(sizeof(GpuDrawArguments) == 16, "APIs read this layout");

// An indirect dispatch, and how many entries it has to cover.
struct GpuWorkCount
{
    uint32_t groups[3];
    uint32_t entries;
};
static_assert(sizeof(GpuWorkCount) == 16, "shaders read this layout");

// The most groups in one mesh draw, and the most draws a list is split into, as asrSceneCounts.glsl.
constexpr uint32_t MESH_PART = 255 * 4096;
constexpr uint32_t MESH_PARTS = 8;

// What culling fills in. The late lists continue where the early ones ended, and so does
// the late part of the group list.
struct GpuSceneCounts
{
    GpuDrawArguments early[SCENE_LISTS];
    GpuDrawArguments late[SCENE_LISTS];
    GpuWorkCount retest;    // the late cull's entries
    GpuWorkCount groups[2]; // groups whose clusters are tested, early and late

    // Temporary, while the Mac's GPU page faults in the resolve are found: which of its
    // checks failed (GUARD_*), on how many pixels, and the largest bad value. A pixel that
    // fails one is drawn magenta and read no further, so it cannot fault.
    uint32_t guardBits;
    uint32_t guardPixels;
    uint32_t guardValue;

    // Entries a full list turned away this frame. The lists are sized for every cluster of
    // every instance, so this stays 0 below the MAX_VISIBLE_CLUSTERS cap.
    uint32_t dropped;

    // Mac OIT: not 0 once a pixel has more than MACOIT_LAYERS fragments, so a tail to
    // weight by moments. The tail pass draws from macoitTail, which the gate fills from the
    // blended lists, early then late, or leaves empty when there is no tail.
    uint32_t macoitTailSeen;
    uint32_t skinAuditSamples; // --audit: one actual GPU position per skinned cluster
    uint32_t skinAuditErrors;
    uint32_t skinAuditMaxError; // positive float bits: metres from direct float skinning
    GpuDrawArguments macoitTail[2 * SCENE_BLENDED_LISTS];
    GpuDrawArguments selection; // the early cull's selected clusters, for the selection mask
    GpuDrawArguments shadow[SCENE_LISTS]; // static casters into updated tiles, at GpuShadowViews::listStart[0]
    GpuWorkCount shadowGroups; // groups whose clusters are tested for a shadow view
    GpuDrawArguments shadowMoving[SCENE_LISTS]; // moving casters, at GpuShadowViews::listStart[1]
    GpuWorkCount shadowMovingGroups;  // moving casters' groups, from the group entries' end backwards
    // Shadow casters' triangles, static [0] and moving [1]: per cascade, and those drawn into
    // more than one cascade, once per further cascade (asrenderer_test's shadow line).
    uint32_t shadowViewTriangles[2][SHADOW_CASCADES];
    uint32_t shadowRepeatTriangles[2];
    // The frame's first refusal by a full list (turnAway() in asrSceneCullC.glsl): site
    // (bits 0-7, DROP_*), cull phase (8-15) and list (16-), then the slot asked for, the
    // room, the instance and the cluster or group.
    uint32_t droppedFirst[5];
    // The shadow reach passes' bound on each list's entries, static [0] (update frames) and
    // moving [1], per view: the layout passes place the lists from it (asrShadowFitC.glsl).
    uint32_t shadowDemand[2][MAX_SHADOW_VIEWS][SCENE_LISTS];
    uint32_t shadowWanted[2]; // views with any demand
    uint32_t shadowDrawn[2];  // views the pool took: static ones updated, moving ones drawn
    uint32_t shadowPlaced[2]; // pool entries the layout placed
    // Vertex blocks to deform, early, late and shadow: the binding's first claim lists its
    // chosen LOD's blocks (requestSkinAs()), the skin vertex passes dispatch over them only.
    GpuWorkCount skinWork[3];
    // Mesh-shader draws (asrSceneVisibilityMesh.glsl): each list's instanceCount as groups
    // in rows of up to MESH_ROW, written by asrMeshArgumentsC.glsl just before the draws,
    // for early, late, shadow and shadowMoving (MESH_DRAWS_*). A VkDrawMeshTasksIndirectCommandEXT
    // and a MTLDispatchThreadgroupsIndirectArguments. entries excludes padding in the last row.
    // A list longer than MESH_PART is drawn in several: see meshDrawParts().
    GpuWorkCount meshDraws[4][SCENE_LISTS][MESH_PARTS];
    // SCENE_SEEN_* bits: what the frame shows, set before it is lit (noteSeen() in
    // asrShadowReceiversC.glsl) with the arguments below. The CPU reads them a frame later for
    // what it cannot leave to the GPU: see setWaterVisible().
    uint32_t seen;
    // At GpuSceneView::cursor: 1 + the instance of the solid surface, its distance along the view
    // axis, and that of the first blended surface with enough cover. 0 without one.
    uint32_t cursorInstance; // noteCursor() in asrSceneResolve.glsl
    float cursorSolid;
    float cursorLayer; // noteCursorLayer() in asrSceneMacOITResolveC.glsl
    GpuWorkCount waterWork[4]; // WATER_WORK_*: dispatches, with no groups unless the frame shows water
    GpuDrawArguments starDraw; // no instances unless it shows sky
};
static_assert(sizeof(GpuSceneCounts) == 2804 + 2 * (MAX_SHADOW_VIEWS - 4) * SCENE_LISTS * 4 + 4 * SCENE_LISTS * MESH_PARTS * 16 + 2 * SHADOW_CASCADES * 4 + 80, "shaders read this layout");
static_assert(offsetof(GpuSceneCounts, seen) == 20492, "asrSceneResolve.glsl's SCENE_SEEN_OFFSET");
static_assert(offsetof(GpuSceneCounts, cursorLayer) == 20504, "asrSceneMacOITResolveC.glsl's CURSOR_LAYER_OFFSET");
constexpr uint32_t SCENE_SEEN_SKY = 1u << 0;   // a pixel showed the sky
constexpr uint32_t SCENE_SEEN_WATER = 1u << 1; // a pixel showed water: the camera above it, a surface or the horizon below it
constexpr uint32_t SCENE_SEEN_ALL = ~0u;       // before any readback: everything runs
constexpr uint32_t WATER_WORK_SCREEN = 0;    // the screen, 8 pixels a group
constexpr uint32_t WATER_WORK_PLANAR = 1;    // the planar reflection, 8 texels a group
constexpr uint32_t WATER_WORK_CULL = 2;      // its cull, 64 instances a group
constexpr uint32_t WATER_WORK_RECEIVERS = 3; // its shadow receivers, 16 texels a group
constexpr uint32_t RECEIVERS_PLANAR = 1;     // ScenePush::phase of the receivers pass over the planar reflection
constexpr uint32_t WATER_GATE_NONE = 0;      // GpuSceneView::waterGate: no water can show
constexpr uint32_t WATER_GATE_SEEN = 1;      // where a pixel shows it
constexpr uint32_t WATER_GATE_ALWAYS = 2;    // the camera under the water or within a wave of it
constexpr uint32_t MESH_DRAWS_EARLY = 0;
constexpr uint32_t MESH_DRAWS_LATE = 1;
constexpr uint32_t MESH_DRAWS_SHADOW = 2;
constexpr uint32_t MESH_DRAWS_SHADOW_MOVING = 3;

// One shadow view, written by the shadow fit pass. Positions are relative to the camera, as
// scenePosition() places vertices, so a far region keeps its precision.
struct GpuShadowView
{
    float viewProjection[16]; // camera-relative world to the map's clip space; depth 1 towards the light
    float planes[6][4];       // camera-relative; none on the light's side, which depth clamp keeps
    float lightDirection[4];  // towards the light; w: metres per texel
    float depthRange;         // metres from depth 0 to depth 1
    uint32_t layer;
    int32_t origin[2];        // the window's centre, in texels of the world-anchored grid across the light
    int32_t previousOrigin[2]; // last frame's: the shift pass moves the cache by the difference
    float depthOrigin;        // metres along the light the depth is measured from, stepped
    float lodScale;           // the camera's LOD scale the cache was drawn with
    uint32_t valid;           // 0: nothing cached yet
    // A local map's square in its layer: corner and texels across. 0 across: the whole layer
    // (a cascade). A local view's viewProjection is a perspective one (w: distance along the
    // light), lightDirection its forward and w the metres per texel one metre away.
    uint32_t rect[3];
};
static_assert(sizeof(GpuShadowView) == 224, "shaders read this layout");

struct GpuShadowViews
{
    float splits[8];   // each cascade's far distance from the camera, metres; SHADOW_CASCADES of them
    uint32_t count;    // views filled this frame, 0 with no light to cast
    uint32_t light;    // SHADOW_LIGHT_*
    uint32_t keep;     // a bit per cascade whose demand bits stay this frame: one drawn whole, or gone, starts again
    uint32_t forcedDue; // every cascade's bit the frame the casting light changes (asrShadowFitC.glsl); also puts cachedLight on 16 bytes
    float cachedLight[4]; // the light direction the cache was drawn for, stepped (ASRendererShadowSunStep)
    GpuShadowView views[MAX_SHADOW_VIEWS];
    uint32_t dirty[MAX_SHADOW_VIEWS][SHADOW_TILES]; // a word per tile row, a bit per tile: redraw this frame
    uint32_t receivers[MAX_SHADOW_VIEWS][SHADOW_TILES]; // tiles a visible pixel reads this frame: moving casters go only there
    // The fit pass keeps each cascade as it was before an update moved it: a cascade the pool
    // cannot take this update gets it back, re-placed for the camera, and its cache stays.
    GpuShadowView previous[SHADOW_CASCADES];
    // The layout passes' placement of the shadow lists in the pool, static [0] and moving [1]:
    // static entries live from the early cull to the store, moving ones after it, so both
    // start at 0. Read by the cull's admission and by the shadow draws.
    uint32_t listStart[2][SCENE_LISTS];
    uint32_t listRoom[2][SCENE_LISTS];
    uint32_t drawn[2];  // views placed: static ones updated this frame, moving ones drawn
    uint32_t redraw;    // views left out of an update: drawn whole at the next one
    uint32_t localCount; // local maps this frame, views SHADOW_CASCADES on (count stays the cascades')
    // Views with moving casters drawn, from the moving layout: the next shift pass leaves a
    // local map with none and no dirty tile alone, as its working map is its cache already.
    uint32_t movingViews;
    uint32_t movingPad[3];
    // What the cached maps hold of each texture slot, as texture feedback (asrShadowFitC.glsl
    // adds it every frame): a bit per level (1 << level, FEEDBACK_MAX_LEVEL + 1 levels) per
    // cascade, two cascades a word, from the first. Drawn by asrShadowMaskedF,
    // cleared with a cascade's full redraw. Without it a texture only a shadow showed (a leaf
    // canopy off screen) lost its size, and its shadow changed shape as the camera turned.
    uint32_t demand[SHADOW_DEMAND_SLOTS][SHADOW_DEMAND_WORDS];
};
static_assert(sizeof(GpuShadowViews) == 64 + MAX_SHADOW_VIEWS * 224 + 2 * MAX_SHADOW_VIEWS * SHADOW_TILES * 4 + SHADOW_CASCADES * 224 +
                                         4 * SCENE_LISTS * 4 + 32 + SHADOW_DEMAND_SLOTS * SHADOW_DEMAND_WORDS * 4,
              "shaders read this layout");
static_assert(offsetof(GpuSceneCounts, guardBits) == 816, "asrSceneResolve.glsl's GUARD_OFFSET");
static_assert(offsetof(GpuSceneCounts, macoitTailSeen) == 832, "asrSceneMacOIT.glsl's MACOIT_TAIL_SEEN_OFFSET");
static_assert(offsetof(GpuSceneCounts, skinAuditSamples) == 836, "asrSceneSkinAudit.glsl's counter offset");

// Transparency is Mac OIT, the viewer's own, rebuilt: the MACOIT_LAYERS nearest layers of each
// pixel are exact, found by their keys (22 bits of log depth above 8 bits of alpha, biased so
// every key is a positive normal float, so float and integer order agree), and what lies
// behind them is weighted by four power moments of its optical depth. See asrSceneMacOIT.glsl.
constexpr uint32_t MACOIT_LAYERS = 4;
constexpr uint32_t MACOIT_KEYS = 0; // the Mac OIT passes, in order
constexpr uint32_t MACOIT_TAIL = 1;
constexpr uint32_t MACOIT_COLOR = 2;
constexpr uint32_t MACOIT_EMPTY_KEY = 0xFFFFFFFFu; // behind every real key; keys compare as integers
constexpr uint32_t MACOIT_GATE = 6; // the cull shader's phase that fills GpuSceneCounts::macoitTail

// Mac OIT's state, one buffer kept between frames: the clear dispatch resets every pixel a
// frame touched. For P pixels: P * MACOIT_LAYERS keys, nearest first
// (empty: MACOIT_EMPTY_KEY); P farthest depths, the bits of a positive float (empty: 0); P
// fragment counts (empty: 0). Then the touched tiles, RESOLVE_GROUP_SIZE pixels square, T of
// them: the resolve's dispatch arguments (3 words, written by the gate), the tiles listed this
// frame (1 word), the dispatch's tile count (1 word), T flags (empty: 0) and T listed tiles.
// The runs after the keys are initialized to 0.
constexpr uint64_t macoitTiles(uint32_t width, uint32_t height)
{
    return uint64_t((width + RESOLVE_GROUP_SIZE - 1) / RESOLVE_GROUP_SIZE) * ((height + RESOLVE_GROUP_SIZE - 1) / RESOLVE_GROUP_SIZE);
}
constexpr uint64_t macoitResolveArgumentsOffset(uint32_t width, uint32_t height)
{
    return uint64_t(width) * height * (MACOIT_LAYERS + 2) * sizeof(uint32_t);
}
constexpr uint64_t macoitBytes(uint32_t width, uint32_t height)
{
    return macoitResolveArgumentsOffset(width, height) + (5 + 2 * macoitTiles(width, height)) * sizeof(uint32_t);
}

constexpr uint32_t GUARD_ENTRY = 1;     // a visibility pixel names an entry past the visible list
constexpr uint32_t GUARD_INSTANCE = 2;  // an entry names an instance past instanceEnd
constexpr uint32_t GUARD_CLUSTER = 4;   // an entry names a cluster past the cluster table
constexpr uint32_t GUARD_MATERIAL = 8;  // an instance names a material past the material table
constexpr uint32_t GUARD_ADDRESSES = 16; // a cluster's three addresses are not in one chunk, in order

// How the counts start each frame: only the draws' sizes are set.
GpuSceneCounts sceneCountsTemplate();

// An entry of the visible list, the retest list and the group list.
struct GpuListEntry
{
    uint32_t instance;
    uint32_t cluster;
};
static_assert(sizeof(GpuListEntry) == 8, "shaders read this layout");

// Push constants of every scene shader.
struct ScenePush
{
    uint64_t view;
    uint64_t instances;
    uint64_t geometries;
    uint64_t clusters;
    uint64_t materials;
    uint64_t visible;
    uint64_t counts;
    uint64_t retest;
    uint64_t pyramid;
    uint64_t groups; // the group list
    uint64_t feedback; // a word per texture slot: see FEEDBACK_SAMPLES
    uint64_t terrains;
    uint64_t macoit; // Mac OIT's per-pixel state: see macoitBytes()
    uint64_t skinWork; // vertex blocks to deform: three runs of GpuSceneView::blockEnd words, see GpuSceneCounts::skinWork
    uint32_t list;
    uint32_t phase;  // one of CULL_*, SKIN_*, MACOIT_*, or the pyramid level being read
};
static_assert(sizeof(ScenePush) == 120, "shaders read this layout");

// One cluster of a built geometry. Offsets count from the start of GeometryData::blob.
struct ClusterData
{
    float center[3];
    float radius;
    uint32_t cone;
    uint32_t triangles;
    uint32_t indexOffset; // in bytes, and four-byte aligned
};

// Clusters [firstCluster, firstCluster + clusterCount) of a built geometry.
struct ClusterGroupData
{
    float center[3];
    float radius;
    uint32_t cone;
    uint32_t firstCluster;
    uint32_t clusterCount;
};

// A geometry ready for the GPU: built on any thread, and moved into the queue. The blob
// is indices, then positions, then attributes, and goes up in one copy.
struct GeometryData
{
    std::vector<uint8_t> blob;
    std::vector<ClusterData> clusters;   // in group order
    std::vector<ClusterGroupData> groups; // empty when there are CLUSTERS_WITHOUT_GROUPS or fewer
    uint32_t positionsOffset = 0;
    uint32_t attributesOffset = 0;
    uint32_t vertexCount = 0;
    bool skinned = false; // SkinWeights follow the attributes
    float center[3] = { 0.f, 0.f, 0.f }; // packed = (object - center) / scale
    float scale = 1.f;
    float radius = 0.f;                  // in packed units, around the packed origin
    float triangleWidth = 0.f;           // object units: the mean triangle's, as an equilateral one

    // Skinned: for each joint index some weight names, the sphere around the vertices it
    // moves, in object space. How far a skin can move them from that joint follows from it,
    // so joints a skin lists but no vertex uses cost nothing.
    struct JointSphere
    {
        uint32_t joint;
        float center[3];
        float radius;
    };
    std::vector<JointSphere> jointSpheres;
};

// A box to pack into. The LODs of one face must share one, because an instance's
// matrix holds it and the GPU picks the LOD after that.
struct GeometryBox
{
    float center[3];
    float scale;
};

// Cuts a face into clusters and packs it. Takes about a hundred nanoseconds per triangle,
// so it belongs on a worker. Triangles are reordered, and vertices stay where they are.
// With no box given, the face's own bounds are used. weights, one per vertex, make a
// geometry that skinned instances can draw.
GeometryData buildGeometry(const SceneVertex* vertices, uint32_t vertexCount, const uint16_t* indices, uint32_t indexCount,
                           const GeometryBox* box = nullptr, const SkinWeights* weights = nullptr);

// A square of ground: a grid of (size + 1) by (size + 1) points, row after row, x first.
// size is a power of two.
struct TerrainGrid
{
    uint32_t size = 16;
    float origin[2] = { 0.f, 0.f }; // where the first point is, in region metres
    float spacing = 1.f;            // metres between points
    const float* heights = nullptr; // one per point
    const float* normals = nullptr; // three per point
    const float* blends = nullptr;  // two per point, the vertex UV: composition and noise
};

// One LOD of a patch of ground: every step-th point inside, and at every step all points of
// its four edges, so patches next to each other share their edges exactly at any LODs and
// never crack. A cell touching an edge fans out from its centre to the edge's points. Step 1
// is the full grid; a larger step must divide size and leave at least two cells per side.
void buildTerrainLod(const TerrainGrid& grid, uint32_t step, std::vector<SceneVertex>& vertices, std::vector<uint16_t>& indices);

struct SceneCamera3D
{
    float viewProjection[16]; // column-major, Y down, reversed depth; see makeCamera()
    float position[3];
    float viewRows[3][4];     // world to camera, looking down -Z
    float focal[2];           // the projection's x and y scales
    float nearClip;
    float lodScale;           // distances count this much more: above 1 lowers detail
    float farClip;            // nothing past this is drawn; 0 means no limit
    uint32_t debugView = 0;   // development: 0 shaded or a DEBUG_VIEW_* below
    // A tile of a larger picture (tileCamera()): where the view axis falls in the tile's own
    // -1 to 1 square, Y down, and how many tiles would span the picture each way.
    float centre[2] = { 0.f, 0.f };
    float tiles[2] = { 1.f, 1.f };
    // The mouse, 0 to 1 across the view from its top left, for SceneStats::cursorPoint; outside, none.
    float cursor[2] = { -1.f, -1.f };
};

// What GpuSceneView::debugView shows instead of the shaded scene.
constexpr uint32_t DEBUG_VIEW_NORMALS = 1;    // world normals as colours
constexpr uint32_t DEBUG_VIEW_ALBEDO = 2;     // the surface colour, no light
constexpr uint32_t DEBUG_VIEW_ALPHA_MODE = 3; // grey opaque, green cut-out, red blended
constexpr uint32_t DEBUG_VIEW_CLUSTERS = 4;   // one colour per drawn cluster
constexpr uint32_t DEBUG_VIEW_NO_OCCLUSION = 5; // shaded, with occlusion culling off
// 6 and 7 are shader-only: see asrSceneCommon.glsl.
constexpr uint32_t DEBUG_VIEW_SHADOW_CASCADES = 8; // each pixel's cascade as a colour, dark where shadowed; grey past them
constexpr uint32_t DEBUG_VIEW_NO_CONTACT = 9;      // shaded without contact shadows
constexpr uint32_t DEBUG_VIEW_SHADOW_PATH = 11;    // the shadow filter's path: green box, yellow box with high blockers, magenta disc
constexpr uint32_t DEBUG_VIEW_SHADOW_CAUSE = 10;   // why the sun or moon does not reach: red normal away, yellow inverted, blue to green the maps

// A look-at camera with reversed depth and no far plane. World space is the viewer's:
// right-handed, Z up. Y comes out flipped, as Vulkan wants it, and asr_spirv2msl turns
// that back for Metal, so one matrix suits both.
SceneCamera3D makeCamera(const float eye[3], const float target[3], float verticalFovRadians, float aspect, float nearClip);

// The same from the camera's own axes, for a camera that can roll. Both are unit length.
SceneCamera3D makeCameraFromAxes(const float eye[3], const float forward[3], const float up[3], float verticalFovRadians, float aspect,
                                 float nearClip, float farClip);

// Per view constants read by every scene shader.
struct GpuSceneView
{
    float viewProjection[16];
    float camera[4];
    float planes[6][4];       // pointing inwards: left, right, top, bottom, near, and one nothing fails
    float pixelSize[4];       // width, height, 1 / width, 1 / height
    float viewRows[3][4];
    float previousRows[3][4]; // the view the depth pyramid was made from
    float projection[4];      // focal x, focal y, near, LOD scale
    float previousProjection[4]; // focal x, focal y, near, and 0 when the pyramid cannot be used
    uint32_t listBase[SCENE_LISTS]; // where each list starts in the visible list
    uint32_t pyramidOffset[PYRAMID_MAX_LEVELS]; // where each level starts, in floats; level 1 is first
    uint32_t instanceEnd;
    uint32_t pyramidLevels;
    float farClip;            // a true distance from the camera, so turning changes nothing; 0 is no limit
    uint32_t feedback;        // the texture feedback window and place: see FEEDBACK_SAMPLES
    uint32_t visibleEnd;      // entries in the visible list, and of the two tables, which the
    uint32_t clusterEnd;      // resolve checks before it reads through them: see GpuSceneCounts::guard
    uint32_t materialEnd;
    uint32_t groupEnd;        // entries in the group list; the retest list's are retestEnd

    // The avatar tables, in SceneTable order from Skeletons, and what the skin passes cover.
    uint64_t skinTables[16];
    uint64_t drawOnly;        // not 0: a bit per skeleton, and only instances bound to one set are drawn
    uint32_t time;            // the frame's own time, microseconds, wrapping as GpuSkeleton::time does
    uint32_t paletteEnd;
    uint32_t bindingEnd;
    uint32_t blockEnd;        // vertex blocks
    uint32_t morphWorkEnd;
    uint32_t jointEnd;
    uint32_t skinAudit;
    uint32_t clusterBlockEnd;
    uint32_t debugView;       // SceneCamera3D::debugView
    uint32_t selectionEnd;    // entries the selection list holds; 0: nothing selected, none drawn
    uint64_t selection;       // the selection list: the early cull's clusters of selected instances
    uint32_t hiddenSelections; // not 0: outlines show behind other objects too, fainter
    float outlineWidth;       // pixels
    float selectionColors[9][4]; // SELECTION_COLOR_*, as the viewer's colour table has them
    uint64_t atmosphere;      // the frame's GpuAtmosphere (asratmosphere.h), after the view in its buffer
    uint64_t exposure;        // GpuExposure, which the exposure pass writes from the sky
    float userExposure;       // RenderExposure: multiplies the exposure the sky gives
    float toneMix;            // RenderTonemapMix: 0 the exposed colour clamped, 1 fully tone mapped
    uint32_t toneMapper;      // TONE_MAPPER_*
    float bloomStrength;      // ASRendererBloomStrength: the share of all light spread by bloom
    float glowStrength;       // RenderGlowStrength, 0 with RenderGlow off: SL glow's light into bloom
    float exposureAdaptation; // ASRendererExposureAdaptation: 1 adapts fully to the light, less adapts partly
    uint64_t resolveTiles;    // GpuResolveTiles: the resolve's tiles by material kind
    uint32_t shadowListEnd;   // the shadow list pool, entries; the layout passes place the lists in it, the shadow group entries follow
    uint32_t shadowGroupEnd;  // room for shadow group entries
    uint32_t shadowCascades;  // cascades fitted and drawn, 0 with shadows off
    float shadowDistance;     // metres the cascades reach at most
    uint64_t shadowViews;     // GpuShadowViews
    uint64_t shadowLists;     // shadow clusters, then shadow group entries
    float shadowResolution;   // texels across a cascade
    uint32_t shadowDirtyCount; // spheres at shadowDirty
    uint64_t shadowDirty;     // world spheres (x, y, z, radius) whose cached shadow is stale; a negative radius: all
    float shadowLightStep;    // cosine of ASRendererShadowSunStep: the cache's light moves when the light leaves it
    uint32_t shadowUpdate;    // 1: the shadow maps are redrawn this frame; 0: every reader uses the last ones (ASRendererShadowInterval)
    uint64_t instanceLods;    // a word per instance: the LOD every view draws it with, chosen by CULL_LOD; LOD_UNKNOWN when new
    uint64_t lodProposals;    // a word per instance: a static caster's next LOD, taken when an update redraws every view; else LOD_UNKNOWN
    uint64_t shadowReach;     // a word per instance: the shadow views it casts into, a bit each (CULL_REACH_*), for every reader
    uint64_t contactShadows;  // the contact shadow pass's work list: see asrContactShadows.glsl
    float anisotropy;         // the samplers' (RenderAnisotropicLevel), 1 for none: giveFeedback() asks for what they read
    uint32_t selectionStamp;  // this frame's mark in the selection tiles (asrOverlayMaskF.glsl), never 0
    uint32_t retestEnd;       // entries the retest list holds
    float shadowLodTexels;    // ASRendererShadowLodTexels: a shadow twin's widest mean triangle, in texels of its finest cascade
    uint32_t shadowDue;       // a bit per cascade redrawn this frame (static and moving casters); 0 with shadowUpdate 0
    float glowDelta;         // ToneInput::glowDelta
    uint64_t probes;          // GpuProbes (asrprobes.h)
    float aoRadius;           // SkyInput's ambient occlusion settings
    float aoPower;
    float aoThickness;
    uint32_t aoLayout;        // SkyInput::aoLayout(): 0 with it off
    uint64_t lights;          // GpuLights (asrlights.h)
    float cameraLodPixels;    // AvatarDetail::pixels(): a skinned binding's widest mean triangle on screen, in pixels
    uint32_t waterGate;       // WATER_GATE_*: see waterGate()
    uint32_t waterGatePad[2]; // the vec4s below start on 16 bytes
    float centre[4];          // SceneCamera3D::centre, this view's, then the depth pyramid's
    float whole[4];           // the whole picture's focal x and y, width and height: the view's own unless it is a tile
    float cursor[4];          // SceneCamera3D::cursor as a pixel, then as given
};
// The selection mask's tiles, SELECTION_TILE pixels square: the mask pass stamps the ones it
// covers, and the outline searches only near them (F16).
constexpr uint32_t SELECTION_TILE = 16;

// The contact shadow pass's work list, as ContactShadowsRef: a 32-byte header, then up to
// CONTACT_MAX_ENTRIES bands of 16 bytes. Its first 16 bytes are the main pass's indirect dispatch.
constexpr uint32_t CONTACT_GROUP = 128;
constexpr uint32_t CONTACT_MAX_ENTRIES = 4 * 132;
constexpr uint64_t CONTACT_SHADOWS_BYTES = 32 + uint64_t(CONTACT_MAX_ENTRIES) * 16;

// The resolve runs once per material kind, each over only the tiles holding that kind
// (asrSceneClassifyC.glsl). Header: a dispatch per kind slot; then each kind's tile list,
// resolveTileCapacity() entries apart.
constexpr uint32_t RESOLVE_KINDS = 3;      // sky, surface, terrain (RESOLVE_KIND_* in asrSceneCommon.glsl)
constexpr uint32_t RESOLVE_KIND_SLOTS = 4; // the header's room
constexpr uint32_t RESOLVE_TILES_HEADER = RESOLVE_KIND_SLOTS * 16;
inline uint32_t resolveTileCapacity(uint32_t width, uint32_t height)
{
    return ((width + RESOLVE_GROUP_SIZE - 1) / RESOLVE_GROUP_SIZE) * ((height + RESOLVE_GROUP_SIZE - 1) / RESOLVE_GROUP_SIZE);
}
inline uint64_t resolveTilesBytes(uint32_t width, uint32_t height)
{
    return RESOLVE_TILES_HEADER + uint64_t(RESOLVE_KINDS) * resolveTileCapacity(width, height) * 4;
}
static_assert(sizeof(GpuSceneView) == 1104, "shaders read this layout");
static_assert(offsetof(GpuSceneView, centre) == 1056, "std430 aligns a vec4 to 16");
static_assert(offsetof(GpuSceneView, probes) == 1008, "std430 aligns a uint64_t to 8");
static_assert(offsetof(GpuSceneView, shadowDirty) % 8 == 0, "std430 aligns a uint64_t to 8");
static_assert(offsetof(GpuSceneView, instanceLods) % 8 == 0, "std430 aligns a uint64_t to 8");
static_assert(offsetof(GpuSceneView, shadowViews) % 8 == 0, "std430 aligns a uint64_t to 8");
// The atmosphere follows the view in its buffer, and its shader struct holds vec4s.
static_assert(sizeof(GpuSceneView) % 16 == 0, "the atmosphere after the view must stay 16-byte aligned");

// RenderTonemapType's values: LL's two, then the new renderer's own.
constexpr uint32_t TONE_MAPPER_PBR_NEUTRAL = 0; // Khronos PBR Neutral
constexpr uint32_t TONE_MAPPER_ACES = 1;        // ACES, Hill's fit: LL's default
constexpr uint32_t TONE_MAPPER_AGX = 2;         // AgX

constexpr uint32_t CLOUD_SHADE_SIZE = 128; // cells a side of the map of the clouds' shade, 16 m each

// What the exposure pass leaves for the frame's readers.
struct GpuExposure
{
    float exposure;    // what scene colour is multiplied by before tone mapping, without RenderExposure
    float illuminance; // on a horizontal surface at the camera: sky and sun, the floor applied
    float pad[2];
    float skyIrradiance[3]; // the sky alone on that surface, rgb, in the sun's units: the clouds' ambient
    float pad2;
    float twilightBand[3];  // the sky low under the sun once it has set, rgb: the twilight arch's source
    float pad3;
    // Surface lighting, made once per frame from the sky (see lightSurface() in asrSceneCommon.glsl).
    float sunLight[3];  // the sun's illuminance on a surface facing it, after the air, rgb
    float pad4;
    float sunDirection[3]; // world, as the atmosphere's
    float pad5;
    float moonLight[3]; // the same for the moon
    float pad6;
    float moonDirection[3];
    float pad7;
    float ambient[9][4]; // irradiance from the sky and the ground below as order-2 spherical harmonics, rgb, already convolved
    // The clouds' shade on the world (asrCloudShadeC.glsl), read by cloudShade() in asrSceneCommon.glsl.
    float cloudAxes[4][4]; // the map's two axes across the light, for the sun then the moon; w: the camera's place in its cell
    uint32_t cloudLights;  // bit 0 the sun, bit 1 the moon: shaded by clouds this frame
    float cloudDiffused;   // of the light a cloud keeps from the direct beam, the share that still comes down, scattered
    uint32_t pad8[2];
    uint32_t cloudShade[CLOUD_SHADE_SIZE * CLOUD_SHADE_SIZE]; // two 16-bit shares, the sun's and the moon's
};
static_assert(offsetof(GpuExposure, cloudAxes) == 256 && offsetof(GpuExposure, cloudShade) == 336, "shaders read this layout");
// Where outlines meet, the mask keeps the higher one, so the order is OpenGL's precedence.
constexpr uint32_t SELECTION_COLOR_FACE = 0;            // the face tool's tint, not an outline
constexpr uint32_t SELECTION_COLOR_HIGHLIGHT_CHILD = 1; // HighlightChildColor: a child the pointer would pick
constexpr uint32_t SELECTION_COLOR_HIGHLIGHT_ROOT = 2;  // HighlightParentColor
constexpr uint32_t SELECTION_COLOR_CHILD = 3;           // SilhouetteChildColor
constexpr uint32_t SELECTION_COLOR_ROOT = 4;            // SilhouetteParentColor
constexpr uint32_t SELECTION_COLOR_TRANSIENT = 5;       // ContextSilhouetteColor: the pie menu's object, never shown hidden
constexpr uint32_t SELECTION_COLOR_INSPECT = 6;         // HighlightInspectColor: the one the Inspect list picks
constexpr uint32_t SELECTION_COLOR_FOCUS = 7;           // the media focus colour
constexpr uint32_t SELECTION_COLOR_REMOVE = 8;          // red: Ctrl takes highlighted objects out of the selection
constexpr uint32_t SELECTION_COLORS = 9;
static_assert(offsetof(GpuSceneView, selection) % 8 == 0, "std430 aligns a uint64_t to 8");

// How many mesh draws each list takes this frame, from the room it has (GpuSceneCounts::meshDraws).
struct MeshDrawParts
{
    uint8_t camera[SCENE_LISTS]{};
    uint8_t shadow = 1; // any one list can take the whole shadow pool

    uint32_t count(uint32_t meshPhase, uint32_t list) const { return meshPhase >= MESH_DRAWS_SHADOW ? shadow : camera[list]; }
};
MeshDrawParts meshDrawParts(const GpuSceneView& view); // after SceneStore::fillView()

// ScenePush::list for one part of a list's mesh draw, and where its arguments are.
constexpr uint32_t meshDrawPush(uint32_t list, uint32_t part)
{
    return list | (part << 8);
}
constexpr uint64_t meshDrawOffset(uint32_t meshPhase, uint32_t list, uint32_t part)
{
    return offsetof(GpuSceneCounts, meshDraws) + ((uint64_t(meshPhase) * SCENE_LISTS + list) * MESH_PARTS + part) * sizeof(GpuWorkCount);
}

// The view's shadow part, after SceneStore::fillView(): `cascades` 0 turns shadows off.
void fillShadowView(GpuSceneView& view, uint32_t cascades, uint32_t mapSize, float distance, uint64_t shadowViews, uint64_t shadowLists);

// The time skeletons and views are stamped with.
uint32_t sceneTime(std::chrono::steady_clock::time_point time);

// previous is the camera of the frame that left the depth pyramid, or null when there is none.
void fillSceneView(GpuSceneView& view, const SceneCamera3D& camera, const SceneCamera3D* previous, uint32_t width, uint32_t height);
// The scene point under the mouse in the finished frame `view` drew; false over the sky.
bool cursorPoint(const GpuSceneView& view, const GpuSceneCounts& counts, float point[3]);

// A depth pyramid is a plain array of floats. Level L holds, for each block of 2^L by 2^L
// pixels, the farthest depth in it. Level 0 is the depth buffer itself. Sizes round up,
// so a texel always covers exactly its 2x2 below, and no level needs filtering. Fills
// in where each level starts, and returns the number of floats.
uint32_t pyramidLayout(uint32_t width, uint32_t height, uint32_t offsets[PYRAMID_MAX_LEVELS], uint32_t& levels);

inline uint32_t pyramidLevelSize(uint32_t pixels, uint32_t level)
{
    return (pixels + (1u << level) - 1) >> level;
}

// Instances: which geometry and material, and where.
struct InstanceDesc
{
    uint32_t geometry = 0;
    uint32_t material = 0;
    uint32_t flags = 0;      // INSTANCE_DOUBLE_SIDED, INSTANCE_MASKED, a rank
    float objectToWorld[12]; // three rows
    float lodCenter[3] = { 0.f, 0.f, 0.f }; // shared by an object's faces, so they agree on an LOD
    float lodSize = 0.f;     // 0 uses the instance's own bounding sphere
    float cullCenter[3] = { 0.f, 0.f, 0.f }; // the draw distance's sphere: the whole linkset
    float cullRadius = 0.f;  // 0 uses the instance's own bounding sphere
    float hudDepth = 0.f;    // INSTANCE_HUD: the HUD pass's sort distance along the HUD camera, as OpenGL's

    // On a skeleton: with a skin, the geometry is skinned, objectToWorld and lodCenter are
    // unused, and LOD measures from the skeleton. Without one, the instance follows joint:
    // objectToWorld and lodCenter are then in that joint's space.
    uint32_t skeleton = 0;
    uint32_t skin = 0;
    uint32_t joint = 0;
    uint32_t morph = 0; // skinned: from addMorph(), its set made from this geometry's vertices
    // Skinned, without a morph: the finest of a chain only its shadow twin draws (simplified
    // shadow LODs), in place of geometry's own coarser LODs. 0 for those.
    uint32_t shadowGeometry = 0;
};

// One morph target: the vertices it moves and, for each, deltas of position, normal and
// binormal (3 floats) and UV (2). A masked target's deltas are scaled per vertex by a mask
// each avatar gives, as clothing alpha masks do.
struct MorphTargetDesc
{
    std::vector<uint32_t> vertices;
    std::vector<float> positions;
    std::vector<float> normals;
    std::vector<float> binormals;
    std::vector<float> uvs;
    bool masked = false;
};

// A mesh's base vertices, 3 floats each and 2 for UVs, in the order its geometry has them.
struct MorphSetDesc
{
    std::vector<float> positions;
    std::vector<float> normals;
    std::vector<float> binormals;
    std::vector<float> uvs;
    std::vector<MorphTargetDesc> targets;
    float normalSoften = 0.65f; // how much of a normal delta counts, as the viewer softens them
};

// A rigged mesh's skin: for each of its joints, inverse bind times bind shape as three rows,
// and which joint of a skeleton it is. All skeletons number their joints alike.
struct SkinDesc
{
    std::vector<float> matrices; // 12 per joint
    std::vector<uint16_t> joints;
};

// Texture animation (llSetTextureAnim), as the viewer's LLTextureAnim modes.
constexpr uint32_t TEXTURE_ANIM_ON = 0x01;
constexpr uint32_t TEXTURE_ANIM_LOOP = 0x02;
constexpr uint32_t TEXTURE_ANIM_REVERSE = 0x04;
constexpr uint32_t TEXTURE_ANIM_PING_PONG = 0x08;
constexpr uint32_t TEXTURE_ANIM_SMOOTH = 0x10;
constexpr uint32_t TEXTURE_ANIM_ROTATE = 0x20;
constexpr uint32_t TEXTURE_ANIM_SCALE = 0x40;

// A face's texture animation. With TEXTURE_ANIM_ON the scene store rewrites the material's
// UV rows each frame, from the frame's time; what the animation leaves is the face's own.
// No padding: the viewer compares and hashes it as bytes.
struct TextureAnimDesc
{
    int64_t at = 0;        // steady_clock microseconds at which the frame counter was counter
    uint32_t mode = 0;     // TEXTURE_ANIM_*; without ON, nothing animates
    float counter = 0.f;   // frames, before looping, reversing and start
    float rate = 0.f;      // frames per second
    float sizeX = 0.f;     // the frame grid; 0 for none
    float sizeY = 0.f;
    float start = 0.f;     // first frame
    float length = 0.f;    // frames; 0 for the whole grid
    float rotation = 0.f;  // the face's own transform, radians
    float scaleS = 1.f;
    float scaleT = 1.f;
    float offsetS = 0.f;
    float offsetT = 0.f;
};
static_assert(sizeof(TextureAnimDesc) == 56, "compared and hashed as bytes, so it has no padding");

// The 2x3 UV matrix of a face transform, as the viewer's LLFace::xform(): rotate about the
// centre, then scale, then offset.
void uvTransformRows(float c, float s, float scaleS, float scaleT, float offsetS, float offsetT, float row0[3], float row1[3]);

// An animated face's UV rows at time, as the viewer's LLViewerTextureAnim::animateTextures().
void textureAnimRows(const TextureAnimDesc& anim, std::chrono::steady_clock::time_point time, float row0[3], float row1[3]);

struct MaterialDesc
{
    float color[4] = { 1.f, 1.f, 1.f, 1.f };
    float uvRow0[3] = { 1.f, 0.f, 0.f };
    float uvRow1[3] = { 0.f, 1.f, 0.f };
    uint32_t texture = 0;
    float alphaCutoff = 0.5f;
    bool planar = false;
    float planarScale[3] = { 0.f, 0.f, 0.f };
    float planarOffset[3] = { 0.f, 0.f, 0.f };

    // Not 0: a terrain from addTerrain(), whose layers this blends, and texture is unused. The
    // planar scale and offset then take packed positions to region metres, and a vertex's
    // UV is its composition and noise.
    uint32_t terrain = 0;

    // With TEXTURE_ANIM_ON, uvRow0 and uvRow1 are animated from this instead.
    TextureAnimDesc anim;

    // Lighting. A map is used when its texture is not 0.
    struct Map
    {
        uint32_t texture = 0;
        float uvRow0[3] = { 1.f, 0.f, 0.f };
        float uvRow1[3] = { 0.f, 1.f, 0.f };
        bool animated = false; // with TEXTURE_ANIM_ON: its rows are the colour texture's, animated with them
    } maps[MATERIAL_EXTRA_MAPS];
    float specular[4] = { 0.f, 0.f, 0.f, 0.f }; // legacy: sRGB colour and glossiness, 0 to 1
    float envIntensity = 0.f;
    float emissive[3] = {};     // glTF emissive factor, independent of base colour and glow
    float glow = 0.f;           // the face's glow, 0 to 1 (LLTextureEntry::getGlow()): into the image's alpha for bloom
    bool fullbright = false;
    bool emissivePending = false; // authored map not yet resident
    bool emissiveAlpha = false; // legacy DIFFUSE_ALPHA_MODE_EMISSIVE
    bool linearColor = false;   // glTF: color is linear, applied to the decoded texture (MATERIAL_FLAG_LINEAR_COLOR)
    bool pbr = false;           // glTF metallic-roughness (MATERIAL_FLAG_PBR): specular, envIntensity unused
    float metallic = 0.f;
    float roughness = 1.f;
    uint32_t legacyBump = LEGACY_BUMP_NONE;
};

struct TerrainLayerDesc
{
    uint32_t texture = 0;
    float uvRow0[3] = { 1.f, 0.f, 0.f };
    float uvRow1[3] = { 0.f, 1.f, 0.f };
    float color[4] = { 1.f, 1.f, 1.f, 1.f };
};

struct TerrainDesc
{
    TerrainLayerDesc layers[TERRAIN_LAYERS];
    uint32_t ramp = 0;
    uint32_t kind = TERRAIN_TEXTURES;
    uint32_t planes = 1;
    float sharpness = 8.f;
};

struct TerrainCommand
{
    uint32_t id = 0;
    TerrainDesc desc;
};

struct GeometryCommand
{
    uint32_t id = 0;
    GeometryData data;
    uint32_t coarser = 0;
    float coarserAt = 0.f;
};

struct InstanceCommand
{
    enum class Type : uint8_t
    {
        Set,
        Remove
    };
    Type type = Type::Set;
    uint32_t id = 0;
    InstanceDesc desc;
};

struct MaterialCommand
{
    uint32_t id = 0;
    MaterialDesc desc;
};

struct SkeletonCommand
{
    uint32_t id = 0;
    uint32_t jointCount = 0;  // not 0: the skeleton is new
    std::vector<float> rows;  // a pose, 12 per joint, or empty
    uint32_t time = 0;
    uint32_t interpolate = 0; // not 0: drawn one gap late, blended between the last two poses, a gap at most this long (microseconds)
};

struct SkinCommand
{
    uint32_t id = 0;
    SkinDesc desc;
};

struct MorphSetCommand
{
    uint32_t id = 0;
    MorphSetDesc desc;
};

struct MorphCommand
{
    uint32_t id = 0;
    uint32_t set = 0;            // not 0: the morph is new
    uint32_t target = 0xFFFFFFFFu; // not that: a mask for this target, else weights
    std::vector<float> values;
};

// Handed over in one piece by SceneQueue::take().
struct SceneCommands
{
    std::vector<TerrainCommand> terrains;
    std::vector<MaterialCommand> materials;
    std::vector<GeometryCommand> geometries;
    std::vector<SkeletonCommand> skeletons;
    std::vector<SkinCommand> skins;
    std::vector<MorphSetCommand> morphSets;
    std::vector<MorphCommand> morphs;
    std::vector<InstanceCommand> instances;
    std::vector<uint32_t> removedGeometries;
    std::vector<uint32_t> removedMaterials;
    std::vector<uint32_t> removedTerrains;
    std::vector<uint32_t> removedSkeletons;
    std::vector<std::pair<uint32_t, bool>> residentSkeletons;
    std::vector<std::pair<uint32_t, bool>> fullDetailSkeletons;
    std::vector<uint32_t> removedSkins;
    std::vector<uint32_t> removedMorphSets;
    std::vector<uint32_t> removedMorphs;

    bool empty() const
    {
        return terrains.empty() && materials.empty() && geometries.empty() && skeletons.empty() && skins.empty() && morphSets.empty() &&
               morphs.empty() && instances.empty() && removedGeometries.empty() && removedMaterials.empty() && removedTerrains.empty() &&
               removedSkeletons.empty() && residentSkeletons.empty() && fullDetailSkeletons.empty() && removedSkins.empty() && removedMorphSets.empty() && removedMorphs.empty();
    }
};

// What the main thread and workers call while the render thread runs. Instances
// can name a geometry before its data has reached the GPU, and appear once it has.
class SceneQueue
{
public:
    SceneQueue();

    // coarser is a geometry added earlier, packed in the same box, that takes over
    // once distance / object size passes coarserAt. Instances name the finest LOD.
    uint32_t addGeometry(GeometryData&& data, uint32_t coarser = 0, float coarserAt = 0.f);

    // Takes effect once no instance, and no finer LOD, still uses it.
    void removeGeometry(uint32_t id);

    uint32_t addMaterial(const MaterialDesc& desc);
    void setMaterial(uint32_t id, const MaterialDesc& desc);
    void removeMaterial(uint32_t id);

    // A ground blend, which materials name by MaterialDesc::terrain. Ids start at 1.
    uint32_t addTerrain(const TerrainDesc& desc);
    void setTerrain(uint32_t id, const TerrainDesc& desc);
    void removeTerrain(uint32_t id);

    uint32_t addInstance(const InstanceDesc& desc);
    void setInstance(uint32_t id, const InstanceDesc& desc);
    void removeInstance(uint32_t id);

    // An avatar's or animated object's joints. Ids start at 1. A pose is jointCount
    // matrices of three rows, joint to render space, as of time; the GPU carries the motion
    // between the last two on to each frame's time. Removal waits for its last instance.
    // With interpolate, it is drawn one gap late instead, blended between the last two
    // poses, so it never overshoots: for far avatars posed every few frames. The gap counts
    // as at most interpolate, so the first pose after a rest does not take seconds.
    uint32_t addSkeleton(uint32_t jointCount);
    void poseSkeleton(uint32_t id, const float* rows, uint32_t jointCount, std::chrono::steady_clock::time_point time,
                      std::chrono::microseconds interpolate = std::chrono::microseconds(0));
    void removeSkeleton(uint32_t id);
    // Not resident: its skinned instances give back their deformed copies and draw nothing,
    // for an avatar well out of view. Resident again, they are skinned in that same update.
    void setSkeletonResident(uint32_t id, bool resident);
    // Full detail (the local avatar, and those set to always render fully): its skinned
    // meshes cast the LOD they show, off screen too, never a coarser shadow twin's (an SL
    // body's lower LODs often lack whole parts).
    void setSkeletonFullDetail(uint32_t id, bool full);

    // Ids start at 1. Removal waits for its last instance.
    uint32_t addSkin(SkinDesc&& desc);
    void removeSkin(uint32_t id);

    // Ids start at 1. A morph starts with every weight 0 and no masks, which is the base
    // mesh. A mask has a value per vertex of its target, in the target's order. Removal
    // of either waits for its last user.
    uint32_t addMorphSet(MorphSetDesc&& desc);
    void removeMorphSet(uint32_t id);
    uint32_t addMorph(uint32_t set);
    void setMorphWeights(uint32_t id, const float* weights, uint32_t count);
    void setMorphMask(uint32_t id, uint32_t target, const float* values, uint32_t count);
    void removeMorph(uint32_t id);

    // Every manual reflection probe there is, replacing those set before.
    void setProbes(std::vector<ProbeVolume>&& probes);

    // Every local light there is this frame, My Lights included, replacing those set before.
    void setLights(LightSet&& lights);

    // Render thread.
    void take(SceneCommands& commands);
    bool takeProbes(std::vector<ProbeVolume>& probes); // false when none were set since
    bool takeLights(LightSet& lights); // false when none were set since: the last ones stay
    uint32_t reserveGeometry(); // for the store's own geometries
    uint32_t reserveInstance(); // for the store's own instances (shadow twins)
    void releaseGeometry(uint32_t id);
    void releaseInstance(uint32_t id);
    void releaseMaterial(uint32_t id);
    void releaseTerrain(uint32_t id);
    void releaseSkeleton(uint32_t id);
    void releaseSkin(uint32_t id);
    void releaseMorphSet(uint32_t id);
    void releaseMorph(uint32_t id);

private:
    uint32_t takeId(std::vector<uint32_t>& free, uint32_t& next); // with mMutex held

    std::mutex mMutex; // held only to move a command, so neither thread really waits
    SceneCommands mCommands;
    std::vector<ProbeVolume> mProbeVolumes;
    bool mProbesSet = false;
    LightSet mLights;
    bool mLightsSet = false;
    std::vector<uint32_t> mFreeGeometries;
    std::vector<uint32_t> mFreeInstances;
    std::vector<uint32_t> mFreeMaterials;
    std::vector<uint32_t> mFreeTerrains;
    std::vector<uint32_t> mFreeSkeletons;
    std::vector<uint32_t> mFreeSkins;
    std::vector<uint32_t> mFreeMorphSets;
    std::vector<uint32_t> mFreeMorphs;
    uint32_t mNextMorphSet = 1;
    uint32_t mNextMorph = 1;
    uint32_t mNextGeometry = 1; // 0 is the empty geometry
    uint32_t mNextInstance = 0;
    uint32_t mNextMaterial = 1; // 0 is plain white
    uint32_t mNextTerrain = 1;  // 0 means none
    uint32_t mNextSkeleton = 1;
    uint32_t mNextSkin = 1;
};

} // namespace asr
