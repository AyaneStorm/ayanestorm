/**
 * asrShadowAlpha.glsl
 * A shadow caster with holes, masked and blended alike, into the depth map
 * (asrShadowMaskedF.glsl; doc/ayanestorm-new-renderer-shadows-rebuild.md, step 3): alpha
 * tested at the material's cutoff (blended: 0.5), as the shown surface is. The alpha is read
 * one level finer than the shadow texel covers, so a strand's averaged alpha at a coarse
 * level does not fall under the cutoff and flip on and off as the texel moves. The level read
 * is added to GpuShadowViews::demand, so streaming keeps the texture at that size while the
 * cached map shows it.
 */
#extension GL_EXT_nonuniform_qualifier : require
#include "asrSceneCommon.glsl"

layout(set = 0, binding = 0) uniform texture2D textures[65536];
layout(set = 0, binding = 1) uniform sampler samplers[4];

layout(location = 1) in vec2 vary_uv;
layout(location = 2) flat in uint vary_texture;
layout(location = 3) flat in vec2 vary_alpha;
layout(location = 4) flat in uint vary_layer;

// Blended casters, as OpenGL's shadowAlphaMaskF.glsl: nothing below 0.05, solid from 0.88. In
// between OpenGL drops every other column (a half shadow at any alpha; its blotches crawled over
// faces under the old filter); here a 4x4 ordered dither keeps alpha's share of texels, which the
// filter averages into a partial shadow. Tested 12 December 2026 on blended hair over a swaying
// body: no blotches, fewer pixels changing between frames than the hard 0.5 cut (audit S5).
const float SHADOW_BLENDED_NONE = 0.05;
const float SHADOW_BLENDED_SOLID = 0.88;

// Anchored to the world's texel grid, not the map's: a cascade's cache scrolls by whole texels,
// and a caster crossing a dirty tile is drawn again whole over the kept texels. Map-anchored,
// each scroll laid a second pattern over the first, and a 0.4 pane went solid while the camera
// turned (glass flicker, 17 Dec 2026). The sun's cascades are views 0-3, by layer.
float shadowDither()
{
    ivec2 at = ivec2(gl_FragCoord.xy);
    if (vary_layer < SHADOW_CASCADES)
    {
        at += ShadowViewsRef(ViewRef(push.view).shadowViews).views[vary_layer].origin;
    }
    const uvec2 p = uvec2(at) & 3u;
    const uint bayer = ((p.x ^ p.y) & 1u) * 8u + (p.y & 1u) * 4u + (((p.x ^ p.y) >> 1) & 1u) * 2u + ((p.y >> 1) & 1u);
    return (float(bayer) + 0.5) * (1.0 / 16.0);
}

void main()
{
    const uint slot = vary_texture & 0xFFFFFu;
    const uint sampler_index = (vary_texture >> 28) & 3u;
    const vec2 uvDx = dFdx(vary_uv);
    const vec2 uvDy = dFdy(vary_uv);

    if (slot != 0u && vary_layer < SHADOW_CASCADES)
    {
        // The level read, as giveFeedback() counts it: texels across the texture. The alpha
        // is read with half the gradients (below), so one level finer (audit M5).
        const float footprint = vary_alpha.y != 0.0 ? 0.25 : 1.0;
        const float anisotropy = max(ViewRef(push.view).anisotropy, 1.0);
        const float step = max(max(max(dot(uvDx, uvDx), dot(uvDy, uvDy)) / (anisotropy * anisotropy), min(dot(uvDx, uvDx), dot(uvDy, uvDy))) * footprint,
                               1e-30);
        const uint level = uint(clamp(ceil(-0.5 * log2(step)), 0.0, float(FEEDBACK_MAX_LEVEL)));
        if (push.phase == SHADOW_DRAW_MOVING)
        {
            // Drawn again every frame: this frame's feedback only, as a visible face gives it,
            // so the demand ends with the caster (audit S7).
            const uint feedback = ViewRef(push.view).feedback;
            if (feedback != 0u)
            {
                const uint seenWord = ((feedback >> 4) << FEEDBACK_LEVEL_BITS) | (level + 1u);
                FeedbackRef seen = FeedbackRef(push.feedback);
                if (seen.words[slot] < seenWord)
                {
                    atomicMax(seen.words[slot], seenWord);
                }
            }
        }
        else
        {
            // Kept with the cached tiles it was drawn into (asrShadowDemandC.glsl).
            const uint bit = 1u << ((vary_layer & 1u) * 16u + level);
            ShadowViewsRef shadows = ShadowViewsRef(ViewRef(push.view).shadowViews);
            const uint word = slot * SHADOW_DEMAND_WORDS + (vary_layer >> 1);
            if ((shadows.demand[word] & bit) == 0u)
            {
                atomicOr(shadows.demand[word], bit);
            }
        }
    }

    // vary_alpha.y: masked, the texture alpha a shown texel reaches, as asrSceneMaskedF.glsl
    // tests it (past 1: never shown, 0: always); negative, blended, whose texture alpha times
    // the colour's (vary_alpha.x) is dithered between SHADOW_BLENDED_NONE and _SOLID.
    const float threshold = vary_alpha.y;
    if (threshold > 1.0)
    {
        discard;
    }
    if (threshold == 0.0)
    {
        return;
    }
    const float alpha = textureGrad(sampler2D(textures[nonuniformEXT(slot)], samplers[nonuniformEXT(sampler_index)]), vary_uv, uvDx * 0.5, uvDy * 0.5).a;
    if (threshold < 0.0)
    {
        const float cover = alpha * vary_alpha.x;
        if (cover < SHADOW_BLENDED_NONE ||
            (cover < SHADOW_BLENDED_SOLID && cover < mix(SHADOW_BLENDED_NONE, SHADOW_BLENDED_SOLID, shadowDither())))
        {
            discard;
        }
    }
    else if (alpha < threshold)
    {
        discard;
    }
}
