/**
 * asrSceneSkinDemand.glsl
 * Culling admits deformation work only after a cluster gets a draw-list entry.
 * The first consumer wins: a late cluster can reuse an early deformation, while
 * a binding hidden by previous depth gets another chance against current depth.
 * Author: chanayane@firestorm
 */
const uint SKIN_DEMAND_NONE = 0u;
const uint SKIN_DEMAND_EARLY = 1u;
const uint SKIN_DEMAND_LATE = 2u;
const uint SKIN_DEMAND_SHADOW = 3u; // only a shadow asked, after the final depth: SKIN_VERTICES_SHADOW

layout(buffer_reference, std430) buffer SkinDemandRef { Binding items[]; };
layout(buffer_reference, std430) writeonly buffer SkinWorkWriteRef { uint words[]; };

// The claim that wins lists the binding's vertex blocks for its phase (one run of
// view.blockEnd words per demand), so the skin vertex pass dispatches over them alone
// rather than over every allocated block. A binding wins once a frame and its chosen LOD
// never has more blocks than it holds, so a run cannot overflow.
void requestSkinAs(ViewRef view, Instance instance, uint demand)
{
    if ((instance.flags & INSTANCE_SKINNED) == 0u) return;
    SkinDemandRef bindings = SkinDemandRef(view.skinTables[SKIN_TABLE_BINDINGS]);
    if (atomicCompSwap(bindings.items[instance.binding].skinDemand, SKIN_DEMAND_NONE, demand) != SKIN_DEMAND_NONE) return;
    const Binding binding = bindings.items[instance.binding];
    if (binding.kind != BINDING_SKINNED || binding.chosen == 0u) return;
    const Geometry lod = GeometriesRef(push.geometries).items[binding.chosen];
    const Cluster first = ClustersRef(push.clusters).items[lod.firstCluster];
    const uint blocks = (vertexCountOf(first.positions, first.attributes) + SKIN_BLOCK - 1u) / SKIN_BLOCK;
    CountsRef counts = CountsRef(push.output_counts);
    const uint work = demand - SKIN_DEMAND_EARLY;
    const uint start = atomicAdd(counts.skinWork[work].entries, blocks);
    atomicAdd(counts.skinWork[work].groups[0], blocks);
    SkinWorkWriteRef list = SkinWorkWriteRef(push.skinWork);
    const uint base = work * view.blockEnd;
    for (uint i = 0u; i < blocks && start + i < view.blockEnd; ++i)
    {
        list.words[base + start + i] = binding.firstBlock + i;
    }
}

void requestSkin(ViewRef view, Instance instance, bool late)
{
    requestSkinAs(view, instance, late ? SKIN_DEMAND_LATE : SKIN_DEMAND_EARLY);
}
