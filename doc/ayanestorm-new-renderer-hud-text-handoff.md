# Handoff: HUD text, name tags and sprites missing (new renderer)

Written for Astra, 14 Dec 2026. I could not find the cause; this lists what is known and what is only guessed.

## Follow-up, 14 Dec 2026 — native HUD updates and particle submission

Source review by chanayane@firestorm. The original notes below describe the pre-fix state.

- `display()` returns after `display_native()`, skipping the OpenGL HUD update. The native path now runs `LLHUDManager::updateEffects()` and `LLHUDObject::updateAll()` after the camera update. This refreshes text positions, visibility and name tag layout even when the previous UI recording is reused.
- `LLHUDText::render()` excludes attachment text. Only `updateAll()` fills `sVisibleHUDTextObjects`. The native path now draws that list with HUD matrices after `markUIHud()` and restores the world matrices before `render_ui_3d()`.
- The saved `AvatarNameTagMode` was 0 (`RENDER_NAME_NEVER`). Test with names enabled and a nearby avatar. Check world text behind a wall and attached text at different HUD zoom levels.
- The reported sprites are particle effects. `LLWorld::updateParticles()` runs in idle. `asrworld.cpp::volumeOf()` accepts only `LL_PCODE_VOLUME`. No native extractor for `LLVOPartGroup` was found. Particle drawing is listed under P5 in `ayanestorm-new-renderer-plan.md` and remains separate from this fix.
- No runtime verification yet. The log contains an inventory entry for the round HUD but no face dump. Its text source and the reported regression date remain unconfirmed.

### Particle history through 19596c1b96

The current branch introduced `display_native()` in 34bf4d8006 (5 November) and added `LLHUDObject::renderAll()` in a241f735ee (12 November). Direct HUD effects such as `LLHUDEffectBlob` submit textured triangles there. Scripted particle systems use separate particle groups. The native renderer and bridge history only showed particle timing in 729ba446fc and star sprites, with no evidence of a removed particle group draw path. The December 12 change in 7eb586ef8d mentioning `LLVOPartGroup` removed a picking comment.

## Symptoms (reported by the user, viewer, new renderer)

- A round HUD (object key 68d852e9-1770-6813-df74-aaf8f168d5b2) shows a black centre where text should be. In OpenGL the text shows.
- Name tags do not show.
- Sprites do not show.
- The HUD text has been missing for 3-4 days at most (so since about 10-11 Dec). The user usually keeps name tags off, so it is not known when those stopped.

## Measured / checked

- `git log --since=2026-12-09`: no file whose path contains ui, hud, overlay, display or text changed, apart from floater_as_my_lights.xml.
- No commit since 9 Dec touches the UI depth result or pass (`asrscenegraph.cpp`, `ui depth`, `ResultUIDepth`).
- The only `uiTextureBits` change since 9 Dec is in 7eb586ef8d, and it is for light textures.
- Floating text and name tags draw in `LLHUDObject::renderAll()` inside the world UI part (`llviewerdisplay.cpp` ~285-306, between `ASR::beginUIWorld()` and `ASR::markUIHud()`). They are tested against the scene depth (a241f735ee, 998373d4f9, 12 Nov).
- HUD-attached floating text also uses `LLHUDText::renderAllHUD()`, which only `pipeline.cpp:4337` calls (the OpenGL HUD pass).
- `UIList::clearDepth()` (asruilist.cpp:137) has changed only in e1f2e74dee (28 Nov, F12: skipped while the depth mask is off, and bounded by the scissor). That is older than the regression.

## Inferred, not verified

- All three draw as textured, blended billboards (font atlas or sprite image), so one shared cause is plausible: their textures, their blending, or the scene depth they are tested against.
- Commits since 10 Dec that change state the UI pass could read indirectly:
  - texture residency: ee13c8431d
  - worn-mesh LOD: 470a58c1c6
  - Mac OIT skips: 801858cbd3
  - AO: eb999b4b9f
  - probes: 3c5e98b7c1 and later
  - local lights: 7eb586ef8d
  - skin blocks: 767e87c050

  None of these has been read with this bug in mind.
- The HUD's centre may not be floating text at all. It could be a textured face (font texture by offsets, or media). If so, it is a separate bug in the overlay pipeline (`asrOverlayHudF`, last changed 8c76fbf74b, 28 Nov).

- The user suspects the Mac OIT rework (801858cbd3, 13 Dec; it fits the 3-4 days). That commit changes only `asrSceneMacOIT.glsl` and `asrSceneMacOITVertex.glsl`. It reworks how transparent layers are kept and rejected early (new discards in the tail). It could explain particle sprites if they go through Mac OIT as blended world faces. It cannot directly explain name tags or floating text, which are drawn by the UI pass and not by Mac OIT, unless the scene depth they are tested against changed. Not checked.

## Not done yet

- The face dump of the HUD: right-click it, then set `ASRendererLocalShift` to 0.001 and back to 0, and read the `face ... texture ... media` lines in AyaneStorm.log.
- Checking whether name tags show in OpenGL with the same settings.
- Bisecting between the viewer builds from 9 to 14 Dec.

### Native particle rendering feasibility

Keep the CPU simulation initially. A viewer-side extractor can snapshot active particles for the render thread. `LLViewerPartSim::mViewerPartGroups` is protected, so direct enumeration needs a narrow accessor. `LLVOPartGroup::getGeometry()` supplies the reference for billboards, velocity alignment and ribbon endpoints. Expand billboards with the render camera to follow camera motion between snapshots.

Start with textured, alpha-blended world particles against scene depth. Mac OIT weights colour by alpha and transmission and accumulates optical depth. Additive particles should contribute light without increasing opacity. Check custom blend factors, glow, lighting, ribbons and HUD particles separately against OpenGL. The GPU simulation migration can follow independently.
