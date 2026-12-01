// The maps' shadow on screen, over tiles holding terrain: the resolve stopped at the surface's
// normal (RESOLVE_SHADOW in asrSceneResolve.glsl).
#version 460
#extension GL_GOOGLE_include_directive : require
#define RESOLVE_KIND 2 // RESOLVE_KIND_TERRAIN
#define RESOLVE_SHADOW
#include "asrSceneResolve.glsl"
