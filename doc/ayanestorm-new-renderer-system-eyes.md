# New renderer missing system eyes

Author: chanayane@firestorm

## Rigid eye meshes and skinning

Both `avatar_eye.llm` and `avatar_eye_1.llm` have a zero HasWeights flag at byte offset 24. `LLPolyMeshSharedData::allocateVertexData()` still allocates and zeroes `mWeights`. Only weighted meshes get skin joints in `LLAvatarJointMesh::setMesh()`.

Testing the buffer pointer in `ASRAvatarBody::sharedMesh()` sent both eyes through skinning. With no joint entries, `makeSkin()` returned zero and `updatePart()` cleared the eyes before material selection. Using `reference->hasWeights()` selects the rigid joint transform, matching `LLViewerJointMesh::drawShape()`.

## Runtime check

View an avatar with a visible eye bake and no mesh eyes. Check both eyes at close range and across the eye LOD transition. Confirm they follow gaze and head motion.

## Grey system eyes after the rigid mesh fix, 13 December 2026

The 01:25:44 UTC LocalShift inspection showed both eye instances submitted on mEyeLeft and mEyeRight. Both used the same bake with discard −1, size 1×1 and zero components. The viewer marked the avatar fully loaded. That flag does not establish that the eye image is resident.

`ASRAvatarBody::updatePart()` registers the avatar drawable as the texture user. The initial sizing loop in `ASRWorld::judgeTexture()` only recognized wearers through attachments in `sObjects`. Without usable viewer faces or an image for GPU feedback, the request could remain unsized. The shared `textureWearer()` lookup now includes direct avatar users in initial sizing, distance checks and the idle texture diagnostic. The existing 128² bootstrap contribution and subsequent mip policy remain unchanged.

Pending runtime check under texture pressure. Inspect a newly visible remote avatar and repeat after turning away and back. Click the avatar, change ASRendererLocalShift from 0 to 0.01 and restore 0. Check submitted parts 5 and 6 for a nonnegative discard and populated image, then verify the iris or baked transparency. If the image remains absent, check fetch state and missing-asset status for that bake. The original inspection did not establish server availability.

## Eye geometry crossing the eyelids

The close-up shows grey regions above and below the lids. A missing bake also loses its alpha mask, so the image alone cannot identify the cause of the overlap.

Both eye LODs have an Eyeball_Size morph in avatar_lad.xml and nonzero position deltas in the LLM files. LLViewerJointMesh reads the avatar's current coordinates, normals and UVs. The native rigid path used shared base coordinates even for avatars whose eye shape had changed. The new path stores each visible eye's geometry separately, checks its local coordinates and LOD for changes and computes packing bounds from the shaped vertices. Gaze remains a joint transform. Hidden and replaced eyes release their geometry.

Compare small and large head and eye settings, gaze changes and both LODs with OpenGL. Check the lid edges again after the eye bake is resident. Runtime verification pending.
