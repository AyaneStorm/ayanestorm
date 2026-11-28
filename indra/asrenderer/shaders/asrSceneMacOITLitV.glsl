/**
 * asrSceneMacOITLitV.glsl
 * Mac OIT vertices for the colour pass: also the skinned normal and tangent it is lit with.
 * See asrSceneMacOITVertex.glsl.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#define MACOIT_LIT 1
#include "asrSceneMacOITVertex.glsl"
