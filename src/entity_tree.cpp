#include "entity_tree.h"

#include <algorithm>
#include <cctype>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ifc_property.h"
#include "parsing/IfcLoader.h"
#include "schema/IfcSchemaManager.h"
#include "schema/ifc-schema.h"

namespace wlx_ifc {

namespace {

    // Case-insensitive comparison of two UTF-8 names (byte-wise tolower).
    int CompareNameNoCase(const std::string& a, const std::string& b) {
        size_t n = std::min(a.size(), b.size());
        for (size_t i = 0; i < n; i++) {
            auto ca = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(a[i])));
            auto cb = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(b[i])));
            if (ca != cb)
                return ca < cb ? -1 : 1;
        }
        if (a.size() != b.size())
            return a.size() < b.size() ? -1 : 1;
        return 0;
    }

    void SortNodes(std::vector<EntityTreeNode>& nodes) {
        std::sort(nodes.begin(), nodes.end(), [](const EntityTreeNode& a, const EntityTreeNode& b) {
            int cmp = CompareNameNoCase(a.name, b.name);
            if (cmp != 0)
                return cmp < 0;
            return a.expressID < b.expressID;
        });
    }

    // Guards against pathological parent chains and deep recursion.
    constexpr uint32_t kMaxChainLength = 200;
    constexpr uint32_t kMaxTreeDepth = 64;

} // namespace

void BuildEntityTree(const webifc::parsing::IfcLoader& loader, const webifc::schema::IfcSchemaManager& schemaManager,
                     IFCModel& model) {
    EntityTree tree;

    // Collect the set of expressIDs that have meshes.
    std::unordered_set<uint32_t> meshed;
    for (const auto& mesh : model.meshes) {
        if (mesh.expressID != 0)
            meshed.insert(mesh.expressID);
    }

    if (meshed.empty()) {
        model.entityTree = std::move(tree);
        return;
    }

    // child -> parent map from both decomposition relations.
    std::unordered_map<uint32_t, uint32_t> parentOf;

    auto readRelations = [&](uint32_t relType, uint32_t parentArg, uint32_t childrenArg) {
        auto relIDs = loader.GetExpressIDsWithType(relType);
        for (uint32_t relID : relIDs) {
            loader.MoveToArgumentOffset(relID, parentArg);
            uint32_t parentID = loader.GetRefArgument();
            if (!loader.IsValidExpressID(parentID))
                continue;

            loader.MoveToArgumentOffset(relID, childrenArg);
            auto offsets = loader.GetSetArgument();
            for (uint32_t off : offsets) {
                if (loader.GetTokenType(off) != webifc::parsing::IfcTokenType::REF)
                    continue;
                uint32_t childID = loader.GetRefArgument(off);
                if (loader.IsValidExpressID(childID))
                    parentOf.emplace(childID, parentID);
            }
        }
    };

    // IfcRelAggregates: Arg4 = RelatingObject (parent), Arg5 = RelatedObjects (children).
    readRelations(webifc::schema::IFCRELAGGREGATES, 4, 5);
    // IfcRelContainedInSpatialStructure: Arg4 = RelatedElements (children), Arg5 = RelatingStructure (parent).
    readRelations(webifc::schema::IFCRELCONTAINEDINSPATIALSTRUCTURE, 5, 4);

    // Walk the ancestor chain of every meshed element. All ancestors are
    // containers that transitively contain meshed elements and are kept;
    // elements without any parent are unassigned.
    std::unordered_set<uint32_t> kept;
    std::unordered_set<uint32_t> unassignedSet;
    for (uint32_t id : meshed) {
        std::vector<uint32_t> chain;
        uint32_t cur = id;
        while (true) {
            auto it = parentOf.find(cur);
            if (it == parentOf.end())
                break;
            chain.push_back(it->second);
            cur = it->second;
            if (chain.size() > kMaxChainLength)
                break; // cycle guard
        }
        if (chain.empty()) {
            unassignedSet.insert(id);
        } else {
            for (uint32_t ancestor : chain)
                kept.insert(ancestor);
        }
    }

    // Adjacency among kept containers and meshed leaves.
    std::unordered_map<uint32_t, std::vector<uint32_t>> childrenOf;
    for (const auto& kv : parentOf) {
        uint32_t child = kv.first;
        uint32_t par = kv.second;
        if (kept.count(par) == 0)
            continue;
        if (kept.count(child) == 0 && meshed.count(child) == 0)
            continue;
        childrenOf[par].push_back(child);
    }

    // The hierarchy is built once from the (const) loader — the recursion
    // helper below only reads, so a small lambda set is enough.
    auto typeName = [&schemaManager](uint32_t ifcType) -> std::string {
        if (ifcType == 0)
            return {};
        return schemaManager.IfcTypeCodeToType(ifcType);
    };

    auto makeLeaf = [&](uint32_t id) -> EntityTreeNode {
        EntityTreeNode node;
        node.expressID = id;
        node.ifcType = loader.GetLineType(id);
        auto idIt = model.elementIdentities.find(id);
        if (idIt != model.elementIdentities.end() && !idIt->second.name.empty()) {
            node.name = idIt->second.name;
        } else {
            loader.MoveToArgumentOffset(id, 2);
            node.name = ReadOptionalStringArg(loader);
        }
        if (node.name.empty())
            node.name = typeName(node.ifcType);
        if (node.name.empty())
            node.name = "#" + std::to_string(id);
        return node;
    };

    std::function<EntityTreeNode(uint32_t, uint32_t)> makeNode = [&](uint32_t id, uint32_t depth) -> EntityTreeNode {
        EntityTreeNode node;
        node.expressID = id;
        node.ifcType = loader.GetLineType(id);
        loader.MoveToArgumentOffset(id, 2);
        node.name = ReadOptionalStringArg(loader);
        if (node.name.empty())
            node.name = typeName(node.ifcType);
        if (node.name.empty())
            node.name = "#" + std::to_string(id);

        if (depth < kMaxTreeDepth) {
            auto it = childrenOf.find(id);
            if (it != childrenOf.end()) {
                for (uint32_t kid : it->second) {
                    if (kept.count(kid) != 0) {
                        node.children.push_back(makeNode(kid, depth + 1));
                    } else {
                        node.children.push_back(makeLeaf(kid));
                    }
                }
                SortNodes(node.children);
            }
        }
        return node;
    };

    // Top-level nodes: kept containers without a kept parent.
    std::vector<uint32_t> roots;
    for (uint32_t id : kept) {
        auto it = parentOf.find(id);
        if (it == parentOf.end() || kept.count(it->second) == 0)
            roots.push_back(id);
    }
    for (uint32_t r : roots)
        tree.roots.push_back(makeNode(r, 0));
    SortNodes(tree.roots);

    std::vector<uint32_t> unassigned(unassignedSet.begin(), unassignedSet.end());
    for (uint32_t id : unassigned)
        tree.unassigned.push_back(makeLeaf(id));
    SortNodes(tree.unassigned);
    tree.hasUnassigned = !tree.unassigned.empty();

    model.entityTree = std::move(tree);
}

void ComputeEntityBounds(IFCModel& model) {
    model.entityBounds.clear();
    for (const auto& mesh : model.meshes) {
        if (mesh.expressID == 0 || mesh.vertices.empty())
            continue;
        auto it = model.entityBounds.find(mesh.expressID);
        if (it == model.entityBounds.end()) {
            model.entityBounds.emplace(mesh.expressID, std::make_pair(mesh.bboxMin, mesh.bboxMax));
        } else {
            it->second.first = glm::min(it->second.first, mesh.bboxMin);
            it->second.second = glm::max(it->second.second, mesh.bboxMax);
        }
    }
}

} // namespace wlx_ifc
