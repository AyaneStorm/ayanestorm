/**
 * asrDisplay.glsl
 * @author chanayane@firestorm
 * A pixel's scene light as shown: bloom, exposure, tone mapping, sRGB and SL glow. Shared by
 * the antialiasing pass and the composite, whichever of them does it. Include asrBloom.glsl
 * and declare `bloom` first.
 */

vec3 displayedColor(ViewRef view, ivec2 pixel, vec3 color)
{
    const ivec2 scene = ivec2(view.pixelSize);
    if (view.bloomStrength > 0.0)
    {
        // Bloom moves a share of the light into the chain's mean.
        const vec3 spread = bloomBilinear(ivec2(0), bloomLevelSize(scene, 0u), (vec2(pixel) + 0.5) * 0.5);
        color = color * (1.0 - view.bloomStrength) + spread * (1.0 / float(BLOOM_LEVELS));
    }
    vec3 displayed = displayColor(view, color);
    if (view.glowStrength > 0.0)
    {
        // As glowcombineF, add authored glow after tone mapping and gamma correction.
        displayed += bloomBilinear(bloomLevelOrigin(scene, 1u), bloomLevelSize(scene, 1u), (vec2(pixel) + 0.5) * 0.25);
    }
    return displayed;
}
