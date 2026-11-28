/**
 * Optional native scene edge antialiasing before bloom and tone mapping.
 * @author chanayane@firestorm
 */

float edgeAALuma(vec3 color)
{
    const float luma = clamp(dot(color, vec3(0.2126, 0.7152, 0.0722)), 0.0, 60000.0);
    return sqrt(luma / (1.0 + luma)); // compress HDR highlights for edge detection
}

vec3 edgeAA(ivec2 pixel, ivec2 extent, vec3 center)
{
    const ivec2 low = max(pixel - 1, ivec2(0));
    const ivec2 high = min(pixel + 1, extent - 1);
    const vec3 left = imageLoad(sceneColor, ivec2(low.x, pixel.y)).rgb;
    const vec3 right = imageLoad(sceneColor, ivec2(high.x, pixel.y)).rgb;
    const vec3 top = imageLoad(sceneColor, ivec2(pixel.x, low.y)).rgb;
    const vec3 bottom = imageLoad(sceneColor, ivec2(pixel.x, high.y)).rgb;
    const float m = edgeAALuma(center);
    const float l = edgeAALuma(left);
    const float r = edgeAALuma(right);
    const float t = edgeAALuma(top);
    const float b = edgeAALuma(bottom);
    const float darkest = min(m, min(min(l, r), min(t, b)));
    const float brightest = max(m, max(max(l, r), max(t, b)));
    const float contrast = brightest - darkest;
    if (contrast < max(0.04, 0.125 * brightest))
    {
        return center;
    }

    // The four quadrants vote for the edge normal. Blend mainly across diagonal edges
    // and thin detail, with a small footprint to keep fine textures readable.
    const float nw = edgeAALuma(imageLoad(sceneColor, low).rgb);
    const float ne = edgeAALuma(imageLoad(sceneColor, ivec2(high.x, low.y)).rgb);
    const float sw = edgeAALuma(imageLoad(sceneColor, ivec2(low.x, high.y)).rgb);
    const float se = edgeAALuma(imageLoad(sceneColor, high).rgb);
    const float dx = abs((ne + 2.0 * r + se) - (nw + 2.0 * l + sw));
    const float dy = abs((sw + 2.0 * b + se) - (nw + 2.0 * t + ne));
    const float diagonal = 2.0 * min(dx, dy) / max(dx + dy, 1e-5);
    const float localMean = (2.0 * (l + r + t + b) + nw + ne + sw + se) / 12.0;
    const float isolated = smoothstep(0.30, 0.80, abs(m - localMean) / contrast);
    const vec3 horizontal = abs(r - m) > abs(l - m) ? right : left;
    const vec3 vertical = abs(b - m) > abs(t - m) ? bottom : top;
    const vec3 across = mix((left + right + top + bottom) * 0.25, mix(horizontal, vertical, dy / max(dx + dy, 1e-5)),
                            smoothstep(0.0, contrast, dx + dy));
    return mix(center, across, 0.25 * max(diagonal, isolated));
}
