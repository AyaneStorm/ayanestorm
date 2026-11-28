/**
 * asrShadowAlpha.glsl
 * A shadow caster with holes, masked and blended alike, included twice (doc/ayanestorm-new-
 * renderer-shadows.md, hair opacity maps):
 *
 * asrShadowMaskedF.glsl, into the depth map: only where the texture is solid at the level the
 * shadow texel covers (SHADOW_ALPHA_SOLID: a leaf's centre). It also adds the level read to
 * GpuShadowViews::demand, so streaming keeps the texture at that size while the cached map
 * shows it.
 *
 * asrShadowOpacityF.glsl (OPACITY), into the opacity map, depth tested but not written: the
 * rest, by its coverage c, as optical depth t = -log(1 - c), summed with t times its depth,
 * so a reader finds the light let through, exp(-sum t), and the casters' mean depth. Behind
 * the first solid caster nothing is added (the depth test): hair at the back of a head does
 * not move the mean behind the face.
 *
 * Hair strands are far thinner than a texel: cut at 0.5 into the depth map they became an
 * on/off pattern that pulsed over faces as the avatar moved (user's capture, 26 November
 * 2026), and OpenGL's every-other-column cut below 0.88 smeared into grey blotches.
 */
#extension GL_EXT_nonuniform_qualifier : require
#include "asrSceneCommon.glsl"

layout(set = 0, binding = 0) uniform texture2D textures[65536];
layout(set = 0, binding = 1) uniform sampler samplers[4];

layout(location = 1) in vec2 vary_uv;
layout(location = 2) flat in uint vary_texture;
layout(location = 3) flat in vec2 vary_alpha;
layout(location = 4) flat in uint vary_layer;

#ifdef OPACITY
layout(location = 0) out vec2 frag_opacity;
#endif

const float SHADOW_ALPHA_SOLID = 0.9;      // coverage written as depth
const float SHADOW_ALPHA_FAINT = 1.0 / 255.0; // coverage too small to add
const float SHADOW_OPTICAL_MAX = 8.0;       // a fully covered texel's optical depth: 0.03 % let through

void main()
{
#ifdef OPACITY
    if (push.phase == SHADOW_DRAW_STATIC)
    {
        // Optical depth adds up, so a static caster reaching from a dirty tile into a clean one
        // must not add itself again over what the cache kept there (depth is idempotent).
        ViewRef view = ViewRef(push.view);
        ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
        const uvec2 tile = uvec2(gl_FragCoord.xy * (float(SHADOW_TILES) / view.shadowResolution));
        if ((shadows.dirty[vary_layer * SHADOW_TILES + tile.y] & (1u << tile.x)) == 0u)
        {
            discard;
        }
    }
#endif
    const uint slot = vary_texture & 0xFFFFFu;
    const uint sampler_index = (vary_texture >> 28) & 3u;
    const vec2 uvDx = dFdx(vary_uv);
    const vec2 uvDy = dFdy(vary_uv);
    float coverage;

#ifndef OPACITY
    if (slot != 0u && vary_layer < 4u)
    {
        // The level read, as giveFeedback() counts it: texels across the texture. A masked
        // caster reads 4 samples with half the gradients (below), so one level finer (audit M5).
        const float footprint = vary_alpha.y > 0.0 && vary_alpha.y <= 1.0 ? 0.25 : 1.0;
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
            const uint word = slot * 2u + (vary_layer >> 1);
            if ((shadows.demand[word] & bit) == 0u)
            {
                atomicOr(shadows.demand[word], bit);
            }
        }
    }
#endif

    // Blended: the filtered alpha times the colour's. Masked (vary_alpha.y, the texture alpha
    // a shown texel reaches, as asrSceneMaskedF.glsl tests it): the share of 4 samples, each a
    // quarter of the shadow texel's footprint, that pass that test; none past 1, all at 0. So a
    // texture of uniform alpha 0.6 casts nothing at cutoff 0.7 and solid at 0.3 (review P1,
    // 28 November), while a shadow texel on a leaf's edge stays partly covered.
    const float threshold = vary_alpha.y;
    if (threshold > 1.0)
    {
        discard;
    }
    if (threshold < 0.0)
    {
        coverage = textureGrad(sampler2D(textures[nonuniformEXT(slot)], samplers[nonuniformEXT(sampler_index)]), vary_uv, uvDx, uvDy).a * vary_alpha.x;
    }
    else if (threshold == 0.0)
    {
        coverage = 1.0;
    }
    else
    {
        float shown = 0.0;
        for (uint i = 0u; i < 4u; ++i)
        {
            const vec2 offset = ((i & 1u) != 0u ? 0.25 : -0.25) * uvDx + ((i & 2u) != 0u ? 0.25 : -0.25) * uvDy;
            shown += step(threshold, textureGrad(sampler2D(textures[nonuniformEXT(slot)], samplers[nonuniformEXT(sampler_index)]),
                                                 vary_uv + offset, uvDx * 0.5, uvDy * 0.5).a);
        }
        coverage = shown * 0.25;
    }
#ifdef OPACITY
    if (coverage >= SHADOW_ALPHA_SOLID || coverage < SHADOW_ALPHA_FAINT)
    {
        discard;
    }
    const float optical = min(-log(1.0 - coverage), SHADOW_OPTICAL_MAX);
    frag_opacity = vec2(optical, optical * gl_FragCoord.z);
#else
    if (coverage < SHADOW_ALPHA_SOLID)
    {
        discard;
    }
#endif
}
