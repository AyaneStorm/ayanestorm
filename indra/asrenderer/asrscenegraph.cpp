/**
 * @file asrscenegraph.cpp
 * asrscenegraph.cpp
 * See asrscenegraph.h.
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
#include "asrscenegraph.h"

#include "asratmosphere.h"

#include <algorithm>
#include <cstring>

namespace asr
{

void invalidateAtmosphereTables(FrameGraph& graph, const GpuAtmosphere& atmosphere, AtmosphereTablesKey& kept)
{
    AtmosphereTablesKey now;
    float* at = now.values;
    const auto put = [&at](const float* values, size_t count) { at = std::copy(values, values + count, at); };
    put(&atmosphere.bottomRadius, 1);
    put(&atmosphere.topRadius, 1);
    put(atmosphere.rayleighScattering, 3);
    put(atmosphere.mieScattering, 3);
    put(atmosphere.mieExtinction, 3);
    put(atmosphere.absorptionExtinction, 3);
    put(atmosphere.groundAlbedo, 3);
    put(&atmosphere.mieG, 1);
    put(&atmosphere.multipleScattering, 1);
    put(&atmosphere.profiles[0][0][0], 3 * 3 * 4);
    // A day cycle moves these a little every frame; the tables are made again only when a
    // value has moved by more than 1/256 of itself, too little to see, not 60 times a second.
    if (kept.made)
    {
        bool same = true;
        for (size_t i = 0; same && i < std::size(now.values); ++i)
        {
            same = std::fabs(now.values[i] - kept.values[i]) <= std::fabs(kept.values[i]) * (1.f / 256.f);
        }
        if (same)
        {
            return;
        }
    }
    std::memcpy(kept.values, now.values, sizeof(now.values));
    kept.made = true;
    graph.invalidate(ResultTransmittanceLut);
    graph.invalidate(ResultMultiscatterLut);
}

void setWaterVisible(FrameGraph& graph, bool visible, bool moving, bool heights)
{
    graph.setEnabled(PassWaterReflection, visible && !heights);
    graph.setEnabled(PassWaterWake, (visible && moving) || heights);
    graph.setEnabled(PassWaterSpectrum, visible && moving && !heights);
    graph.setEnabled(PassMacOITFar, visible && moving && !heights);
    graph.setEnabled(PassWater, visible || heights);
    // Keep transparent geometry out of the signed-height display, including the lake card.
    for (PassId pass : { PassMacOITKeys, PassMacOITGate, PassMacOITTail, PassMacOITColor, PassMacOITResolve })
    {
        graph.setEnabled(pass, !heights);
    }
}

void declareSceneGraph(FrameGraph& graph)
{
    using namespace GraphAccess;

    graph.addResult("scene data", ResultScope::Persistent);
    graph.addResult("draw arguments", ResultScope::Frame);
    graph.addResult("visible clusters", ResultScope::Frame);
    graph.addResult("retest list", ResultScope::Frame);
    graph.addResult("visibility", ResultScope::Frame);
    graph.addResult("depth", ResultScope::Frame);
    graph.addResult("depth pyramid", ResultScope::Persistent);
    graph.addResult("scene counts", ResultScope::Frame);
    graph.addResult("audit visibility", ResultScope::Frame);
    graph.addResult("audit pixels", ResultScope::Frame);
    graph.addResult("group list", ResultScope::Frame);
    graph.addResult("texture feedback", ResultScope::Persistent);
    graph.addResult("feedback readback", ResultScope::Frame);
    graph.addResult("scene color", ResultScope::Frame);
    // Sparse cleanup leaves the untouched sums at zero for the next frame's attachment loads.
    graph.addResult("macoit state", ResultScope::Persistent);
    graph.addResult("macoit moments", ResultScope::Persistent);
    graph.addResult("macoit tail depth", ResultScope::Persistent);
    graph.addResult("macoit color", ResultScope::Persistent);
    graph.addResult("macoit weights", ResultScope::Persistent);
    graph.addResult("macoit far color", ResultScope::Frame);
    graph.addResult("macoit far weights", ResultScope::Frame);
    graph.addResult("water spectrum", ResultScope::Persistent);
    graph.addResult("water wake", ResultScope::Persistent);
    graph.addResult("selection list", ResultScope::Frame);
    graph.addResult("selection mask", ResultScope::Frame);
    graph.addResult("selection tiles", ResultScope::Frame); // stale words hold an older stamp: never cleared
    graph.addResult("ui depth", ResultScope::Frame);
    graph.addResult("transmittance lut", ResultScope::UntilChanged); // see invalidateAtmosphereTables()
    graph.addResult("multiscatter lut", ResultScope::UntilChanged);
    graph.addResult("sky view lut", ResultScope::Frame);
    graph.addResult("aerial lut", ResultScope::Frame);
    graph.addResult("exposure", ResultScope::Frame);
    graph.addResult("bloom", ResultScope::Frame);
    graph.addResult("resolve tiles", ResultScope::Frame);
    graph.addResult("shadow views", ResultScope::Persistent); // last frame's windows place this frame's cache
    graph.addResult("shadow lists", ResultScope::Frame);
    graph.addResult("sun shadow", ResultScope::Persistent); // read as is between updates (ASRendererShadowInterval)
    graph.addResult("shadow cache", ResultScope::Persistent);
    graph.addResult("instance lods", ResultScope::Persistent);
    graph.addResult("contact shadows", ResultScope::Frame);
    graph.addResult("sun shadow mask", ResultScope::Frame);
    graph.addResult("sun shadow screen", ResultScope::Frame);
    graph.addResult("sun shadow blur", ResultScope::Persistent); // scratch, written and read inside its pass
    graph.addResult("shadow reach", ResultScope::Frame);
    graph.addResult("probes", ResultScope::Persistent);
    graph.addResult("surface normals", ResultScope::Frame);
    graph.addResult("ambient occlusion", ResultScope::Frame);
    graph.addResult("ambient occlusion blur", ResultScope::Persistent); // scratch, written and read inside its pass
    graph.addResult("light tiles", ResultScope::Frame);
    graph.addResult("linear capture", ResultScope::Frame);

    // The group passes read their dispatch size from the counts, so they take the draw
    // arguments as Indirect too.
    // The upload also empties the shadow views when the maps are new (mShadowReset).
    graph.addPass("upload", { { ResultSceneData, CopyWrite | Keep }, { ResultDrawArguments, CopyWrite },
                              { ResultShadowViews, CopyWrite | Keep } });

    // Joint-derived conservative bounds need no deformed positions. Culling can therefore
    // decide demand before spending vertex bandwidth; late depth rejection has recovery.
    for (const char* name : { "skin pose", "skin palette", "skin bind", "skin morph", "skin clusters", "skin groups" })
    {
        if (std::string_view(name) == "skin bind")
        {
            // Shadow twins choose their LOD from the last frame's cascades (shadowLod()), so
            // after the upload's reset, before the fit replaces them (audit S9).
            graph.addPass(name, { { ResultSceneData, ComputeRead | ComputeWrite | Keep }, { ResultShadowViews, ComputeRead } });
            continue;
        }
        graph.addPass(name, { { ResultSceneData, ComputeRead | ComputeWrite | Keep } });
    }
    // The cascades, before the cull that reads them.
    graph.addPass("shadow fit", { { ResultShadowViews, ComputeRead | ComputeWrite | Keep } });
    // Each instance's LOD, read by every cull below; a changed one marks its cached shadow dirty.
    graph.addPass("lod select", { { ResultSceneData, ComputeRead },
                                  { ResultShadowViews, ComputeRead | ComputeWrite | Keep },
                                  { ResultInstanceLods, ComputeRead | ComputeWrite | Keep } });
    // At updates: where each static caster casts, and the pool's lists for them, before the
    // early cull fills them. A cascade the pool cannot take gets its window back.
    graph.addPass("shadow static reach", { { ResultSceneData, ComputeRead },
                                           { ResultInstanceLods, ComputeRead },
                                           { ResultShadowViews, ComputeRead },
                                           { ResultDrawArguments, ComputeWrite | Keep },
                                           { ResultShadowReach, ComputeWrite } });
    graph.addPass("shadow static layout", { { ResultDrawArguments, ComputeRead | ComputeWrite | Keep },
                                            { ResultShadowViews, ComputeRead | ComputeWrite | Keep } });
    // What the cached maps show of each texture, into the texture feedback (asrShadowDemandC),
    // after the layout settles which cascades are drawn whole.
    graph.addPass("shadow demand", { { ResultShadowViews, CopyWrite | ComputeRead | ComputeWrite | Keep }, // clears new slots' demand first
                                     { ResultTextureFeedback, ComputeWrite | Keep } });
    // Shadow views are culled in the same threads as the main view: see asrscene.h. It takes
    // an update's proposed LODs (takeLod()).
    graph.addPass("cull early", { { ResultSceneData, ComputeRead | ComputeWrite | Keep },
                                  { ResultInstanceLods, ComputeRead | ComputeWrite | Keep },
                                  { ResultShadowReach, ComputeRead | Keep },
                                  { ResultDepthPyramid, ComputeRead | PreviousFrame },
                                  // Blended clusters in view mark receivers (markBlendedReceivers).
                                  { ResultShadowViews, ComputeRead | ComputeWrite | Keep },
                                  { ResultDrawArguments, ComputeWrite | Keep },
                                  { ResultVisibleClusters, ComputeWrite },
                                  { ResultRetestList, ComputeWrite },
                                  { ResultGroupList, ComputeWrite },
                                  { ResultSelectionList, ComputeWrite },
                                  { ResultShadowLists, ComputeWrite } });
    graph.addPass("groups early", { { ResultSceneData, ComputeRead | ComputeWrite | Keep },
                                    { ResultDepthPyramid, ComputeRead | PreviousFrame },
                                    { ResultGroupList, ComputeRead },
                                    { ResultShadowViews, ComputeRead | ComputeWrite | Keep },
                                    { ResultDrawArguments, Indirect | ComputeWrite | Keep },
                                    { ResultVisibleClusters, ComputeWrite | Keep },
                                    { ResultRetestList, ComputeWrite | Keep } });
    graph.addPass("shadow groups", { { ResultSceneData, ComputeRead | ComputeWrite | Keep },
                                     { ResultShadowViews, ComputeRead },
                                     { ResultDrawArguments, Indirect | ComputeWrite | Keep },
                                     { ResultShadowLists, ComputeRead | ComputeWrite | Keep } });
    // The skin vertex passes dispatch over the blocks their claims listed (GpuSceneCounts::skinWork).
    graph.addPass("skin vertices", { { ResultSceneData, ComputeRead | ComputeWrite | Keep }, { ResultDrawArguments, Indirect | ComputeRead } });
    // Its body is a no-op outside audit mode. Audit positions must follow deformation,
    // while the read-counts pass must still see their results in the same frame.
    graph.addPass("skin audit", { { ResultSceneData, ComputeRead },
                                  { ResultDrawArguments, ComputeWrite | Keep } });
    graph.addPass("draw early", { { ResultSceneData, VertexRead },
                                  { ResultDrawArguments, Indirect },
                                  { ResultVisibleClusters, VertexRead },
                                  { ResultVisibility, ColorTarget },
                                  { ResultDepth, DepthTarget } });
    graph.addPass("pyramid early", { { ResultDepth, ComputeRead }, { ResultDepthPyramid, ComputeWrite } });
    graph.addPass("cull late", { { ResultSceneData, ComputeRead | ComputeWrite | Keep },
                                 { ResultInstanceLods, ComputeRead },
                                 { ResultDepthPyramid, ComputeRead },
                                 { ResultRetestList, ComputeRead },
                                 { ResultShadowViews, ComputeRead | ComputeWrite | Keep },
                                 { ResultDrawArguments, Indirect | ComputeWrite | Keep },
                                 { ResultVisibleClusters, ComputeWrite | Keep },
                                 { ResultGroupList, ComputeWrite | Keep } });
    graph.addPass("groups late", { { ResultSceneData, ComputeRead | ComputeWrite | Keep },
                                   { ResultDepthPyramid, ComputeRead },
                                   { ResultGroupList, ComputeRead },
                                   { ResultShadowViews, ComputeRead | ComputeWrite | Keep },
                                   { ResultDrawArguments, Indirect | ComputeWrite | Keep },
                                   { ResultVisibleClusters, ComputeWrite | Keep } });
    graph.addPass("skin vertices late", { { ResultSceneData, ComputeRead | ComputeWrite | Keep }, { ResultDrawArguments, Indirect | ComputeRead } });
    graph.addPass("draw late", { { ResultSceneData, VertexRead },
                                 { ResultDrawArguments, Indirect },
                                 { ResultVisibleClusters, VertexRead },
                                 { ResultVisibility, ColorTarget | Keep },
                                 { ResultDepth, DepthTarget | Keep } });
    graph.addPass("pyramid final", { { ResultDepth, ComputeRead },
                                     { ResultDrawArguments, ComputeRead | Keep }, // nothing drawn late: it skips itself
                                     { ResultDepthPyramid, ComputeWrite | Keep } });
    // Moving casters after the final depth (asrShadowReceiversC.glsl): drawn into a cascade
    // only where a visible pixel reads it, then skinned if nothing else asked.
    graph.addPass("shadow receivers", { { ResultDepth, ComputeRead | Keep },
                                        { ResultDrawArguments, ComputeRead | ComputeWrite | Keep }, // noteSeen()
                                        { ResultShadowViews, ComputeRead | ComputeWrite | Keep } });
    // Through the probes' cull, draw and work list (W2). Before the moving casters, so that a
    // shadow seen only in the water is drawn; the water pass lights it.
    graph.addPass("water reflection", { { ResultSceneData, ComputeRead | VertexRead | FragmentRead },
                                        { ResultDrawArguments, Indirect | ComputeWrite | Keep }, // what its list turned away
                                        { ResultProbes, ComputeRead | ComputeWrite | Keep },
                                        { ResultShadowViews, ComputeRead | ComputeWrite | Keep } });
    // The static cache (see asrShadowShiftF.glsl): shifted into the working map, static
    // casters drawn into its dirty tiles, copied back, then moving casters on top. Moving
    // casters are culled after the store, so their lists reuse the pool the static ones used.
    graph.addPass("shadow shift", { { ResultShadowViews, FragmentRead },
                                    { ResultShadowCache, FragmentRead | PreviousFrame },
                                    { ResultSunShadow, DepthTarget | Keep } });
    // Masked casters add the texture levels they read to GpuShadowViews::demand.
    graph.addPass("shadow draw", { { ResultSceneData, VertexRead },
                                   { ResultDrawArguments, Indirect },
                                   { ResultShadowViews, VertexRead | FragmentRead | FragmentWrite | Keep },
                                   { ResultShadowLists, VertexRead },
                                   { ResultSunShadow, DepthTarget | Keep } });
    // Also clears the dirty tiles it has drawn: marks gathered until the next update add up.
    graph.addPass("shadow store", { { ResultSunShadow, CopyRead | Keep },
                                    { ResultShadowCache, CopyWrite },
                                    { ResultShadowViews, CopyWrite | Keep } });
    graph.addPass("shadow moving reach", { { ResultSceneData, ComputeRead },
                                           { ResultInstanceLods, ComputeRead },
                                           { ResultShadowViews, ComputeRead },
                                           { ResultDrawArguments, ComputeWrite | Keep },
                                           { ResultShadowReach, ComputeWrite | Keep } });
    graph.addPass("shadow moving layout", { { ResultDrawArguments, ComputeRead | ComputeWrite | Keep },
                                            { ResultShadowViews, ComputeRead | ComputeWrite | Keep } });
    graph.addPass("shadow moving cull", { { ResultSceneData, ComputeRead | ComputeWrite | Keep },
                                          { ResultInstanceLods, ComputeRead },
                                          { ResultShadowReach, ComputeRead },
                                          { ResultShadowViews, ComputeRead },
                                          { ResultDrawArguments, ComputeWrite | Keep },
                                          { ResultShadowLists, ComputeWrite | Keep } });
    graph.addPass("shadow moving groups", { { ResultSceneData, ComputeRead | ComputeWrite | Keep },
                                            { ResultShadowViews, ComputeRead },
                                            { ResultDrawArguments, Indirect | ComputeWrite | Keep },
                                            { ResultShadowLists, ComputeRead | ComputeWrite | Keep } });
    graph.addPass("skin vertices shadow", { { ResultSceneData, ComputeRead | ComputeWrite | Keep }, { ResultDrawArguments, Indirect | ComputeRead } });
    graph.addPass("shadow moving", { { ResultSceneData, VertexRead },
                                     { ResultDrawArguments, Indirect },
                                     { ResultShadowViews, VertexRead | FragmentRead | FragmentWrite | Keep },
                                     { ResultShadowLists, VertexRead },
                                     { ResultSunShadow, DepthTarget | Keep },
                                     { ResultTextureFeedback, FragmentWrite | Keep } }); // moving casters' demand (S7)
    // The sky's tables, rebuilt every frame since EEP skies blend: each reads the ones before.
    graph.addPass("transmittance lut", { { ResultTransmittanceLut, ComputeWrite } });
    graph.addPass("multiscatter lut", { { ResultTransmittanceLut, ComputeRead }, { ResultMultiscatterLut, ComputeWrite } });
    graph.addPass("sky view lut", { { ResultTransmittanceLut, ComputeRead },
                                    { ResultMultiscatterLut, ComputeRead },
                                    { ResultSkyViewLut, ComputeWrite } });
    graph.addPass("aerial lut", { { ResultTransmittanceLut, ComputeRead },
                                  { ResultMultiscatterLut, ComputeRead },
                                  { ResultAerialLut, ComputeWrite } });
    graph.addPass("exposure", { { ResultTransmittanceLut, ComputeRead }, { ResultSkyViewLut, ComputeRead }, { ResultExposure, ComputeWrite } });
    // A cull, a draw, a copy and dispatches, with the barriers between them inside the pass.
    graph.addPass("probes", { { ResultSceneData, ComputeRead | VertexRead | FragmentRead },
                              { ResultTransmittanceLut, ComputeRead },
                              { ResultMultiscatterLut, ComputeRead },
                              { ResultSkyViewLut, ComputeRead },
                              { ResultExposure, ComputeRead },
                              { ResultDrawArguments, ComputeWrite | Keep }, // what its list turned away
                              { ResultProbes, ComputeRead | ComputeWrite | Keep } });
    // Two dispatches: the work list (light's point, bands, rays), then the rays over it.
    graph.addPass("contact shadows", { { ResultDepth, ComputeRead | Keep },
                                       { ResultExposure, ComputeRead },
                                       { ResultShadowViews, ComputeRead },
                                       { ResultContactShadows, ComputeWrite },
                                       { ResultSunShadowMask, ComputeWrite } });
    // The tiles' counts are cleared inside this pass, before its dispatch.
    graph.addPass("classify", { { ResultSceneData, ComputeRead },
                                { ResultVisibleClusters, ComputeRead },
                                { ResultVisibility, ComputeRead },
                                { ResultResolveTiles, ComputeWrite } });
    // The lights themselves are the frame's upload (GpuLights): only the tiles' masks are made here.
    graph.addPass("light tiles", { { ResultLightTiles, ComputeWrite } });
    // The resolve's body up to the surface's normal (asrSunShadowSurfaceC.glsl), then the
    // disc's grain blurred on screen (asrSunShadowBlurC.glsl), with a barrier between its two passes.
    graph.addPass("sun shadow", { { ResultSceneData, ComputeRead },
                                  { ResultVisibleClusters, ComputeRead },
                                  { ResultVisibility, ComputeRead },
                                  { ResultResolveTiles, Indirect | ComputeRead },
                                  { ResultExposure, ComputeRead },
                                  { ResultShadowViews, ComputeRead },
                                  { ResultSunShadow, ComputeRead },
                                  { ResultSunShadowMask, ComputeRead }, // contact shadows join the maps' before the blur
                                  { ResultShadowReach, ComputeRead }, // shadowFollow()
                                  { ResultSunShadowScreen, ComputeWrite },
                                  { ResultSurfaceNormals, ComputeWrite } });
    graph.addPass("sun shadow blur", { { ResultDepth, ComputeRead | Keep },
                                       { ResultSunShadowScreen, ComputeRead | ComputeWrite | Keep },
                                       { ResultSunShadowBlur, ComputeRead | ComputeWrite | Keep } }); // read back inside the pass, after its own barrier
    // Measured, then blurred along x and y with a barrier between; nothing with it off.
    graph.addPass("ambient occlusion", { { ResultDepth, ComputeRead | Keep },
                                         { ResultDepthPyramid, ComputeRead },
                                         { ResultSurfaceNormals, ComputeRead },
                                         { ResultAmbientOcclusion, ComputeWrite },
                                         { ResultAmbientOcclusionBlur, ComputeRead | ComputeWrite | Keep } });
    graph.addPass("resolve", { { ResultSceneData, ComputeRead },
                               { ResultLightTiles, ComputeRead },
                               { ResultAmbientOcclusion, ComputeRead },
                               { ResultProbes, ComputeRead },
                               { ResultSunShadowMask, ComputeRead },
                               { ResultSunShadowScreen, ComputeRead },
                               { ResultDepth, ComputeRead | Keep }, // where the mask was written
                               { ResultVisibleClusters, ComputeRead },
                               { ResultVisibility, ComputeRead },
                               { ResultResolveTiles, Indirect | ComputeRead },
                               { ResultTransmittanceLut, ComputeRead },
                               { ResultSkyViewLut, ComputeRead },
                               { ResultAerialLut, ComputeRead },
                               { ResultExposure, ComputeRead },
                               { ResultShadowViews, ComputeRead },
                               { ResultSunShadow, ComputeRead },
                               { ResultSceneColor, ComputeWrite },
                               { ResultTextureFeedback, ComputeWrite | Keep } });
    // A separate timer covers all fixed wake steps for this frame.
    graph.addPass("water wake", { { ResultSceneData, ComputeRead },
                                  { ResultWaterWake, ComputeRead | ComputeWrite | Keep } });
    // Advance the waves while depth and scene colour still have their compute layouts.
    graph.addPass("water spectrum", { { ResultSceneData, ComputeRead },
                                      { ResultVisibleClusters, ComputeRead },
                                      { ResultDrawArguments, ComputeRead },
                                      { ResultDepth, ComputeRead },
                                      { ResultSceneColor, ComputeRead | ComputeWrite | Keep },
                                      { ResultWaterSpectrum, ComputeRead | ComputeWrite | Keep } });
    // The stars, added to the lit image where the depth is still the far plane, before the
    // blended layers go over it.
    graph.addPass("stars", { { ResultTransmittanceLut, FragmentRead },
                             { ResultSkyViewLut, FragmentRead }, // the sky behind each star fades it
                             { ResultExposure, VertexRead | FragmentRead },
                             { ResultDrawArguments, Indirect }, // GpuSceneCounts::starDraw
                             { ResultDepth, DepthTarget | Keep },
                             { ResultSceneColor, ColorTarget | Keep },
                             { ResultTextureFeedback, FragmentWrite | Keep } });
    declareMacOIT(graph);
    // The refraction copy includes the far layers. The near layers go over the water.
    // First its planar reflection is lit (PassWaterReflection drew it).
    graph.addPass("water", { { ResultSceneData, ComputeRead | VertexRead | FragmentRead },
                             { ResultVisibility, ComputeRead },
                             { ResultWaterWake, ComputeRead },
                             { ResultWaterSpectrum, ComputeRead },
                             { ResultLightTiles, ComputeRead },
                             { ResultDrawArguments, Indirect }, // GpuSceneCounts::waterWork
                             { ResultProbes, ComputeRead | ComputeWrite | Keep },
                             { ResultDepth, ComputeRead | Keep },
                             { ResultTransmittanceLut, ComputeRead },
                             { ResultSkyViewLut, ComputeRead },
                             { ResultAerialLut, ComputeRead },
                             { ResultExposure, ComputeRead },
                             { ResultShadowViews, ComputeRead },
                             { ResultSunShadow, ComputeRead },
                             { ResultSceneColor, ComputeRead | ComputeWrite | Keep },
                             { ResultTextureFeedback, ComputeWrite | Keep } });
    // Only the near resolve clears the shared state and persistent sums.
    graph.addPass("macoit resolve", { { ResultMacOITMoments, ComputeWrite | Keep },
                                      { ResultMacOITTailDepth, ComputeWrite | Keep },
                                      { ResultMacOITColor, ComputeRead | ComputeWrite | Keep },
                                      { ResultMacOITWeights, ComputeRead | ComputeWrite | Keep },
                                      { ResultMacOITState, Indirect | ComputeRead | ComputeWrite | Keep },
                                      { ResultSceneColor, ComputeRead | ComputeWrite | Keep } });
    // Bloom and SL glow from the scene colour: all its levels, down then up, in one pass.
    graph.addPass("bloom", { { ResultSceneColor, ComputeRead },
                             { ResultExposure, ComputeRead },
                             { ResultBloom, ComputeWrite } });
    // Only for a linear capture (asrenderer_test --capture-linear), while the image is still light.
    graph.addPass("read linear", { { ResultSceneColor, CopyRead }, { ResultLinearCapture, CopyWrite } });
    // Tone mapping and SMAA (asrAntialias.glsl). Nothing below reads the scene colour as light.
    graph.addPass("antialias", { { ResultSceneColor, ComputeRead | ComputeWrite | Keep }, { ResultBloom, ComputeRead } });
    // The scene's selections against the final opaque depth, read as a texture, and the
    // HUD's selected entries in the HUD view. The composite pass draws outlines from it.
    graph.addPass("selection mask", { { ResultSceneData, VertexRead | FragmentRead },
                                      { ResultDrawArguments, Indirect | Keep },
                                      { ResultSelectionList, VertexRead },
                                      { ResultDepth, FragmentRead | Keep },
                                      { ResultSelectionMask, ColorTarget },
                                      { ResultSelectionTiles, FragmentWrite } });
    // The final opaque depth into the window-sized UI depth, in the world view, which the
    // UI's world part then tests against, as OpenGL's render_hud_elements() does.
    graph.addPass("ui depth", { { ResultDepth, FragmentRead | Keep }, { ResultUIDepth, DepthTarget } });
    graph.addPass("read counts", { { ResultDrawArguments, CopyRead }, { ResultSceneCounts, CopyWrite } });

    // The audit runs last, and reuses the lists: nothing after it reads them. All of it
    // goes when its sink is off, so a normal frame pays nothing for it.
    graph.addPass("audit reset", { { ResultDrawArguments, CopyWrite | Keep } });
    graph.addPass("audit cull", { { ResultSceneData, ComputeRead },
                                  { ResultInstanceLods, ComputeRead },
                                  { ResultDrawArguments, ComputeWrite | Keep },
                                  { ResultVisibleClusters, ComputeWrite | Keep },
                                  { ResultGroupList, ComputeWrite | Keep } });
    graph.addPass("audit groups", { { ResultSceneData, ComputeRead },
                                    { ResultGroupList, ComputeRead },
                                    { ResultDrawArguments, Indirect | ComputeWrite | Keep },
                                    { ResultVisibleClusters, ComputeWrite | Keep } });
    graph.addPass("audit draw", { { ResultSceneData, VertexRead },
                                  { ResultDrawArguments, Indirect },
                                  { ResultVisibleClusters, VertexRead },
                                  { ResultDepth, DepthTarget | Keep },
                                  { ResultAuditVisibility, ColorTarget } });
    graph.addPass("audit read", { { ResultAuditVisibility, CopyRead }, { ResultAuditPixels, CopyWrite } });

    // Only on the last frame of a feedback window, when its sink is on.
    graph.addPass("read feedback", { { ResultTextureFeedback, CopyRead }, { ResultFeedbackReadback, CopyWrite } });

    graph.setSink(ResultSceneColor, FragmentRead, true);
    graph.setSink(ResultExposure, FragmentRead, true); // the composite exposes scene colour by it
    graph.setSink(ResultBloom, FragmentRead, true);
    graph.setSink(ResultSceneCounts, CopyRead, true);
}

void declareMacOIT(FrameGraph& graph)
{
    using namespace GraphAccess;

    // Keys: the blended lists, early and late, against the opaque depth, which none of the
    // three passes writes. Fragments also flag a tail in the counts.
    graph.addPass("macoit keys", { { ResultSceneData, VertexRead | FragmentRead },
                                   { ResultDrawArguments, Indirect | FragmentWrite | Keep },
                                   { ResultVisibleClusters, VertexRead },
                                   { ResultDepth, DepthTarget | Keep },
                                   { ResultExposure, FragmentRead }, // the shared fragment code shades with it
                                   { ResultMacOITState, FragmentRead | FragmentWrite | Keep } });
    // Empties the tail pass's draws when no pixel has a tail, and sizes the resolve by the
    // tiles the keys listed.
    graph.addPass("macoit gate", { { ResultDrawArguments, ComputeRead | ComputeWrite | Keep },
                                   { ResultMacOITState, ComputeRead | ComputeWrite | Keep } });
    graph.addPass("macoit tail", { { ResultSceneData, VertexRead | FragmentRead },
                                   { ResultDrawArguments, Indirect },
                                   { ResultVisibleClusters, VertexRead },
                                   { ResultDepth, DepthTarget | Keep },
                                   { ResultMacOITState, FragmentRead },
                                   { ResultExposure, FragmentRead },
                                   { ResultMacOITMoments, ColorTarget | Keep }, // zeroed by initialization or sparse cleanup
                                   { ResultMacOITTailDepth, ColorTarget | Keep } });
    graph.addPass("macoit color", { { ResultSceneData, VertexRead | FragmentRead },
                                    { ResultWaterSpectrum, FragmentRead },
                                    { ResultProbes, FragmentRead },
                                    { ResultLightTiles, FragmentRead },
                                    { ResultDrawArguments, Indirect },
                                    { ResultVisibleClusters, VertexRead },
                                    { ResultDepth, DepthTarget | Keep },
                                    { ResultMacOITState, FragmentRead },
                                    { ResultMacOITMoments, FragmentRead },
                                    { ResultMacOITTailDepth, FragmentRead },
                                    { ResultExposure, FragmentRead },
                                    { ResultAerialLut, FragmentRead },
                                    { ResultSkyViewLut, FragmentRead }, // shiny layers reflect the sky
                                    { ResultShadowViews, FragmentRead },
                                    { ResultShadowReach, FragmentRead }, // shadowFollow()
                                    { ResultSunShadow, FragmentRead },
                                    { ResultMacOITColor, ColorTarget | Keep },
                                    { ResultMacOITWeights, ColorTarget | Keep },
                                    { ResultMacOITFarColor, ColorTarget },
                                    { ResultMacOITFarWeights, ColorTarget },
                                    { ResultTextureFeedback, FragmentWrite | Keep } });
    graph.addPass("macoit far", { { ResultMacOITFarColor, ComputeRead },
                                  { ResultMacOITFarWeights, ComputeRead },
                                  { ResultMacOITState, Indirect | ComputeRead },
                                  { ResultSceneColor, ComputeRead | ComputeWrite | Keep } });
}

} // namespace asr
