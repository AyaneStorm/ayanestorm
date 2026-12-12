# New renderer missing system eyes

Author: chanayane@firestorm

## Rigid eye meshes and skinning

Both `avatar_eye.llm` and `avatar_eye_1.llm` have a zero HasWeights flag at byte offset 24. `LLPolyMeshSharedData::allocateVertexData()` still allocates and zeroes `mWeights`. Only weighted meshes get skin joints in `LLAvatarJointMesh::setMesh()`.

Testing the buffer pointer in `ASRAvatarBody::sharedMesh()` sent both eyes through skinning. With no joint entries, `makeSkin()` returned zero and `updatePart()` cleared the eyes before material selection. Using `reference->hasWeights()` selects the rigid joint transform, matching `LLViewerJointMesh::drawShape()`.

## Runtime check

View an avatar with a visible eye bake and no mesh eyes. Check both eyes at close range and across the eye LOD transition. Confirm they follow gaze and head motion.
