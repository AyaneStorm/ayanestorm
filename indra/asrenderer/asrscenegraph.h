/**
 * @file asrscenegraph.h
 * asrscenegraph.h
 * The scene's passes and results, declared once for both backends. A backend only
 * gives each pass its body, and turns transitions into whatever its API needs.
 *
 * Two-phase occlusion: the first phase tests clusters against last frame's depth and
 * draws what passes, which is nearly everything that will show. A pyramid of the new
 * depth is built, and what the first phase hid is tested again against it. So the guess
 * from last frame can cost extra drawing, but can never lose anything.
 * @author chanayane@ayanestorm
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * AyaneStorm Viewer Source Code
 * Copyright (C) 2026, Ayane Lyla
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * $/LicenseInfo$
 */
#pragma once

#include "asrframegraph.h"

#include <algorithm>
#include <vector>

namespace asr
{

// Added in this order by declareSceneGraph(), so these are their ids.
enum SceneResult : ResultId
{
    ResultSceneData,      // tables and geometry chunks
    ResultDrawArguments,
    ResultVisibleClusters,
    ResultRetestList,
    ResultVisibility,
    ResultDepth,
    ResultDepthPyramid,
    ResultSceneCounts,    // read back for statistics
    ResultAuditVisibility,
    ResultAuditPixels,
    ResultGroupList,      // cluster groups whose clusters are tested next
    ResultTextureFeedback, // a word per texture slot, added to by every resolve
    ResultFeedbackReadback, // read back at the end of a feedback window

    // Transparency's interface: it composites the blended lists, against the opaque depth,
    // over the opaque image the resolve and the stars leave in the scene colour, in place.
    // Whatever does it can be replaced as a whole: see declareMacOIT(). Its own results below
    // are private to it. Later effects (depth of field) read the scene colour with transparency.
    ResultSceneColor,     // the opaque image, then opaque and transparent together
    ResultMacOITState,    // Mac OIT's per-pixel keys, farthest depth and count, kept clean between frames
    ResultMacOITMoments,  // tail moments
    ResultMacOITTailDepth, // tail optical depth
    ResultMacOITColor,    // sum of colour * weight, and glow
    ResultMacOITWeights,  // sum of weight, and of optical depth
    ResultMacOITFarColor,
    ResultMacOITFarWeights,
    ResultWaterSpectrum,  // wave heights shared by Mac OIT and water
    ResultWaterWake,      // world-space height, velocity, foam and air
    ResultSelectionList,  // the early cull's clusters of selected instances
    ResultSelectionMask,  // where selections are, for the outline: see asrOverlayMaskF.glsl
    ResultSelectionTiles, // which SELECTION_TILE squares of the mask hold any, stamped by the frame
    ResultUIDepth,        // window-sized: the scene depth in the world view, for the UI's world part
    ResultTransmittanceLut, // the sky's tables (asratmosphere.h): these two kept until the air changes, the rest every frame
    ResultMultiscatterLut,
    ResultSkyViewLut,
    ResultAerialLut,      // the aerial perspective volume, along the main view's rays
    ResultExposure,      // GpuExposure, from the sky: read by shading and the composite
    ResultBloom,         // bloom's levels in one atlas, read by the composite
    ResultResolveTiles,  // GpuResolveTiles: the resolve's tiles and dispatches by material kind
    ResultShadowViews,   // GpuShadowViews: the cascades, placed by the shadow fit pass
    ResultShadowLists,   // the shadow views' clusters, tagged by view, then their group entries
    ResultSunShadow,     // the sun's or moon's cascades, a depth layer each
    ResultShadowCache,   // their static casters alone, kept between frames
    ResultInstanceLods,  // each instance's LOD, kept to see it change
    ResultContactShadows, // the contact shadow pass's work list (asrContactShadows.glsl)
    ResultSunShadowMask, // contact shadows for the opaque pixels, read by the resolve
    ResultSunShadowScreen, // the maps' shadow per opaque pixel and its blur radius, blurred, read by the resolve
    ResultSunShadowBlur,   // the blur's pass along x
    ResultShadowReach,   // a word per instance: the shadow views each caster reaches (GpuSceneView::shadowReach)
    ResultProbes,        // the reflection probes' captures, light and atlas (asrProbes.glsl)
    ResultSurfaceNormals,   // the opaque pixels' smooth normals, with ambient occlusion on
    ResultAmbientOcclusion, // the ambient's share reaching each opaque pixel, read by the resolve
    ResultAmbientOcclusionBlur, // its blur's pass along x
    ResultLightTiles,       // a bit per local light for each screen tile (asrlights.h), read by all surface shading
    ResultLinearCapture,    // scene colour before tone mapping, read back for tests
    ResultCount
};

enum ScenePass : PassId
{
    PassUpload,
    PassSkinPose, // cheap pose/bounds work before culling; deformation follows demand
    PassSkinPalette,
    PassSkinBind,
    PassSkinMorph,
    PassSkinClusters,
    PassSkinGroups,
    PassShadowFit,     // the cascades, from last frame's depth
    PassLodSelect,     // each instance's one LOD, for every view; marks cached shadows it changes
    PassShadowStaticReach,  // updates: static casters' views and entry bound (CULL_REACH_STATIC)
    PassShadowStaticLayout, // updates: their lists in the pool; views it cannot take keep their cache
    PassShadowDemand,  // what the cached maps show of each texture, into the texture feedback
    PassCullEarly,     // the main view and every shadow view
    PassGroupsEarly,
    PassShadowGroups,  // before skinning, so shadow casters ask for it as drawn clusters do
    PassSkinVertices,
    PassSkinAudit,
    PassDrawEarly,
    PassPyramidEarly,
    PassCullLate,
    PassGroupsLate,
    PassSkinVerticesLate,
    PassDrawLate,
    PassPyramidFinal,
    PassShadowReceivers, // from the final depth: per cascade, the tiles a visible pixel reads
    PassWaterReflection, // the water's planar reflection drawn unlit, and the tiles its surfaces read
    PassShadowShift,   // the static cache into the working map, scrolled, dirty tiles emptied
    PassShadowDraw,    // static casters into dirty tiles, every shadow view in one draw per list
    PassShadowStore,   // the working map back into the cache
    PassShadowMovingReach,  // moving casters' views and entry bound, after the store: the pool's static entries are done
    PassShadowMovingLayout, // their lists, from the pool's start
    PassShadowMovingCull, // moving casters, only where a receiver tile can take their shadow
    PassShadowMovingGroups,
    PassSkinVerticesShadow, // avatars only a shadow asked for
    PassShadowMoving,  // moving casters on top
    PassTransmittanceLut,
    PassMultiscatterLut,
    PassSkyViewLut,
    PassAerialLut,
    PassExposure,
    PassProbes,        // one probe captured when one is stale, and some lit again in turn
    PassContactShadows, // towards the light through the final depth, into the sun shadow mask
    PassClassify,     // the resolve's tiles by material kind
    PassLightTiles,   // each screen tile's local lights
    PassSunShadow,     // the maps' shadow per opaque pixel, over the resolve's surface and terrain tiles
    PassSunShadowBlur, // the disc's grain blurred, along x then y
    PassAmbientOcclusion, // asrAmbientOcclusionC.glsl
    PassResolve,       // one indirect dispatch per kind
    PassWaterWake,
    PassWaterSpectrum,
    PassStars,         // only while the sky has stars to show
    PassMacOITKeys,   // Mac OIT, declared by declareMacOIT()
    PassMacOITGate,
    PassMacOITTail,
    PassMacOITColor,
    PassMacOITFar,
    PassWater,         // refracts the opaque scene and the far Mac OIT layers
    PassMacOITResolve,
    PassBloom,
    PassReadLinear,    // only when a capture asks for linear scene colour
    PassAntialias,     // the scene colour is display values after it, with SMAA or sharpening on
    PassSelectionMask, // only while something is selected: the mask's sink is off otherwise
    PassUIDepth,       // only while the UI's world part tests depth: see asruilist.h
    PassReadCounts,
    PassAuditReset,
    PassAuditCull,
    PassAuditGroups,
    PassAuditDraw,
    PassAuditRead,
    PassReadFeedback,
    PassCount
};

constexpr uint32_t MAX_SCENE_PASSES = PassCount;

void declareSceneGraph(FrameGraph& graph);
constexpr uint32_t DEBUG_VIEW_WAKE_HEIGHTS = 18; // test renderer, raw wake grid
// visible: water can show (waterGate()); the GPU skips its drawing where nothing shows it.
// moving: it showed lately, so its waves advance and Mac OIT splits at its surface. heights: the wake view.
void setWaterVisible(FrameGraph& graph, bool visible, bool moving, bool heights = false);

// Texture slots in runs of consecutive numbers, each once, for one fill per run; empties the
// list (S7: the shadow demand of slots given a new image).
template <typename Fill>
void forEachSlotRun(std::vector<uint32_t>& slots, Fill fill)
{
    std::sort(slots.begin(), slots.end());
    slots.erase(std::unique(slots.begin(), slots.end()), slots.end());
    for (size_t at = 0; at < slots.size();)
    {
        size_t end = at + 1;
        while (end < slots.size() && slots[end] == slots[end - 1] + 1)
        {
            ++end;
        }
        fill(slots[at], uint32_t(end - at));
        at = end;
    }
    slots.clear();
}

struct GpuAtmosphere;

// What the transmittance and multiscatter tables read of the sky: the air's make-up, never the
// camera or the sun (asrAtmosphereTransmittanceC.glsl, asrAtmosphereMultiscatterC.glsl). The
// tables are kept results, made again only when this changes (F5).
struct AtmosphereTablesKey
{
    float values[2 + 4 * 3 + 3 + 2 + 3 * 3 * 4]{};
    bool made = false;
};

// Before the frame's passes run: marks both tables to be made again when the key changed.
void invalidateAtmosphereTables(FrameGraph& graph, const GpuAtmosphere& atmosphere, AtmosphereTablesKey& kept);

// Transparency by Mac OIT: composites the blended lists over ResultSceneColor, against the
// opaque depth. Another transparency replaces these passes with its own (FrameGraph's
// replacement), making the same result, and no reader of it changes.
void declareMacOIT(FrameGraph& graph);

} // namespace asr
