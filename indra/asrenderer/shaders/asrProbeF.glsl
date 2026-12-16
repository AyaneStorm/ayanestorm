/**
 * asrProbeF.glsl
 * The surface a probe sees: color, normal and distance, unlit. No texture feedback: a
 * capture shows what is loaded, and is made again in time. The shadow maps have no color
 * targets: only its discard counts there.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require
#include "asrSceneCommon.glsl"

layout(set = 0, binding = 0) uniform texture2D textures[65536];
layout(set = 0, binding = 1) uniform sampler samplers[4];

layout(location = 0) in vec2 vary_uv;
layout(location = 1) in vec3 vary_normal;
layout(location = 2) in vec3 vary_fromProbe;
layout(location = 3) flat in uint vary_material;
layout(location = 4) in vec2 vary_region;
layout(location = 5) flat in uint vary_masked;
layout(location = 6) in float vary_above; // the planar reflection cuts what is under the water
layout(location = 0) out vec4 frag_color;
layout(location = 1) out vec4 frag_normal;
layout(location = 2) out float frag_distance;

vec4 sampleBits(uint bits, vec2 uv, vec2 uvDx, vec2 uvDy)
{
    return textureGrad(sampler2D(textures[nonuniformEXT(bits & 0xFFFFFu)], samplers[nonuniformEXT((bits >> 28) & 3u)]), uv, uvDx, uvDy);
}

void main()
{
    const vec2 uvDx = dFdx(vary_uv);
    const vec2 uvDy = dFdy(vary_uv);
    const vec2 regionDx = dFdx(vary_region);
    const vec2 regionDy = dFdy(vary_region);
    if (vary_above < 0.0) // after the derivatives, which its neighbours need
    {
        discard;
    }
    const Material material = MaterialsRef(push.materials).items[vary_material];
    vec4 color;
    float emissive = 0.0;
    if (material.mapping == MATERIAL_TERRAIN)
    {
        // terrainColor() in asrSceneResolve.glsl, its layers laid from above only.
        const Terrain terrain = TerrainsRef(push.terrains).items[material.texture];
        const float alpha1 = sampleBits(terrain.ramp, vary_uv, uvDx, uvDy).a;
        const float alpha2 = sampleBits(terrain.ramp, vary_uv - vec2(2.0, 0.0), uvDx, uvDy).a;
        const float alphaFinal = sampleBits(terrain.ramp, vary_uv - vec2(1.0, 0.0), uvDx, uvDy).a;
        const vec4 weights = vec4(alphaFinal * alpha1, alphaFinal * (1.0 - alpha1), (1.0 - alphaFinal) * alpha2, (1.0 - alphaFinal) * (1.0 - alpha2));
        color = vec4(0.0);
        for (uint i = 0u; i < TERRAIN_LAYERS; ++i)
        {
            const TerrainLayer layer = terrain.layers[i];
            const vec2 uv = vec2(dot(layer.uvRow0, vec3(vary_region, 1.0)), dot(layer.uvRow1, vec3(vary_region, 1.0)));
            const mat2 turn = transpose(mat2(layer.uvRow0.xy, layer.uvRow1.xy));
            color += weights[i] * tintBaseColor(sampleBits(layer.texture, uv, turn * regionDx, turn * regionDy), layer.color, true);
        }
    }
    else
    {
        const vec4 texel = sampleBits(material.texture, vary_uv, uvDx, uvDy);
        color = tintBaseColor(texel, material.color, (material.flags & MATERIAL_FLAG_LINEAR_COLOR) != 0u);
        // Opaque faces keep unused or emissive texture alpha: only masked ones are cut out.
        if (vary_masked != 0u && color.a < material.alphaCutoff)
        {
            discard;
        }
        emissive = (material.flags & MATERIAL_FLAG_FULLBRIGHT) != 0u ? 1.0 : (material.flags & MATERIAL_FLAG_EMISSIVE_ALPHA) != 0u ? color.a : 0.0;
    }
    // A two-sided face shows either side: the one seen.
    vec3 normal = normalize(vary_normal);
    normal = dot(normal, vary_fromProbe) > 0.0 ? -normal : normal;
    frag_color = vec4(color.rgb, 1.0);
    frag_normal = vec4(normal * 0.5 + 0.5, emissive);
    frag_distance = length(vary_fromProbe);
}
