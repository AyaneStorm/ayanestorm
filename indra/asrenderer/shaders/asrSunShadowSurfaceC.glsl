// The maps' shadow on screen, over tiles holding surfaces: the resolve stopped at the surface's
// normal (RESOLVE_SHADOW in asrSceneResolve.glsl).
#version 460
#extension GL_GOOGLE_include_directive : require
#define RESOLVE_KIND 1 // RESOLVE_KIND_SURFACE
#define RESOLVE_SHADOW
#include "asrSceneResolve.glsl"
