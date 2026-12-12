/**
 * asrShadowShiftV.glsl
 * One triangle over each cascade's layer, an instance per cascade. See asrShadowShiftF.glsl.
 * A cascade not due this frame (GpuSceneView::shadowDue) gets none: its map stays as drawn.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_ARB_shader_viewport_layer_array : require
#include "asrSceneCommon.glsl"

layout(location = 0) flat out uint vary_layer;

void main()
{
    const vec2 corner = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    const bool due = (shadowDueOf(ViewRef(push.view)) & (1u << uint(gl_InstanceIndex))) != 0u;
    gl_Position = due ? vec4(corner * 2.0 - 1.0, 0.0, 1.0) : vec4(0.0, 0.0, 0.0, 1.0);
    gl_Layer = gl_InstanceIndex;
    vary_layer = uint(gl_InstanceIndex);
}
