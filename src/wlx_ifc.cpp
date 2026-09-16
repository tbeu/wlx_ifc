/* wlx_ifc — Total Commander Lister plugin for IFC files
 * Renders 3-D IFC building geometry via OpenGL using the web-ifc library.
 */

#include <windows.h>
#include <windowsx.h>
#include <wincodec.h>
#include <psapi.h>
#include <commctrl.h>
#include <GL/gl.h>
#include <GL/glu.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <chrono>
#include <unordered_map>
#include <vector>

#include <glm/glm.hpp>

#include "ifc_log_sink.h"

#include <mz.h>
#include <mz_strm.h>
#include <mz_zip.h>
#include <mz_zip_rw.h>

#include "ifc_shared.h"
#include "parsing/IfcLoader.h"
#include "schema/IfcSchemaManager.h"
#include "schema/ifc-schema.h"
#include "geometry/IfcGeometryProcessor.h"
#include "geometry/representation/geometry.h"
#include "geometry/representation/IfcGeometry.h"

#include <gsl/gsl>

#include "listplug.h"

#include "ifc_model.h"
#include "ifc_property.h"
#include "entity_inspection.h"
#include "entity_tree.h"

using namespace wlx_ifc;

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "psapi.lib")

// Map of filename (lowercase) -> file data, populated from IFCZIP archives
using ZipResourceMap = std::unordered_map<std::string, std::vector<uint8_t>>;

/* ------------------------------------------------------------------ */
/*  globals                                                           */
/* ------------------------------------------------------------------ */

extern HINSTANCE g_hInst;
static const wchar_t* WND_CLASS = L"WlxIfcGLWndClass";
static bool g_classRegistered = false;
static const UINT WM_IFC_LOAD_DONE = WM_APP + 1;
// Tree view requests a zoom-to on the selected entity (Enter key).
static const UINT WM_IFC_ZOOM_SELECTED = WM_APP + 2;
static const UINT_PTR kLogTimerId = 1; // refresh timer for the diagnostics overlay while loading
static std::thread g_previewThread;    // serialises preview loads — see ListGetPreviewBitmapW

/* ------------------------------------------------------------------ */
/*  PNG / image loading via WIC                                       */
/* ------------------------------------------------------------------ */

// Decode image bytes (PNG, JPEG, etc.) into a 32-bit RGBA pixel buffer.
// Returns true on success; outWidth/outHeight are set, outPixels is filled.
static bool DecodeImageToRGBA(const void* data, size_t dataLen, std::vector<uint8_t>& outPixels, UINT& outWidth,
                              UINT& outHeight) {
    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;

    auto cleanup = gsl::finally([&]() {
        if (converter)
            converter->Release();
        if (frame)
            frame->Release();
        if (decoder)
            decoder->Release();
        if (stream)
            stream->Release();
        if (factory)
            factory->Release();
    });

    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(hr))
        return false;

    hr = factory->CreateStream(&stream);
    if (FAILED(hr))
        return false;

    hr = stream->InitializeFromMemory(const_cast<BYTE*>(static_cast<const BYTE*>(data)), static_cast<DWORD>(dataLen));
    if (FAILED(hr))
        return false;

    hr = factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr))
        return false;

    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr))
        return false;

    hr = factory->CreateFormatConverter(&converter);
    if (FAILED(hr))
        return false;

    hr = converter->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0,
                               WICBitmapPaletteTypeCustom);
    if (FAILED(hr))
        return false;

    converter->GetSize(&outWidth, &outHeight);
    outPixels.resize(outWidth * outHeight * 4);
    hr = converter->CopyPixels(nullptr, outWidth * 4, static_cast<UINT>(outPixels.size()), outPixels.data());
    return SUCCEEDED(hr);
}

// Decode a hex-encoded binary string (as found in IFCBLOBTEXTURE raster data)
// into raw bytes.
static std::vector<uint8_t> HexDecode(std::string_view hex) {
    std::vector<uint8_t> bytes;
    bytes.reserve(hex.size() / 2);
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        unsigned int val = 0;
        char buf[3] = {hex[i], hex[i + 1], '\0'};
        if (sscanf_s(buf, "%02x", &val) == 1)
            bytes.push_back(static_cast<uint8_t>(val));
    }
    return bytes;
}

/* ------------------------------------------------------------------ */
/*  Texture info parsed from IFC                                      */
/* ------------------------------------------------------------------ */

struct TexMapInfo {
    uint32_t faceSetID = 0;          // the IFCTRIANGULATEDFACESET expressID
    std::vector<float> uvList;       // flat list of UV coords from IFCTEXTUREVERTEXLIST (u0,v0,u1,v1,...)
    std::vector<uint32_t> uvIndices; // flat list of UV indices per triangle (3 per tri, 1-based)
    std::vector<uint8_t> imageData;  // decoded image bytes (PNG/JPEG raw file data)
    std::wstring imageURL;           // external image path (for IFCIMAGETEXTURE)
    // Pre-decoded RGBA pixels (for IFCPIXELTEXTURE — bypasses WIC)
    std::vector<uint8_t> rgbaPixels;
    uint32_t pixelW = 0, pixelH = 0;
};

// Extract the double-quoted binary hex value from a raw IFC entity line.
// STEP Part 21 binary encoding: "<padding-indicator><hex-chars>"
static std::string ExtractBlobHex(std::string_view content, uint32_t expressID) {
    // Search for #<id>=IFCBLOBTEXTURE(...,"<hex>");
    std::string tag = "#" + std::to_string(expressID) + "=";
    auto pos = content.find(tag);
    if (pos == std::string::npos)
        return {};
    // Find the last double-quote-delimited value in this entity line
    auto lineEnd = content.find(';', pos);
    if (lineEnd == std::string::npos)
        lineEnd = content.size();
    // Find the last '"..."' pair before the semicolon
    auto lastDQ = content.rfind('"', lineEnd);
    if (lastDQ == std::string::npos || lastDQ <= pos)
        return {};
    auto openDQ = content.rfind('"', lastDQ - 1);
    if (openDQ == std::string::npos || openDQ <= pos)
        return {};
    std::string hex(content.substr(openDQ + 1, lastDQ - openDQ - 1));
    // First char is the STEP binary padding indicator — skip it
    if (!hex.empty())
        hex = hex.substr(1);
    return hex;
}

// Extract IFCPIXELTEXTURE pixel data directly from raw IFC content.
// Returns true and fills rgbaPixels/w/h on success.
static bool ExtractPixelTexture(std::string_view content, uint32_t expressID, std::vector<uint8_t>& rgbaPixels,
                                uint32_t& outW, uint32_t& outH) {
    std::string tag = "#" + std::to_string(expressID) + "=";
    auto pos = content.find(tag);
    if (pos == std::string::npos)
        return false;

    auto lineEnd = content.find(';', pos);
    if (lineEnd == std::string::npos)
        lineEnd = content.size();

    // Find "IFCPIXELTEXTURE(" and skip to the arguments
    auto parenPos = content.find('(', pos);
    if (parenPos == std::string::npos || parenPos >= lineEnd)
        return false;

    // Arguments: RepeatS, RepeatT, Mode, TextureTransform, Parameter, Width, Height, ColourComponents, (Pixel...)
    // We need to skip the first 5 args (comma-separated), then read Width, Height, ColourComponents
    size_t cur = parenPos + 1;
    int commaCount = 0;
    int parenDepth = 0;
    // Skip first 5 arguments
    while (cur < lineEnd && commaCount < 5) {
        char c = content[cur];
        if (c == '(') {
            parenDepth++;
        } else if (c == ')') {
            parenDepth--;
        } else if (c == ',' && parenDepth == 0) {
            commaCount++;
        }
        cur++;
    }

    // Parse Width
    uint32_t w = 0;
    uint32_t h = 0;
    uint32_t colComp = 0;
    while (cur < lineEnd && (content[cur] == ' ' || content[cur] == '\r' || content[cur] == '\n'))
        cur++;
    while (cur < lineEnd && content[cur] >= '0' && content[cur] <= '9')
        w = w * 10 + (content[cur++] - '0');
    // Skip comma
    while (cur < lineEnd && content[cur] != ',')
        cur++;
    cur++; // skip ','

    // Parse Height
    while (cur < lineEnd && (content[cur] == ' ' || content[cur] == '\r' || content[cur] == '\n'))
        cur++;
    while (cur < lineEnd && content[cur] >= '0' && content[cur] <= '9')
        h = h * 10 + (content[cur++] - '0');
    while (cur < lineEnd && content[cur] != ',')
        cur++;
    cur++;

    // Parse ColourComponents
    while (cur < lineEnd && (content[cur] == ' ' || content[cur] == '\r' || content[cur] == '\n'))
        cur++;
    while (cur < lineEnd && content[cur] >= '0' && content[cur] <= '9')
        colComp = colComp * 10 + (content[cur++] - '0');

    if (w == 0 || h == 0 || colComp == 0 || colComp > 4)
        return false;

    // Now extract all double-quoted binary values from the pixel list
    rgbaPixels.clear();
    rgbaPixels.reserve(w * h * 4);
    while (cur < lineEnd) {
        auto dq1 = content.find('"', cur);
        if (dq1 == std::string::npos || dq1 >= lineEnd)
            break;
        auto dq2 = content.find('"', dq1 + 1);
        if (dq2 == std::string::npos || dq2 >= lineEnd)
            break;

        // Extract hex between quotes, skip first char (padding indicator)
        std::string pixHex(content.substr(dq1 + 2, dq2 - dq1 - 2)); // +2 skips '"' and padding char
        auto bytes = HexDecode(pixHex);

        uint8_t r = 0;
        uint8_t g = 0;
        uint8_t b = 0;
        uint8_t a = 255;
        if (colComp == 1 && !bytes.empty()) {
            r = g = b = bytes[0];
        } else if (colComp == 2 && bytes.size() >= 2) {
            r = g = b = bytes[0];
            a = bytes[1];
        } else if (colComp == 3 && bytes.size() >= 3) {
            r = bytes[0];
            g = bytes[1];
            b = bytes[2];
        } else if (colComp == 4 && bytes.size() >= 4) {
            r = bytes[0];
            g = bytes[1];
            b = bytes[2];
            a = bytes[3];
        }

        rgbaPixels.push_back(r);
        rgbaPixels.push_back(g);
        rgbaPixels.push_back(b);
        rgbaPixels.push_back(a);

        cur = dq2 + 1;
    }

    outW = w;
    outH = h;
    return rgbaPixels.size() == w * h * 4;
}

// Parse texture data from the IFC file for all IFCINDEXEDTRIANGLETEXTUREMAP entities.
static std::vector<TexMapInfo> ParseTextureMaps(const webifc::parsing::IfcLoader& loader, const std::wstring& ifcDir,
                                                const std::string& fileContent,
                                                const ZipResourceMap* zipResources = nullptr) {
    std::vector<TexMapInfo> result;

    auto texMapIDs = loader.GetExpressIDsWithType(webifc::schema::IFCINDEXEDTRIANGLETEXTUREMAP);
    for (uint32_t tmID : texMapIDs) {
        TexMapInfo info;

        // Arg 0: Maps — set of texture refs, e.g. (#35)
        loader.MoveToArgumentOffset(tmID, 0);
        auto texRefs = loader.GetSetArgument();
        uint32_t textureID = 0;
        if (!texRefs.empty())
            textureID = loader.GetRefArgument(texRefs[0]);

        // Arg 1: MappedTo — ref to IFCTRIANGULATEDFACESET
        loader.MoveToArgumentOffset(tmID, 1);
        info.faceSetID = loader.GetRefArgument();

        // Arg 2: TexCoords — ref to IFCTEXTUREVERTEXLIST
        loader.MoveToArgumentOffset(tmID, 2);
        uint32_t texVertListID = loader.GetRefArgument();

        // Arg 3: TexCoordIndex — list of triples ((1,2,3),(1,3,4),...)
        // Each triple is a SET_BEGIN with 3 INTEGERs
        loader.MoveToArgumentOffset(tmID, 3);
        {
            auto tt = loader.GetTokenType();
            if (tt == webifc::parsing::IfcTokenType::SET_BEGIN) {
                // Read triples until SET_END
                while (true) {
                    tt = loader.GetTokenType();
                    if (tt == webifc::parsing::IfcTokenType::SET_END)
                        break;
                    if (tt == webifc::parsing::IfcTokenType::SET_BEGIN) {
                        // read 3 integers
                        for (int k = 0; k < 3; k++) {
                            loader.GetTokenType(); // consume INTEGER token type
                            loader.StepBack();
                            info.uvIndices.push_back(static_cast<uint32_t>(loader.GetIntArgument()));
                        }
                        loader.GetTokenType(); // consume SET_END of the triple
                    }
                }
            }
        }

        // Parse IFCTEXTUREVERTEXLIST — Arg 0: list of 2D points
        loader.MoveToArgumentOffset(texVertListID, 0);
        {
            auto tt = loader.GetTokenType();
            if (tt == webifc::parsing::IfcTokenType::SET_BEGIN) {
                while (true) {
                    tt = loader.GetTokenType();
                    if (tt == webifc::parsing::IfcTokenType::SET_END)
                        break;
                    if (tt == webifc::parsing::IfcTokenType::SET_BEGIN) {
                        // read 2 REALs
                        for (int k = 0; k < 2; k++) {
                            loader.GetTokenType();
                            loader.StepBack();
                            info.uvList.push_back(static_cast<float>(loader.GetDoubleArgument()));
                        }
                        loader.GetTokenType(); // SET_END
                    }
                }
            }
        }

        // Parse texture image data
        if (textureID != 0 && loader.IsValidExpressID(textureID)) {
            uint32_t texType = loader.GetLineType(textureID);

            if (texType == webifc::schema::IFCIMAGETEXTURE) {
                // Arg 5: URLReference (string)
                loader.MoveToArgumentOffset(textureID, 5);
                std::string url = loader.GetDecodedStringArgument();
                // Build full path relative to IFC file directory
                std::filesystem::path imgPath(url);
                if (imgPath.is_relative())
                    imgPath = std::filesystem::path(ifcDir) / imgPath;
                info.imageURL = imgPath.wstring();

                // Try ZIP resources first, then filesystem
                bool found = false;
                if (zipResources) {
                    // Normalize to forward slashes and lowercase for lookup
                    std::string key = url;
                    std::replace(key.begin(), key.end(), '\\', '/');
                    std::transform(key.begin(), key.end(), key.begin(),
                                   [](unsigned char c) { return static_cast<char>(tolower(c)); });
                    // Also try just the filename part
                    auto slash = key.rfind('/');
                    std::string nameOnly = (slash != std::string::npos) ? key.substr(slash + 1) : key;
                    auto it = zipResources->find(nameOnly);
                    if (it == zipResources->end())
                        it = zipResources->find(key);
                    if (it != zipResources->end()) {
                        info.imageData = it->second;
                        found = true;
                    }
                }
                if (!found) {
                    std::ifstream imgFile(imgPath, std::ios::binary);
                    if (imgFile) {
                        imgFile.seekg(0, std::ios::end);
                        auto imgSize = imgFile.tellg();
                        imgFile.seekg(0, std::ios::beg);
                        if (imgSize > 0) {
                            info.imageData.resize(static_cast<size_t>(imgSize));
                            imgFile.read(reinterpret_cast<char*>(info.imageData.data()), imgSize);
                        }
                    }
                }
            } else if (texType == webifc::schema::IFCBLOBTEXTURE) {
                // web-ifc tokenizer does not handle STEP binary (double-quoted) values,
                // so we extract the hex string directly from the raw file content.
                std::string hexData = ExtractBlobHex(fileContent, textureID);
                info.imageData = HexDecode(hexData);
            } else if (texType == webifc::schema::IFCPIXELTEXTURE) {
                // web-ifc tokenizer does not handle STEP binary (double-quoted) values,
                // so we extract pixel data directly from the raw file content.
                ExtractPixelTexture(fileContent, textureID, info.rgbaPixels, info.pixelW, info.pixelH);
            }
        }

        bool hasTexture = !info.imageData.empty() || !info.rgbaPixels.empty();
        if (hasTexture && !info.uvList.empty() && !info.uvIndices.empty())
            result.push_back(std::move(info));
    }

    return result;
}

/* ------------------------------------------------------------------ */
/*  Geometry collection helpers                                       */
/* ------------------------------------------------------------------ */

// Default colors by IFC element type (used when no explicit style is defined)
struct DefaultColor {
    float r, g, b, a;
};

static DefaultColor GetDefaultColorForType(uint32_t ifcType) {
    // Palette taken verbatim from IfcOpenShell's DEFAULT_STYLES dict in
    // src/ifcopenshell-python/ifcopenshell/geom/occ_utils.py
    // (https://github.com/IfcOpenShell/IfcOpenShell, LGPL-3.0,
    //  © Thomas Krijnen). Used as a fallback when the IFC file defines
    // no IfcSurfaceStyle for a given element.
    using namespace webifc::schema;
    switch (ifcType) {
    case IFCSITE:
        return {0.75f, 0.80f, 0.65f, 1.0f};
    case IFCSLAB:
        return {0.40f, 0.40f, 0.40f, 1.0f};
    case IFCWALL:
    case IFCWALLSTANDARDCASE:
        return {0.90f, 0.90f, 0.90f, 1.0f};
    case IFCWINDOW:
        return {0.75f, 0.80f, 0.75f, 0.3f};
    case IFCDOOR:
        return {0.55f, 0.30f, 0.15f, 1.0f};
    case IFCBEAM:
        return {0.75f, 0.70f, 0.70f, 1.0f};
    case IFCRAILING:
    case IFCMEMBER:
        return {0.65f, 0.60f, 0.60f, 1.0f};
    case IFCPLATE:
        return {0.80f, 0.80f, 0.80f, 1.0f};
    default:
        return {0.70f, 0.70f, 0.70f, 1.0f}; // "DEFAULT"
    }
}

// Cached raw geometry data (untransformed) for instancing.
struct RawGeomData {
    std::vector<double> vertexData; // x,y,z, nx,ny,nz per vertex
    std::vector<uint32_t> indexData;
    bool isPolygon = false;
};

// Convert a single placed geometry from web-ifc into an IFCModelMesh and
// append it to model.meshes, expanding the bounding box.
// geomCache: maps geometryExpressID -> cached raw geometry data.
// When a geometry is reused, we copy from cache instead of fetching from web-ifc
// again (web-ifc mutates geometry on each GetGeometry/Normalize cycle).
static void CollectPlacedGeometry(webifc::geometry::IfcGeometryProcessor& geomProc,
                                  const webifc::geometry::IfcPlacedGeometry& placed, uint32_t ifcType,
                                  uint32_t expressID, const std::string& elementType, IFCModel& model,
                                  std::unordered_map<uint32_t, RawGeomData>& geomCache) {
    // Look up or populate the cache
    auto it = geomCache.find(placed.geometryExpressID);
    if (it == geomCache.end()) {
        webifc::geometry::IfcGeometry* geom = nullptr;
        try {
            geom = &geomProc.GetGeometry(placed.geometryExpressID);
        } catch (...) {
            return;
        }

        if (geom->vertexData.empty())
            return;
        if (!geom->isPolygon && geom->indexData.empty())
            return;

        RawGeomData raw;
        raw.vertexData = std::move(geom->vertexData);
        raw.indexData = std::move(geom->indexData);
        raw.isPolygon = geom->isPolygon;
        it = geomCache.emplace(placed.geometryExpressID, std::move(raw)).first;
    }

    const RawGeomData& raw = it->second; // cppcheck-suppress[derefInvalidIteratorRedundantCheck]
    if (raw.vertexData.empty())
        return;

    IFCModelMesh mesh;
    // Detect if web-ifc returned a "default" color (no meaningful style):
    //  - pure white (1,1,1,1) = no IfcSurfaceStyle at all
    //  - generic grey (~0.8,0.8,0.8,1) = authoring tool's default material
    auto isDefault = [&]() {
        if (placed.color.r >= 0.99 && placed.color.g >= 0.99 && placed.color.b >= 0.99 && placed.color.a >= 0.99)
            return true;
        const double tol = 0.02;
        return std::abs(placed.color.r - 0.8) < tol && std::abs(placed.color.g - 0.8) < tol &&
               std::abs(placed.color.b - 0.8) < tol && placed.color.a >= 0.99;
    };
    if (isDefault()) {
        auto dc = GetDefaultColorForType(ifcType);
        mesh.color[0] = dc.r;
        mesh.color[1] = dc.g;
        mesh.color[2] = dc.b;
        mesh.color[3] = dc.a;
    } else {
        mesh.color[0] = static_cast<float>(placed.color.r);
        mesh.color[1] = static_cast<float>(placed.color.g);
        mesh.color[2] = static_cast<float>(placed.color.b);
        mesh.color[3] = static_cast<float>(placed.color.a);
    }
    mesh.isPolyline = raw.isPolygon;

    const glm::dmat4& xform = placed.transformation;
    const glm::dmat3 normalMat = glm::transpose(glm::inverse(glm::dmat3(xform)));
    size_t vertCount = raw.vertexData.size() / 6;

    mesh.vertices.resize(vertCount * 6);
    for (size_t v = 0; v < vertCount; v++) {
        glm::dvec4 pos(raw.vertexData[v * 6 + 0], raw.vertexData[v * 6 + 1], raw.vertexData[v * 6 + 2], 1.0);
        glm::dvec3 nor(raw.vertexData[v * 6 + 3], raw.vertexData[v * 6 + 4], raw.vertexData[v * 6 + 5]);

        glm::dvec4 tpos = xform * pos;
        glm::dvec3 tnor = glm::normalize(normalMat * nor);

        mesh.vertices[v * 6 + 0] = static_cast<float>(tpos.x);
        mesh.vertices[v * 6 + 1] = static_cast<float>(tpos.y);
        mesh.vertices[v * 6 + 2] = static_cast<float>(tpos.z);
        mesh.vertices[v * 6 + 3] = static_cast<float>(tnor.x);
        mesh.vertices[v * 6 + 4] = static_cast<float>(tnor.y);
        mesh.vertices[v * 6 + 5] = static_cast<float>(tnor.z);

        model.bboxMin = glm::min(model.bboxMin, glm::dvec3(tpos));
        model.bboxMax = glm::max(model.bboxMax, glm::dvec3(tpos));
    }

    mesh.indices = raw.indexData;
    mesh.geomExpressID = placed.geometryExpressID;
    mesh.expressID = expressID;
    mesh.elementType = elementType;
    model.meshes.push_back(std::move(mesh));
}

// Try GetFlatMesh on expressID and collect all resulting meshes into model.
static void CollectFlatMesh(webifc::geometry::IfcGeometryProcessor& geomProc, uint32_t expressID, uint32_t ifcType,
                            const std::string& elementType, IFCModel& model,
                            std::unordered_map<uint32_t, RawGeomData>& geomCache) {
    webifc::geometry::IfcFlatMesh flatMesh;
    try {
        flatMesh = geomProc.GetFlatMesh(expressID);
    } catch (...) {
        return;
    }

    for (const auto& placed : flatMesh.geometries)
        CollectPlacedGeometry(geomProc, placed, ifcType, expressID, elementType, model, geomCache);
}

// Assign texture map UV data and pending pixel data to matching meshes.
static void ApplyTextureMaps(const std::vector<TexMapInfo>& texMaps, IFCModel& model) {
    for (const auto& tm : texMaps) {
        for (auto& mesh : model.meshes) {
            if (mesh.geomExpressID != tm.faceSetID)
                continue;

            size_t triCount = mesh.indices.size() / 3;
            size_t uvTriCount = tm.uvIndices.size() / 3;
            size_t vertCount = mesh.vertices.size() / 6;

            if (uvTriCount != triCount)
                continue;

            mesh.texCoords.resize(vertCount * 2, 0.0f);
            size_t uvListSize = tm.uvList.size() / 2;

            for (size_t tri = 0; tri < triCount; tri++) {
                for (int k = 0; k < 3; k++) {
                    uint32_t vertIdx = mesh.indices[tri * 3 + k];
                    uint32_t uvIdx = tm.uvIndices[tri * 3 + k] - 1;

                    if (uvIdx < uvListSize && vertIdx < vertCount) {
                        mesh.texCoords[vertIdx * 2 + 0] = tm.uvList[uvIdx * 2 + 0];
                        mesh.texCoords[vertIdx * 2 + 1] = tm.uvList[uvIdx * 2 + 1];
                    }
                }
            }

            if (!tm.rgbaPixels.empty() && tm.pixelW > 0 && tm.pixelH > 0) {
                mesh.pendingPixels = tm.rgbaPixels;
                mesh.pendingTexW = tm.pixelW;
                mesh.pendingTexH = tm.pixelH;
            } else if (!tm.imageData.empty()) {
                UINT tw = 0;
                UINT th = 0;
                std::vector<uint8_t> pixels;
                if (DecodeImageToRGBA(tm.imageData.data(), tm.imageData.size(), pixels, tw, th)) {
                    mesh.pendingPixels = std::move(pixels);
                    mesh.pendingTexW = tw;
                    mesh.pendingTexH = th;
                }
            }
        }
    }
}

// Parse IFCINDEXEDCOLOURMAP entities and assign per-vertex colours to meshes.
static void ApplyColourMaps(const webifc::parsing::IfcLoader& loader, IFCModel& model) {
    auto colourMapIDs = loader.GetExpressIDsWithType(webifc::schema::IFCINDEXEDCOLOURMAP);
    for (auto cmID : colourMapIDs) {
        loader.MoveToArgumentOffset(cmID, 0);
        uint32_t faceSetID = loader.GetRefArgument();

        loader.MoveToArgumentOffset(cmID, 1);
        float opacity = 1.0f;
        if (loader.GetTokenType() == webifc::parsing::IfcTokenType::REAL) {
            loader.StepBack();
            opacity = static_cast<float>(loader.GetDoubleArgument());
        }

        loader.MoveToArgumentOffset(cmID, 2);
        uint32_t colourListID = loader.GetRefArgument();

        loader.MoveToArgumentOffset(cmID, 3);
        std::vector<uint32_t> colourIndex;
        {
            auto tt = loader.GetTokenType();
            if (tt == webifc::parsing::IfcTokenType::SET_BEGIN) {
                while (true) {
                    tt = loader.GetTokenType();
                    if (tt == webifc::parsing::IfcTokenType::SET_END)
                        break;
                    loader.StepBack();
                    colourIndex.push_back(static_cast<uint32_t>(loader.GetIntArgument()));
                }
            }
        }

        std::vector<float> rgbList;
        loader.MoveToArgumentOffset(colourListID, 0);
        {
            auto tt = loader.GetTokenType();
            if (tt == webifc::parsing::IfcTokenType::SET_BEGIN) {
                while (true) {
                    tt = loader.GetTokenType();
                    if (tt == webifc::parsing::IfcTokenType::SET_END)
                        break;
                    if (tt == webifc::parsing::IfcTokenType::SET_BEGIN) {
                        for (int k = 0; k < 3; k++) {
                            loader.GetTokenType();
                            loader.StepBack();
                            rgbList.push_back(static_cast<float>(loader.GetDoubleArgument()));
                        }
                        loader.GetTokenType();
                    }
                }
            }
        }

        if (colourIndex.empty() || rgbList.empty())
            continue;

        size_t numColours = rgbList.size() / 3;

        for (auto& mesh : model.meshes) {
            if (mesh.geomExpressID != faceSetID)
                continue;

            size_t triCount = mesh.indices.size() / 3;
            size_t vertCount = mesh.vertices.size() / 6;
            if (colourIndex.size() != triCount)
                continue;

            mesh.vertexColors.resize(vertCount * 4);
            for (size_t tri = 0; tri < triCount; tri++) {
                uint32_t cIdx = colourIndex[tri] - 1;
                if (cIdx >= numColours)
                    cIdx = 0;
                float r = rgbList[cIdx * 3 + 0];
                float g = rgbList[cIdx * 3 + 1];
                float b = rgbList[cIdx * 3 + 2];

                for (int k = 0; k < 3; k++) {
                    uint32_t vi = mesh.indices[tri * 3 + k];
                    if (vi < vertCount) {
                        mesh.vertexColors[vi * 4 + 0] = r;
                        mesh.vertexColors[vi * 4 + 1] = g;
                        mesh.vertexColors[vi * 4 + 2] = b;
                        mesh.vertexColors[vi * 4 + 3] = opacity;
                    }
                }
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/*  IFC loading                                                       */
/* ------------------------------------------------------------------ */

// Extract an IFCZIP archive: returns the .ifc content as a string and
// populates zipResources with all other files (textures etc.).
static bool ExtractIfcZip(const wchar_t* zipPath, std::string& ifcContent, ZipResourceMap& zipResources) {
    // minizip-ng expects UTF-8 path
    int utf8Len = WideCharToMultiByte(CP_UTF8, 0, zipPath, -1, nullptr, 0, nullptr, nullptr);
    if (utf8Len <= 0)
        return false;
    std::string utf8Path(utf8Len - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, zipPath, -1, utf8Path.data(), utf8Len, nullptr, nullptr);

    void* reader = mz_zip_reader_create();
    if (!reader)
        return false;

    auto deleteReader = gsl::finally([&]() { mz_zip_reader_delete(&reader); });

    bool ok = false;
    if (mz_zip_reader_open_file(reader, utf8Path.c_str()) == MZ_OK) {
        int32_t err = mz_zip_reader_goto_first_entry(reader);
        while (err == MZ_OK) {
            mz_zip_file* fileInfo = nullptr;
            if (mz_zip_reader_entry_get_info(reader, &fileInfo) == MZ_OK && fileInfo->filename &&
                mz_zip_reader_entry_is_dir(reader) != MZ_OK) {
                int32_t bufLen = mz_zip_reader_entry_save_buffer_length(reader);
                if (bufLen > 0) {
                    std::vector<uint8_t> buf(static_cast<size_t>(bufLen));
                    if (mz_zip_reader_entry_save_buffer(reader, buf.data(), bufLen) == MZ_OK) {
                        std::string name(fileInfo->filename);
                        // Check if this is the .ifc file
                        std::string entryExt;
                        auto dot = name.rfind('.');
                        if (dot != std::string::npos)
                            entryExt = name.substr(dot + 1);
                        std::transform(entryExt.begin(), entryExt.end(), entryExt.begin(),
                                       [](unsigned char c) { return static_cast<char>(tolower(c)); });

                        if (entryExt == "ifc" && ifcContent.empty()) {
                            ifcContent.assign(reinterpret_cast<char*>(buf.data()), buf.size());
                            ok = true;
                        } else {
                            // Store as resource — use lowercase filename as key
                            std::string key = name;
                            auto slash = key.rfind('/');
                            if (slash != std::string::npos)
                                key = key.substr(slash + 1);
                            auto bslash = key.rfind('\\');
                            if (bslash != std::string::npos)
                                key = key.substr(bslash + 1);
                            std::transform(key.begin(), key.end(), key.begin(),
                                           [](unsigned char c) { return static_cast<char>(tolower(c)); });
                            zipResources[std::move(key)] = std::move(buf);
                        }
                    }
                }
            }
            err = mz_zip_reader_goto_next_entry(reader);
        }
        mz_zip_reader_close(reader);
    }
    return ok;
}

// Forward declarations
static void ComputeSharpEdges(IFCModel& model);

static bool ReadIfcFile(const wchar_t* filePath, std::string& content, ZipResourceMap& zipResources) {
    std::filesystem::path fpath(filePath);
    std::string ext = fpath.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });

    if (ext == ".ifczip")
        return ExtractIfcZip(filePath, content, zipResources);

    // Read entire file into a string buffer
    std::ifstream file(filePath, std::ios::binary);
    if (!file)
        return false;

    file.seekg(0, std::ios::end);
    auto size = file.tellg();
    if (size <= 0)
        return false;
    file.seekg(0, std::ios::beg);

    content.resize(static_cast<size_t>(size));
    if (!file.read(content.data(), size))
        return false;

    return true;
}

static bool SeedCoordinationMatrix(webifc::parsing::IfcLoader& loader, const webifc::schema::IfcSchemaManager& schemaManager,
                                   const std::vector<ifc_shared::TypeElementBatch>& typeBatches, IFCModel& model,
                                   glm::dmat4& coordinationMatrix, uint32_t& seededExpressID) {
    auto coordProc = ifc_shared::CreateProcessor(loader, schemaManager, /*coordinateToOrigin=*/true);
    std::unordered_map<uint32_t, RawGeomData> seedCache;

    for (const auto& tb : typeBatches) {
        std::string typeName(schemaManager.IfcTypeCodeToType(tb.type));
        for (auto id : tb.ids) {
            webifc::geometry::IfcFlatMesh flatMesh;
            try {
                flatMesh = coordProc.GetFlatMesh(id);
            } catch (...) {
                continue;
            }

            if (flatMesh.geometries.empty())
                continue;

            coordinationMatrix = coordProc.GetCoordinationMatrix();
            seededExpressID = id;

            // Keep this geometry so we don't process it again in workers.
            CollectFlatMesh(coordProc, id, tb.type, typeName, model, seedCache);
            return true;
        }
    }
    return false;
}

static bool LoadIfcGeometry(const wchar_t* filePath, IFCModel& model, HWND listWin = nullptr) {
    // Capture engine log diagnostics (warn + error) so the 'D' key can show them.
    SetupLogCapture();

    model.deleteTextures();
    model.clear();

    std::string content;
    ZipResourceMap zipResources;

    if (!ReadIfcFile(filePath, content, zipResources))
        return false;

    // Set up web-ifc loader (single-threaded: parsing + extraction)
    webifc::schema::IfcSchemaManager schemaManager;
    webifc::parsing::IfcLoader mainLoader(ifc_shared::TAPE_SIZE, ifc_shared::MEMORY_LIMIT, ifc_shared::LINEWRITER_BUF,
                                          schemaManager);

    if (!mainLoader.LoadFile([&](char* dest, size_t sourceOffset, size_t destSize) -> uint32_t {
            if (sourceOffset >= content.size())
                return 0;
            uint32_t length = static_cast<uint32_t>((std::min)(content.size() - sourceOffset, destSize));
            memcpy(dest, &content[sourceOffset], length);
            return length;
        })) {
        return false;
    }

    // ---- Collect element IDs from all types (single-threaded) ----
    size_t totalElements = 0;
    auto typeBatches = ifc_shared::CollectTypeBatches(schemaManager, mainLoader, totalElements);

    // ---- Establish shared coordination matrix once (no redundant work) ----
    glm::dmat4 coordinationMatrix(1.0);
    uint32_t seededExpressID = 0;
    bool hasCoordinationMatrix =
        SeedCoordinationMatrix(mainLoader, schemaManager, typeBatches, model, coordinationMatrix, seededExpressID);

    // ---- Parallel geometry processing ----
    unsigned int numWorkers = std::max(1u, std::thread::hardware_concurrency());
    numWorkers = std::min(numWorkers, ifc_shared::MAX_WORKERS);

    // Partition elements round-robin across workers
    struct PerWorker {
        std::vector<std::pair<uint32_t, uint32_t>> work; // (type, expressID)
        IFCModel localModel;
        std::unordered_map<uint32_t, RawGeomData> geomCache;
    };
    std::vector<PerWorker> perWorker(numWorkers);

    auto partitioned = ifc_shared::PartitionWork(typeBatches, numWorkers);
    for (unsigned int w = 0; w < numWorkers; w++) {
        for (const auto& item : partitioned[w]) {
            if (hasCoordinationMatrix && item.second == seededExpressID)
                continue;
            perWorker[w].work.push_back(item);
        }
    }

    // Pre-compute type name map to avoid per-element string allocations in the worker hot loop
    std::unordered_map<uint32_t, std::string> typeNames;
    for (const auto& tb : typeBatches)
        typeNames.emplace(tb.type, schemaManager.IfcTypeCodeToType(tb.type));

    std::atomic<size_t> processedCount{0};
    std::atomic<int> lastReportedPct{-1};
    const bool reportProgress = (listWin != nullptr && totalElements > 0);
    std::vector<std::exception_ptr> workerExceptions(numWorkers);

    // Build worker functions
    std::vector<std::function<void()>> workerFns(numWorkers);
    for (unsigned int w = 0; w < numWorkers; w++) {
        workerFns[w] = [&, w]() {
            try {
                // Clone the main loader — shares parsed data (no redundant
                // parsing, no duplicate tape) while giving each worker its
                // own cursor for thread-safe concurrent reads.
                std::unique_ptr<webifc::parsing::IfcLoader> wLoader(mainLoader.Clone());

                auto wProc = ifc_shared::CreateProcessor(*wLoader, schemaManager, /*coordinateToOrigin=*/false);
                if (hasCoordinationMatrix)
                    wProc.SetCoordinationMatrix(coordinationMatrix);

                for (auto& [type, expressID] : perWorker[w].work) {
                    const std::string& typeName = typeNames[type];
                    CollectFlatMesh(wProc, expressID, type, typeName, perWorker[w].localModel, perWorker[w].geomCache);

                    size_t done = ++processedCount;
                    if (reportProgress && totalElements > 0) {
                        int pct = static_cast<int>(done * 100 / totalElements);
                        int expected = lastReportedPct.load();
                        if (pct / 5 != expected / 5 && lastReportedPct.compare_exchange_strong(expected, pct)) {
                            PostMessageW(GetParent(listWin), WM_COMMAND, MAKELONG(pct, itm_percent), (LPARAM)listWin);
                        }
                    }
                }
            } catch (const std::bad_alloc&) {
                // Worker out of memory — keep whatever was collected
            } catch (...) {
                workerExceptions[w] = std::current_exception();
            }
        };
    }

    ifc_shared::LaunchAndWaitWorkers(std::move(workerFns), workerExceptions);

    // ---- Merge per-worker models ----
    for (auto& pw : perWorker) {
        for (auto& mesh : pw.localModel.meshes)
            model.meshes.push_back(std::move(mesh));
        model.bboxMin = glm::min(model.bboxMin, pw.localModel.bboxMin);
        model.bboxMax = glm::max(model.bboxMax, pw.localModel.bboxMax);
    }

    // Signal 100 % progress
    if (reportProgress && totalElements > 0) {
        PostMessageW(GetParent(listWin), WM_COMMAND, MAKELONG(100, itm_percent), (LPARAM)listWin);
    }

    // Fallback: if no geometry was found via element instances, try type products
    // (e.g. IFCBOILERTYPE with IFCREPRESENTATIONMAP but no placed instance).
    // Use the main loader (single-threaded).
    if (model.meshes.empty()) {
        try {
            // Create a temporary processor from the main loader
            auto fallbackProc = ifc_shared::CreateProcessor(mainLoader, schemaManager, /*coordinateToOrigin=*/true);
            std::unordered_map<uint32_t, RawGeomData> fallbackCache;

            auto repMapIDs = mainLoader.GetExpressIDsWithType(webifc::schema::IFCREPRESENTATIONMAP);
            std::string fallbackType(schemaManager.IfcTypeCodeToType(webifc::schema::IFCREPRESENTATIONMAP));
            for (auto repMapID : repMapIDs) {
                CollectFlatMesh(fallbackProc, repMapID, webifc::schema::IFCREPRESENTATIONMAP, fallbackType, model,
                                fallbackCache);
            }
        } catch (const std::bad_alloc&) {
        }
    }

    // --- Parse texture maps and assign UV data to meshes ---
    std::wstring ifcDir;
    {
        std::filesystem::path p(filePath);
        ifcDir = p.parent_path().wstring();
    }

    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(hr)) {
        const ZipResourceMap* pZipRes = zipResources.empty() ? nullptr : &zipResources;
        auto texMaps = ParseTextureMaps(mainLoader, ifcDir, content, pZipRes);
        ApplyTextureMaps(texMaps, model);

        // --- Parse indexed colour maps (per-face colours) ---
        ApplyColourMaps(mainLoader, model);

        // --- Parse IFC property sets for hover popup ---
        try {
            LoadIfcUnits(mainLoader, model);
            LoadIfcProperties(mainLoader, model);
            LoadIfcIdentities(mainLoader, model);
            BuildEntityTree(mainLoader, schemaManager, model);
        } catch (const std::bad_alloc&) {
        } catch (...) {
        }

        CoUninitialize();
    }

    // Release the (potentially large) file content buffer
    content.clear();
    content.shrink_to_fit();

    model.computeBounds();
    model.computeMeshBounds();
    ComputeEntityBounds(model);

    // Detect sharp edges across all meshes (cross-mesh aware).
    ComputeSharpEdges(model);

    return !model.meshes.empty();
}

/* ------------------------------------------------------------------ */
/*  Per-window state                                                  */
/* ------------------------------------------------------------------ */

struct PluginState {
    // OpenGL context
    HGLRC hGLRC = nullptr;
    HDC hDC = nullptr;

    // Statistics (status bar)
    double loadTimeMs = 0.0;
    uint64_t peakMemory = 0;

    // Hover/entity inspection
    size_t hoveredMeshIndex = SIZE_MAX;

    // Entity tree panel (toggle with 'T')
    HWND hwndTree = nullptr;
    WNDPROC treeOldProc = nullptr;
    double dpiScale = 1.0;          // LOGPIXELSX / 96

    // Background loading
    std::thread loadThread;

    IFCModel model;

    // Camera
    float rotX = 30.0f, rotY = -45.0f;
    float zoom = 1.0f;
    float panX = 0.0f, panY = 0.0f;
    int width = 1, height = 1;

    // Drag state
    int dragButton = 0; // 1=left, 2=middle, 3=right
    float dragRotX = 0, dragRotY = 0;
    float dragPanX = 0, dragPanY = 0;

    // Load state: 0 = running, 1 = cancel requested (destroyer owns cleanup),
    //             2 = thread done (thread posted message, UI owns cleanup)
    std::atomic<int> loadState{0};
    std::atomic<uint32_t> loadGen{0}; // generation counter to discard stale messages

    uint32_t elementCount = 0;
    uint32_t vertexCount = 0;
    uint32_t triangleCount = 0;
    DWORD copyFlashTick = 0; // GetTickCount() when properties were copied (popup hint flash)

    int treeWidth = 300;            // current panel width (client pixels)
    int treeGrab = 6;               // splitter grab strip width (DPI-scaled)
    int dragTreeWidth = 0;          // treeWidth at splitter drag start
    uint32_t selectedExpressID = 0; // persistent tree selection (expressID)

    POINT dragStart{};
    POINT cursorPos{};

    // Appearance
    bool darkMode = true;
    // Visual mode cycled by key G: 0=faces only, 1=faces+sharp edges, 2=wireframe, 3=faces+all edges.
    uint8_t visMode = 0;
    bool ortho = false;

    bool dragging = false;
    bool dragMoved = false;           // drag moved beyond a click (pan/rotate intent)
    size_t clickHoveredMeshIndex = SIZE_MAX; // entity hovered at mouse-down (for middle-click copy)
    bool loading = false;             // true while background thread is running
    bool loadFailed = false;          // true if loading finished with no geometry
    bool showStatusBar = false;       // toggled by key S
    bool showPopup = false;           // show property popup on hover (toggle with 'B')
    bool showLog = false;             // show diagnostics log overlay (toggle with 'D')
    bool showTree = false;
    bool splitting = false;           // splitter drag in progress
    bool populatingTree = false;      // guard against TVN_SELCHANGED during populate

    // Width of the OpenGL client area (full width minus the tree panel).
    [[nodiscard]] int glWidth() const {
        int w = width - (showTree ? treeWidth : 0);
        return w > 0 ? w : 1;
    }
};

/* ------------------------------------------------------------------ */
/*  Statistics helpers                                                */
/* ------------------------------------------------------------------ */

static void ComputeModelStatistics(PluginState* s) {
    uint32_t vertexCount = 0;
    uint32_t triangleCount = 0;
    uint32_t elementCount = 0;

    for (const auto& mesh : s->model.meshes) {
        if (mesh.isPolyline) {
            elementCount++;
        } else if (!mesh.indices.empty()) {
            elementCount++;
            vertexCount += static_cast<uint32_t>(mesh.vertices.size() / 6); // 6 floats per vertex (x,y,z, nx,ny,nz)
            triangleCount += static_cast<uint32_t>(mesh.indices.size() / 3);
        }
    }

    s->vertexCount = vertexCount;
    s->triangleCount = triangleCount;
    s->elementCount = elementCount;
}

struct QuantPos {
    int64_t x, y, z;
    bool operator==(const QuantPos& o) const noexcept {
        return x == o.x && y == o.y && z == o.z;
    }
};

struct QuantPosHash {
    size_t operator()(const QuantPos& p) const noexcept {
        auto h = static_cast<size_t>(p.x);
        h ^= static_cast<size_t>(p.y) + 0x9e3779b9 + (h << 6) + (h >> 2);
        h ^= static_cast<size_t>(p.z) + 0x9e3779b9 + (h << 6) + (h >> 2);
        return h;
    }
};

struct EdgeInfo {
    glm::dvec3 normal{0, 0, 0};
    uint32_t count = 0;
    bool sharp = false;
    uint32_t origA = 0;
    uint32_t origB = 0;
};

static std::vector<uint32_t> WeldVertices(const std::vector<float>& vertices, size_t vertCount,
                                          const glm::dvec3& bboxMin, const glm::dvec3& bboxMax) {
    glm::dvec3 ext = bboxMax - bboxMin;
    double meshSize = glm::length(ext);
    if (meshSize <= 0.0)
        meshSize = 1.0;
    double weldTol = meshSize * 1e-6;
    weldTol = std::max(weldTol, 1e-12);

    auto quantize = [&](double v) -> int64_t { return static_cast<int64_t>(std::llround(v / weldTol)); };

    std::vector<uint32_t> weldRemap(vertCount);
    std::unordered_map<QuantPos, uint32_t, QuantPosHash> weldMap;
    weldMap.reserve(vertCount);

    for (size_t v = 0; v < vertCount; ++v) {
        QuantPos qp{quantize(vertices[v * 6]), quantize(vertices[v * 6 + 1]), quantize(vertices[v * 6 + 2])};
        auto it = weldMap.find(qp);
        if (it == weldMap.end()) {
            auto idx = static_cast<uint32_t>(weldMap.size());
            weldMap.emplace(qp, idx);
            weldRemap[v] = idx;
        } else {
            weldRemap[v] = it->second;
        }
    }
    return weldRemap;
}

static void ClassifyEdges(const std::vector<float>& vertices, const std::vector<uint32_t>& indices,
                          const std::vector<uint32_t>& weldRemap, double kSharpCos, IFCModelMesh& mesh) {
    size_t vertCount = vertices.size() / 6;
    size_t triCount = indices.size() / 3;

    std::unordered_map<uint64_t, EdgeInfo> edgeMap;
    edgeMap.reserve(triCount * 2);

    for (size_t t = 0; t < triCount; ++t) {
        uint32_t i0 = indices[t * 3];
        uint32_t i1 = indices[t * 3 + 1];
        uint32_t i2 = indices[t * 3 + 2];
        if (i0 >= vertCount || i1 >= vertCount || i2 >= vertCount)
            continue;

        uint32_t w0 = weldRemap[i0];
        uint32_t w1 = weldRemap[i1];
        uint32_t w2 = weldRemap[i2];
        if (w0 == w1 || w1 == w2 || w2 == w0)
            continue;

        glm::dvec3 p0(vertices[i0 * 6], vertices[i0 * 6 + 1], vertices[i0 * 6 + 2]);
        glm::dvec3 p1(vertices[i1 * 6], vertices[i1 * 6 + 1], vertices[i1 * 6 + 2]);
        glm::dvec3 p2(vertices[i2 * 6], vertices[i2 * 6 + 1], vertices[i2 * 6 + 2]);
        glm::dvec3 fn = glm::cross(p1 - p0, p2 - p0);

        auto addEdge = [&](uint32_t origA, uint32_t origB, uint32_t weldA, uint32_t weldB) {
            uint64_t key =
                (static_cast<uint64_t>(std::min(weldA, weldB)) << 32) | static_cast<uint64_t>(std::max(weldA, weldB));
            auto& e = edgeMap[key];
            if (e.count == 0) {
                e.normal = fn;
                e.origA = origA;
                e.origB = origB;
            } else {
                double lenSq1 = glm::dot(e.normal, e.normal);
                double lenSq2 = glm::dot(fn, fn);
                if (lenSq1 > 1e-20 && lenSq2 > 1e-20) {
                    double d = glm::dot(glm::normalize(e.normal), glm::normalize(fn));
                    if (d < kSharpCos)
                        e.sharp = true;
                }
            }
            e.count++;
        };
        addEdge(i0, i1, w0, w1);
        addEdge(i1, i2, w1, w2);
        addEdge(i2, i0, w2, w0);
    }

    mesh.edgeIndices.clear();
    mesh.allEdgeIndices.clear();
    mesh.edgeIndices.reserve(edgeMap.size() * 2);
    mesh.allEdgeIndices.reserve(edgeMap.size() * 2);

    for (const auto& kv : edgeMap) {
        const auto& e = kv.second;
        uint32_t a = e.origA;
        uint32_t b = e.origB;

        // All deduplicated edges go to allEdgeIndices (visMode 3).
        mesh.allEdgeIndices.push_back(a);
        mesh.allEdgeIndices.push_back(b);

        // Sharp edges: boundary (count==1) OR interior diverging (count>=2 && sharp).
        if (e.count == 1 || e.sharp) {
            mesh.edgeIndices.push_back(a);
            mesh.edgeIndices.push_back(b);
        }
    }
}

static void ComputeSharpEdges(IFCModel& model) {
    constexpr double kSharpAngleDeg = 60.0;
    const double kSharpCos = std::cos(glm::radians(kSharpAngleDeg));

    for (auto& mesh : model.meshes) {
        if (mesh.isPolyline || mesh.vertices.empty() || mesh.indices.empty())
            continue;

        auto weldRemap = WeldVertices(mesh.vertices, mesh.vertices.size() / 6, mesh.bboxMin, mesh.bboxMax);
        ClassifyEdges(mesh.vertices, mesh.indices, weldRemap, kSharpCos, mesh);
    }
}

static uint64_t QueryWorkingSetBytes() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
        return static_cast<uint64_t>(pmc.WorkingSetSize);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/*  OpenGL helpers                                                    */
/* ------------------------------------------------------------------ */

static void UploadTextures(IFCModel& model) {
    for (auto& mesh : model.meshes) {
        if (!mesh.pendingPixels.empty() && mesh.glTexID == 0) {
            GLuint tex = 0;
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, static_cast<GLsizei>(mesh.pendingTexW),
                         static_cast<GLsizei>(mesh.pendingTexH), 0, GL_RGBA, GL_UNSIGNED_BYTE, mesh.pendingPixels.data());
            mesh.glTexID = tex;
            mesh.pendingPixels.clear();
            mesh.pendingPixels.shrink_to_fit();
        }
    }
}

static void DrawMeshesBasic(const IFCModel& model) {
    for (const auto& mesh : model.meshes) {
        if (mesh.vertices.empty())
            continue;

        if (mesh.isPolyline) {
            glDisable(GL_LIGHTING);
            glColor4fv(mesh.color);
            glEnableClientState(GL_VERTEX_ARRAY);
            glVertexPointer(3, GL_FLOAT, 6 * sizeof(float), mesh.vertices.data());
            glDrawArrays(GL_LINE_STRIP, 0, static_cast<GLsizei>(mesh.vertices.size() / 6));
            glDisableClientState(GL_VERTEX_ARRAY);
            glEnable(GL_LIGHTING);
            continue;
        }

        if (mesh.indices.empty())
            continue;

        bool hasTexture = (mesh.glTexID != 0 && !mesh.texCoords.empty());

        if (hasTexture) {
            glEnable(GL_TEXTURE_2D);
            glBindTexture(GL_TEXTURE_2D, mesh.glTexID);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        }

        bool hasVertColors = !mesh.vertexColors.empty();

        if (hasVertColors) {
            glEnableClientState(GL_COLOR_ARRAY);
        } else {
            glColor4fv(mesh.color);
        }

        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_NORMAL_ARRAY);
        glVertexPointer(3, GL_FLOAT, 6 * sizeof(float), mesh.vertices.data());
        glNormalPointer(GL_FLOAT, 6 * sizeof(float), mesh.vertices.data() + 3);

        if (hasVertColors)
            glColorPointer(4, GL_FLOAT, 0, mesh.vertexColors.data());

        if (hasTexture) {
            glEnableClientState(GL_TEXTURE_COORD_ARRAY);
            glTexCoordPointer(2, GL_FLOAT, 0, mesh.texCoords.data());
        }

        glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(mesh.indices.size()), GL_UNSIGNED_INT, mesh.indices.data());

        if (hasTexture)
            glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        if (hasVertColors)
            glDisableClientState(GL_COLOR_ARRAY);
        glDisableClientState(GL_NORMAL_ARRAY);
        glDisableClientState(GL_VERTEX_ARRAY);

        if (hasTexture) {
            glBindTexture(GL_TEXTURE_2D, 0);
            glDisable(GL_TEXTURE_2D);
        }
    }
}

static void SetupProjection(PluginState* s) {
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();

    double aspect = (s->height > 0) ? static_cast<double>(s->glWidth()) / s->height : 1.0;
    double dist = s->model.radius * 3.0 / s->zoom;
    double nearP = dist * 0.01;
    double farP = dist * 100.0;

    if (s->ortho) {
        double halfH = dist * tan(glm::radians(22.5));
        double halfW = halfH * aspect;
        glOrtho(-halfW, halfW, -halfH, halfH, nearP, farP);
    } else {
        gluPerspective(45.0, aspect, nearP, farP);
    }

    glMatrixMode(GL_MODELVIEW);
}

static void RenderStatusBar(HWND hwnd, PluginState* s) {
    const int sbHeight = 23;
    int sbTop = s->height - sbHeight;
    sbTop = std::max(sbTop, 0);
    const int glW = s->glWidth();

    // Get DC for this window and render text overlay
    HDC hdc = GetDC(hwnd);
    if (!hdc)
        return;

    auto releaseDC = gsl::finally([&]() { ReleaseDC(hwnd, hdc); });

    // Background
    HBRUSH sbBg = CreateSolidBrush(s->darkMode ? RGB(45, 45, 45) : RGB(240, 240, 240));
    RECT sbRect = {0, sbTop, glW, s->height};
    FillRect(hdc, &sbRect, sbBg);
    DeleteObject(sbBg);

    // Top border line
    HPEN sbPen = CreatePen(PS_SOLID, 1, s->darkMode ? RGB(80, 80, 80) : RGB(180, 180, 180));
    HPEN oldPen = (HPEN)SelectObject(hdc, sbPen);
    MoveToEx(hdc, 0, sbTop, nullptr);
    LineTo(hdc, glW, sbTop);
    SelectObject(hdc, oldPen);
    DeleteObject(sbPen);

    // Font
    auto hFont = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    auto oldFont = (HFONT)SelectObject(hdc, hFont);
    auto restoreFont = gsl::finally([&]() { SelectObject(hdc, oldFont); });
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, s->darkMode ? RGB(200, 200, 200) : RGB(60, 60, 60));

    wchar_t buf[256];

    const wchar_t* modeStr = L"Faces";
    switch (s->visMode) {
    case 1:
        modeStr = L"Faces+Sharp";
        break;
    case 2:
        modeStr = L"Wireframe";
        break;
    case 3:
        modeStr = L"Faces+All";
        break;
    default:
        break;
    }

    // Left side: View mode, Elements, Vertices, Triangles
    RECT leftRect = {8, sbTop, glW / 2, s->height};
    swprintf_s(buf, L"%s  |  Elements: %u  |  Vertices: %u  |  Triangles: %u", modeStr, s->elementCount, s->vertexCount,
               s->triangleCount);
    DrawTextW(hdc, buf, -1, &leftRect, DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    // Right side: Peak Memory, Load Time
    RECT rightRect = {glW / 2, sbTop, glW - 8, s->height};
    double memMB = static_cast<double>(s->peakMemory) / (1024.0 * 1024.0);
    swprintf_s(buf, L"Peak Memory: %.1f MB  |  Load Time: %.1f ms", memMB, s->loadTimeMs);
    DrawTextW(hdc, buf, -1, &rightRect, DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_RIGHT);
}

// Render the splitter seam between the GL area and the tree panel so the
// resize grab zone is visible.
static void RenderTreeSeparator(HWND hwnd, PluginState* s) {
    int x = s->glWidth() - 1;
    if (x < 0)
        return;

    HDC hdc = GetDC(hwnd);
    if (!hdc)
        return;

    auto releaseDC = gsl::finally([&]() { ReleaseDC(hwnd, hdc); });

    HPEN sepPen = CreatePen(PS_SOLID, 1, s->darkMode ? RGB(70, 70, 70) : RGB(150, 150, 150));
    HPEN oldPen = (HPEN)SelectObject(hdc, sepPen);
    MoveToEx(hdc, x, 0, nullptr);
    LineTo(hdc, x, s->height);
    SelectObject(hdc, oldPen);
    DeleteObject(sepPen);
}

// Render the captured engine diagnostics as a panel overlay in the top-left
// corner. Toggled with the 'D' key.
static void RenderLogOverlay(HWND hwnd, PluginState* s) {
    auto logRing = GetLogRing();
    if (!logRing)
        return;

    std::vector<std::wstring> lines = logRing->snapshot(LogRingSink::kMaxLines);
    HDC hdc = GetDC(hwnd);
    if (!hdc)
        return;

    auto releaseDC = gsl::finally([&]() { ReleaseDC(hwnd, hdc); });

    int dpiY = GetDeviceCaps(hdc, LOGPIXELSY);
    double dpiScale = dpiY / 96.0;
    const int pad = static_cast<int>(8 * dpiScale);
    const int lineH = static_cast<int>(15 * dpiScale);
    const int headerH = static_cast<int>(22 * dpiScale);

    constexpr size_t kMaxRows = 30;
    const size_t shownStart = lines.size() > kMaxRows ? lines.size() - kMaxRows : 0;
    const int bodyRows = static_cast<int>(lines.size() - shownStart);

    int panelW = s->glWidth();
    int panelH = pad + headerH + bodyRows * lineH + pad;

    // Panel background + border
    RECT panelRect = {0, 0, panelW, panelH};
    HBRUSH panelBg = CreateSolidBrush(s->darkMode ? RGB(38, 38, 38) : RGB(232, 232, 232));
    FillRect(hdc, &panelRect, panelBg);
    DeleteObject(panelBg);

    HPEN borderPen = CreatePen(PS_SOLID, 1, s->darkMode ? RGB(120, 120, 120) : RGB(160, 160, 160));
    HPEN oldPen = static_cast<HPEN>(SelectObject(hdc, borderPen));
    SelectObject(hdc, GetStockObject(NULL_BRUSH));
    Rectangle(hdc, 0, 0, panelW, panelH);
    SelectObject(hdc, oldPen);
    DeleteObject(borderPen);

    auto hFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    auto oldFont = static_cast<HFONT>(SelectObject(hdc, hFont));
    auto restoreFont = gsl::finally([&]() { SelectObject(hdc, oldFont); });
    SetBkMode(hdc, TRANSPARENT);

    // Header
    wchar_t header[128];
    swprintf_s(header, L"Diagnostics (%zu line%s) — press D to close", lines.size(), lines.size() == 1 ? L"" : L"s");
    RECT headerRect = {pad, pad, panelW - pad, pad + headerH};
    SetTextColor(hdc, s->darkMode ? RGB(140, 180, 255) : RGB(0, 60, 160));
    DrawTextW(hdc, header, -1, &headerRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    if (lines.empty()) {
        RECT emptyRect = {pad, pad + headerH, panelW - pad, panelH - pad};
        SetTextColor(hdc, s->darkMode ? RGB(180, 180, 180) : RGB(90, 90, 90));
        DrawTextW(hdc, L"No warnings or errors captured.", -1, &emptyRect, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
    } else {
        int y = pad + headerH;
        for (size_t i = shownStart; i < lines.size(); i++) {
            // Colour-code by severity prefix.
            const std::wstring& line = lines[i];
            COLORREF textColor = s->darkMode ? RGB(210, 210, 210) : RGB(60, 60, 60);
            if (line.find(L"[warning]") != std::wstring::npos) {
                textColor = RGB(230, 170, 60);
            } else if (line.find(L"[error]") != std::wstring::npos) {
                textColor = RGB(230, 90, 90);
            }
            SetTextColor(hdc, textColor);

            RECT lineRect = {pad, y, panelW - pad, y + lineH};
            DrawTextW(hdc, line.c_str(), -1, &lineRect, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            y += lineH;
        }
    }
}

// Keep the diagnostics overlay live while a load is in progress: a running load only
// repaints on demand, so we run a short timer that forces repaints while the overlay is
// open and a file is loading. The timer is stopped as soon as loading ends or the
// overlay is closed.
static void UpdateLogTimer(HWND hwnd, PluginState* s) {
    if (s->loading && s->showLog) {
        SetTimer(hwnd, kLogTimerId, 250, nullptr);
    } else {
        KillTimer(hwnd, kLogTimerId);
    }
}

static void RenderScene(HWND hwnd, PluginState* s, HDC overlayDC = nullptr, bool skipOverlays = false) {
    wglMakeCurrent(s->hDC, s->hGLRC);

    glViewport(0, 0, s->glWidth(), s->height);
    SetupProjection(s);

    float bg = s->darkMode ? 0.2f : 0.85f;
    glClearColor(bg, bg, bg, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    glEnable(GL_DEPTH_TEST);
    glEnable(GL_LIGHTING);
    glEnable(GL_LIGHT0);
    glEnable(GL_COLOR_MATERIAL);
    glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
    glEnable(GL_NORMALIZE);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    // Light: directional from upper-right-front
    GLfloat lightAmb[] = {0.15f, 0.15f, 0.15f, 1.0f};
    GLfloat lightDif[] = {0.85f, 0.85f, 0.85f, 1.0f};
    glLightfv(GL_LIGHT0, GL_AMBIENT, lightAmb);
    glLightfv(GL_LIGHT0, GL_DIFFUSE, lightDif);

    // Camera transform
    glLoadIdentity();

    // Set light position in eye-space (after identity, before camera transform)
    GLfloat lightPos[] = {1.0f, 2.0f, 3.0f, 0.0f};
    glLightfv(GL_LIGHT0, GL_POSITION, lightPos);

    double dist = s->model.radius * 3.0 / s->zoom;
    glTranslated(s->panX, s->panY, -dist);
    glRotatef(s->rotX, 1.0f, 0.0f, 0.0f);
    glRotatef(s->rotY, 0.0f, 1.0f, 0.0f);
    glTranslated(-s->model.center.x, -s->model.center.y, -s->model.center.z);

    UploadTextures(s->model);

    const bool wireframe = (s->visMode == 2);
    const bool showSharpEdges = (s->visMode == 1);
    const bool showAllEdges = (s->visMode == 3);

    glPolygonMode(GL_FRONT_AND_BACK, wireframe ? GL_LINE : GL_FILL);
    if (wireframe)
        glLineWidth(1.0f);
    if (!wireframe) {
        // Keep filled surfaces slightly behind to reduce edge z-fighting.
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(1.0f, 1.0f);
    }

    DrawMeshesBasic(s->model);

    if (showSharpEdges || showAllEdges) {
        // Edge overlay: draw mesh edges on top of faces.
        glDisable(GL_POLYGON_OFFSET_FILL);
        glDisable(GL_LIGHTING);
        glDisable(GL_TEXTURE_2D);
        glDisable(GL_BLEND);
        glDepthMask(GL_FALSE);
        glEnable(GL_POLYGON_OFFSET_LINE);
        glPolygonOffset(-1.0f, -1.0f);
        glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        glLineWidth(2.0f);

        if (s->darkMode) {
            glColor4f(0.08f, 0.08f, 0.08f, 1.0f);
        } else {
            glColor4f(0.22f, 0.22f, 0.22f, 1.0f);
        }

        for (const auto& mesh : s->model.meshes) {
            if (mesh.isPolyline || mesh.vertices.empty())
                continue;

            const auto& indices = showSharpEdges ? mesh.edgeIndices : mesh.allEdgeIndices;
            if (indices.empty())
                continue;

            glEnableClientState(GL_VERTEX_ARRAY);
            glVertexPointer(3, GL_FLOAT, 6 * sizeof(float), mesh.vertices.data());
            glDrawElements(GL_LINES, static_cast<GLsizei>(indices.size()), GL_UNSIGNED_INT, indices.data());
            glDisableClientState(GL_VERTEX_ARRAY);
        }

        glDisable(GL_POLYGON_OFFSET_LINE);
        glDepthMask(GL_TRUE);
        glEnable(GL_BLEND);
    }

    // ---- Tree selection highlight overlay (orange) ----
    // Drawn before the hover highlight so green hover stays on top when both
    // are active.
    if (!skipOverlays && s->selectedExpressID != 0) {
        auto drawSelected = [&]() {
            for (const auto& mesh : s->model.meshes) {
                if (mesh.expressID != s->selectedExpressID)
                    continue;
                if (mesh.vertices.empty() || mesh.indices.empty() || mesh.isPolyline)
                    continue;
                glEnableClientState(GL_VERTEX_ARRAY);
                glVertexPointer(3, GL_FLOAT, 6 * sizeof(float), mesh.vertices.data());
                glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(mesh.indices.size()), GL_UNSIGNED_INT,
                               mesh.indices.data());
                glDisableClientState(GL_VERTEX_ARRAY);
            }
        };

        glDisable(GL_LIGHTING);
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(-1.0f, -1.0f);
        glDepthFunc(GL_LEQUAL);

        // Semi-transparent orange fill
        glColor4f(1.0f, 0.55f, 0.0f, 0.25f);
        glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        drawSelected();

        // Outline in darker orange
        glColor4f(0.9f, 0.45f, 0.0f, 0.7f);
        glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        glLineWidth(2.0f);
        drawSelected();
        glLineWidth(1.0f);

        glDisable(GL_POLYGON_OFFSET_FILL);
        glDepthFunc(GL_LESS);
        glEnable(GL_LIGHTING);
        glPolygonMode(GL_FRONT_AND_BACK, wireframe ? GL_LINE : GL_FILL);
    }

    // ---- Hover highlight overlay (green semi-transparent) ----
    if (!skipOverlays && s->hoveredMeshIndex != SIZE_MAX && s->hoveredMeshIndex < s->model.meshes.size()) {
        const auto& hmesh = s->model.meshes[s->hoveredMeshIndex];
        if (!hmesh.vertices.empty() && !hmesh.indices.empty() && !hmesh.isPolyline) {
            glDisable(GL_LIGHTING);
            glEnable(GL_POLYGON_OFFSET_FILL);
            glPolygonOffset(-1.0f, -1.0f);
            glDepthFunc(GL_LEQUAL);

            // Semi-transparent green fill
            glColor4f(0.0f, 1.0f, 0.0f, 0.25f);
            glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
            glEnableClientState(GL_VERTEX_ARRAY);
            glVertexPointer(3, GL_FLOAT, 6 * sizeof(float), hmesh.vertices.data());
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(hmesh.indices.size()), GL_UNSIGNED_INT, hmesh.indices.data());
            glDisableClientState(GL_VERTEX_ARRAY);

            // Wireframe outline in darker green
            glColor4f(0.0f, 0.78f, 0.0f, 0.7f);
            glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
            glLineWidth(2.0f);
            glEnableClientState(GL_VERTEX_ARRAY);
            glVertexPointer(3, GL_FLOAT, 6 * sizeof(float), hmesh.vertices.data());
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(hmesh.indices.size()), GL_UNSIGNED_INT, hmesh.indices.data());
            glDisableClientState(GL_VERTEX_ARRAY);
            glLineWidth(1.0f);

            glDisable(GL_POLYGON_OFFSET_FILL);
            glDepthFunc(GL_LESS);
            glEnable(GL_LIGHTING);
            glPolygonMode(GL_FRONT_AND_BACK, wireframe ? GL_LINE : GL_FILL);
        }
    }

    glDisable(GL_LIGHTING);
    glDisable(GL_DEPTH_TEST);

    SwapBuffers(s->hDC);

    if (!skipOverlays && s->showStatusBar)
        RenderStatusBar(hwnd, s);

    if (!skipOverlays && s->showTree)
        RenderTreeSeparator(hwnd, s);

    if (!skipOverlays && s->showLog)
        RenderLogOverlay(hwnd, s);

    if (!skipOverlays && overlayDC && s->showPopup && s->hoveredMeshIndex != SIZE_MAX &&
        s->hoveredMeshIndex < s->model.meshes.size()) {
        bool copyFlash = s->copyFlashTick != 0 && GetTickCount() - s->copyFlashTick < 1500;
        RenderEntityPopup(overlayDC, s->model, s->model.meshes[s->hoveredMeshIndex], s->hoveredMeshIndex, s->darkMode,
                          s->cursorPos, s->glWidth(), s->height, copyFlash);
    }
}

/* ------------------------------------------------------------------ */
/*  GL context setup / teardown                                       */
/* ------------------------------------------------------------------ */

static bool CreateGLContext(HWND hwnd, PluginState* s) {
    s->hDC = GetDC(hwnd);
    if (!s->hDC)
        return false;

    PIXELFORMATDESCRIPTOR pfd{};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pfd.cStencilBits = 8;
    pfd.iLayerType = PFD_MAIN_PLANE;

    int fmt = ChoosePixelFormat(s->hDC, &pfd);
    if (!fmt || !SetPixelFormat(s->hDC, fmt, &pfd)) {
        ReleaseDC(hwnd, s->hDC);
        s->hDC = nullptr;
        return false;
    }

    s->hGLRC = wglCreateContext(s->hDC);
    if (!s->hGLRC) {
        ReleaseDC(hwnd, s->hDC);
        s->hDC = nullptr;
        return false;
    }

    wglMakeCurrent(s->hDC, s->hGLRC);
    return true;
}

static void DestroyGLContext(HWND hwnd, PluginState* s) {
    if (s->hGLRC) {
        wglMakeCurrent(nullptr, nullptr);
        wglDeleteContext(s->hGLRC);
        s->hGLRC = nullptr;
    }
    if (s->hDC) {
        ReleaseDC(hwnd, s->hDC);
        s->hDC = nullptr;
    }
}

/* ------------------------------------------------------------------ */
/*  Camera reset helper                                               */
/* ------------------------------------------------------------------ */

static void ResetCamera(PluginState* s) {
    s->rotX = 30.0f;
    s->rotY = -45.0f;
    s->zoom = 1.0f;
    s->panX = 0.0f;
    s->panY = 0.0f;
}

/* ------------------------------------------------------------------ */
/*  Entity tree panel                                                 */
/* ------------------------------------------------------------------ */

static LRESULT CALLBACK TreeWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

// Create the SysTreeView32 child window on first use, subclass it and apply
// classic dark-mode colors (the plugin has no comctl32 v6 manifest, so the
// tree is unthemed and TVM_SET*COLOR messages work).
static void EnsureTreeWindow(HWND parent, PluginState* s) {
    if (s->hwndTree)
        return;

    HWND hwndTree =
        CreateWindowExW(0, WC_TREEVIEWW, L"",
                        WS_CHILD | WS_TABSTOP | TVS_HASLINES | TVS_HASBUTTONS | TVS_LINESATROOT | TVS_SHOWSELALWAYS, 0,
                        0, 100, 100, parent, nullptr, g_hInst, nullptr);
    if (!hwndTree)
        return;

    s->hwndTree = hwndTree;
    s->treeOldProc =
        reinterpret_cast<WNDPROC>(SetWindowLongPtrW(hwndTree, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&TreeWndProc)));

    TreeView_SetBkColor(hwndTree, s->darkMode ? RGB(40, 40, 40) : GetSysColor(COLOR_WINDOW));
    TreeView_SetTextColor(hwndTree, s->darkMode ? RGB(210, 210, 210) : GetSysColor(COLOR_WINDOWTEXT));
    SendMessageW(hwndTree, TVM_SETLINECOLOR, 0, s->darkMode ? RGB(80, 80, 80) : CLR_DEFAULT);
}

// Insert one EntityTreeNode (and its children) into the tree view.
static void InsertTreeNode(PluginState* s, const EntityTreeNode& node, HTREEITEM parent) {
    std::wstring text = Utf8ToWide(node.name);
    if (text.empty()) {
        wchar_t buf[64];
        swprintf_s(buf, L"#%u", node.expressID);
        text = buf;
    }

    TVINSERTSTRUCTW ins{};
    ins.hParent = parent;
    ins.hInsertAfter = TVI_LAST;
    ins.itemex.mask = TVIF_TEXT | TVIF_PARAM;
    ins.itemex.pszText = const_cast<LPWSTR>(text.c_str());
    ins.itemex.lParam = node.expressID;
    auto hItem =
        reinterpret_cast<HTREEITEM>(SendMessageW(s->hwndTree, TVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&ins)));
    if (!hItem)
        return;

    for (const auto& child : node.children)
        InsertTreeNode(s, child, hItem);

    if (!node.children.empty())
        TreeView_Expand(s->hwndTree, hItem, TVE_EXPAND);
}

// Rebuild the tree contents from model.entityTree.
static void PopulateTree(PluginState* s) {
    if (!s->hwndTree)
        return;

    // Re-apply colors — dark mode may have changed since creation.
    TreeView_SetBkColor(s->hwndTree, s->darkMode ? RGB(40, 40, 40) : GetSysColor(COLOR_WINDOW));
    TreeView_SetTextColor(s->hwndTree, s->darkMode ? RGB(210, 210, 210) : GetSysColor(COLOR_WINDOWTEXT));
    SendMessageW(s->hwndTree, TVM_SETLINECOLOR, 0, s->darkMode ? RGB(80, 80, 80) : CLR_DEFAULT);

    s->populatingTree = true;
    SendMessageW(s->hwndTree, WM_SETREDRAW, FALSE, 0);
    TreeView_DeleteAllItems(s->hwndTree);

    for (const auto& root : s->model.entityTree.roots)
        InsertTreeNode(s, root, TVI_ROOT);

    if (s->model.entityTree.hasUnassigned) {
        std::wstring text = L"(Unassigned)";
        TVINSERTSTRUCTW ins{};
        ins.hParent = TVI_ROOT;
        ins.hInsertAfter = TVI_LAST;
        ins.itemex.mask = TVIF_TEXT | TVIF_PARAM;
        ins.itemex.pszText = const_cast<LPWSTR>(text.c_str());
        ins.itemex.lParam = 0;
        auto hUn =
            reinterpret_cast<HTREEITEM>(SendMessageW(s->hwndTree, TVM_INSERTITEMW, 0, reinterpret_cast<LPARAM>(&ins)));
        for (const auto& child : s->model.entityTree.unassigned)
            InsertTreeNode(s, child, hUn);
        if (hUn && !s->model.entityTree.unassigned.empty())
            TreeView_Expand(s->hwndTree, hUn, TVE_EXPAND);
    }

    SendMessageW(s->hwndTree, WM_SETREDRAW, TRUE, 0);
    s->populatingTree = false;
}

// Recursively find the tree item whose lParam holds the given expressID.
// Returns nullptr when no node carries that ID. Recursion depth is bounded by
// the tree depth built in BuildEntityTree, so it cannot overflow the stack.
static HTREEITEM FindTreeItemByExpressID(HWND hwndTree, HTREEITEM root, uint32_t expressID) {
    for (HTREEITEM hItem = TreeView_GetChild(hwndTree, root); hItem;
         hItem = TreeView_GetNextSibling(hwndTree, hItem)) {
        TVITEMW item{};
        item.hItem = hItem;
        item.mask = TVIF_PARAM;
        if (TreeView_GetItem(hwndTree, &item) && static_cast<uint32_t>(item.lParam) == expressID)
            return hItem;
        HTREEITEM hChild = FindTreeItemByExpressID(hwndTree, hItem, expressID);
        if (hChild)
            return hChild;
    }
    return nullptr;
}

// Sync a selection picked in the 3-D view to the entity tree: select the
// matching node and scroll it into view. A zero expressID clears the tree
// selection. No-op while the tree panel has never been created.
static void SyncSelectionToTree(PluginState* s, uint32_t expressID) {
    if (!s->hwndTree)
        return;
    HTREEITEM hItem = expressID == 0 ? nullptr : FindTreeItemByExpressID(s->hwndTree, TVI_ROOT, expressID);
    TreeView_SelectItem(s->hwndTree, hItem);
    if (hItem)
        SendMessageW(s->hwndTree, TVM_ENSUREVISIBLE, 0, reinterpret_cast<LPARAM>(hItem));
}

// Toggle the entity tree panel on/off (key 'T').
static void ToggleTreePanel(HWND hwnd, PluginState* s) {
    s->showTree = !s->showTree;

    if (s->showTree) {
        EnsureTreeWindow(hwnd, s);
        if (!s->hwndTree) {
            // Tree control could not be created — revert to hidden state.
            s->showTree = false;
            return;
        }
        PopulateTree(s);
        MoveWindow(s->hwndTree, s->glWidth(), 0, s->treeWidth, s->height, TRUE);
        ShowWindow(s->hwndTree, SW_SHOW);
    } else {
        if (s->hwndTree)
            ShowWindow(s->hwndTree, SW_HIDE);
        SetFocus(hwnd);
    }

    if (s->hGLRC) {
        wglMakeCurrent(s->hDC, s->hGLRC);
        glViewport(0, 0, s->glWidth(), s->height);
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

// Center the camera on the selected entity and zoom so it fills the viewport.
// Matches the transform chain of RenderScene: modelview = T(pan) * RotX * RotY * T(-center),
// so a point p lands at view-space RotX(RotY(p - center)) + pan; setting pan =
// -(RotX(RotY(c - center))).xy centers the entity. The zoom uses the same
// half-angle as SetupProjection (45° perspective => tan(22.5°)), so it works
// for both perspective and orthographic projection.
static void ZoomToEntity(PluginState* s) {
    if (s->selectedExpressID == 0)
        return;

    auto it = s->model.entityBounds.find(s->selectedExpressID);
    if (it == s->model.entityBounds.end())
        return;

    const glm::dvec3& bmin = it->second.first;
    const glm::dvec3& bmax = it->second.second;
    glm::dvec3 c = (bmin + bmax) * 0.5;
    double r = glm::length(bmax - bmin) * 0.5;
    r = std::max(r, s->model.radius * 1e-4);

    // 5 % margin so the entity does not touch the viewport edges (and float
    // rounding cannot push it just outside the exact-fit zoom).
    double zoom = s->model.radius * 3.0 * std::tan(glm::radians(22.5)) / r * 0.95;
    s->zoom = static_cast<float>(std::clamp(zoom, 0.01, 1000.0));

    glm::dvec3 v = c - s->model.center;
    double cy = std::cos(glm::radians(static_cast<double>(s->rotY)));
    double sy = std::sin(glm::radians(static_cast<double>(s->rotY)));
    double cx = std::cos(glm::radians(static_cast<double>(s->rotX)));
    double sx = std::sin(glm::radians(static_cast<double>(s->rotX)));

    // RotY first, then RotX — same order as the RenderScene matrix chain.
    double x1 = cy * v.x + sy * v.z;
    double z1 = -sy * v.x + cy * v.z;
    double y2 = cx * v.y - sx * z1;

    s->panX = static_cast<float>(-x1);
    s->panY = static_cast<float>(-y2);
}

// Subclassed window proc of the SysTreeView32 control. Forwards the plugin
// shortcut keys to the GL window, zooms on Enter, closes the panel on Escape,
// starts a splitter drag from its left edge, and passes everything else
// through to the native tree view proc.
static LRESULT CALLBACK TreeWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    HWND parent = GetParent(hwnd);
    auto* s = reinterpret_cast<PluginState*>(GetWindowLongPtrW(parent, GWLP_USERDATA));
    if (!s)
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    switch (msg) {
    case WM_KEYDOWN: {
        UINT key = static_cast<UINT>(wParam);
        if (key == 'G' || key == 'B' || key == 'O' || key == 'S' || key == 'D' || key == 'T') {
            PostMessageW(parent, WM_KEYDOWN, wParam, lParam);
            return 0;
        }
        if (key == VK_RETURN) {
            // Enter zooms to the selected entity (same as double-click).
            PostMessageW(parent, WM_IFC_ZOOM_SELECTED, 0, 0);
            return 0;
        }
        if (key == VK_ESCAPE) {
            ToggleTreePanel(parent, s);
            return 0;
        }
        break;
    }
    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            POINT pt;
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            // The left edge of the tree is part of the splitter grab zone.
            if (pt.x <= s->treeGrab) {
                SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
                return TRUE;
            }
        }
        break;
    case WM_LBUTTONDOWN: {
        int x = GET_X_LPARAM(lParam);
        if (x <= s->treeGrab) {
            // Forward to the GL window in parent coordinates to start a
            // splitter drag; SetCapture in the parent routes the subsequent
            // mouse moves/release there.
            POINT pt = {x, GET_Y_LPARAM(lParam)};
            MapWindowPoints(hwnd, parent, &pt, 1);
            SendMessageW(parent, WM_LBUTTONDOWN, wParam, MAKELPARAM(pt.x, pt.y));
            return 0;
        }
        break;
    }
    default:
        break;
    }

    return CallWindowProcW(s->treeOldProc, hwnd, msg, wParam, lParam);
}

/* ------------------------------------------------------------------ */
/*  Window procedure                                                  */
/* ------------------------------------------------------------------ */

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* s = reinterpret_cast<PluginState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg) {
    case WM_SIZE: {
        if (!s)
            break;
        s->width = LOWORD(lParam);
        s->height = HIWORD(lParam);
        s->width = std::max(s->width, 1);
        s->height = std::max(s->height, 1);
        if (s->treeWidth > s->width - 2 * s->treeGrab)
            s->treeWidth = std::max(2 * s->treeGrab, s->width - 2 * s->treeGrab);
        if (s->hwndTree && s->showTree)
            MoveWindow(s->hwndTree, s->glWidth(), 0, s->treeWidth, s->height, TRUE);
        if (s->hGLRC) {
            wglMakeCurrent(s->hDC, s->hGLRC);
            glViewport(0, 0, s->glWidth(), s->height);
            SetupProjection(s);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        auto endPaint = gsl::finally([&]() { EndPaint(hwnd, &ps); });
        if (s && s->loading) {
            RECT rc;
            GetClientRect(hwnd, &rc);
            if (s->darkMode) {
                FillRect(hdc, &rc, static_cast<HBRUSH>(GetStockObject(DKGRAY_BRUSH)));
                SetTextColor(hdc, RGB(200, 200, 200));
            } else {
                FillRect(hdc, &rc, static_cast<HBRUSH>(GetStockObject(LTGRAY_BRUSH)));
                SetTextColor(hdc, RGB(60, 60, 60));
            }
            SetBkMode(hdc, TRANSPARENT);
            DrawTextW(hdc, L"Loading...", -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            if (s->showLog)
                RenderLogOverlay(hwnd, s);
            return 0;
        }
        if (s && s->hGLRC) {
            RenderScene(hwnd, s, hdc);
            return 0;
        }
        if (s && s->loadFailed) {
            // Loading finished but no geometry was found (or GL context creation failed).
            // Draw an explicit message so the user isn't left staring at a stale
            // "Loading..." frame or a blank window.
            RECT rc;
            GetClientRect(hwnd, &rc);
            if (s->darkMode) {
                FillRect(hdc, &rc, static_cast<HBRUSH>(GetStockObject(DKGRAY_BRUSH)));
                SetTextColor(hdc, RGB(200, 200, 200));
            } else {
                FillRect(hdc, &rc, static_cast<HBRUSH>(GetStockObject(LTGRAY_BRUSH)));
                SetTextColor(hdc, RGB(60, 60, 60));
            }
            SetBkMode(hdc, TRANSPARENT);
            DrawTextW(hdc, L"No geometry found in this IFC file.", -1, &rc,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            return 0;
        }
        return 0;
    }

    case WM_ERASEBKGND:
        return 1; // suppress flicker

    case WM_MOUSELEAVE:
        if (s && s->hoveredMeshIndex != SIZE_MAX) {
            s->hoveredMeshIndex = SIZE_MAX;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_GETDLGCODE:
        return DLGC_WANTALLKEYS | DLGC_WANTCHARS;

    /* ---- entity tree notifications ---- */
    case WM_NOTIFY: {
        if (!s)
            break;
        const auto* nmhdr = reinterpret_cast<NMHDR*>(lParam);
        if (!nmhdr || nmhdr->hwndFrom != s->hwndTree)
            break;

        switch (nmhdr->code) {
        case TVN_SELCHANGED: {
            if (s->populatingTree)
                break;
            // Read the new item's lParam directly from the notification
            // instead of sending a re-entrant TVM_GETITEM into the tree
            // while it is still processing the mouse message.
            const auto* tvn = reinterpret_cast<NMTREEVIEWW*>(lParam);
            s->selectedExpressID = static_cast<uint32_t>(tvn->itemNew.lParam);
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        }
        case NM_DBLCLK: {
            // The tree selects an item on mouse-down, so by the time the
            // double-click notification arrives the selection already holds
            // the double-clicked item. Zoom to it (no-op for containers and
            // the synthetic "(Unassigned)" node).
            ZoomToEntity(s);
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        }
        default:
            break;
        }
        return 0;
    }

    /* ---- splitter cursor ---- */
    case WM_SETCURSOR: {
        if (!s)
            break;
        if (LOWORD(lParam) == HTCLIENT && s->showTree) {
            if (s->splitting) {
                SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
                return TRUE;
            }
            POINT pt;
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            if (pt.x >= s->glWidth() - s->treeGrab && pt.x <= s->glWidth()) {
                SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
                return TRUE;
            }
        }
        break;
    }

    /* ---- mouse rotation (left drag) ---- */
    case WM_LBUTTONDOWN: {
        if (!s)
            break;
        int x = GET_X_LPARAM(lParam);
        // Start a splitter drag instead of a rotate drag in the grab strip.
        if (s->showTree && x >= s->glWidth() - s->treeGrab) {
            s->splitting = true;
            s->dragStart = {x, GET_Y_LPARAM(lParam)};
            s->dragTreeWidth = s->treeWidth;
            SetFocus(hwnd);
            SetCapture(hwnd);
            return 0;
        }
        SetFocus(hwnd);
        s->dragging = true;
        s->dragMoved = false;
        s->clickHoveredMeshIndex = s->hoveredMeshIndex;
        s->dragButton = 1;
        s->dragStart = {x, GET_Y_LPARAM(lParam)};
        s->dragRotX = s->rotX;
        s->dragRotY = s->rotY;
        SetCapture(hwnd);
        return 0;
    }

    /* ---- mouse pan (middle or right drag) ---- */
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN: {
        if (!s)
            break;
        SetFocus(hwnd);
        s->dragging = true;
        s->dragMoved = false;
        s->clickHoveredMeshIndex = s->hoveredMeshIndex;
        s->dragButton = (msg == WM_MBUTTONDOWN) ? 2 : 3;
        s->dragStart = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        s->dragPanX = s->panX;
        s->dragPanY = s->panY;
        SetCapture(hwnd);
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (!s)
            break;
        int x = GET_X_LPARAM(lParam);
        int y = GET_Y_LPARAM(lParam);
        s->cursorPos = {x, y};

        // Splitter drag: resize the tree panel.
        if (s->splitting) {
            int dx = x - s->dragStart.x;
            int newW = s->dragTreeWidth - dx;
            int minW = static_cast<int>(std::min(240.0 * s->dpiScale, s->width / 2.0));
            int maxW = s->width - static_cast<int>(240.0 * s->dpiScale);
            newW = std::clamp(newW, std::min(minW, maxW), std::max(minW, maxW));
            if (newW != s->treeWidth) {
                s->treeWidth = newW;
                if (s->hwndTree)
                    MoveWindow(s->hwndTree, s->glWidth(), 0, s->treeWidth, s->height, TRUE);
                if (s->hGLRC) {
                    wglMakeCurrent(s->hDC, s->hGLRC);
                    glViewport(0, 0, s->glWidth(), s->height);
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }

        // Request WM_MOUSELEAVE notification to clear hover on mouse exit
        {
            TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
        }

        // Hover detection when not dragging
        if (!s->dragging && s->hGLRC) {
            size_t hit = HitTest(s->hDC, s->hGLRC, s->model, x, y, s->width, s->height);
            if (hit != s->hoveredMeshIndex) {
                s->hoveredMeshIndex = hit;
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (s->showPopup) {
                // Refresh popup position on mouse move
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }

        if (!s->dragging)
            return 0;

        int dx = x - s->dragStart.x;
        int dy = y - s->dragStart.y;
        if (dx != 0 || dy != 0)
            s->dragMoved = true;

        if (s->dragButton == 1) // rotation
        {
            s->rotY = s->dragRotY + static_cast<float>(dx) * 0.5f;
            s->rotX = std::clamp(s->dragRotX + static_cast<float>(dy) * 0.5f, -90.0f, 90.0f);
        } else // pan
        {
            auto scale = static_cast<float>(s->model.radius * 2.0 / s->height / s->zoom);
            s->panX = s->dragPanX + static_cast<float>(dx) * scale;
            s->panY = s->dragPanY - static_cast<float>(dy) * scale;
        }
        s->hoveredMeshIndex = SIZE_MAX; // hide hover while dragging
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_MBUTTONUP: {
        if (!s)
            break;
        // A middle click without drag movement copies the full properties of
        // the entity under the cursor. This works even where keyboard
        // shortcuts are intercepted by the TC lister window.
        if (!s->dragMoved && !s->splitting && s->clickHoveredMeshIndex != SIZE_MAX &&
            s->clickHoveredMeshIndex < s->model.meshes.size()) {
            if (CopyEntityPropertiesToClipboard(hwnd, s->model, s->model.meshes[s->clickHoveredMeshIndex],
                                                s->clickHoveredMeshIndex)) {
                s->copyFlashTick = GetTickCount();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        s->dragging = false;
        s->dragMoved = false;
        ReleaseCapture();
        return 0;
    }

    case WM_LBUTTONUP:
    case WM_RBUTTONUP: {
        if (!s)
            break;
        if (s->splitting)
            s->splitting = false;
        // A left click without drag movement selects the entity under the
        // cursor and mirrors that selection onto the entity tree; a click on
        // empty space clears the selection.
        bool wasLeftClick = !s->dragMoved && s->dragButton == 1;
        s->dragging = false;
        s->dragMoved = false;
        ReleaseCapture();
        if (wasLeftClick) {
            uint32_t id = 0;
            if (s->clickHoveredMeshIndex != SIZE_MAX && s->clickHoveredMeshIndex < s->model.meshes.size())
                id = s->model.meshes[s->clickHoveredMeshIndex].expressID;
            s->selectedExpressID = id;
            SyncSelectionToTree(s, id);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }

    /* ---- mouse wheel zoom ---- */
    case WM_MOUSEWHEEL: {
        if (!s)
            break;
        int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        float factor = (delta > 0) ? 1.1f : 1.0f / 1.1f;
        s->zoom = std::clamp(s->zoom * factor, 0.01f, 1000.0f);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    /* ---- double-click: reset view ---- */
    case WM_LBUTTONDBLCLK: {
        if (!s)
            break;
        ResetCamera(s);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_KEYDOWN: {
        if (!s)
            break;
        if (wParam == 'G') {
            s->visMode = static_cast<uint8_t>((s->visMode + 1) % 4);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == 'B') {
            s->showPopup = !s->showPopup;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == 'O') {
            s->ortho = !s->ortho;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_LEFT) {
            s->rotY -= 5.0f;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_RIGHT) {
            s->rotY += 5.0f;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_UP) {
            s->rotX -= 5.0f;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_DOWN) {
            s->rotX += 5.0f;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_ADD || wParam == VK_OEM_PLUS) {
            s->zoom *= 1.1f;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_SUBTRACT || wParam == VK_OEM_MINUS) {
            s->zoom /= 1.1f;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_HOME) {
            s->rotX = 30.0f;
            s->rotY = -45.0f;
            s->zoom = 1.0f;
            s->panX = 0.0f;
            s->panY = 0.0f;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == 'S') {
            s->showStatusBar = !s->showStatusBar;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == 'D') {
            s->showLog = !s->showLog;
            UpdateLogTimer(hwnd, s);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == 'T') {
            ToggleTreePanel(hwnd, s);
            return 0;
        }
        break;
    }

    case WM_TIMER:
        if (wParam == kLogTimerId && s) {
            // Refresh the overlay while loading; stop the timer once loading finishes.
            if (s->loading && s->showLog) {
                InvalidateRect(hwnd, nullptr, FALSE);
            } else {
                KillTimer(hwnd, kLogTimerId);
            }
        }
        return 0;

    case WM_IFC_ZOOM_SELECTED: {
        // Enter pressed in the tree: zoom to the selected entity.
        if (!s)
            break;
        ZoomToEntity(s);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_IFC_LOAD_DONE: {
        if (!s)
            break;
        // wParam carries the generation of the load that finished.
        // Ignore stale messages from a previous load.
        if (static_cast<uint32_t>(wParam) != s->loadGen.load())
            return 0;

        // Join the background thread
        if (s->loadThread.joinable())
            s->loadThread.join();
        s->loading = false;
        s->selectedExpressID = 0;
        UpdateLogTimer(hwnd, s);

        if (s->model.meshes.empty()) {
            s->loadFailed = true;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        // Repopulate and re-show the tree panel (hidden while loading).
        if (s->hwndTree && s->showTree) {
            PopulateTree(s);
            MoveWindow(s->hwndTree, s->glWidth(), 0, s->treeWidth, s->height, TRUE);
            ShowWindow(s->hwndTree, SW_SHOW);
        }

        // Now create GL context and render
        if (!s->hGLRC) {
            if (!CreateGLContext(hwnd, s)) {
                s->loadFailed = true;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
        }
        ComputeModelStatistics(s);
        ResetCamera(s);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_NCDESTROY:
        if (s) {
            // Restore the tree's original window proc before the subclass proc
            // can be called with a dangling parent/userdata.
            if (s->hwndTree && s->treeOldProc) {
                SetWindowLongPtrW(s->hwndTree, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(s->treeOldProc));
                s->hwndTree = nullptr;
                s->treeOldProc = nullptr;
            }
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            // Try to transition 0 (running) → 1 (cancel).
            // If successful, the thread will delete s when it finishes.
            int expected = 0;
            if (s->loading && s->loadState.compare_exchange_strong(expected, 1)) {
                // Thread is still running — detach; thread will delete s.
                // Clean up GL resources now — the thread doesn't own them and
                // the window is about to be destroyed.
                s->model.deleteTextures();
                DestroyGLContext(hwnd, s);
                if (s->loadThread.joinable())
                    s->loadThread.detach();
            } else {
                // Thread already finished (state==2) or no thread running
                if (s->loadThread.joinable())
                    s->loadThread.join();
                s->model.deleteTextures();
                DestroyGLContext(hwnd, s);
                delete s;
            }
        }
        return 0;
    default:
        break;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* ------------------------------------------------------------------ */
/*  Window class registration                                         */
/* ------------------------------------------------------------------ */

static void EnsureClassRegistered() {
    if (g_classRegistered)
        return;

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS | CS_OWNDC;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = g_hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = WND_CLASS;

    if (RegisterClassExW(&wc))
        g_classRegistered = true;
}

/* ------------------------------------------------------------------ */
/*  WLX plugin API                                                    */
/* ------------------------------------------------------------------ */

// Called from DllMain(DLL_PROCESS_DETACH) to safely release the static
// preview thread so its destructor does not call std::terminate.
void CleanupPreviewThread() {
    if (g_previewThread.joinable())
        g_previewThread.detach();
}

// WLX plugin API — exports controlled via .def file

void __stdcall ListGetDetectString(char* DetectString, int maxlen) {
    const char* ds = "EXT=\"IFC\" | EXT=\"IFCZIP\"";
    lstrcpynA(DetectString, ds, maxlen);
}

void __stdcall ListSetDefaultParams([[maybe_unused]] ListDefaultParamStruct* dps) {
    // No configuration file needed for now
}

// SEH wrapper — cannot coexist with C++ objects that have destructors in
// the same function, so it lives in its own helper.
static bool LoadIfcGeometrySafe(const wchar_t* path, IFCModel& model, HWND listWin = nullptr) {
    __try {
        return LoadIfcGeometry(path, model, listWin);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void LoadThreadProc(HWND hwnd, const std::wstring& filePath, PluginState* s, uint32_t gen) {
    auto startTime = std::chrono::high_resolution_clock::now();
    uint64_t baselineWorkingSet = QueryWorkingSetBytes();
    std::atomic<bool> sampleWorkingSet{true};
    uint64_t peakWorkingSet = baselineWorkingSet;

    std::thread wsSampler([&]() {
        while (sampleWorkingSet.load(std::memory_order_relaxed)) {
            uint64_t ws = QueryWorkingSetBytes();
            peakWorkingSet = std::max(ws, peakWorkingSet);
            Sleep(20);
        }
        uint64_t ws = QueryWorkingSetBytes();
        peakWorkingSet = std::max(ws, peakWorkingSet);
    });

    try {
        LoadIfcGeometrySafe(filePath.c_str(), s->model, hwnd);
    } catch (...) {
        // Swallow all exceptions so the thread never calls std::terminate
    }

    auto endTime = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(endTime - startTime);
    s->loadTimeMs = static_cast<double>(duration.count());

    sampleWorkingSet.store(false, std::memory_order_relaxed);
    if (wsSampler.joinable())
        wsSampler.join();

    // Per-load peak memory over baseline so it resets each new load.
    if (peakWorkingSet >= baselineWorkingSet) {
        s->peakMemory = peakWorkingSet - baselineWorkingSet;
    } else {
        s->peakMemory = 0;
    }

    // Try to transition 0 (running) → 2 (done).
    // If the state is already 1 (cancel), the window was destroyed and we own s.
    // If the state is already 2 (ListLoadNextW pre-empted us), do nothing — caller owns s.
    int expected = 0;
    if (s->loadState.compare_exchange_strong(expected, 2)) {
        // Successfully transitioned to done — post message to UI thread
        PostMessageW(hwnd, WM_IFC_LOAD_DONE, static_cast<WPARAM>(gen), 0);
    } else if (expected == 1) {
        // State was 1 (cancel) — window is gone, we own s
        delete s;
    }
    // else: state was 2 (ListLoadNextW pre-empted us) — do nothing, caller owns s
}

// Initialize common controls once per process (the DLL loads into the TC
// process, so a static guard suffices).
static void EnsureCommonControls() {
    static std::once_flag initFlag;
    std::call_once(initFlag, []() {
        INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_TREEVIEW_CLASSES};
        InitCommonControlsEx(&icc);
    });
}

HWND __stdcall ListLoadW(HWND ParentWin, WCHAR* FileToLoad, int ShowFlags) {
    EnsureClassRegistered();
    EnsureCommonControls();

    auto* s = new (std::nothrow) PluginState();
    if (!s)
        return nullptr;

    s->darkMode = (ShowFlags & lcp_darkmode) != 0;

    RECT rc;
    GetClientRect(ParentWin, &rc);
    s->width = rc.right - rc.left;
    s->height = rc.bottom - rc.top;
    s->width = std::max(s->width, 1);
    s->height = std::max(s->height, 1);

    HDC dpiDC = GetDC(ParentWin);
    if (dpiDC) {
        s->dpiScale = GetDeviceCaps(dpiDC, LOGPIXELSX) / 96.0;
        if (s->dpiScale <= 0.0)
            s->dpiScale = 1.0;
        ReleaseDC(ParentWin, dpiDC);
    }
    s->treeGrab = std::max(4, static_cast<int>(6 * s->dpiScale));
    int treeMinW = static_cast<int>(240 * s->dpiScale);
    int treeMaxW = static_cast<int>(500 * s->dpiScale);
    s->treeWidth = std::clamp(s->width / 4, treeMinW, std::max(treeMinW, treeMaxW));

    // WS_CLIPCHILDREN keeps the parent's GDI painting and the SwapBuffers
    // blit out of the tree child's area. Without it every GL repaint (e.g.
    // each mouse move with the properties popup on) wipes the tree's pixels
    // and makes it flicker.
    HWND hwnd = CreateWindowExW(0, WND_CLASS, L"", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN, 0, 0, s->width, s->height,
                                ParentWin, nullptr, g_hInst, nullptr);

    if (!hwnd) {
        delete s;
        return nullptr;
    }

    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(s));
    SetFocus(hwnd);

    // Start background loading — window shows "Loading..." immediately
    s->loading = true;
    s->loadState.store(0);
    s->loadFailed = false;
    s->peakMemory = 0;
    s->loadTimeMs = 0.0;
    uint32_t gen = ++s->loadGen;
    std::wstring path(FileToLoad);
    s->loadThread = std::thread(LoadThreadProc, hwnd, std::move(path), s, gen);
    UpdateLogTimer(hwnd, s);

    return hwnd;
}

HWND __stdcall ListLoad(HWND ParentWin, char* FileToLoad, int ShowFlags) {
    if (!FileToLoad)
        return nullptr;
    int len = MultiByteToWideChar(CP_ACP, 0, FileToLoad, -1, nullptr, 0);
    std::vector<WCHAR> wpath(len);
    MultiByteToWideChar(CP_ACP, 0, FileToLoad, -1, wpath.data(), len);
    return ListLoadW(ParentWin, wpath.data(), ShowFlags);
}

int __stdcall ListLoadNextW([[maybe_unused]] HWND ParentWin, HWND PluginWin, WCHAR* FileToLoad, int ShowFlags) {
    auto* s = reinterpret_cast<PluginState*>(GetWindowLongPtrW(PluginWin, GWLP_USERDATA));
    if (!s)
        return LISTPLUGIN_ERROR;

    s->darkMode = (ShowFlags & lcp_darkmode) != 0;

    // Bump generation so any in-flight WM_IFC_LOAD_DONE from old load is ignored
    ++s->loadGen;

    // Cancel any in-progress background load.
    // CAS 0→2 forces the thread to see "already done" and skip PostMessage/delete.
    // (State 1 means "thread owns cleanup" — only used in WM_NCDESTROY detach.)
    int expected = 0;
    s->loadState.compare_exchange_strong(expected, 2);
    if (s->loadThread.joinable())
        s->loadThread.join();

    // Delete old GL textures before loading new file
    if (s->hGLRC) {
        wglMakeCurrent(s->hDC, s->hGLRC);
        s->model.deleteTextures();
    }

    // Start background loading for the new file
    s->loading = true;
    s->loadState.store(0);
    s->loadFailed = false;
    s->peakMemory = 0;
    s->loadTimeMs = 0.0;
    s->model.clear();
    s->selectedExpressID = 0;
    s->hoveredMeshIndex = SIZE_MAX;
    // Hide the tree while loading (its contents are stale) — re-shown in
    // WM_IFC_LOAD_DONE.
    if (s->hwndTree && s->showTree)
        ShowWindow(s->hwndTree, SW_HIDE);
    uint32_t gen = ++s->loadGen;
    std::wstring path(FileToLoad);
    s->loadThread = std::thread(LoadThreadProc, PluginWin, std::move(path), s, gen);
    UpdateLogTimer(PluginWin, s);

    SetFocus(PluginWin);
    InvalidateRect(PluginWin, nullptr, FALSE);
    return LISTPLUGIN_OK;
}

int __stdcall ListLoadNext(HWND ParentWin, HWND PluginWin, char* FileToLoad, int ShowFlags) {
    if (!FileToLoad)
        return LISTPLUGIN_ERROR;
    int len = MultiByteToWideChar(CP_ACP, 0, FileToLoad, -1, nullptr, 0);
    std::vector<WCHAR> wpath(len);
    MultiByteToWideChar(CP_ACP, 0, FileToLoad, -1, wpath.data(), len);
    return ListLoadNextW(ParentWin, PluginWin, wpath.data(), ShowFlags);
}

void __stdcall ListCloseWindow(HWND ListWin) {
    auto* s = reinterpret_cast<PluginState*>(GetWindowLongPtrW(ListWin, GWLP_USERDATA));
    if (s) {
        s->peakMemory = 0;
        s->loadTimeMs = 0.0;
    }
    DestroyWindow(ListWin);
}

int __stdcall ListSendCommand(HWND ListWin, int Command, [[maybe_unused]] int Parameter) {
    if (!ListWin)
        return LISTPLUGIN_ERROR;

    auto* s = reinterpret_cast<PluginState*>(GetWindowLongPtrW(ListWin, GWLP_USERDATA));
    if (!s)
        return LISTPLUGIN_ERROR;

    switch (Command) {
    case lc_copy: {
        // Read current OpenGL framebuffer
        wglMakeCurrent(s->hDC, s->hGLRC);
        int w = s->glWidth();
        int h = s->height;
        if (w <= 0 || h <= 0)
            return LISTPLUGIN_ERROR;

        // Render without overlays so the capture is a clean view
        RenderScene(ListWin, s, nullptr, /*skipOverlays=*/true);

        BITMAPINFOHEADER bih = {};
        bih.biSize = sizeof(BITMAPINFOHEADER);
        bih.biWidth = w;
        bih.biHeight = h;
        bih.biPlanes = 1;
        bih.biBitCount = 24;
        bih.biCompression = BI_RGB;
        bih.biSizeImage = ((w * 3 + 3) & ~3) * h;

        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + bih.biSizeImage);
        if (!hMem)
            return LISTPLUGIN_ERROR;

        auto freeMem = gsl::finally([&]() {
            if (hMem)
                GlobalFree(hMem);
        });

        auto* pData = reinterpret_cast<BYTE*>(GlobalLock(hMem));
        memcpy(pData, &bih, sizeof(BITMAPINFOHEADER));

        BYTE* pixels = pData + sizeof(BITMAPINFOHEADER);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glReadPixels(0, 0, w, h, GL_BGR_EXT, GL_UNSIGNED_BYTE, pixels);

        GlobalUnlock(hMem);

        // Restore normal view (with overlays)
        InvalidateRect(ListWin, nullptr, FALSE);

        if (OpenClipboard(ListWin)) {
            EmptyClipboard();
            if (SetClipboardData(CF_DIB, hMem)) {
                hMem = nullptr;
                CloseClipboard();
                return LISTPLUGIN_OK;
            }
            CloseClipboard();
        }

        return LISTPLUGIN_ERROR;
    }

    default:
        break;
    }

    return LISTPLUGIN_OK;
}

/* ------------------------------------------------------------------ */
/*  Preview bitmap (thumbnail) support                                */
/* ------------------------------------------------------------------ */

HBITMAP __stdcall ListGetPreviewBitmapW(WCHAR* FileToLoad, int width, int height, char* /*contentbuf*/,
                                        int /*contentbuflen*/) {
    if (!FileToLoad || width <= 0 || height <= 0)
        return nullptr;

    // Clamp to reasonable max to avoid excessive memory allocation
    width = std::min(width, 4096);
    height = std::min(height, 4096);

    auto result = std::make_shared<PreviewLoadResult>();
    if (!result->hEvent)
        return nullptr;

    // Join any previous timed-out preview thread before starting a new one.
    // Each LoadIfcGeometry call allocates ~64 MB+; letting detached threads
    // pile up across many files causes resource exhaustion and crashes.
    if (g_previewThread.joinable())
        g_previewThread.join();

    // Load geometry in a background thread; wait up to 30 s.
    // The shared_ptr guarantees the event and model stay alive even if we time out.
    g_previewThread = std::thread([result, filePath = std::wstring(FileToLoad)]() {
        try {
            result->success = LoadIfcGeometrySafe(filePath.c_str(), result->model);
        } catch (...) {
        }
        SetEvent(result->hEvent);
    });

    if (WaitForSingleObject(result->hEvent, 30000) != WAIT_OBJECT_0)
        return nullptr; // thread keeps running; will be joined on next call

    g_previewThread.join();

    if (!result->success || result->model.meshes.empty())
        return nullptr;

    IFCModel& model = result->model;

    // Create a hidden helper window for the offscreen GL context.
    // Use the built-in "STATIC" class to avoid interference with the plugin WndProc.
    HWND hwnd = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, width, height, nullptr, nullptr, g_hInst, nullptr);
    if (!hwnd)
        return nullptr;

    auto cleanupHwnd = gsl::finally([&]() { DestroyWindow(hwnd); });

    HDC hDC = GetDC(hwnd);
    if (!hDC)
        return nullptr;

    auto cleanupDC = gsl::finally([&]() { ReleaseDC(hwnd, hDC); });

    PIXELFORMATDESCRIPTOR pfd{};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pfd.cStencilBits = 8;
    pfd.iLayerType = PFD_MAIN_PLANE;

    int fmt = ChoosePixelFormat(hDC, &pfd);
    if (!fmt || !SetPixelFormat(hDC, fmt, &pfd))
        return nullptr;

    HGLRC hGLRC = wglCreateContext(hDC);
    if (!hGLRC)
        return nullptr;

    auto cleanupGL = gsl::finally([&]() {
        wglMakeCurrent(nullptr, nullptr);
        wglDeleteContext(hGLRC);
    });
    wglMakeCurrent(hDC, hGLRC);

    // Render the scene with default camera
    glViewport(0, 0, width, height);

    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    double aspect = static_cast<double>(width) / height;
    double dist = model.radius * 3.0;
    double nearP = dist * 0.01;
    double farP = dist * 100.0;
    gluPerspective(45.0, aspect, nearP, farP);
    glMatrixMode(GL_MODELVIEW);

    // Transparent background — TC composites 32-bit alpha bitmaps over its own background
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    glEnable(GL_DEPTH_TEST);
    glEnable(GL_LIGHTING);
    glEnable(GL_LIGHT0);
    glEnable(GL_COLOR_MATERIAL);
    glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
    glEnable(GL_NORMALIZE);

    GLfloat lightAmb[] = {0.15f, 0.15f, 0.15f, 1.0f};
    GLfloat lightDif[] = {0.85f, 0.85f, 0.85f, 1.0f};
    glLightfv(GL_LIGHT0, GL_AMBIENT, lightAmb);
    glLightfv(GL_LIGHT0, GL_DIFFUSE, lightDif);

    glLoadIdentity();
    GLfloat lightPos[] = {1.0f, 2.0f, 3.0f, 0.0f};
    glLightfv(GL_LIGHT0, GL_POSITION, lightPos);

    glTranslated(0.0, 0.0, -dist);
    glRotatef(30.0f, 1.0f, 0.0f, 0.0f);
    glRotatef(-45.0f, 0.0f, 1.0f, 0.0f);
    glTranslated(-model.center.x, -model.center.y, -model.center.z);

    UploadTextures(model);
    DrawMeshesBasic(model);

    glFinish();

    // Read back pixels (GL returns bottom-up rows in RGBA order)
    std::vector<uint8_t> pixels(width * height * 4);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());

    // Clean up GL resources
    model.deleteTextures();

    // Create a 32-bit BGRA DIB section for alpha-aware preview.
    // TC uses AlphaBlend to composite if biBitCount==32 and any pixel has non-zero alpha.
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dibBits = nullptr;
    HBITMAP hBmp = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
    if (!hBmp || !dibBits)
        return nullptr;

    // Convert RGBA (GL) → premultiplied BGRA (DIB), row by row
    auto* dst = static_cast<uint8_t*>(dibBits);
    for (int y = 0; y < height; y++) {
        const uint8_t* src = pixels.data() + y * width * 4;
        for (int x = 0; x < width; x++) {
            uint8_t r = src[x * 4 + 0];
            uint8_t g = src[x * 4 + 1];
            uint8_t b = src[x * 4 + 2];
            uint8_t a = src[x * 4 + 3];
            // Premultiply alpha (required by AlphaBlend)
            dst[(y * width + x) * 4 + 0] = static_cast<uint8_t>(b * a / 255);
            dst[(y * width + x) * 4 + 1] = static_cast<uint8_t>(g * a / 255);
            dst[(y * width + x) * 4 + 2] = static_cast<uint8_t>(r * a / 255);
            dst[(y * width + x) * 4 + 3] = a;
        }
    }

    return hBmp;
}

HBITMAP __stdcall ListGetPreviewBitmap(char* FileToLoad, int width, int height, char* contentbuf, int contentbuflen) {
    if (!FileToLoad)
        return nullptr;
    int len = MultiByteToWideChar(CP_ACP, 0, FileToLoad, -1, nullptr, 0);
    std::vector<WCHAR> wpath(len);
    MultiByteToWideChar(CP_ACP, 0, FileToLoad, -1, wpath.data(), len);
    return ListGetPreviewBitmapW(wpath.data(), width, height, contentbuf, contentbuflen);
}
