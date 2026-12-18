/**
 * asrMeshArgumentsC.glsl
 * Mesh-shader draws take {groups x, y, z} where vertex draws take instanceCount (GpuSceneCounts
 * in asrscene.h): copies each list's count of the early, late, shadow and moving shadow draws
 * into meshDraws as a grid. One workgroup, dispatched after a cull and before the mesh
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
    for (uint i = gl_LocalInvocationIndex; i < 4u * LISTS; i += 64u)
    {
        const uint phase = i / LISTS;
        const uint list = i % LISTS;
        const uint count = phase == 0u ? counts.early[list].instanceCount
                         : phase == 1u ? counts.late[list].instanceCount
                         : phase == 2u ? counts.shadow[list].instanceCount
                                       : counts.shadowMoving[list].instanceCount;
        counts.meshDraws[i].groups[0] = min(count, MESH_ROW);
        counts.meshDraws[i].groups[1] = 1u + (max(count, 1u) - 1u) / MESH_ROW;
        counts.meshDraws[i].groups[2] = 1u;
        counts.meshDraws[i].entries = count;
    }
}
