/**
 * asrOverlayOutlineF.glsl
 * Selection outlines, from the mask (see asrOverlayMaskF.glsl), blended over the image
 * after tone mapping: around each selected shape, a band outlineWidth pixels wide that
 * fades outward, in the colour of the nearest selected pixel. Parts behind other objects
 * show at 0.4, as OpenGL's hidden selection lines, when hiddenSelections is set; else they
 * are not outlined. Faces the face tool selected are tinted. Scene phase: the scene's
 * selections, drawn before the HUD; HUD phase: the HUD's own, drawn over it.
 * Author: chanayane@firestorm
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"

layout(set = 1, binding = 10, rgba8) uniform readonly image2D selectionMask;
layout(set = 1, binding = 2, r32ui) uniform readonly uimage2D selectionTiles; // asrOverlayMaskF.glsl
const uint SELECTION_TILE = 16u; // asrscene.h

layout(location = 0) out vec4 frag_color;

const uint OVERLAY_OUTLINE_SCENE = 0u; // push.phase
const uint OVERLAY_OUTLINE_HUD = 1u;
const int MAX_OUTLINE_RADIUS = 4;      // the search square's half size, in pixels
const float HIDDEN_STRENGTH = 0.4;

// How strongly a mask texel counts as selected, and in which colour (SELECTION_COLOR_*).
// The pie menu's object is never outlined behind others, as OpenGL draws it.
float coverage(vec4 mask, bool hud, bool hidden, out uint colour)
{
    if (hud)
    {
        colour = uint(mask.a * 255.0 + 0.5);
        return colour != 0u ? 1.0 : 0.0;
    }
    colour = uint(mask.g * 255.0 + 0.5);
    if (mask.r > 0.75)
    {
        return 1.0;
    }
    return mask.r > 0.0 && hidden && colour != SELECTION_COLOR_TRANSIENT ? HIDDEN_STRENGTH : 0.0;
}

void main()
{
    ViewRef view = ViewRef(push.view);
    // The window pixel, less the world view's place in it (push.list, x low, y high).
    const ivec2 pixel = ivec2(gl_FragCoord.xy) - ivec2(push.list & 0xFFFFu, push.list >> 16);
    const ivec2 size = imageSize(selectionMask);
    const bool hud = push.phase == OVERLAY_OUTLINE_HUD;
    const bool hidden = view.hiddenSelections != 0u;
    const float width = clamp(view.outlineWidth, 1.0, float(MAX_OUTLINE_RADIUS));
    const int radius = int(ceil(width));

    // Nothing selected in the tiles the search square touches (at most four): nothing to draw.
    const ivec2 tiles = imageSize(selectionTiles);
    const ivec2 first = clamp((pixel - radius) / int(SELECTION_TILE), ivec2(0), tiles - 1);
    const ivec2 last = clamp((pixel + radius) / int(SELECTION_TILE), ivec2(0), tiles - 1);
    bool tileSelected = false;
    for (int y = first.y; y <= last.y; ++y)
    {
        for (int x = first.x; x <= last.x; ++x)
        {
            tileSelected = tileSelected || imageLoad(selectionTiles, ivec2(x, y)).r == view.selectionStamp;
        }
    }
    if (!tileSelected)
    {
        discard;
    }

    const vec4 own = imageLoad(selectionMask, pixel);

    uint ownColour = 0u;
    if (coverage(own, hud, hidden, ownColour) > 0.0)
    {
        // Inside a selected shape: only the face tool's tint shows here.
        if (!hud && own.b > 0.0)
        {
            frag_color = view.selectionColors[SELECTION_COLOR_FACE];
            return;
        }
        discard;
    }

    // Outside: the nearest selected pixel within the band decides colour and fade.
    float best = width + 1.0;
    float strength = 0.0;
    uint colour = 0u;
    for (int y = -radius; y <= radius; ++y)
    {
        for (int x = -radius; x <= radius; ++x)
        {
            const ivec2 at = pixel + ivec2(x, y);
            if (any(lessThan(at, ivec2(0))) || any(greaterThanEqual(at, size)))
            {
                continue;
            }
            uint nearColour = 0u;
            const float near = coverage(imageLoad(selectionMask, at), hud, hidden, nearColour);
            const float distance = length(vec2(x, y));
            // The nearer pixel wins; at the same distance, the stronger and the higher colour.
            if (near > 0.0 && (distance < best || (distance == best && (near > strength || nearColour > colour))))
            {
                best = distance;
                strength = near;
                colour = nearColour;
            }
        }
    }
    if (strength == 0.0 || best > width)
    {
        discard;
    }
    const vec4 tint = view.selectionColors[min(colour, 8u)];
    const float fade = 1.0 - (best - 1.0) / width; // full at the edge, gone past the band
    frag_color = vec4(tint.rgb, tint.a * strength * clamp(fade, 0.0, 1.0));
}
