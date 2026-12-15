/**
 * asrWaterExclusionV.glsl
 * Water exclusion (water study section 6): the faces that hold water out (LL's rule: an
 * alpha-gradient texture on a face that is not blended, not on an attachment), drawn as plain
 * triangles from push.visible: three camera-frame positions (xyz, w unused) per triangle.
 * asrWaterExclusionF.glsl marks the pixels where they are in front of the scene.
 * Author: chanayane@firestorm
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"

layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer ExclusionVerticesRef
{
    vec4 positions[];
};

void main()
{
    ViewRef view = ViewRef(push.view);
    const vec3 position = ExclusionVerticesRef(push.visible).positions[gl_VertexIndex].xyz;
    gl_Position = view.viewProjection * vec4(position - view.camera.xyz, 0.0) + view.viewProjection * vec4(view.camera.xyz, 1.0);
}
