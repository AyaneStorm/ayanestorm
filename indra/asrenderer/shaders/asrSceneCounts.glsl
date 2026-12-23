/**
 * asrSceneCounts.glsl
 * What the culls share: the facing test, and the frame's draw counts with what full lists
 * turned away, GpuSceneCounts in asrscene.h.
 * Included after asrSceneCommon.glsl.
 */
struct DrawArguments
{
    uint vertexCount;
    uint instanceCount;
    uint firstVertex;
    uint firstInstance;
};

// Large single-row mesh draws lose geometry on Metal (M4 crowd sweep).
// 4096 columns keep even the 26-bit visibility range within 16384 rows.
const uint MESH_ROW = 4096u;
// Metal draws nothing at all, without an error, from 2^20 groups a draw (measured on the M4,
// 23 Dec 2026); Vulkan promises 2^22. A longer list is drawn in parts of this many groups,
// 255 full rows. push.list holds the list in its low 8 bits, the part above.
const uint MESH_PART = 255u * MESH_ROW;
const uint MESH_PARTS = 8u; // as asrscene.h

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
    uint shadowDemand[2 * MAX_SHADOW_VIEWS * LISTS]; // [(moving * MAX_SHADOW_VIEWS + view) * LISTS + list]: see reachShadows()
    uint shadowWanted[2];
    uint shadowDrawn[2];
    uint shadowPlaced[2];
    WorkCount skinWork[3]; // early, late, shadow: see requestSkinAs()
    WorkCount meshDraws[4 * LISTS * MESH_PARTS]; // [(phase * LISTS + list) * MESH_PARTS + part]: see asrMeshArgumentsC.glsl
    uint seen; // SCENE_SEEN_* (asrscene.h): set by asrShadowReceiversC.glsl's noteSeen()
    uint cursorInstance; // these three: see GpuSceneCounts
    float cursorSolid;
    float cursorLayer;
    WorkCount waterWork[4]; // WATER_WORK_*: no groups unless this frame shows water (asrShadowReceiversC.glsl)
    DrawArguments starDraw; // no stars unless it shows sky
};
const uint WATER_WORK_SCREEN = 0u; // as asrscene.h
const uint WATER_WORK_PLANAR = 1u;
const uint WATER_WORK_CULL = 2u;
const uint WATER_WORK_RECEIVERS = 3u;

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
const uint DROP_PROBE = 7u;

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
