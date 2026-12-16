// Shared by tile classification and terrain-only shoreline shading.
// @author chanayane@firestorm
// The kind the resolve gives this pixel. Entries it rejects go to surfaces, whose pass reports them.
uint pixelKind(ViewRef view, ivec2 pixel)
{
    const uint id = imageLoad(visibility, pixel).r;
    if (id == 0xFFFFFFFFu)
    {
        return RESOLVE_KIND_SKY;
    }
    const uint entry = id >> 6;
    if (entry >= view.visibleEnd)
    {
        return RESOLVE_KIND_SURFACE;
    }
    const ListEntry visible = ListRef(push.visible).items[entry];
    if (visible.instance >= view.instanceEnd || visible.cluster >= view.clusterEnd)
    {
        return RESOLVE_KIND_SURFACE;
    }
    const uint material = InstancesRef(push.instances).items[visible.instance].material;
    if (material >= view.materialEnd)
    {
        return RESOLVE_KIND_SURFACE;
    }
    return MaterialsRef(push.materials).items[material].mapping == MATERIAL_TERRAIN ? RESOLVE_KIND_TERRAIN : RESOLVE_KIND_SURFACE;
}
