#pragma once

#include <windows.h>
#include <GL/gl.h>

#include <cstdint>
#include <cstddef>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <glm/glm.hpp>

namespace wlx_ifc {

// Single mesh within an IFC model.
struct IFCModelMesh {
    std::vector<float> vertices;     // interleaved: x,y,z, nx,ny,nz per vertex
    std::vector<float> texCoords;    // interleaved: u,v per vertex (empty if no texture)
    std::vector<float> vertexColors; // per-vertex RGBA (4 floats per vertex, empty if uniform)
    std::vector<uint32_t> indices;
    std::vector<uint32_t> edgeIndices;    // line-list indices for sharp edges (visMode 1)
    std::vector<uint32_t> allEdgeIndices; // line-list indices for all triangle edges (visMode 3)
    float color[4] = {};
    uint32_t geomExpressID = 0; // source geometry expressID for texture matching
    bool isPolyline = false;    // true for curve/polyline geometry (render as GL_LINE_STRIP)
    GLuint glTexID = 0;         // OpenGL texture name (0 = no texture)
    // Decoded RGBA pixels awaiting GL upload (decoded during loading with COM active)
    std::vector<uint8_t> pendingPixels;
    UINT pendingTexW = 0, pendingTexH = 0;
    // Per-mesh bounding box (computed after loading)
    glm::dvec3 bboxMin{1e30};
    glm::dvec3 bboxMax{-1e30};
    // IFC element metadata for hover popup
    std::string elementType;
    uint32_t expressID = 0;
};

struct IFCProperty {
    std::string name;
    std::string value;
    std::string unit;
    // Nested complex property children (empty for leaf values). When non-empty
    // this node is a container and value/unit are ignored.
    std::vector<IFCProperty> children;
};

struct IFCPropertySet {
    std::string name;
    std::vector<IFCProperty> properties;
};

// IFC identity attributes of an element (IfcRoot-derived): the element Name,
// the compressed GlobalId and the expanded original 128-bit UUID.
struct IFCIdentity {
    std::string name;
    std::string globalId;     // 22-character compressed IFC GUID
    std::string originalGuid; // expanded 128-bit UUID (36 chars incl. hyphens)
};

// Node of the spatial entity tree shown in the tree panel. expressID is the
// IFC expressID of the entity (0 for the synthetic "(Unassigned)" container);
// ifcType is the web-ifc type code (0 for synthetic nodes); name holds the
// display text (entity name, or the IFC type name as fallback).
struct EntityTreeNode {
    uint32_t expressID = 0;
    uint32_t ifcType = 0;
    std::string name;
    std::vector<EntityTreeNode> children;
};

// Spatial entity hierarchy: top-level containers (project/site/building/...)
// that transitively contain meshed elements, plus the elements that have no
// spatial parent at all (shown under a synthetic "(Unassigned)" node).
struct EntityTree {
    std::vector<EntityTreeNode> roots;
    std::vector<EntityTreeNode> unassigned;
    bool hasUnassigned = false;
};

struct IFCModel {
    std::vector<IFCModelMesh> meshes;
    std::unordered_map<uint32_t, std::vector<IFCPropertySet>> elementProperties;
    std::unordered_map<uint32_t, IFCIdentity> elementIdentities;
    std::unordered_map<uint32_t, std::string> unitMap;         // expressID -> display unit
    std::unordered_map<std::string, std::string> projectUnits; // UnitType -> display unit
    EntityTree entityTree;
    // Merged AABB per element expressID (accumulated over all its meshes)
    std::unordered_map<uint32_t, std::pair<glm::dvec3, glm::dvec3>> entityBounds;
    glm::dvec3 bboxMin{1e30};
    glm::dvec3 bboxMax{-1e30};
    glm::dvec3 center{0.0};
    double radius = 1.0;

    void clear() {
        meshes.clear();
        elementProperties.clear();
        elementIdentities.clear();
        unitMap.clear();
        projectUnits.clear();
        entityTree = EntityTree();
        entityBounds.clear();
        bboxMin = glm::dvec3(1e30);
        bboxMax = glm::dvec3(-1e30);
        center = glm::dvec3(0.0);
        radius = 1.0;
    }

    void deleteTextures() {
        for (auto& m : meshes)
            if (m.glTexID) {
                glDeleteTextures(1, &m.glTexID);
                m.glTexID = 0;
            }
    }

    void computeBounds() {
        if (bboxMin.x > bboxMax.x) {
            center = glm::dvec3(0.0);
            radius = 1.0;
            return;
        }
        center = (bboxMin + bboxMax) * 0.5;
        glm::dvec3 ext = bboxMax - bboxMin;
        radius = glm::length(ext) * 0.5;
        if (radius < 1e-6)
            radius = 1.0;
    }

    void computeMeshBounds() {
        for (auto& mesh : meshes) {
            if (mesh.vertices.empty())
                continue;
            double minX = 1e30, minY = 1e30, minZ = 1e30;
            double maxX = -1e30, maxY = -1e30, maxZ = -1e30;
            for (size_t v = 0; v < mesh.vertices.size() / 6; v++) {
                double x = mesh.vertices[v * 6 + 0];
                double y = mesh.vertices[v * 6 + 1];
                double z = mesh.vertices[v * 6 + 2];
                if (x < minX)
                    minX = x;
                if (y < minY)
                    minY = y;
                if (z < minZ)
                    minZ = z;
                if (x > maxX)
                    maxX = x;
                if (y > maxY)
                    maxY = y;
                if (z > maxZ)
                    maxZ = z;
            }
            mesh.bboxMin = glm::dvec3(minX, minY, minZ);
            mesh.bboxMax = glm::dvec3(maxX, maxY, maxZ);
        }
    }
};

// Preview bitmap loading with timeout support.
// The event + model live in a shared_ptr so the detached thread can safely
// outlive the caller without use-after-free.
struct PreviewLoadResult {
    IFCModel model;
    bool success = false;
    HANDLE hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    PreviewLoadResult() = default;
    PreviewLoadResult(const PreviewLoadResult&) = delete;
    PreviewLoadResult& operator=(const PreviewLoadResult&) = delete;
    ~PreviewLoadResult() {
        if (hEvent)
            CloseHandle(hEvent);
    }
};

} // namespace wlx_ifc
