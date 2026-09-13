#pragma once

#include "ifc_model.h"

namespace webifc::parsing {
class IfcLoader;
}
namespace webifc::schema {
class IfcSchemaManager;
}

namespace wlx_ifc {

// Build the spatial entity tree (Project > Site > Building > Storey > elements)
// from IfcRelAggregates and IfcRelContainedInSpatialStructure relations and
// store it in model.entityTree. Only entities that have meshes appear, plus
// their spatial ancestors; elements without a spatial parent are collected in
// model.entityTree.unassigned. Runs on the load thread and must not touch any
// window handles. Must be called after LoadIfcIdentities (names) with the main
// loader, i.e. after the geometry workers have been joined.
void BuildEntityTree(const webifc::parsing::IfcLoader& loader, const webifc::schema::IfcSchemaManager& schemaManager,
                     IFCModel& model);

// Accumulate per-expressID AABBs from the meshes into model.entityBounds.
// Must be called after IFCModel::computeMeshBounds().
void ComputeEntityBounds(IFCModel& model);

} // namespace wlx_ifc
