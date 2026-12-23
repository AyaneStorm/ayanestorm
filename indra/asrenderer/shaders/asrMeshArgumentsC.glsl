/**
 * asrMeshArgumentsC.glsl
 * Mesh-shader draws take {groups x, y, z} where vertex draws take instanceCount (GpuSceneCounts
 * in asrscene.h): copies each list's count of the early, late, shadow and moving shadow draws
 * into meshDraws as a grid, or several for a long list (MESH_PART). One workgroup, dispatched after a cull and before the mesh
 * draws that read its lists.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"
#include "asrSceneCounts.glsl"

layout(local_size_x = 64) in;

void main()
{
    CountsRef counts = CountsRef(push.output_counts);
    for (uint i = gl_LocalInvocationIndex; i < 4u * LISTS * MESH_PARTS; i += 64u)
    {
        const uint part = i % MESH_PARTS;
        const uint phase = i / MESH_PARTS / LISTS;
        const uint list = i / MESH_PARTS % LISTS;
        const uint all = phase == 0u ? counts.early[list].instanceCount
                       : phase == 1u ? counts.late[list].instanceCount
                       : phase == 2u ? counts.shadow[list].instanceCount
                                     : counts.shadowMoving[list].instanceCount;
        const uint first = part * MESH_PART;
        const uint count = all > first ? min(all - first, MESH_PART) : 0u;
        counts.meshDraws[i].groups[0] = min(count, MESH_ROW);
        counts.meshDraws[i].groups[1] = 1u + (max(count, 1u) - 1u) / MESH_ROW;
        counts.meshDraws[i].groups[2] = 1u;
        counts.meshDraws[i].entries = count;
    }
}
