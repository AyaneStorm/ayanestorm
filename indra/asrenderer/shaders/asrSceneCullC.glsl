/**
 * asrSceneCullC.glsl
 * Finds the clusters to draw. The draw counts are the list lengths, so the draws that
 * follow need nothing from the CPU. It does six jobs, chosen by push.phase:
 *
 * Early: one thread per instance. Picks an LOD, and tests the instance against the view
 * and against last frame's depth pyramid. A small geometry has its clusters tested right
 * there, each also for facing away. A larger one has its groups tested the same way, and
 * each group that passes goes on the group list. What the pyramid hides goes on the
 * retest list, and the rest is drawn.
 *
 * Groups early: one thread per cluster of each group on the list, tested as above. So a
 * dense mesh close up is spread over many threads, not walked by one.
 *
 * Late: one thread per retest entry, tested against the pyramid of this frame's depth. A
 * group that passes goes on the late part of the group list, for groups late.
 *
 * Audit, and groups audit: as early, but with no occlusion test: a test's way of finding
 * what occlusion got wrong.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"
#include "asrSceneSkinDemand.glsl"
#include "asrShadowPlace.glsl"

layout(local_size_x = 64) in;

const uint CULL_EARLY = 0u;
const uint CULL_LATE = 1u;
const uint CULL_AUDIT = 2u;
const uint CULL_GROUPS_EARLY = 3u;
const uint CULL_GROUPS_LATE = 4u;
const uint CULL_GROUPS_AUDIT = 5u;
const uint CULL_GROUPS_SHADOW = 7u;
const uint CULL_LOD = 8u;
const uint CULL_MOVING = 9u;
const uint CULL_GROUPS_MOVING = 10u;
const uint CULL_REACH_STATIC = 11u;  // update frames, after the LOD job
const uint CULL_LAYOUT_STATIC = 12u; // one workgroup, after it
const uint CULL_REACH_MOVING = 13u;  // every frame, after the shadow store
const uint CULL_LAYOUT_MOVING = 14u;
const uint LOD_UNKNOWN = 0xFFFFFFFFu; // a new instance index, or a new LOD table
layout(buffer_reference, std430) buffer LodsRef { uint items[]; };

const uint WHOLE_INSTANCE = 0xFFFFFFFFu;
const uint RETEST_GROUP = 0x80000000u;
const uint MAX_LODS = 4u;
const uint CLUSTER_GROUP_SIZE = 32u;
const uint GROUPS_PER_WORKGROUP = 2u; // 64 threads, one per cluster of a group

struct DrawArguments
{
    uint vertexCount;
    uint instanceCount;
    uint firstVertex;
    uint firstInstance;
};

struct WorkCount
{
    uint groups[3]; // an indirect dispatch
    uint entries;
};

layout(buffer_reference, std430) buffer CountsRef
{
    DrawArguments early[LISTS];
    DrawArguments late[LISTS];
    WorkCount retest;
    WorkCount groupWork[2]; // early, late
    uint guard[3]; // the resolve's, see GpuSceneCounts::guard
    uint dropped;  // entries a full list turned away
    uint macoitTailSeen;
    uint countsUnused[3];
    DrawArguments macoitTail[2u * BLENDED_LISTS];
    DrawArguments selection; // see addSelected()
    DrawArguments shadow[LISTS]; // see drawShadow()
    WorkCount shadowGroups;
    DrawArguments shadowMoving[LISTS];
    WorkCount shadowMovingGroups;
    uint shadowViewTriangles[2][SHADOW_CASCADES]; // see drawShadow()
    uint shadowRepeatTriangles[2];
    uint droppedFirst[5]; // see GpuSceneCounts
    uint opacityMipTiles;
    uint shadowDemand[2 * SHADOW_CASCADES * LISTS]; // [(moving * SHADOW_CASCADES + view) * LISTS + list]: see reachShadows()
    uint shadowWanted[2];
    uint shadowDrawn[2];
    uint shadowPlaced[2];
};

const uint MACOIT_GATE = 6u;
layout(buffer_reference, std430) writeonly buffer ListWriteRef { ListEntry items[]; };
layout(buffer_reference, std430) readonly buffer PyramidRef { float values[]; };

// Which camera the pyramid belongs to in this job.
vec4 occluderRows[3];
vec2 occluderFocal;
float occluderNear;
bool testOcclusion;

bool latePhase()
{
    return push.phase == CULL_LATE || push.phase == CULL_GROUPS_LATE;
}

bool earlyPhase()
{
    return push.phase == CULL_EARLY || push.phase == CULL_GROUPS_EARLY;
}

// True when every pixel the sphere covers already shows something nearer. The screen
// rectangle of a perspective sphere comes from the two lines through the eye that touch
// it, in each axis.
bool hiddenByPyramid(ViewRef view, vec3 center, float radius)
{
    if (!testOcclusion)
    {
        return false;
    }
    const vec3 eye = transformPoint(occluderRows, center);
    const float distanceAlong = -eye.z;
    if (distanceAlong - radius <= occluderNear)
    {
        return false; // reaches the near plane, or is behind it
    }

    const vec2 cx = vec2(-eye.x, -distanceAlong);
    const vec2 cy = vec2(-eye.y, -distanceAlong);
    const vec2 vx = vec2(sqrt(dot(cx, cx) - radius * radius), radius);
    const vec2 vy = vec2(sqrt(dot(cy, cy) - radius * radius), radius);
    const vec2 lowX = mat2(vx.x, vx.y, -vx.y, vx.x) * cx;
    const vec2 highX = mat2(vx.x, -vx.y, vx.y, vx.x) * cx;
    const vec2 lowY = mat2(vy.x, vy.y, -vy.y, vy.x) * cy;
    const vec2 highY = mat2(vy.x, -vy.y, vy.y, vy.x) * cy;

    // In pixels, where y runs down the screen.
    const vec2 size = view.pixelSize.xy;
    const vec2 lowest = vec2(0.5 + 0.5 * lowX.x / lowX.y * occluderFocal.x, 0.5 - 0.5 * highY.x / highY.y * occluderFocal.y) * size;
    const vec2 highest = vec2(0.5 + 0.5 * highX.x / highX.y * occluderFocal.x, 0.5 - 0.5 * lowY.x / lowY.y * occluderFocal.y) * size;
    if (highest.x <= 0.0 || highest.y <= 0.0 || lowest.x >= size.x || lowest.y >= size.y)
    {
        return false; // the pyramid says nothing about what was off screen
    }

    const uvec2 first = uvec2(max(floor(lowest), vec2(0.0)));
    const uvec2 last = uvec2(min(floor(highest), size - 1.0));

    // The level where the rectangle spans at most two texels each way.
    const uint span = max(last.x - first.x, last.y - first.y);
    const uint level = clamp(uint(findMSB(span) + 1), 1u, view.pyramidLevels);
    const uvec2 from = first >> level;
    const uvec2 to = last >> level;
    const uint row = pyramidLevelSize(uint(size.x), level);
    const uint offset = view.pyramidOffset[level - 1u];
    PyramidRef pyramid = PyramidRef(push.pyramid);
    const float farthest = min(min(pyramid.values[offset + from.y * row + from.x], pyramid.values[offset + from.y * row + to.x]),
                               min(pyramid.values[offset + to.y * row + from.x], pyramid.values[offset + to.y * row + to.x]));

    // Reversed depth with no far plane: depth is near / distance.
    return occluderNear / (distanceAlong - radius) < farthest;
}

// The camera in packed space. Which side of a triangle faces the camera survives any
// affine transform, so the normal cone stays valid for stretched prims this way.
vec3 cameraInPacked(Instance instance, vec3 camera)
{
    const mat3 linear = mat3(instance.rows[0].xyz, instance.rows[1].xyz, instance.rows[2].xyz); // transposed
    const vec3 offset = camera - vec3(instance.rows[0].w, instance.rows[1].w, instance.rows[2].w);
    return inverse(transpose(linear)) * offset;
}

// For a cluster or a group: true when every triangle inside the sphere faces away.
bool facesAway(uint cone, vec3 center, float radius, vec3 camera)
{
    const float cutoff = float(int(cone) >> 24) / 127.0;
    if (cutoff >= 1.0)
    {
        return false;
    }
    const vec3 axis = vec3(float(int(cone << 24) >> 24), float(int(cone << 16) >> 24), float(int(cone << 8) >> 24)) / 127.0;
    const vec3 toSphere = center - camera;
    return dot(toSphere, axis) >= cutoff * length(toSphere) + radius;
}

uint kindOf(uint flags)
{
    return (flags & INSTANCE_BLENDED) != 0u ? BLENDED_KIND + ((flags >> 1) & 1u) : (flags >> 1) & 3u; // sceneKind()
}

uint listOf(uint flags, uint triangles)
{
    return kindOf(flags) * 4u + (triangles <= 2u ? 0u : triangles <= 8u ? 1u : triangles <= 32u ? 2u : 3u);
}

// No direction of the matrix can stretch more than this, whatever its rotation and
// stretch, so a sphere scaled by it stays around the object.
float scaleBoundOf(Instance instance)
{
    const vec3 row0 = instance.rows[0].xyz;
    const vec3 row1 = instance.rows[1].xyz;
    const vec3 row2 = instance.rows[2].xyz;
    return sqrt(dot(row0, row0) + dot(row1, row1) + dot(row2, row2));
}

// Every list write takes its place with an atomic add, checked against the room left. A
// thread that finds the list full takes its add back, so the count ends at the entries
// written and is what the draw or dispatch that reads it covers. No place is handed out
// twice: the count is at the room or above while any thread is taking an add back.
const uint TAKE_BACK = 0xFFFFFFFFu; // adds as minus one

// Where a refusal happened, GpuSceneCounts::droppedFirst.
const uint DROP_DRAW = 1u;
const uint DROP_SELECTED = 2u;
const uint DROP_RETEST = 3u;
const uint DROP_GROUP = 4u;
const uint DROP_SHADOW = 5u;
const uint DROP_SHADOW_GROUP = 6u;

// The first refusal of the frame also records what was refused and where (audit R4).
void turnAway(CountsRef counts, uint site, uint list, uint slot, uint room, uint instanceIndex, uint id)
{
    if (atomicAdd(counts.dropped, 1u) == 0u)
    {
        counts.droppedFirst[0] = site | (push.phase << 8) | (list << 16);
        counts.droppedFirst[1] = slot;
        counts.droppedFirst[2] = room;
        counts.droppedFirst[3] = instanceIndex;
        counts.droppedFirst[4] = id;
    }
}

// Where a list's room ends: where the next one starts.
uint listEnd(ViewRef view, uint list)
{
    return list + 1u < LISTS ? view.listBase[list + 1u] : view.visibleEnd;
}

void draw(ViewRef view, Instance instance, uint instanceIndex, uint clusterId, uint triangles)
{
    const uint list = listOf(instance.flags, triangles);
    const uint room = listEnd(view, list) - view.listBase[list];
    CountsRef counts = CountsRef(push.output_counts);
    ListWriteRef visible = ListWriteRef(push.visible);
    if (latePhase())
    {
        // The late list carries on where the early one ended, so a visibility pixel
        // numbers one entry of one list whichever draw made it.
        const uint earlyCount = counts.early[list].instanceCount;
        const uint slot = atomicAdd(counts.late[list].instanceCount, 1u);
        if (slot >= room - earlyCount)
        {
            atomicAdd(counts.late[list].instanceCount, TAKE_BACK);
            turnAway(counts, DROP_DRAW, list, earlyCount + slot, room, instanceIndex, clusterId);
            return;
        }
        if (slot == 0u)
        {
            counts.late[list].firstInstance = earlyCount;
        }
        visible.items[view.listBase[list] + earlyCount + slot] = ListEntry(instanceIndex, clusterId);
    }
    else
    {
        const uint slot = atomicAdd(counts.early[list].instanceCount, 1u);
        if (slot >= room)
        {
            atomicAdd(counts.early[list].instanceCount, TAKE_BACK);
            turnAway(counts, DROP_DRAW, list, slot, room, instanceIndex, clusterId);
            return;
        }
        visible.items[view.listBase[list] + slot] = ListEntry(instanceIndex, clusterId);
    }
    if (earlyPhase() || latePhase()) requestSkin(view, instance, latePhase());
}

// A selected instance in view: every cluster of the LOD the scene draws goes on the
// selection list, hidden ones too, so the mask has the same surface the scene shows and
// what lies behind other objects. Its skinning is asked for, as a drawn cluster asks.
void addSelected(ViewRef view, Instance instance, uint instanceIndex, Geometry geometry)
{
    CountsRef counts = CountsRef(push.output_counts);
    const uint first = atomicAdd(counts.selection.instanceCount, geometry.clusterCount);
    const uint stored = first >= view.selectionEnd ? 0u : min(geometry.clusterCount, view.selectionEnd - first);
    if (stored < geometry.clusterCount)
    {
        atomicAdd(counts.selection.instanceCount, stored - geometry.clusterCount); // gives the rest back
        turnAway(counts, DROP_SELECTED, 0u, first + geometry.clusterCount, view.selectionEnd, instanceIndex, geometry.clusterCount);
    }
    ListWriteRef selection = ListWriteRef(view.selection);
    for (uint i = 0u; i < stored; ++i)
    {
        selection.items[first + i] = ListEntry(instanceIndex, geometry.firstCluster + i);
    }
    requestSkin(view, instance, false);
}

void retest(ViewRef view, uint instanceIndex, uint clusterId)
{
    CountsRef counts = CountsRef(push.output_counts);
    const uint slot = atomicAdd(counts.retest.entries, 1u);
    if (slot >= view.retestEnd)
    {
        atomicAdd(counts.retest.entries, TAKE_BACK);
        turnAway(counts, DROP_RETEST, 0u, slot, view.retestEnd, instanceIndex, clusterId);
        return;
    }
    if ((slot & 63u) == 0u)
    {
        atomicAdd(counts.retest.groups[0], 1u);
    }
    ListWriteRef(push.retest).items[slot] = ListEntry(instanceIndex, clusterId);
}

// A group whose clusters are to be tested, by the groups job of the same phase. The late
// part of the list carries on where the early part ended.
void addGroup(ViewRef view, uint instanceIndex, uint groupId)
{
    CountsRef counts = CountsRef(push.output_counts);
    const uint work = latePhase() ? 1u : 0u;
    const uint base = work == 1u ? counts.groupWork[0].entries : 0u;
    const uint slot = atomicAdd(counts.groupWork[work].entries, 1u);
    if (slot >= view.groupEnd - base)
    {
        atomicAdd(counts.groupWork[work].entries, TAKE_BACK);
        turnAway(counts, DROP_GROUP, 0u, base + slot, view.groupEnd, instanceIndex, groupId);
        return;
    }
    if (slot % GROUPS_PER_WORKGROUP == 0u)
    {
        atomicAdd(counts.groupWork[work].groups[0], 1u);
    }
    ListWriteRef(push.groups).items[base + slot] = ListEntry(instanceIndex, groupId);
}

// From the finest LOD to the one wanted at this distance from the camera. An LOD still on its
// way is passed over.
uint geometryAtDistance(ViewRef view, Instance instance, float scaleBound, float distanceToCamera)
{
    GeometriesRef geometries = GeometriesRef(push.geometries);
    uint id = instance.geometry;
    Geometry geometry = geometries.items[id];
    if (geometry.coarser == 0u)
    {
        return id;
    }

    const float size = instance.lod.w <= 0.0 ? geometry.radius * scaleBound : instance.lod.w;
    const float ratio = distanceToCamera * view.projection.w / size;
    for (uint lod = 1u; lod < MAX_LODS && geometry.coarser != 0u; ++lod)
    {
        if (geometry.clusterCount != 0u && ratio <= geometry.coarserAt)
        {
            break;
        }
        const Geometry coarser = geometries.items[geometry.coarser];
        if (coarser.clusterCount == 0u && geometry.clusterCount != 0u)
        {
            break;
        }
        id = geometry.coarser;
        geometry = coarser;
    }
    return id;
}

uint chooseGeometry(ViewRef view, Instance instance, float scaleBound)
{
    const vec3 center = instance.lod.w <= 0.0 ? vec3(instance.rows[0].w, instance.rows[1].w, instance.rows[2].w) : instance.lod.xyz;
    return geometryAtDistance(view, instance, scaleBound, distance(center, view.camera.xyz));
}

// A blended cluster the camera shows: Mac OIT shades its layers with the shadow maps, but
// they are not in the depth asrShadowReceiversC.glsl reads, so glass over the sky marked
// nothing, its moving casters were not drawn and its opacity levels not built (audit S3,
// S8). Its bound marks what asrShadowReceiversC.glsl marks for each point of it: the
// cascades its points are read from, as asr_shadow_sun() picks them (the finest whose window
// holds the point, and the next one in its blend band), with the filter's reach. Where reads
// are redirected to a finer map, its opacity levels gate looks at these marks itself
// (asrShadowOpacityMipsC.glsl). The shadow fit cleared the marks before this cull.
void markTiles(ShadowViewsRef shadows, uint v, vec2 at, float reach, float tile)
{
    const uint columns = shadowTileBits(at.x - reach, at.x + reach, tile);
    const int first = max(int(floor((at.y - reach) / tile)), 0);
    const int last = min(int(ceil((at.y + reach) / tile)) - 1, int(SHADOW_TILES) - 1);
    for (int row = first; row <= last && columns != 0u; ++row)
    {
        atomicOr(shadows.receivers[v * SHADOW_TILES + uint(row)], columns);
    }
}

void markBlendedReceivers(ViewRef view, vec3 relative, float radius)
{
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    const uint count = view.shadowCascades == 0u ? 0u : min(shadows.count, SHADOW_CASCADES);
    const float size = view.shadowResolution;
    const float tile = size / float(SHADOW_TILES);
    for (uint i = 0u; i < count; ++i)
    {
        const float texel = shadows.views[i].lightDirection.w;
        const vec2 at = ((shadows.views[i].viewProjection * vec4(relative, 1.0)).xy * 0.5 + 0.5) * size;
        const float inside = min(min(at.x, size - at.x), min(at.y, size - at.y)) - SHADOW_FILTER_MARGIN; // as shadowPlace()
        const float extent = radius / texel;
        if (inside + extent < 0.0)
        {
            continue; // no point of it inside this window: read from a coarser cascade
        }
        markTiles(shadows, i, at, extent + SHADOW_RECEIVER_REACH, tile);
        if (inside - extent >= SHADOW_BLEND * size)
        {
            break; // every point of it is read from this cascade alone
        }
    }
}

void testCluster(ViewRef view, Instance instance, uint instanceIndex, uint clusterId, vec3 camera, float scaleBound)
{
    const Cluster cluster = ClustersRef(push.clusters).items[clusterId];
    if ((instance.flags & INSTANCE_DOUBLE_SIDED) == 0u && facesAway(cluster.cone, cluster.center, cluster.radius, camera))
    {
        return;
    }
    const vec3 center = transformPoint(instance.rows, cluster.center);
    const float radius = cluster.radius * scaleBound;
    if (!insideView(view, center, radius))
    {
        return;
    }
    if (!hiddenByPyramid(view, center, radius))
    {
        draw(view, instance, instanceIndex, clusterId, cluster.triangles);
        if ((instance.flags & INSTANCE_BLENDED) != 0u && (earlyPhase() || latePhase()))
        {
            markBlendedReceivers(view, center - view.camera.xyz, radius);
        }
    }
    else if (earlyPhase())
    {
        retest(view, instanceIndex, clusterId);
    }
}

void testGroup(ViewRef view, Instance instance, uint instanceIndex, uint groupId, vec3 camera, float scaleBound)
{
    const ClusterGroup group = ClusterGroupsRef(push.clusters).items[groupId];
    if ((instance.flags & INSTANCE_DOUBLE_SIDED) == 0u && facesAway(group.cone, group.center, group.radius, camera))
    {
        return;
    }
    const vec3 center = transformPoint(instance.rows, group.center);
    const float radius = group.radius * scaleBound;
    if (!insideView(view, center, radius))
    {
        return;
    }
    if (!hiddenByPyramid(view, center, radius))
    {
        addGroup(view, instanceIndex, groupId);
    }
    else if (earlyPhase())
    {
        retest(view, instanceIndex, RETEST_GROUP | groupId);
    }
}

// A view can draw only the instances bound to chosen skeletons: avatars over a plain colour.
bool chosenByView(ViewRef view, Instance instance)
{
    if ((instance.flags & INSTANCE_HUD) != 0u)
    {
        return false; // HUD space: drawn by the HUD pass only
    }
    if (view.drawOnly == 0ul)
    {
        return true;
    }
    if ((instance.flags & INSTANCE_BOUND) == 0u)
    {
        return false;
    }
    const uint skeleton = BindingsRef(view.skinTables[SKIN_TABLE_BINDINGS]).items[instance.binding].skeleton;
    return (WordsRef(view.drawOnly).words[skeleton >> 5] & (1u << (skeleton & 31u))) != 0u;
}

// Shadow views (see asrscene.h): tested by the early cull, right after the instance has its
// LOD, so nothing about an instance is worked out twice. Every bound is transformed once and
// tested against each view still in its mask. No facing test and no occlusion: OpenGL draws
// its shadow maps with culling off, so a one-sided face casts from both sides.
struct ShadowGroupEntry
{
    uint instance;
    uint group;
    uint views; // a bit per shadow view the group's sphere is inside
};
layout(buffer_reference, std430) buffer ShadowGroupsRef { ShadowGroupEntry items[]; };

ShadowGroupsRef shadowGroups(ViewRef view)
{
    return ShadowGroupsRef(view.shadowLists + uint64_t(view.shadowListEnd) * 8ul);
}

// The views of `candidates` whose box holds the sphere, `relative` to the camera.
uint shadowViewsOf(ViewRef view, vec3 relative, float radius, uint candidates)
{
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    uint passed = 0u;
    for (uint bits = candidates; bits != 0u; bits &= bits - 1u)
    {
        const uint v = uint(findLSB(bits));
        bool inside = true;
        for (int i = 0; i < 6 && inside; ++i)
        {
            inside = dot(shadows.views[v].planes[i], vec4(relative, 1.0)) >= -radius;
        }
        passed |= inside ? 1u << v : 0u;
    }
    return passed;
}

// Moving casters are drawn every frame; static ones only into their views' dirty tiles.
// Moved lately, skinned, or a cutout whose texture animates: its holes move across the light,
// so a cached shadow would keep an old frame (audit M3). A solid caster casts without its
// texture, so its animated colour stays cached.
bool movingCaster(Instance instance)
{
    if ((instance.flags & (INSTANCE_MOVING | INSTANCE_BOUND)) != 0u)
    {
        return true;
    }
    return (instance.flags & (INSTANCE_MASKED | INSTANCE_BLENDED)) != 0u &&
           (MaterialsRef(push.materials).items[instance.material].flags & MATERIAL_FLAG_ANIMATED_UV) != 0u;
}

// The views of `candidates` where the sphere touches a dirty tile.
uint dirtyViewsOf(ViewRef view, vec3 relative, float radius, uint candidates)
{
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    const float size = view.shadowResolution;
    const float tile = size / float(SHADOW_TILES);
    uint passed = 0u;
    for (uint bits = candidates; bits != 0u; bits &= bits - 1u)
    {
        const uint v = uint(findLSB(bits));
        const vec2 at = ((shadows.views[v].viewProjection * vec4(relative, 1.0)).xy * 0.5 + 0.5) * size;
        const float reach = radius / shadows.views[v].lightDirection.w;
        const uint columns = shadowTileBits(at.x - reach, at.x + reach, tile);
        const int first = max(int(floor((at.y - reach) / tile)), 0);
        const int last = min(int(ceil((at.y + reach) / tile)) - 1, int(SHADOW_TILES) - 1);
        for (int row = first; row <= last && columns != 0u; ++row)
        {
            if ((shadows.dirty[v * SHADOW_TILES + uint(row)] & columns) != 0u)
            {
                passed |= 1u << v;
                break;
            }
        }
    }
    return passed;
}

// One entry per view in `views`, all taken with one atomic, in the list the layout job
// placed (layoutShadows()). Its room is the reach bound of every view it placed, so nothing
// is turned away unless the pool left a view out, which `views` then no longer holds.
void drawShadow(ViewRef view, Instance instance, uint instanceIndex, uint clusterId, uint triangles, uint views)
{
    const bool moving = movingCaster(instance);
    const uint side = moving ? 1u : 0u;
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    // finestReader() may fold into a finer view than the reach's, one not due this frame too.
    views &= shadows.drawn[side] & view.shadowDue;
    if (views == 0u)
    {
        return;
    }
    const uint list = listOf(instance.flags, triangles);
    const uint base = shadows.listStart[side * LISTS + list];
    const uint room = shadows.listRoom[side * LISTS + list];
    const uint wanted = uint(bitCount(views));
    CountsRef counts = CountsRef(push.output_counts);
    uint slot = moving ? atomicAdd(counts.shadowMoving[list].instanceCount, wanted) : atomicAdd(counts.shadow[list].instanceCount, wanted);
    if (slot + wanted > room)
    {
        if (moving)
        {
            atomicAdd(counts.shadowMoving[list].instanceCount, 0u - wanted);
        }
        else
        {
            atomicAdd(counts.shadow[list].instanceCount, 0u - wanted);
        }
        turnAway(counts, DROP_SHADOW, list, slot + wanted, room, instanceIndex, clusterId);
        return;
    }
    ListWriteRef lists = ListWriteRef(view.shadowLists);
    for (uint bits = views; bits != 0u; bits &= bits - 1u)
    {
        const uint at = base + slot;
        const uint v = uint(findLSB(bits));
        lists.items[at] = ListEntry(instanceIndex | (v << SHADOW_VIEW_SHIFT), clusterId);
        ++slot;
        if (view.skinAudit != 0u && v < SHADOW_CASCADES) // --audit only: the counters contend
        {
            atomicAdd(counts.shadowViewTriangles[moving ? 1 : 0][v], triangles);
        }
    }
    if (view.skinAudit != 0u && wanted > 1u)
    {
        atomicAdd(counts.shadowRepeatTriangles[moving ? 1 : 0], triangles * (wanted - 1u));
    }
    // Moving casters are culled after the final depth: skinned by SKIN_VERTICES_SHADOW
    // unless the main view already asked.
    requestSkinAs(view, instance, moving ? SKIN_DEMAND_SHADOW : SKIN_DEMAND_EARLY);
}

// Static casters' group entries from the start, moving ones' from the end backwards: an
// instance is one or the other, so the room for every group holds both.
void addShadowGroup(ViewRef view, uint instanceIndex, uint groupId, uint views, bool moving)
{
    CountsRef counts = CountsRef(push.output_counts);
    const uint staticUsed = moving ? counts.shadowGroups.entries : 0u;
    const uint slot = moving ? atomicAdd(counts.shadowMovingGroups.entries, 1u) : atomicAdd(counts.shadowGroups.entries, 1u);
    if (slot + staticUsed >= view.shadowGroupEnd)
    {
        if (moving)
        {
            atomicAdd(counts.shadowMovingGroups.entries, TAKE_BACK);
        }
        else
        {
            atomicAdd(counts.shadowGroups.entries, TAKE_BACK);
        }
        turnAway(counts, DROP_SHADOW_GROUP, moving ? 1u : 0u, slot + staticUsed, view.shadowGroupEnd, instanceIndex, groupId);
        return;
    }
    if (slot % GROUPS_PER_WORKGROUP == 0u)
    {
        if (moving)
        {
            atomicAdd(counts.shadowMovingGroups.groups[0], 1u);
        }
        else
        {
            atomicAdd(counts.shadowGroups.groups[0], 1u);
        }
    }
    shadowGroups(view).items[moving ? view.shadowGroupEnd - 1u - slot : slot] = ShadowGroupEntry(instanceIndex, groupId, views);
}

// A moving caster's views: where its footprint touches a tile some visible pixel reads
// (asrShadowReceiversC.glsl), and where it is at least a texel wide: a smaller one casts
// nothing that view can show. Receivers are marked with the depth filter's reach; `extra`
// texels widen the caster's footprint by what the opacity filter reads beyond it, the same
// test as wider marks, paid only by casters that write the opacity map.
uint receiverViewsOf(ViewRef view, vec3 relative, float radius, float extra, uint candidates)
{
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    const float size = view.shadowResolution;
    const float tile = size / float(SHADOW_TILES);
    uint passed = 0u;
    for (uint bits = candidates; bits != 0u; bits &= bits - 1u)
    {
        const uint v = uint(findLSB(bits));
        const float texel = shadows.views[v].lightDirection.w;
        if (radius * 2.0 < texel)
        {
            continue;
        }
        const vec2 at = ((shadows.views[v].viewProjection * vec4(relative, 1.0)).xy * 0.5 + 0.5) * size;
        const float reach = radius / texel + extra;
        const uint columns = shadowTileBits(at.x - reach, at.x + reach, tile);
        const int first = max(int(floor((at.y - reach) / tile)), 0);
        const int last = min(int(ceil((at.y + reach) / tile)) - 1, int(SHADOW_TILES) - 1);
        for (int row = first; row <= last && columns != 0u; ++row)
        {
            if ((shadows.receivers[v * SHADOW_TILES + uint(row)] & columns) != 0u)
            {
                passed |= 1u << v;
                break;
            }
        }
    }
    return passed;
}

// The views a bound passes: inside the box, then for a static caster on a dirty tile, for a
// moving one on a receiver tile.
// A moving cluster's cascades, `passed`, reduced to the finest that must hold it: a coarser
// cascade reads inside a finer one's window from that finer map (shadowGather() in
// asrShadow.glsl), so a cluster wholly inside cascade v's window, with a coarse texel to
// spare, is drawn into v alone, for every coarser cascade that needed it too. An 80-avatar
// crowd drew 27 M of its 69 M shadow triangles into two cascades (D1, 28 November 2026). Not
// where a pixel inside cascade v lies past its depth (GpuShadowViews::deep): the coarser map
// is read there as drawn. Clusters only: a group's views are its clusters' candidates.
uint finestReader(ViewRef view, vec3 relative, float radius, uint passed)
{
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    const float size = view.shadowResolution;
    for (uint v = 0u; v + 1u < shadows.count && v + 1u < SHADOW_CASCADES; ++v)
    {
        if ((passed & ~((2u << v) - 1u)) == 0u)
        {
            break; // nothing coarser to fold in
        }
        if ((shadows.deep & (1u << v)) != 0u)
        {
            continue;
        }
        const vec2 at = ((shadows.views[v].viewProjection * vec4(relative, 1.0)).xy * 0.5 + 0.5) * size;
        const float texel = shadows.views[v].lightDirection.w;
        const vec2 inside = min(at, vec2(size) - at) - (radius + shadows.views[v + 1u].lightDirection.w) / texel;
        if (min(inside.x, inside.y) >= 0.0)
        {
            return (passed & ((1u << v) - 1u)) | (1u << v);
        }
    }
    return passed;
}

uint castingViewsOf(ViewRef view, Instance instance, bool moving, vec3 relative, float radius, uint candidates)
{
    // Only the cascades redrawn this frame (view.shadowDue): the others keep their maps as drawn.
    const uint inside = shadowViewsOf(view, relative, radius, candidates & view.shadowDue);
    // Masked and blended casters also write the opacity map (the second round of the shadow draw).
    const float extra = (instance.flags & (INSTANCE_MASKED | INSTANCE_BLENDED)) != 0u ? SHADOW_OPACITY_REACH - SHADOW_RECEIVER_REACH : 0.0;
    return inside == 0u ? 0u : moving ? receiverViewsOf(view, relative, radius, extra, inside) : dirtyViewsOf(view, relative, radius, inside);
}

// One LOD's groups or clusters into the views of `views`.
void castShadows(ViewRef view, Instance instance, uint instanceIndex, Geometry geometry, float scaleBound, uint views, bool moving)
{
    if (geometry.groupCount != 0u)
    {
        for (uint i = 0u; i < geometry.groupCount; ++i)
        {
            const ClusterGroup group = ClusterGroupsRef(push.clusters).items[geometry.firstGroup + i];
            const uint passed = castingViewsOf(view, instance, moving, transformPoint(instance.rows, group.center) - view.camera.xyz, group.radius * scaleBound, views);
            if (passed != 0u)
            {
                addShadowGroup(view, instanceIndex, geometry.firstGroup + i, passed, moving);
            }
        }
        return;
    }
    for (uint i = 0u; i < geometry.clusterCount; ++i)
    {
        const Cluster cluster = ClustersRef(push.clusters).items[geometry.firstCluster + i];
        const vec3 relative = transformPoint(instance.rows, cluster.center) - view.camera.xyz;
        uint passed = castingViewsOf(view, instance, moving, relative, cluster.radius * scaleBound, views);
        passed = moving ? finestReader(view, relative, cluster.radius * scaleBound, passed) : passed;
        if (passed != 0u)
        {
            drawShadow(view, instance, instanceIndex, geometry.firstCluster + i, cluster.triangles, passed);
        }
    }
}

// The LOD job (CULL_LOD), before every other: one thread per instance chooses the LOD every
// view draws it with, the main view and the shadows alike, as OpenGL's shadows use what the
// camera shows. A static instance whose LOD changed has its cached shadow redrawn: its tiles
// are marked dirty before the early cull and the shift pass read them.
void selectLod(ViewRef view, uint instanceIndex)
{
    const Instance instance = InstancesRef(push.instances).items[instanceIndex];
    if (!chosenByView(view, instance))
    {
        return;
    }
    const float scaleBound = scaleBoundOf(instance);
    const uint id = chooseGeometry(view, instance, scaleBound);
    LodsRef lods = LodsRef(view.instanceLods);
    const uint old = lods.items[instanceIndex];
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    if (old == id || view.shadowCascades == 0u || movingCaster(instance) || shadows.count == 0u)
    {
        lods.items[instanceIndex] = id;
        return;
    }
    // A static caster changes LOD only when its cached shadow is redrawn: in between, the new
    // surface met the old LOD's shadow and darkened itself until the next update (terrain
    // flashing while zooming, user's report 28 November 2026). Only an old LOD of this
    // instance's own chain is kept: its index or geometry may have been reused.
    bool kept = false;
    if (old != LOD_UNKNOWN)
    {
        GeometriesRef chain = GeometriesRef(push.geometries);
        uint at = instance.geometry;
        for (uint lod = 0u; lod < MAX_LODS && at != 0u; ++lod)
        {
            if (at == old)
            {
                kept = chain.items[old].clusterCount != 0u;
                break;
            }
            at = chain.items[at].coarser;
        }
    }
    if (kept && view.shadowUpdate == 0u)
    {
        return;
    }
    // At an update the new LOD is only proposed: the early cull takes it if the pool lets the
    // update redraw every view (takeLod()), so the surface never meets a shadow of another LOD.
    if (kept)
    {
        LodsRef(view.lodProposals).items[instanceIndex] = id;
    }
    else
    {
        lods.items[instanceIndex] = id;
    }
    GeometriesRef geometries = GeometriesRef(push.geometries);
    float radius = geometries.items[id].radius;
    radius = old != LOD_UNKNOWN ? max(radius, geometries.items[old].radius) : radius;
    const vec3 relative = vec3(instance.rows[0].w, instance.rows[1].w, instance.rows[2].w) - view.camera.xyz;
    radius *= scaleBound;
    const float size = view.shadowResolution;
    const float tile = size / float(SHADOW_TILES);
    for (uint v = 0u; v < shadows.count; ++v)
    {
        const vec2 at = ((shadows.views[v].viewProjection * vec4(relative, 1.0)).xy * 0.5 + 0.5) * size;
        const float reach = radius / shadows.views[v].lightDirection.w;
        const uint columns = shadowTileBits(at.x - reach, at.x + reach, tile);
        const int first = max(int(floor((at.y - reach) / tile)), 0);
        const int last = min(int(ceil((at.y + reach) / tile)) - 1, int(SHADOW_TILES) - 1);
        for (int row = first; row <= last && columns != 0u; ++row)
        {
            atomicOr(shadows.dirty[v * SHADOW_TILES + uint(row)], columns);
        }
    }
}

// `geometry` is the instance's one LOD (selectLod()).
void cullShadows(ViewRef view, Instance instance, uint instanceIndex, Geometry geometry, float scaleBound)
{
    // The early cull takes static casters, at shadow updates only; moving ones are culled
    // every frame after the final depth (CULL_MOVING), or a moving avatar would sit inside its
    // own older shadow (user's capture, 26 November 2026).
    const bool moving = movingCaster(instance);
    if (view.shadowCascades == 0u || (push.phase == CULL_MOVING) != moving || (!moving && view.shadowUpdate == 0u))
    {
        return;
    }
    // The reach job's views (reachShadows()), less those the pool left out.
    const uint views = LodsRef(view.shadowReach).items[instanceIndex] & ShadowViewsRef(view.shadowViews).drawn[moving ? 1u : 0u];
    if (views == 0u)
    {
        return;
    }
    castShadows(view, instance, instanceIndex, geometry, scaleBound, views, moving);
}

// The moving cull: one thread per instance, after the final depth, for moving casters alone.
void cullMoving(ViewRef view, uint instanceIndex)
{
    const Instance instance = InstancesRef(push.instances).items[instanceIndex];
    if (!movingCaster(instance) || !chosenByView(view, instance))
    {
        return;
    }
    const Geometry geometry = GeometriesRef(push.geometries).items[LodsRef(view.instanceLods).items[instanceIndex]];
    if (geometry.clusterCount != 0u)
    {
        cullShadows(view, instance, instanceIndex, geometry, scaleBoundOf(instance));
    }
}

// The reach jobs (CULL_REACH_*): one thread per instance writes the shadow views each caster
// reaches into view.shadowReach, once for the cull and any later reader, and adds a bound on
// its entries per view and list to GpuSceneCounts::shadowDemand. Static casters at updates,
// after the LOD job's dirty marks; moving ones every frame, from the receiver tiles. The
// bound: each view the instance's sphere reaches takes at most every cluster of the LOD it is
// drawn with, and a static caster with a proposed LOD counts the larger of both per bucket.
shared uint sDemand[SHADOW_CASCADES * LISTS];

uint reachOf(ViewRef view, Instance instance, uint instanceIndex, bool moving)
{
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    const uint count = min(shadows.count, SHADOW_CASCADES);
    if (view.shadowCascades == 0u || count == 0u)
    {
        return 0u;
    }
    // A skinned instance whose shadow twin took a coarser LOD this frame casts through it
    // (asrSceneSkinC.glsl's shadowLod()).
    if ((instance.flags & INSTANCE_SKINNED) != 0u)
    {
        BindingsRef bindings = BindingsRef(view.skinTables[SKIN_TABLE_BINDINGS]);
        const uint twin = bindings.items[instance.binding].twin;
        if (twin != 0u && bindings.items[twin].chosen != 0u)
        {
            return 0u;
        }
    }
    GeometriesRef geometries = GeometriesRef(push.geometries);
    const Geometry geometry = geometries.items[LodsRef(view.instanceLods).items[instanceIndex]];
    if (geometry.clusterCount == 0u)
    {
        return 0u; // the cull skips it too
    }
    uint buckets[4] = geometry.buckets;
    float radius = geometry.radius;
    const uint next = moving ? LOD_UNKNOWN : LodsRef(view.lodProposals).items[instanceIndex];
    if (next != LOD_UNKNOWN)
    {
        const Geometry proposed = geometries.items[next];
        for (uint b = 0u; b < 4u; ++b)
        {
            buckets[b] = max(buckets[b], proposed.buckets[b]);
        }
        radius = max(radius, proposed.radius);
    }
    const vec3 offset = vec3(instance.rows[0].w, instance.rows[1].w, instance.rows[2].w) - view.camera.xyz;
    const uint views = castingViewsOf(view, instance, moving, offset, radius * scaleBoundOf(instance), (1u << count) - 1u);
    const uint kind = kindOf(instance.flags);
    for (uint bits = views; bits != 0u; bits &= bits - 1u)
    {
        const uint v = uint(findLSB(bits));
        for (uint b = 0u; b < 4u; ++b)
        {
            if (buckets[b] != 0u)
            {
                atomicAdd(sDemand[v * LISTS + kind * 4u + b], buckets[b]);
            }
        }
    }
    return views;
}

void reachShadows(ViewRef view, uint instanceIndex, bool moving)
{
    for (uint i = gl_LocalInvocationID.x; i < SHADOW_CASCADES * LISTS; i += gl_WorkGroupSize.x)
    {
        sDemand[i] = 0u;
    }
    barrier();
    if (instanceIndex < view.instanceEnd)
    {
        const Instance instance = InstancesRef(push.instances).items[instanceIndex];
        if (movingCaster(instance) == moving && chosenByView(view, instance))
        {
            LodsRef(view.shadowReach).items[instanceIndex] = reachOf(view, instance, instanceIndex, moving);
        }
    }
    barrier();
    CountsRef counts = CountsRef(push.output_counts);
    const uint side = moving ? SHADOW_CASCADES * LISTS : 0u;
    for (uint i = gl_LocalInvocationID.x; i < SHADOW_CASCADES * LISTS; i += gl_WorkGroupSize.x)
    {
        if (sDemand[i] != 0u)
        {
            atomicAdd(counts.shadowDemand[side + i], sDemand[i]);
        }
    }
}

// The layout jobs (CULL_LAYOUT_*): one workgroup places the shadow lists in the pool, each
// exactly its reach bound over the views placed. Whole views, finest first, while the pool
// holds them; a view with nothing to draw is always placed. Static: a view left out keeps its
// cache, its window goes back to where that was drawn, and it is drawn whole at the next
// update (GpuShadowViews::redraw). Moving: a view left out casts no moving shadow this frame.
// Either way the pool takes the need a frame or two later (SceneStore::noteShadowDemand()).
shared uint sDrawn;

void layoutShadows(ViewRef view, bool moving)
{
    CountsRef counts = CountsRef(push.output_counts);
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    const uint side = moving ? 1u : 0u;
    const uint count = min(shadows.count, SHADOW_CASCADES);
    const uint t = gl_LocalInvocationID.x;
    if (t == 0u)
    {
        uint placed = 0u;
        uint drawn = 0u;
        uint wanted = 0u;
        for (uint v = 0u; v < count; ++v)
        {
            uint need = 0u;
            for (uint list = 0u; list < LISTS; ++list)
            {
                need += counts.shadowDemand[(side * SHADOW_CASCADES + v) * LISTS + list];
            }
            wanted |= need != 0u ? 1u << v : 0u;
            if (placed + need <= view.shadowListEnd)
            {
                placed += need;
                drawn |= 1u << v;
            }
        }
        uint start = 0u;
        for (uint list = 0u; list < LISTS; ++list)
        {
            uint room = 0u;
            for (uint bits = drawn; bits != 0u; bits &= bits - 1u)
            {
                room += counts.shadowDemand[(side * SHADOW_CASCADES + uint(findLSB(bits))) * LISTS + list];
            }
            shadows.listStart[side * LISTS + list] = start;
            shadows.listRoom[side * LISTS + list] = room;
            start += room;
        }
        shadows.drawn[side] = drawn;
        counts.shadowWanted[side] = wanted;
        counts.shadowDrawn[side] = drawn;
        counts.shadowPlaced[side] = placed;
        if (!moving)
        {
            shadows.redraw = ((1u << count) - 1u) & ~drawn;
            shadows.keep |= ~drawn & 0xFu; // asrShadowDemandC.glsl: what it showed is still shown
        }
        sDrawn = drawn;
    }
    barrier();
    if (!moving && t < count && (sDrawn & (1u << t)) == 0u)
    {
        ShadowView shadow = shadows.previous[t];
        if (shadow.valid != 0u)
        {
            keepView(shadow, view.camera.xyz);
            if (t == count - 1u)
            {
                shadows.splits = vec4(shadow.lightDirection.w * view.shadowResolution * 0.5); // the reach, as the fit pass sets it
            }
        }
        shadows.views[t] = shadow;
    }
}

// The shadow groups jobs: as cullGroupClusters(), each cluster tested against its group's
// views. CULL_GROUPS_MOVING reads the moving casters' entries, from the end.
void cullShadowGroupClusters(ViewRef view)
{
    const bool moving = push.phase == CULL_GROUPS_MOVING;
    CountsRef counts = CountsRef(push.output_counts);
    const uint entryIndex = gl_WorkGroupID.x * GROUPS_PER_WORKGROUP + gl_LocalInvocationID.x / CLUSTER_GROUP_SIZE;
    if (entryIndex >= (moving ? counts.shadowMovingGroups.entries : counts.shadowGroups.entries))
    {
        return;
    }
    const ShadowGroupEntry entry = shadowGroups(view).items[moving ? view.shadowGroupEnd - 1u - entryIndex : entryIndex];
    const ClusterGroup group = ClusterGroupsRef(push.clusters).items[entry.group];
    const uint lane = gl_LocalInvocationID.x % CLUSTER_GROUP_SIZE;
    if (lane >= group.clusterCount)
    {
        return;
    }
    const Instance instance = InstancesRef(push.instances).items[entry.instance];
    const uint clusterId = group.firstCluster + lane;
    const Cluster cluster = ClustersRef(push.clusters).items[clusterId];
    const vec3 relative = transformPoint(instance.rows, cluster.center) - view.camera.xyz;
    uint passed = castingViewsOf(view, instance, movingCaster(instance), relative, cluster.radius * scaleBoundOf(instance), entry.views);
    passed = moving ? finestReader(view, relative, cluster.radius * scaleBoundOf(instance), passed) : passed;
    if (passed != 0u)
    {
        drawShadow(view, instance, entry.instance, clusterId, cluster.triangles, passed);
    }
}

// An update's proposed LOD (selectLod()) is taken only if the update redraws every view (every
// view due, and none left out by the pool): a
// view the pool left out keeps the old LOD's shadow, so the old LOD stays and is proposed
// again at the next update.
void takeLod(ViewRef view, uint instanceIndex)
{
    LodsRef proposals = LodsRef(view.lodProposals);
    const uint next = proposals.items[instanceIndex];
    if (next == LOD_UNKNOWN)
    {
        return;
    }
    proposals.items[instanceIndex] = LOD_UNKNOWN;
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    const uint all = (1u << min(shadows.count, SHADOW_CASCADES)) - 1u;
    if ((shadows.drawn[0] & view.shadowDue & all) == all) // every view due: once a second at least
    {
        LodsRef(view.instanceLods).items[instanceIndex] = next;
    }
}

void cullInstance(ViewRef view, uint instanceIndex)
{
    const Instance instance = InstancesRef(push.instances).items[instanceIndex];
    if (!chosenByView(view, instance))
    {
        return;
    }
    if (push.phase == CULL_EARLY && view.shadowUpdate != 0u)
    {
        takeLod(view, instanceIndex);
    }
    const float scaleBound = scaleBoundOf(instance);
    const Geometry geometry = GeometriesRef(push.geometries).items[LodsRef(view.instanceLods).items[instanceIndex]]; // selectLod()
    if (geometry.clusterCount == 0u)
    {
        return;
    }
    if (push.phase == CULL_EARLY)
    {
        cullShadows(view, instance, instanceIndex, geometry, scaleBound);
    }
    if ((instance.flags & INSTANCE_SHADOW_TWIN) != 0u)
    {
        return; // the shadows' alone
    }

    const vec3 center = vec3(instance.rows[0].w, instance.rows[1].w, instance.rows[2].w);
    const float radius = geometry.radius * scaleBound;
    if (!insideView(view, center, radius))
    {
        return;
    }
    if (push.phase == CULL_EARLY && (instance.flags & INSTANCE_SELECTION) != 0u)
    {
        addSelected(view, instance, instanceIndex, geometry);
    }
    if (hiddenByPyramid(view, center, radius))
    {
        if (push.phase == CULL_EARLY)
        {
            retest(view, instanceIndex, WHOLE_INSTANCE);
        }
        return;
    }

    const vec3 camera = cameraInPacked(instance, view.camera.xyz);
    if (geometry.groupCount != 0u)
    {
        for (uint i = 0u; i < geometry.groupCount; ++i)
        {
            testGroup(view, instance, instanceIndex, geometry.firstGroup + i, camera, scaleBound);
        }
    }
    else
    {
        for (uint i = 0u; i < geometry.clusterCount; ++i)
        {
            testCluster(view, instance, instanceIndex, geometry.firstCluster + i, camera, scaleBound);
        }
    }
}

// Groups jobs: each half of the workgroup takes one group, a thread per cluster.
void cullGroupClusters(ViewRef view)
{
    CountsRef counts = CountsRef(push.output_counts);
    const uint work = push.phase == CULL_GROUPS_LATE ? 1u : 0u;
    const uint entryIndex = gl_WorkGroupID.x * GROUPS_PER_WORKGROUP + gl_LocalInvocationID.x / CLUSTER_GROUP_SIZE;
    if (entryIndex >= counts.groupWork[work].entries)
    {
        return;
    }
    const uint base = work == 1u ? counts.groupWork[0].entries : 0u;
    const ListEntry entry = ListRef(push.groups).items[base + entryIndex];
    const ClusterGroup group = ClusterGroupsRef(push.clusters).items[entry.cluster];
    const uint lane = gl_LocalInvocationID.x % CLUSTER_GROUP_SIZE;
    if (lane >= group.clusterCount)
    {
        return;
    }
    const Instance instance = InstancesRef(push.instances).items[entry.instance];
    testCluster(view, instance, entry.instance, group.firstCluster + lane, cameraInPacked(instance, view.camera.xyz), scaleBoundOf(instance));
}

// Mac OIT's tail pass draws the blended lists only when some pixel has a tail; otherwise its
// draws are empty and cost nothing. One thread per draw: early lists, then late. The first
// also sizes the resolve by the tiles the keys listed, none without blended fragments, and
// starts the next frame's list.
void gateMacOITTail()
{
    const uint draw = gl_GlobalInvocationID.x;
    if (draw == 0u)
    {
        MacOITStateRef state = MacOITStateRef(push.macoit);
        const uint arguments = macoitArgumentsWord();
        const uint tiles = state.words[macoitListedWord()];
        // Use short rows like the opaque resolve, even when a dense view exceeds 65535 tiles.
        state.words[arguments] = min(tiles, RESOLVE_DISPATCH_WIDTH);
        state.words[arguments + 1u] = max(1u, (tiles + RESOLVE_DISPATCH_WIDTH - 1u) / RESOLVE_DISPATCH_WIDTH);
        state.words[arguments + 2u] = 1u;
        state.words[macoitDispatchCountWord()] = tiles;
        state.words[macoitListedWord()] = 0u;
    }
    if (draw >= 2u * BLENDED_LISTS)
    {
        return;
    }
    CountsRef counts = CountsRef(push.output_counts);
    const uint list = BLENDED_KIND * 4u + (draw % BLENDED_LISTS);
    DrawArguments arguments = draw < BLENDED_LISTS ? counts.early[list] : counts.late[list];
    if (counts.macoitTailSeen == 0u)
    {
        arguments.instanceCount = 0u;
    }
    counts.macoitTail[draw] = arguments;
}

void main()
{
    ViewRef view = ViewRef(push.view);
    const uint index = gl_GlobalInvocationID.x;
    if (push.phase == MACOIT_GATE)
    {
        gateMacOITTail();
        return;
    }
    if (push.phase == CULL_GROUPS_SHADOW || push.phase == CULL_GROUPS_MOVING)
    {
        cullShadowGroupClusters(view);
        return;
    }
    if (push.phase == CULL_REACH_STATIC || push.phase == CULL_REACH_MOVING)
    {
        reachShadows(view, index, push.phase == CULL_REACH_MOVING);
        return;
    }
    if (push.phase == CULL_LAYOUT_STATIC || push.phase == CULL_LAYOUT_MOVING)
    {
        layoutShadows(view, push.phase == CULL_LAYOUT_MOVING);
        return;
    }
    if (push.phase == CULL_MOVING)
    {
        if (index < view.instanceEnd)
        {
            cullMoving(view, index);
        }
        return;
    }
    if (push.phase == CULL_LOD)
    {
        if (index < view.instanceEnd)
        {
            selectLod(view, index);
        }
        return;
    }
    const bool late = latePhase();
    occluderRows = late ? view.viewRows : view.previousRows;
    occluderFocal = late ? view.projection.xy : view.previousProjection.xy;
    occluderNear = late ? view.projection.z : view.previousProjection.z;
    testOcclusion = view.debugView != DEBUG_VIEW_NO_OCCLUSION && (late || (earlyPhase() && view.previousProjection.w != 0.0));

    if (push.phase >= CULL_GROUPS_EARLY)
    {
        cullGroupClusters(view);
        return;
    }

    if (push.phase == CULL_LATE)
    {
        if (index >= CountsRef(push.output_counts).retest.entries)
        {
            return;
        }
        const ListEntry entry = ListRef(push.retest).items[index];
        if (entry.cluster == WHOLE_INSTANCE)
        {
            cullInstance(view, entry.instance);
            return;
        }
        const Instance instance = InstancesRef(push.instances).items[entry.instance];
        const float scaleBound = scaleBoundOf(instance);
        if ((entry.cluster & RETEST_GROUP) != 0u)
        {
            // Facing and view were tested early, with this same camera.
            const uint groupId = entry.cluster & ~RETEST_GROUP;
            const ClusterGroup group = ClusterGroupsRef(push.clusters).items[groupId];
            if (!hiddenByPyramid(view, transformPoint(instance.rows, group.center), group.radius * scaleBound))
            {
                addGroup(view, entry.instance, groupId);
            }
            return;
        }
        const Cluster cluster = ClustersRef(push.clusters).items[entry.cluster];
        if (!hiddenByPyramid(view, transformPoint(instance.rows, cluster.center), cluster.radius * scaleBound))
        {
            draw(view, instance, entry.instance, entry.cluster, cluster.triangles);
        }
        return;
    }

    if (index < view.instanceEnd)
    {
        cullInstance(view, index);
    }
}
