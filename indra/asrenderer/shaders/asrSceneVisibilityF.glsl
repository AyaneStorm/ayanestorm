/**
 * asrSceneVisibilityF.glsl
 * Writes which triangle covers each pixel, and nothing else. MESH: after the mesh shader
 * (asrSceneVisibilityMesh.glsl), which gives the triangle per primitive.
 */
#version 460
#ifdef MESH
#extension GL_EXT_mesh_shader : require
layout(location = 0) perprimitiveEXT flat in uint vary_visibility;
#else
layout(location = 0) flat in uint vary_visibility;
#endif
layout(location = 0) out uint frag_visibility;

void main()
{
    frag_visibility = vary_visibility;
}
