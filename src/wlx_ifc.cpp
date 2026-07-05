/* wlx_ifc — Total Commander Lister plugin for IFC files
 * Renders 3-D IFC building geometry via OpenGL using the web-ifc library.
 */

#include <windows.h>
#include <windowsx.h>
#include <wincodec.h>
#include <psapi.h>
#include <GL/gl.h>
#include <GL/glu.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <process.h>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <chrono>
#include <unordered_map>
#include <vector>

#include <glm/glm.hpp>
#include <spdlog/spdlog.h>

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

#include "listplug.h"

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
static std::thread g_previewThread; // serialises preview loads — see ListGetPreviewBitmapW

/* ------------------------------------------------------------------ */
/*  IFC model data                                                    */
/* ------------------------------------------------------------------ */

struct IFCModelMesh
{
    std::vector<float> vertices; // interleaved: x,y,z, nx,ny,nz per vertex
    std::vector<float> texCoords; // interleaved: u,v per vertex (empty if no texture)
    std::vector<float> vertexColors; // per-vertex RGBA (4 floats per vertex, empty if uniform)
    std::vector<uint32_t> indices;
    std::vector<uint32_t> edgeIndices; // line-list indices for sharp edges (visMode 1)
    std::vector<uint32_t> allEdgeIndices; // line-list indices for all triangle edges (visMode 3)
    float color[4];
    uint32_t geomExpressID = 0;        // source geometry expressID for texture matching
    bool isPolyline = false;           // true for curve/polyline geometry (render as GL_LINE_STRIP)
    GLuint glTexID = 0;                // OpenGL texture name (0 = no texture)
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

struct IFCProperty
{
    std::string name;
    std::string value;
    std::string unit;
};

struct IFCPropertySet
{
    std::string name;
    std::vector<IFCProperty> properties;
};

struct IFCModel
{
    std::vector<IFCModelMesh> meshes;
    std::unordered_map<uint32_t, std::vector<IFCPropertySet>> elementProperties;
    std::unordered_map<uint32_t, std::string> unitMap; // expressID -> display unit
    std::unordered_map<std::string, std::string> projectUnits; // UnitType -> display unit
    glm::dvec3 bboxMin{1e30};
    glm::dvec3 bboxMax{-1e30};
    glm::dvec3 center{0.0};
    double radius = 1.0;

    void clear()
    {
        meshes.clear();
        elementProperties.clear();
        unitMap.clear();
        projectUnits.clear();
        bboxMin = glm::dvec3(1e30);
        bboxMax = glm::dvec3(-1e30);
        center  = glm::dvec3(0.0);
        radius  = 1.0;
    }

    void deleteTextures()
    {
        for (auto& m : meshes)
            if (m.glTexID) { glDeleteTextures(1, &m.glTexID); m.glTexID = 0; }
    }

    void computeBounds()
    {
        if (bboxMin.x > bboxMax.x)
        {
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

    void computeMeshBounds()
    {
        for (auto& mesh : meshes)
        {
            if (mesh.vertices.empty())
                continue;
            double minX = 1e30, minY = 1e30, minZ = 1e30;
            double maxX = -1e30, maxY = -1e30, maxZ = -1e30;
            for (size_t v = 0; v < mesh.vertices.size() / 6; v++)
            {
                double x = mesh.vertices[v * 6 + 0];
                double y = mesh.vertices[v * 6 + 1];
                double z = mesh.vertices[v * 6 + 2];
                if (x < minX) minX = x;
                if (y < minY) minY = y;
                if (z < minZ) minZ = z;
                if (x > maxX) maxX = x;
                if (y > maxY) maxY = y;
                if (z > maxZ) maxZ = z;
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
    ~PreviewLoadResult() { if (hEvent) CloseHandle(hEvent); }
};

/* ------------------------------------------------------------------ */
/*  PNG / image loading via WIC                                       */
/* ------------------------------------------------------------------ */

// Decode image bytes (PNG, JPEG, etc.) into a 32-bit RGBA pixel buffer.
// Returns true on success; outWidth/outHeight are set, outPixels is filled.
static bool DecodeImageToRGBA(const void* data, size_t dataLen,
                              std::vector<uint8_t>& outPixels,
                              UINT& outWidth, UINT& outHeight)
{
    IWICImagingFactory* factory = nullptr;
    IWICStream* stream = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* converter = nullptr;
    bool ok = false;

    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                 CLSCTX_INPROC_SERVER,
                                 IID_PPV_ARGS(&factory));
    if (FAILED(hr)) goto cleanup;

    hr = factory->CreateStream(&stream);
    if (FAILED(hr)) goto cleanup;

    hr = stream->InitializeFromMemory(
        const_cast<BYTE*>(static_cast<const BYTE*>(data)),
        static_cast<DWORD>(dataLen));
    if (FAILED(hr)) goto cleanup;

    hr = factory->CreateDecoderFromStream(stream, nullptr,
                                          WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr)) goto cleanup;

    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr)) goto cleanup;

    hr = factory->CreateFormatConverter(&converter);
    if (FAILED(hr)) goto cleanup;

    hr = converter->Initialize(frame, GUID_WICPixelFormat32bppRGBA,
                               WICBitmapDitherTypeNone, nullptr, 0.0,
                               WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) goto cleanup;

    converter->GetSize(&outWidth, &outHeight);
    outPixels.resize(outWidth * outHeight * 4);
    hr = converter->CopyPixels(nullptr, outWidth * 4,
                               static_cast<UINT>(outPixels.size()),
                               outPixels.data());
    ok = SUCCEEDED(hr);

cleanup:
    if (converter) converter->Release();
    if (frame)     frame->Release();
    if (decoder)   decoder->Release();
    if (stream)    stream->Release();
    if (factory)   factory->Release();
    return ok;
}

// Decode a hex-encoded binary string (as found in IFCBLOBTEXTURE raster data)
// into raw bytes.
static std::vector<uint8_t> HexDecode(const std::string& hex)
{
    std::vector<uint8_t> bytes;
    bytes.reserve(hex.size() / 2);
    for (size_t i = 0; i + 1 < hex.size(); i += 2)
    {
        unsigned int val = 0;
        char buf[3] = { hex[i], hex[i + 1], '\0' };
        if (sscanf_s(buf, "%02x", &val) == 1)
            bytes.push_back(static_cast<uint8_t>(val));
    }
    return bytes;
}

/* ------------------------------------------------------------------ */
/*  Texture info parsed from IFC                                      */
/* ------------------------------------------------------------------ */

struct TexMapInfo
{
    uint32_t faceSetID = 0;           // the IFCTRIANGULATEDFACESET expressID
    std::vector<float> uvList;        // flat list of UV coords from IFCTEXTUREVERTEXLIST (u0,v0,u1,v1,...)
    std::vector<uint32_t> uvIndices;  // flat list of UV indices per triangle (3 per tri, 1-based)
    std::vector<uint8_t> imageData;   // decoded image bytes (PNG/JPEG raw file data)
    std::wstring imageURL;            // external image path (for IFCIMAGETEXTURE)
    // Pre-decoded RGBA pixels (for IFCPIXELTEXTURE — bypasses WIC)
    std::vector<uint8_t> rgbaPixels;
    uint32_t pixelW = 0, pixelH = 0;
};

// Extract the double-quoted binary hex value from a raw IFC entity line.
// STEP Part 21 binary encoding: "<padding-indicator><hex-chars>"
static std::string ExtractBlobHex(const std::string& content, uint32_t expressID)
{
    // Search for #<id>=IFCBLOBTEXTURE(...,"<hex>");
    std::string tag = "#" + std::to_string(expressID) + "=";
    auto pos = content.find(tag);
    if (pos == std::string::npos) return {};
    // Find the last double-quote-delimited value in this entity line
    auto lineEnd = content.find(';', pos);
    if (lineEnd == std::string::npos) lineEnd = content.size();
    // Find the last '"..."' pair before the semicolon
    auto lastDQ = content.rfind('"', lineEnd);
    if (lastDQ == std::string::npos || lastDQ <= pos) return {};
    auto openDQ = content.rfind('"', lastDQ - 1);
    if (openDQ == std::string::npos || openDQ <= pos) return {};
    std::string hex = content.substr(openDQ + 1, lastDQ - openDQ - 1);
    // First char is the STEP binary padding indicator — skip it
    if (!hex.empty()) hex = hex.substr(1);
    return hex;
}

// Extract IFCPIXELTEXTURE pixel data directly from raw IFC content.
// Returns true and fills rgbaPixels/w/h on success.
static bool ExtractPixelTexture(const std::string& content, uint32_t expressID,
                                std::vector<uint8_t>& rgbaPixels,
                                uint32_t& outW, uint32_t& outH)
{
    std::string tag = "#" + std::to_string(expressID) + "=";
    auto pos = content.find(tag);
    if (pos == std::string::npos) return false;

    auto lineEnd = content.find(';', pos);
    if (lineEnd == std::string::npos) lineEnd = content.size();

    // Find "IFCPIXELTEXTURE(" and skip to the arguments
    auto parenPos = content.find('(', pos);
    if (parenPos == std::string::npos || parenPos >= lineEnd) return false;

    // Arguments: RepeatS, RepeatT, Mode, TextureTransform, Parameter, Width, Height, ColourComponents, (Pixel...)
    // We need to skip the first 5 args (comma-separated), then read Width, Height, ColourComponents
    size_t cur = parenPos + 1;
    int commaCount = 0;
    int parenDepth = 0;
    // Skip first 5 arguments
    while (cur < lineEnd && commaCount < 5)
    {
        char c = content[cur];
        if (c == '(' ) parenDepth++;
        else if (c == ')') parenDepth--;
        else if (c == ',' && parenDepth == 0) commaCount++;
        cur++;
    }

    // Parse Width
    uint32_t w = 0, h = 0, colComp = 0;
    while (cur < lineEnd && (content[cur] == ' ' || content[cur] == '\r' || content[cur] == '\n')) cur++;
    while (cur < lineEnd && content[cur] >= '0' && content[cur] <= '9')
        w = w * 10 + (content[cur++] - '0');
    // Skip comma
    while (cur < lineEnd && content[cur] != ',') cur++;
    cur++; // skip ','

    // Parse Height
    while (cur < lineEnd && (content[cur] == ' ' || content[cur] == '\r' || content[cur] == '\n')) cur++;
    while (cur < lineEnd && content[cur] >= '0' && content[cur] <= '9')
        h = h * 10 + (content[cur++] - '0');
    while (cur < lineEnd && content[cur] != ',') cur++;
    cur++;

    // Parse ColourComponents
    while (cur < lineEnd && (content[cur] == ' ' || content[cur] == '\r' || content[cur] == '\n')) cur++;
    while (cur < lineEnd && content[cur] >= '0' && content[cur] <= '9')
        colComp = colComp * 10 + (content[cur++] - '0');

    if (w == 0 || h == 0 || colComp == 0 || colComp > 4) return false;

    // Now extract all double-quoted binary values from the pixel list
    rgbaPixels.clear();
    rgbaPixels.reserve(w * h * 4);
    while (cur < lineEnd)
    {
        auto dq1 = content.find('"', cur);
        if (dq1 == std::string::npos || dq1 >= lineEnd) break;
        auto dq2 = content.find('"', dq1 + 1);
        if (dq2 == std::string::npos || dq2 >= lineEnd) break;

        // Extract hex between quotes, skip first char (padding indicator)
        std::string pixHex = content.substr(dq1 + 2, dq2 - dq1 - 2); // +2 skips '"' and padding char
        auto bytes = HexDecode(pixHex);

        uint8_t r = 0, g = 0, b = 0, a = 255;
        if (colComp == 1 && bytes.size() >= 1)
            r = g = b = bytes[0];
        else if (colComp == 2 && bytes.size() >= 2)
            { r = g = b = bytes[0]; a = bytes[1]; }
        else if (colComp == 3 && bytes.size() >= 3)
            { r = bytes[0]; g = bytes[1]; b = bytes[2]; }
        else if (colComp == 4 && bytes.size() >= 4)
            { r = bytes[0]; g = bytes[1]; b = bytes[2]; a = bytes[3]; }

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
static std::vector<TexMapInfo> ParseTextureMaps(
    webifc::parsing::IfcLoader& loader,
    const std::wstring& ifcDir,
    const std::string& fileContent,
    const ZipResourceMap* zipResources = nullptr)
{
    std::vector<TexMapInfo> result;

    auto texMapIDs = loader.GetExpressIDsWithType(webifc::schema::IFCINDEXEDTRIANGLETEXTUREMAP);
    for (uint32_t tmID : texMapIDs)
    {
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
            if (tt == webifc::parsing::IfcTokenType::SET_BEGIN)
            {
                // Read triples until SET_END
                while (true)
                {
                    tt = loader.GetTokenType();
                    if (tt == webifc::parsing::IfcTokenType::SET_END)
                        break;
                    if (tt == webifc::parsing::IfcTokenType::SET_BEGIN)
                    {
                        // read 3 integers
                        for (int k = 0; k < 3; k++)
                        {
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
            if (tt == webifc::parsing::IfcTokenType::SET_BEGIN)
            {
                while (true)
                {
                    tt = loader.GetTokenType();
                    if (tt == webifc::parsing::IfcTokenType::SET_END)
                        break;
                    if (tt == webifc::parsing::IfcTokenType::SET_BEGIN)
                    {
                        // read 2 REALs
                        for (int k = 0; k < 2; k++)
                        {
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
        if (textureID != 0 && loader.IsValidExpressID(textureID))
        {
            uint32_t texType = loader.GetLineType(textureID);

            if (texType == webifc::schema::IFCIMAGETEXTURE)
            {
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
                if (zipResources)
                {
                    // Normalize to forward slashes and lowercase for lookup
                    std::string key = url;
                    std::replace(key.begin(), key.end(), '\\', '/');
                    std::transform(key.begin(), key.end(), key.begin(),
                                   [](unsigned char c) { return static_cast<char>(tolower(c)); });
                    // Also try just the filename part
                    auto slash = key.rfind('/');
                    std::string nameOnly = (slash != std::string::npos) ? key.substr(slash + 1) : key;
                    auto it = zipResources->find(nameOnly);
                    if (it == zipResources->end()) it = zipResources->find(key);
                    if (it != zipResources->end())
                    {
                        info.imageData = it->second;
                        found = true;
                    }
                }
                if (!found)
                {
                    std::ifstream imgFile(imgPath, std::ios::binary);
                    if (imgFile)
                    {
                        imgFile.seekg(0, std::ios::end);
                        auto imgSize = imgFile.tellg();
                        imgFile.seekg(0, std::ios::beg);
                        if (imgSize > 0)
                        {
                            info.imageData.resize(static_cast<size_t>(imgSize));
                            imgFile.read(reinterpret_cast<char*>(info.imageData.data()), imgSize);
                        }
                    }
                }
            }
            else if (texType == webifc::schema::IFCBLOBTEXTURE)
            {
                // web-ifc tokenizer does not handle STEP binary (double-quoted) values,
                // so we extract the hex string directly from the raw file content.
                std::string hexData = ExtractBlobHex(fileContent, textureID);
                info.imageData = HexDecode(hexData);
            }
            else if (texType == webifc::schema::IFCPIXELTEXTURE)
            {
                // web-ifc tokenizer does not handle STEP binary (double-quoted) values,
                // so we extract pixel data directly from the raw file content.
                ExtractPixelTexture(fileContent, textureID,
                                    info.rgbaPixels, info.pixelW, info.pixelH);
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
struct DefaultColor { float r, g, b, a; };

static DefaultColor GetDefaultColorForType(uint32_t ifcType)
{
    // Palette taken verbatim from IfcOpenShell's DEFAULT_STYLES dict in
    // src/ifcopenshell-python/ifcopenshell/geom/occ_utils.py
    // (https://github.com/IfcOpenShell/IfcOpenShell, LGPL-3.0,
    //  © Thomas Krijnen). Used as a fallback when the IFC file defines
    // no IfcSurfaceStyle for a given element.
    using namespace webifc::schema;
    switch (ifcType)
    {
        case IFCSITE:             return {0.75f, 0.80f, 0.65f, 1.0f};
        case IFCSLAB:             return {0.40f, 0.40f, 0.40f, 1.0f};
        case IFCWALL:             return {0.90f, 0.90f, 0.90f, 1.0f};
        case IFCWALLSTANDARDCASE: return {0.90f, 0.90f, 0.90f, 1.0f};
        case IFCWINDOW:           return {0.75f, 0.80f, 0.75f, 0.3f};
        case IFCDOOR:             return {0.55f, 0.30f, 0.15f, 1.0f};
        case IFCBEAM:             return {0.75f, 0.70f, 0.70f, 1.0f};
        case IFCRAILING:          return {0.65f, 0.60f, 0.60f, 1.0f};
        case IFCMEMBER:           return {0.65f, 0.60f, 0.60f, 1.0f};
        case IFCPLATE:            return {0.80f, 0.80f, 0.80f, 1.0f};
        default:                  return {0.70f, 0.70f, 0.70f, 1.0f}; // "DEFAULT"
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
static void CollectPlacedGeometry(
    webifc::geometry::IfcGeometryProcessor& geomProc,
    const webifc::geometry::IfcPlacedGeometry& placed,
    uint32_t ifcType,
    uint32_t expressID,
    const std::string& elementType,
    IFCModel& model,
    std::unordered_map<uint32_t, RawGeomData>& geomCache)
{
    // Look up or populate the cache
    auto it = geomCache.find(placed.geometryExpressID);
    if (it == geomCache.end())
    {
        webifc::geometry::IfcGeometry* geom = nullptr;
        try { geom = &geomProc.GetGeometry(placed.geometryExpressID); }
        catch (...) { return; }

        if (geom->vertexData.empty())
            return;
        if (!geom->isPolygon && geom->indexData.empty())
            return;

        RawGeomData raw;
        raw.vertexData = geom->vertexData;
        raw.indexData = geom->indexData;
        raw.isPolygon = geom->isPolygon;
        it = geomCache.emplace(placed.geometryExpressID, std::move(raw)).first;
    }

    const RawGeomData& raw = it->second;
    if (raw.vertexData.empty())
        return;

    IFCModelMesh mesh;
    // Detect if web-ifc returned a "default" color (no meaningful style):
    //  - pure white (1,1,1,1) = no IfcSurfaceStyle at all
    //  - generic grey (~0.8,0.8,0.8,1) = authoring tool's default material
    auto isDefault = [&]() {
        if (placed.color.r >= 0.99 && placed.color.g >= 0.99 &&
            placed.color.b >= 0.99 && placed.color.a >= 0.99)
            return true;
        const double tol = 0.02;
        if (std::abs(placed.color.r - 0.8) < tol &&
            std::abs(placed.color.g - 0.8) < tol &&
            std::abs(placed.color.b - 0.8) < tol &&
            placed.color.a >= 0.99)
            return true;
        return false;
    };
    if (isDefault())
    {
        auto dc = GetDefaultColorForType(ifcType);
        mesh.color[0] = dc.r;
        mesh.color[1] = dc.g;
        mesh.color[2] = dc.b;
        mesh.color[3] = dc.a;
    }
    else
    {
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
    for (size_t v = 0; v < vertCount; v++)
    {
        glm::dvec4 pos(raw.vertexData[v * 6 + 0],
                       raw.vertexData[v * 6 + 1],
                       raw.vertexData[v * 6 + 2], 1.0);
        glm::dvec3 nor(raw.vertexData[v * 6 + 3],
                       raw.vertexData[v * 6 + 4],
                       raw.vertexData[v * 6 + 5]);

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
static void CollectFlatMesh(
    webifc::geometry::IfcGeometryProcessor& geomProc,
    uint32_t expressID,
    uint32_t ifcType,
    const std::string& elementType,
    IFCModel& model,
    std::unordered_map<uint32_t, RawGeomData>& geomCache)
{
    webifc::geometry::IfcFlatMesh flatMesh;
    try { flatMesh = geomProc.GetFlatMesh(expressID); }
    catch (...) { return; }

    for (const auto& placed : flatMesh.geometries)
        CollectPlacedGeometry(geomProc, placed, ifcType, expressID, elementType, model, geomCache);
}

// Assign texture map UV data and pending pixel data to matching meshes.
static void ApplyTextureMaps(const std::vector<TexMapInfo>& texMaps, IFCModel& model)
{
    for (const auto& tm : texMaps)
    {
        for (auto& mesh : model.meshes)
        {
            if (mesh.geomExpressID != tm.faceSetID)
                continue;

            size_t triCount = mesh.indices.size() / 3;
            size_t uvTriCount = tm.uvIndices.size() / 3;
            size_t vertCount = mesh.vertices.size() / 6;

            if (uvTriCount != triCount)
                continue;

            mesh.texCoords.resize(vertCount * 2, 0.0f);
            size_t uvListSize = tm.uvList.size() / 2;

            for (size_t tri = 0; tri < triCount; tri++)
            {
                for (int k = 0; k < 3; k++)
                {
                    uint32_t vertIdx = mesh.indices[tri * 3 + k];
                    uint32_t uvIdx = tm.uvIndices[tri * 3 + k] - 1;

                    if (uvIdx < uvListSize && vertIdx < vertCount)
                    {
                        mesh.texCoords[vertIdx * 2 + 0] = tm.uvList[uvIdx * 2 + 0];
                        mesh.texCoords[vertIdx * 2 + 1] = tm.uvList[uvIdx * 2 + 1];
                    }
                }
            }

            if (!tm.rgbaPixels.empty() && tm.pixelW > 0 && tm.pixelH > 0)
            {
                mesh.pendingPixels = tm.rgbaPixels;
                mesh.pendingTexW = tm.pixelW;
                mesh.pendingTexH = tm.pixelH;
            }
            else if (!tm.imageData.empty())
            {
                UINT tw = 0, th = 0;
                std::vector<uint8_t> pixels;
                if (DecodeImageToRGBA(tm.imageData.data(), tm.imageData.size(),
                                     pixels, tw, th))
                {
                    mesh.pendingPixels = std::move(pixels);
                    mesh.pendingTexW = tw;
                    mesh.pendingTexH = th;
                }
            }
        }
    }
}

// Parse IFCINDEXEDCOLOURMAP entities and assign per-vertex colours to meshes.
static void ApplyColourMaps(webifc::parsing::IfcLoader& loader, IFCModel& model)
{
    auto colourMapIDs = loader.GetExpressIDsWithType(webifc::schema::IFCINDEXEDCOLOURMAP);
    for (auto cmID : colourMapIDs)
    {
        loader.MoveToArgumentOffset(cmID, 0);
        uint32_t faceSetID = loader.GetRefArgument();

        loader.MoveToArgumentOffset(cmID, 1);
        float opacity = 1.0f;
        if (loader.GetTokenType() == webifc::parsing::IfcTokenType::REAL)
        {
            loader.StepBack();
            opacity = static_cast<float>(loader.GetDoubleArgument());
        }

        loader.MoveToArgumentOffset(cmID, 2);
        uint32_t colourListID = loader.GetRefArgument();

        loader.MoveToArgumentOffset(cmID, 3);
        std::vector<uint32_t> colourIndex;
        {
            auto tt = loader.GetTokenType();
            if (tt == webifc::parsing::IfcTokenType::SET_BEGIN)
            {
                while (true)
                {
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
            if (tt == webifc::parsing::IfcTokenType::SET_BEGIN)
            {
                while (true)
                {
                    tt = loader.GetTokenType();
                    if (tt == webifc::parsing::IfcTokenType::SET_END)
                        break;
                    if (tt == webifc::parsing::IfcTokenType::SET_BEGIN)
                    {
                        for (int k = 0; k < 3; k++)
                        {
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

        for (auto& mesh : model.meshes)
        {
            if (mesh.geomExpressID != faceSetID)
                continue;

            size_t triCount = mesh.indices.size() / 3;
            size_t vertCount = mesh.vertices.size() / 6;
            if (colourIndex.size() != triCount)
                continue;

            mesh.vertexColors.resize(vertCount * 4);
            for (size_t tri = 0; tri < triCount; tri++)
            {
                uint32_t cIdx = colourIndex[tri] - 1;
                if (cIdx >= numColours)
                    cIdx = 0;
                float r = rgbList[cIdx * 3 + 0];
                float g = rgbList[cIdx * 3 + 1];
                float b = rgbList[cIdx * 3 + 2];

                for (int k = 0; k < 3; k++)
                {
                    uint32_t vi = mesh.indices[tri * 3 + k];
                    if (vi < vertCount)
                    {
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
static bool ExtractIfcZip(const wchar_t* zipPath,
                          std::string& ifcContent,
                          ZipResourceMap& zipResources)
{
    // minizip-ng expects UTF-8 path
    int utf8Len = WideCharToMultiByte(CP_UTF8, 0, zipPath, -1, nullptr, 0, nullptr, nullptr);
    if (utf8Len <= 0) return false;
    std::string utf8Path(utf8Len - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, zipPath, -1, utf8Path.data(), utf8Len, nullptr, nullptr);

    void* reader = mz_zip_reader_create();
    if (!reader) return false;

    bool ok = false;
    if (mz_zip_reader_open_file(reader, utf8Path.c_str()) == MZ_OK)
    {
        int32_t err = mz_zip_reader_goto_first_entry(reader);
        while (err == MZ_OK)
        {
            mz_zip_file* fileInfo = nullptr;
            if (mz_zip_reader_entry_get_info(reader, &fileInfo) == MZ_OK &&
                fileInfo->filename && mz_zip_reader_entry_is_dir(reader) != MZ_OK)
            {
                int32_t bufLen = mz_zip_reader_entry_save_buffer_length(reader);
                if (bufLen > 0)
                {
                    std::vector<uint8_t> buf(static_cast<size_t>(bufLen));
                    if (mz_zip_reader_entry_save_buffer(reader, buf.data(), bufLen) == MZ_OK)
                    {
                        std::string name(fileInfo->filename);
                        // Check if this is the .ifc file
                        std::string entryExt;
                        auto dot = name.rfind('.');
                        if (dot != std::string::npos)
                            entryExt = name.substr(dot + 1);
                        std::transform(entryExt.begin(), entryExt.end(), entryExt.begin(),
                                       [](unsigned char c) { return static_cast<char>(tolower(c)); });

                        if (entryExt == "ifc" && ifcContent.empty())
                        {
                            ifcContent.assign(reinterpret_cast<char*>(buf.data()), buf.size());
                            ok = true;
                        }
                        else
                        {
                            // Store as resource — use lowercase filename as key
                            std::string key = name;
                            auto slash = key.rfind('/');
                            if (slash != std::string::npos) key = key.substr(slash + 1);
                            auto bslash = key.rfind('\\');
                            if (bslash != std::string::npos) key = key.substr(bslash + 1);
                            std::transform(key.begin(), key.end(), key.begin(),
                                           [](unsigned char c) { return static_cast<char>(tolower(c)); });
                        }
                    }
                }
            }
            err = mz_zip_reader_goto_next_entry(reader);
        }
        mz_zip_reader_close(reader);
    }
    mz_zip_reader_delete(&reader);
    return ok;
}

// Forward declarations
static void ComputeSharpEdges(IFCModel& model);

// Convert a UTF-8 encoded std::string to a Windows wide string.
static std::wstring Utf8ToWide(const std::string& utf8)
{
    if (utf8.empty())
        return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(),
                                  static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0)
        return {};
    std::wstring wide(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(),
                        static_cast<int>(utf8.size()), wide.data(), len);
    return wide;
}

// Read a string argument if the current token is a STRING, otherwise return empty.
static std::string ReadOptionalStringArg(webifc::parsing::IfcLoader& loader)
{
    auto tt = loader.GetTokenType();
    if (tt == webifc::parsing::IfcTokenType::STRING)
    {
        loader.StepBack();
        return loader.GetDecodedStringArgument();
    }
    return {};
}

// Read an IFC value at the current read position and advance past it.
// Strips common IFC type wrappers (IFCLABEL, IFCIDENTIFIER, IFCBOOLEAN, ...)
// and formats booleans / empty values for display.
static std::string ReadIfcValueArg(webifc::parsing::IfcLoader& loader)
{
    auto tt = loader.GetTokenType();
    switch (tt)
    {
    case webifc::parsing::IfcTokenType::SET_BEGIN:
    {
        // Recursively read all values inside the set
        std::string inner;
        bool first = true;
        while (true)
        {
            auto elemTT = loader.GetTokenType();
            if (elemTT == webifc::parsing::IfcTokenType::SET_END)
                break;
            if (!first) inner += ", ";
            first = false;
            loader.StepBack();
            inner += ReadIfcValueArg(loader);
        }
        return "(" + inner + ")";
    }
    case webifc::parsing::IfcTokenType::STRING:
    {
        loader.StepBack();
        std::string s = loader.GetDecodedStringArgument();
        return s.empty() ? "\xF0\x9F\x9B\x87" : s; // U+1F6C7 (no entry sign) for empty string
    }
    case webifc::parsing::IfcTokenType::REAL:
        loader.StepBack();
        return std::to_string(loader.GetDoubleArgument());
    case webifc::parsing::IfcTokenType::INTEGER:
        loader.StepBack();
        return std::to_string(loader.GetIntArgument());
    case webifc::parsing::IfcTokenType::ENUM:
    {
        loader.StepBack();
        std::string e = std::string(loader.GetDecodedStringArgument());
        if (e == ".T." || e == "T") return "\xE2\x9C\x94"; // heavy check mark
        if (e == ".F." || e == "F") return "\xE2\x9C\x96"; // heavy multiplication x
        if (e == ".U.") return "?";
        return e;
    }
    case webifc::parsing::IfcTokenType::LABEL:
    {
        loader.StepBack();
        std::string labelName(loader.GetStringArgument());
        std::string inner = ReadIfcValueArg(loader); // reads the following value/set

        // Strip surrounding parentheses from typed values like IFCLABEL('X')
        if (!inner.empty() && inner.front() == '(' && inner.back() == ')')
            inner = inner.substr(1, inner.size() - 2);

        if (inner.empty() || inner == "()" || inner == "-" || inner == "?")
            return "\xF0\x9F\x9B\x87";

        if (labelName == "IFCBOOLEAN")
        {
            if (inner == "\xE2\x9C\x94" || inner == ".T." || inner == "T") return "\xE2\x9C\x94";
            if (inner == "\xE2\x9C\x96" || inner == ".F." || inner == "F") return "\xE2\x9C\x96";
        }

        return inner;
    }
    case webifc::parsing::IfcTokenType::EMPTY:
        return "\xF0\x9F\x9B\x87";
    default:
        return "?";
    }
}

// Map an IFC SI-unit enum name (e.g. "METRE", "SQUARE_METRE") to a display symbol.
static std::string MapSiUnitName(const std::string& name)
{
    static const std::unordered_map<std::string, std::string> kMap = {
        {"METRE", "m"},
        {"SQUARE_METRE", "m\xC2\xB2"},
        {"CUBIC_METRE", "m\xC2\xB3"},
        {"GRAM", "g"},
        {"KILOGRAM", "kg"},
        {"SECOND", "s"},
        {"AMPERE", "A"},
        {"KELVIN", "K"},
        {"MOLE", "mol"},
        {"CANDELA", "cd"},
        {"RADIAN", "rad"},
        {"STERADIAN", "sr"},
        {"HERTZ", "Hz"},
        {"NEWTON", "N"},
        {"PASCAL", "Pa"},
        {"JOULE", "J"},
        {"WATT", "W"},
        {"COULOMB", "C"},
        {"VOLT", "V"},
        {"FARAD", "F"},
        {"OHM", "\xCE\xA9"},
        {"SIEMENS", "S"},
        {"WEBER", "Wb"},
        {"TESLA", "T"},
        {"HENRY", "H"},
        {"DEGREE_CELSIUS", "\xC2\xB0" "C"},
        {"LUMEN", "lm"},
        {"LUX", "lx"},
        {"BECQUEREL", "Bq"},
        {"GRAY", "Gy"},
        {"SIEVERT", "Sv"},
        {"METRE_PER_SECOND", "m/s"},
        {"METRE_PER_SECOND_SQUARED", "m/s\xC2\xB2"},
        {"CUBIC_METRE_PER_SECOND", "m\xC2\xB3/s"},
        {"LITRE", "l"},
        {"WATT_PER_SQUARE_METRE", "W/m\xC2\xB2"},
        {"CANDELA_PER_SQUARE_METRE", "cd/m\xC2\xB2"},
    };
    auto it = kMap.find(name);
    return (it != kMap.end()) ? it->second : name;
}

// Map an IFC SI prefix enum name (e.g. "MILLI", "KILO") to a display prefix.
static std::string MapSiPrefix(const std::string& prefix)
{
    static const std::unordered_map<std::string, std::string> kMap = {
        {"EXA", "E"}, {"PETA", "P"}, {"TERA", "T"}, {"GIGA", "G"},
        {"MEGA", "M"}, {"KILO", "k"}, {"HECTO", "h"}, {"DECA", "da"},
        {"DECI", "d"}, {"CENTI", "c"}, {"MILLI", "m"}, {"MICRO", "\xC2\xB5"},
        {"NANO", "n"}, {"PICO", "p"}, {"FEMTO", "f"}, {"ATTO", "a"}
    };
    auto it = kMap.find(prefix);
    return (it != kMap.end()) ? it->second : prefix;
}

// Read an IFC enum argument and return its raw text (without dots).
static std::string ReadEnumArg(webifc::parsing::IfcLoader& loader)
{
    auto tt = loader.GetTokenType();
    if (tt == webifc::parsing::IfcTokenType::ENUM)
    {
        loader.StepBack();
        return std::string(loader.GetDecodedStringArgument());
    }
    if (tt == webifc::parsing::IfcTokenType::EMPTY)
        return {};
    // Some files use STRING for names; accept that too
    if (tt == webifc::parsing::IfcTokenType::STRING)
    {
        loader.StepBack();
        return loader.GetDecodedStringArgument();
    }
    return {};
}

// Derive the IFC UnitType enum name (e.g. PLANEANGLEUNIT) from a measure type
// name (e.g. IFCPLANEANGLEMEASURE).
static std::string MeasureTypeToUnitType(const std::string& measureType)
{
    if (measureType.compare(0, 3, "IFC") != 0)
        return {};
    std::string s = measureType.substr(3);
    auto pos = s.rfind("MEASURE");
    if (pos != std::string::npos)
    {
        s.replace(pos, 7, "UNIT");
        return s;
    }
    return {};
}

// Infer a display unit from a typed measure name (e.g. IFCTHERMALTRANSMITTANCEMEASURE)
// when the property's explicit Unit reference is empty.
static std::string InferUnitFromMeasureType(const std::string& measureType)
{
    static const std::unordered_map<std::string, std::string> kMap = {
        {"IFCLENGTHMEASURE", "m"},
        {"IFCPOSITIVELENGTHMEASURE", "m"},
        {"IFCNONNEGATIVELENGTHMEASURE", "m"},
        {"IFCDISTANCEMEASURE", "m"},
        {"IFCAREAMEASURE", "m\xC2\xB2"},
        {"IFCPOSITIVEAREAMEASURE", "m\xC2\xB2"},
        {"IFCVOLUMEMEASURE", "m\xC2\xB3"},
        {"IFCPOSITIVEVOLUMEMEASURE", "m\xC2\xB3"},
        {"IFCMASSMEASURE", "kg"},
        {"IFCPOSITIVEMASSMEASURE", "kg"},
        {"IFCTIMEMEASURE", "s"},
        {"IFCRATIOMEASURE", ""},
        {"IFCNORMALISEDRATIOMEASURE", ""},
        {"IFCPOSITIVERATIOMEASURE", ""},
        {"IFCCOUNTMEASURE", ""},
        {"IFCNUMERICMEASURE", ""},
        {"IFCPHMEASURE", ""},
        {"IFCPLANEANGLEMEASURE", "rad"},
        {"IFCPOSITIVEPLANEANGLEMEASURE", "rad"},
        {"IFCSOLIDANGLEMEASURE", "sr"},
        {"IFCTHERMALTRANSMITTANCEMEASURE", "W/(m\xC2\xB2\xC2\xB7K)"},
        {"IFCHEATFLUXDENSITYMEASURE", "W/m\xC2\xB2"},
        {"IFCPOWERMEASURE", "W"},
        {"IFCTEMPERATUREMEASURE", "\xC2\xB0" "C"},
        {"IFCTHERMODYNAMICTEMPERATUREMEASURE", "K"},
        {"IFCTHERMALRESISTANCEMEASURE", "m\xC2\xB2\xC2\xB7K/W"},
        {"IFCTHERMALCONDUCTIVITYMEASURE", "W/(m\xC2\xB7K)"},
        {"IFCTHERMALADMITTANCEMEASURE", "W/(m\xC2\xB2\xC2\xB7K)"},
        {"IFCTHERMALEXPANSIONCOEFFICIENTMEASURE", "1/K"},
        {"IFCTEMPERATUREGRADIENTMEASURE", "K/m"},
        {"IFCTEMPERATURERATEOFCHANGEMEASURE", "K/s"},
        {"IFCFREQUENCYMEASURE", "Hz"},
        {"IFCROTATIONALFREQUENCYMEASURE", "Hz"},
        {"IFCFORCEMEASURE", "N"},
        {"IFCPRESSUREMEASURE", "Pa"},
        {"IFCPOSITIVEPRESSUREMEASURE", "Pa"},
        {"IFCENERGYMEASURE", "J"},
        {"IFCHEATINGVALUEMEASURE", "J/kg"},
        {"IFCSPECIFICHEATCAPACITYMEASURE", "J/(kg\xC2\xB7K)"},
        {"IFCANGULARVELOCITYMEASURE", "rad/s"},
        {"IFCLINEARVELOCITYMEASURE", "m/s"},
        {"IFCACCELERATIONMEASURE", "m/s\xC2\xB2"},
        {"IFCILLUMINANCEMEASURE", "lx"},
        {"IFCLUMINOUSFLUXMEASURE", "lm"},
        {"IFCLUMINOUSINTENSITYMEASURE", "cd"},
        {"IFCLUMINOUSINTENSITYDISTRIBUTIONMEASURE", "cd/m\xC2\xB2"},
        {"IFCELECTRICCURRENTMEASURE", "A"},
        {"IFCELECTRICVOLTAGEMEASURE", "V"},
        {"IFCELECTRICRESISTANCEMEASURE", "\xCE\xA9"},
        {"IFCELECTRICCONDUCTANCEMEASURE", "S"},
        {"IFCELECTRICCAPACITANCEMEASURE", "F"},
        {"IFCELECTRICINDUCTANCEMEASURE", "H"},
        {"IFCELECTRICCHARGEMEASURE", "C"},
        {"IFCMAGNETICFLUXMEASURE", "Wb"},
        {"IFCMAGNETICFLUXDENSITYMEASURE", "T"},
        {"IFCABSORBEDDOSEMEASURE", "Gy"},
        {"IFCDOSEEQUIVALENTMEASURE", "Sv"},
        {"IFCRADIOACTIVITYMEASURE", "Bq"},
        {"IFCMASSDENSITYMEASURE", "kg/m\xC2\xB3"},
        {"IFCMASSFLOWRATEMEASURE", "kg/s"},
        {"IFCMASSPERLENGTHMEASURE", "kg/m"},
        {"IFCVOLUMETRICFLOWRATEMEASURE", "m\xC2\xB3/s"},
        {"IFCAREADENSITYMEASURE", "kg/m\xC2\xB2"},
        {"IFCTORQUEMEASURE", "N\xC2\xB7m"},
        {"IFCLINEARFORCEMEASURE", "N/m"},
        {"IFCPLANARFORCEMEASURE", "N/m"},
        {"IFCLINEARMOMENTMEASURE", "N\xC2\xB7m"},
        {"IFCLINEARSTIFFNESSMEASURE", "N/m"},
        {"IFCROTATIONALSTIFFNESSMEASURE", "N\xC2\xB7m/rad"},
        {"IFCMODULUSOFELASTICITYMEASURE", "Pa"},
        {"IFCSHEARMODULUSMEASURE", "Pa"},
        {"IFCMOMENTOFINERTIAMEASURE", "m\xE2\x81\xB4"},
        {"IFCSECTIONMODULUSMEASURE", "m\xC2\xB3"},
        {"IFCKINEMATICVISCOSITYMEASURE", "m\xC2\xB2/s"},
        {"IFCDYNAMICVISCOSITYMEASURE", "Pa\xC2\xB7s"},
        {"IFCMOLECULARWEIGHTMEASURE", "g/mol"},
        {"IFCSOUNDPOWERMEASURE", "W"},
        {"IFCSOUNDPRESSUREMEASURE", "Pa"},
        {"IFCMONETARYMEASURE", ""},
    };
    auto it = kMap.find(measureType);
    return (it != kMap.end()) ? it->second : std::string();
}

// Parse IFC unit entities (IfcSIUnit, IfcConversionBasedUnit, IfcDerivedUnit)
// and build model.unitMap keyed by unit expressID. Also parses IfcUnitAssignment
// to build model.projectUnits (UnitType -> display unit).
static void LoadIfcUnits(webifc::parsing::IfcLoader& loader, IFCModel& model)
{
    model.unitMap.clear();
    model.projectUnits.clear();

    // IfcSIUnit: Arg2=Prefix, Arg3=Name
    auto siUnitIDs = loader.GetExpressIDsWithType(webifc::schema::IFCSIUNIT);
    for (uint32_t uid : siUnitIDs)
    {
        loader.MoveToArgumentOffset(uid, 2);
        std::string prefix = ReadEnumArg(loader);
        loader.MoveToArgumentOffset(uid, 3);
        std::string name = ReadEnumArg(loader);

        std::string display = MapSiPrefix(prefix) + MapSiUnitName(name);
        if (display.empty())
            display = name;
        model.unitMap[uid] = display;
    }

    // IfcConversionBasedUnit: Arg2=Name(string)
    auto convUnitIDs = loader.GetExpressIDsWithType(webifc::schema::IFCCONVERSIONBASEDUNIT);
    for (uint32_t uid : convUnitIDs)
    {
        loader.MoveToArgumentOffset(uid, 2);
        std::string name = ReadOptionalStringArg(loader);
        if (name == "DEGREE")
            name = "\xC2\xB0";
        else if (name.empty())
            name = "unit";
        model.unitMap[uid] = name;
    }

    // IfcDerivedUnit: Arg2=Name(string, optional)
    auto derivedUnitIDs = loader.GetExpressIDsWithType(webifc::schema::IFCDERIVEDUNIT);
    for (uint32_t uid : derivedUnitIDs)
    {
        loader.MoveToArgumentOffset(uid, 2);
        std::string name = ReadOptionalStringArg(loader);
        if (name.empty())
        {
            loader.MoveToArgumentOffset(uid, 1);
            name = ReadEnumArg(loader);
        }
        if (name.empty())
            name = "derived unit";
        model.unitMap[uid] = name;
    }

    // IfcMonetaryUnit: Arg0=Currency (enum)
    auto monUnitIDs = loader.GetExpressIDsWithType(webifc::schema::IFCMONETARYUNIT);
    for (uint32_t uid : monUnitIDs)
    {
        loader.MoveToArgumentOffset(uid, 0);
        std::string currency = ReadEnumArg(loader);
        if (currency.empty())
            currency = "?";
        model.unitMap[uid] = currency;
    }

    // IfcUnitAssignment: Arg0=Units (set of unit refs) -> build UnitType -> unit map
    auto unitAssignmentIDs = loader.GetExpressIDsWithType(webifc::schema::IFCUNITASSIGNMENT);
    for (uint32_t uaID : unitAssignmentIDs)
    {
        loader.MoveToArgumentOffset(uaID, 0);
        auto unitOffsets = loader.GetSetArgument();
        for (uint32_t off : unitOffsets)
        {
            if (loader.GetTokenType(off) != webifc::parsing::IfcTokenType::REF)
                continue;
            uint32_t unitID = loader.GetRefArgument(off);
            if (!loader.IsValidExpressID(unitID))
                continue;

            uint32_t uType = loader.GetLineType(unitID);
            if (uType == webifc::schema::IFCMONETARYUNIT)
            {
                auto it = model.unitMap.find(unitID);
                if (it != model.unitMap.end())
                    model.projectUnits["MONETARYUNIT"] = it->second;
                continue;
            }
            if (uType != webifc::schema::IFCSIUNIT &&
                uType != webifc::schema::IFCCONVERSIONBASEDUNIT &&
                uType != webifc::schema::IFCDERIVEDUNIT)
                continue;

            // Arg 1 of all three unit types is UnitType enum
            loader.MoveToArgumentOffset(unitID, 1);
            std::string unitTypeName = ReadEnumArg(loader);
            if (unitTypeName.empty())
                continue;

            auto it = model.unitMap.find(unitID);
            if (it != model.unitMap.end())
                model.projectUnits[unitTypeName] = it->second;
        }
    }
}

// Parse IFC property sets attached to elements via IfcRelDefinesByProperties
// and store them in model.elementProperties keyed by element expressID.
static void LoadIfcProperties(webifc::parsing::IfcLoader& loader, IFCModel& model)
{
    model.elementProperties.clear();

    auto relIDs = loader.GetExpressIDsWithType(webifc::schema::IFCRELDEFINESBYPROPERTIES);
    for (uint32_t relID : relIDs)
    {
        // Arg 4 = RelatedObjects (set of element refs)
        loader.MoveToArgumentOffset(relID, 4);
        auto relatedOffsets = loader.GetSetArgument();
        if (relatedOffsets.empty())
            continue;

        std::vector<uint32_t> relatedObjects;
        relatedObjects.reserve(relatedOffsets.size());
        for (uint32_t off : relatedOffsets)
        {
            if (loader.GetTokenType(off) == webifc::parsing::IfcTokenType::REF)
                relatedObjects.push_back(loader.GetRefArgument(off));
        }
        if (relatedObjects.empty())
            continue;

        // Arg 5 = RelatingPropertyDefinition (ref)
        loader.MoveToArgumentOffset(relID, 5);
        uint32_t propDefID = loader.GetRefArgument();
        if (!loader.IsValidExpressID(propDefID))
            continue;

        uint32_t propDefType = loader.GetLineType(propDefID);
        if (propDefType != webifc::schema::IFCPROPERTYSET)
            continue;

        // Property set name (Arg 2)
        loader.MoveToArgumentOffset(propDefID, 2);
        std::string psName = ReadOptionalStringArg(loader);
        if (psName.empty())
            psName = "PropertySet";

        // Arg 4 = HasProperties (set of property refs)
        loader.MoveToArgumentOffset(propDefID, 4);
        auto propOffsets = loader.GetSetArgument();

        std::vector<uint32_t> propIDs;
        propIDs.reserve(propOffsets.size());
        for (uint32_t off : propOffsets)
        {
            if (loader.GetTokenType(off) == webifc::parsing::IfcTokenType::REF)
                propIDs.push_back(loader.GetRefArgument(off));
        }

        IFCPropertySet pset;
        pset.name = psName;

        for (uint32_t propID : propIDs)
        {
            if (!loader.IsValidExpressID(propID))
                continue;
            uint32_t propType = loader.GetLineType(propID);

            if (propType == webifc::schema::IFCPROPERTYSINGLEVALUE)
            {
                // Arg 0 = Name
                loader.MoveToArgumentOffset(propID, 0);
                std::string propName = ReadOptionalStringArg(loader);
                if (propName.empty())
                    propName = "Property";

                // Arg 2 = NominalValue
                loader.MoveToArgumentOffset(propID, 2);
                std::string inferredUnit;
                auto valTT = loader.GetTokenType();
                if (valTT == webifc::parsing::IfcTokenType::LABEL)
                {
                    loader.StepBack();
                    std::string measureType(loader.GetStringArgument());
                    inferredUnit = InferUnitFromMeasureType(measureType);
                    // Override with the project's unit for this measure type if available
                    std::string unitTypeName = MeasureTypeToUnitType(measureType);
                    if (!unitTypeName.empty())
                    {
                        auto puIt = model.projectUnits.find(unitTypeName);
                        if (puIt != model.projectUnits.end())
                            inferredUnit = puIt->second;
                    }
                    loader.MoveToArgumentOffset(propID, 2);
                }
                std::string valueStr = ReadIfcValueArg(loader);

                // Arg 3 = Unit (optional ref)
                loader.MoveToArgumentOffset(propID, 3);
                std::string unit;
                auto unitTT = loader.GetTokenType();
                if (unitTT == webifc::parsing::IfcTokenType::REF)
                {
                    loader.StepBack();
                    uint32_t unitID = loader.GetRefArgument();
                    auto uIt = model.unitMap.find(unitID);
                    if (uIt != model.unitMap.end())
                        unit = uIt->second;
                    else
                        unit = "*";
                }
                if (unit.empty() && !inferredUnit.empty())
                    unit = inferredUnit;

                pset.properties.push_back({propName, valueStr, unit});
            }
            else if (propType == webifc::schema::IFCPROPERTYENUMERATEDVALUE)
            {
                loader.MoveToArgumentOffset(propID, 0);
                std::string propName = ReadOptionalStringArg(loader);
                if (propName.empty())
                    propName = "Property";
                pset.properties.push_back({propName, "(enumerated)", {}});
            }
            else if (propType == webifc::schema::IFCPROPERTYBOUNDEDVALUE)
            {
                loader.MoveToArgumentOffset(propID, 0);
                std::string propName = ReadOptionalStringArg(loader);
                if (propName.empty())
                    propName = "Property";
                pset.properties.push_back({propName, "(bounded)", {}});
            }
            else if (propType == webifc::schema::IFCPROPERTYLISTVALUE)
            {
                loader.MoveToArgumentOffset(propID, 0);
                std::string propName = ReadOptionalStringArg(loader);
                if (propName.empty())
                    propName = "Property";
                pset.properties.push_back({propName, "(list)", {}});
            }
        }

        // Attach the parsed property set to every related element
        for (uint32_t elemID : relatedObjects)
        {
            model.elementProperties[elemID].push_back(pset);
        }
    }
}

static bool LoadIfcGeometry(const wchar_t* filePath, IFCModel& model, HWND listWin = nullptr)
{
    // Silence spdlog unless WLX_IFC_LOG environment variable is set
    if (!GetEnvironmentVariableA("WLX_IFC_LOG", nullptr, 0))
        spdlog::set_level(spdlog::level::off);

    model.deleteTextures();
    model.clear();

    std::string content;
    ZipResourceMap zipResources;

    // Detect .ifczip by extension
    std::filesystem::path fpath(filePath);
    std::string ext = fpath.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(tolower(c)); });

    if (ext == ".ifczip")
    {
        if (!ExtractIfcZip(filePath, content, zipResources))
            return false;
    }
    else
    {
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
        file.close();
    }

    // Set up web-ifc loader (single-threaded: parsing + extraction)
    webifc::schema::IfcSchemaManager schemaManager;
    webifc::parsing::IfcLoader mainLoader(
        ifc_shared::TAPE_SIZE, ifc_shared::MEMORY_LIMIT,
        ifc_shared::LINEWRITER_BUF, schemaManager);

    mainLoader.LoadFile([&](char* dest, size_t sourceOffset, size_t destSize) -> uint32_t {
        if (sourceOffset >= content.size())
            return 0;
        uint32_t length = static_cast<uint32_t>(
            (std::min)(content.size() - sourceOffset, destSize));
        memcpy(dest, &content[sourceOffset], length);
        return length;
    });

    // ---- Collect element IDs from all types (single-threaded) ----
    size_t totalElements = 0;
    auto typeBatches = ifc_shared::CollectTypeBatches(
        schemaManager, mainLoader, totalElements);

    // ---- Establish shared coordination matrix once (no redundant work) ----
    // We compute the coordination matrix from the first element with geometry
    // and keep that element's meshes, so workers can reuse the same matrix
    // without re-processing it.
    glm::dmat4 coordinationMatrix(1.0);
    uint32_t seededExpressID = 0;
    bool hasCoordinationMatrix = false;
    {
        auto coordProc = ifc_shared::CreateProcessor(
            mainLoader, schemaManager, /*coordinateToOrigin=*/true);
        std::unordered_map<uint32_t, RawGeomData> seedCache;

        for (const auto& tb : typeBatches)
        {
            bool found = false;
            std::string typeName(schemaManager.IfcTypeCodeToType(tb.type));
            for (auto id : tb.ids)
            {
                webifc::geometry::IfcFlatMesh flatMesh;
                try { flatMesh = coordProc.GetFlatMesh(id); }
                catch (...) { continue; }

                if (flatMesh.geometries.empty())
                    continue;

                coordinationMatrix = coordProc.GetCoordinationMatrix();
                hasCoordinationMatrix = true;
                seededExpressID = id;

                // Keep this geometry so we don't process it again in workers.
                CollectFlatMesh(coordProc, id, tb.type, typeName, model, seedCache);
                found = true;
                break;
            }
            if (found)
                break;
        }
    }

    // ---- Parallel geometry processing ----
    unsigned int numWorkers = std::max(1u, std::thread::hardware_concurrency());
    if (numWorkers > ifc_shared::MAX_WORKERS)
        numWorkers = ifc_shared::MAX_WORKERS;

    // Partition elements round-robin across workers
    struct PerWorker {
        std::vector<std::pair<uint32_t, uint32_t>> work; // (type, expressID)
        IFCModel localModel;
        std::unordered_map<uint32_t, RawGeomData> geomCache;
    };
    std::vector<PerWorker> perWorker(numWorkers);

    auto partitioned = ifc_shared::PartitionWork(typeBatches, numWorkers);
    for (unsigned int w = 0; w < numWorkers; w++)
    {
        for (auto& item : partitioned[w])
        {
            if (hasCoordinationMatrix && item.second == seededExpressID)
                continue;
            perWorker[w].work.push_back(item);
        }
    }

    std::atomic<size_t> processedCount{0};
    std::atomic<int> lastReportedPct{-1};
    const bool reportProgress = (listWin != nullptr && totalElements > 0);
    std::vector<std::exception_ptr> workerExceptions(numWorkers);

    // Build worker functions
    std::vector<std::function<void()>> workerFns(numWorkers);
    for (unsigned int w = 0; w < numWorkers; w++)
    {
        workerFns[w] = [&, w]()
        {
            try
            {
                // Clone the main loader — shares parsed data (no redundant
                // parsing, no duplicate tape) while giving each worker its
                // own cursor for thread-safe concurrent reads.
                std::unique_ptr<webifc::parsing::IfcLoader> wLoader(mainLoader.Clone());

                auto wProc = ifc_shared::CreateProcessor(
                    *wLoader, schemaManager, /*coordinateToOrigin=*/false);
                if (hasCoordinationMatrix)
                    wProc.SetCoordinationMatrix(coordinationMatrix);

                for (auto& [type, expressID] : perWorker[w].work)
                {
                    std::string typeName(schemaManager.IfcTypeCodeToType(type));
                    CollectFlatMesh(wProc, expressID, type, typeName,
                                    perWorker[w].localModel,
                                    perWorker[w].geomCache);

                    size_t done = ++processedCount;
                    if (reportProgress && totalElements > 0)
                    {
                        int pct = static_cast<int>(done * 100 / totalElements);
                        int expected = lastReportedPct.load();
                        if (pct / 5 != expected / 5 &&
                            lastReportedPct.compare_exchange_strong(expected, pct))
                        {
                            PostMessageW(GetParent(listWin), WM_COMMAND,
                                         MAKELONG(pct, itm_percent),
                                         (LPARAM)listWin);
                        }
                    }
                }
            }
            catch (const std::bad_alloc&)
            {
                // Worker out of memory — keep whatever was collected
            }
            catch (...)
            {
                workerExceptions[w] = std::current_exception();
            }
        };

    }

    ifc_shared::LaunchAndWaitWorkers(std::move(workerFns), workerExceptions);

    // ---- Merge per-worker models ----
    for (auto& pw : perWorker)
    {
        for (auto& mesh : pw.localModel.meshes)
            model.meshes.push_back(std::move(mesh));
        model.bboxMin = glm::min(model.bboxMin, pw.localModel.bboxMin);
        model.bboxMax = glm::max(model.bboxMax, pw.localModel.bboxMax);
    }

    // Signal 100 % progress
    if (reportProgress && totalElements > 0)
    {
        PostMessageW(GetParent(listWin), WM_COMMAND,
                     MAKELONG(100, itm_percent), (LPARAM)listWin);
    }

    // Fallback: if no geometry was found via element instances, try type products
    // (e.g. IFCBOILERTYPE with IFCREPRESENTATIONMAP but no placed instance).
    // Use the main loader (single-threaded).
    if (model.meshes.empty())
    {
        try
        {
            // Create a temporary processor from the main loader
            auto fallbackProc = ifc_shared::CreateProcessor(
                mainLoader, schemaManager, /*coordinateToOrigin=*/true);
            std::unordered_map<uint32_t, RawGeomData> fallbackCache;

            auto repMapIDs = mainLoader.GetExpressIDsWithType(
                webifc::schema::IFCREPRESENTATIONMAP);
            std::string fallbackType(schemaManager.IfcTypeCodeToType(
                webifc::schema::IFCREPRESENTATIONMAP));
            for (auto repMapID : repMapIDs)
                CollectFlatMesh(fallbackProc, repMapID,
                                webifc::schema::IFCREPRESENTATIONMAP,
                                fallbackType, model, fallbackCache);
        } // end try
        catch (const std::bad_alloc&) {}
    }

    // --- Parse texture maps and assign UV data to meshes ---
    std::wstring ifcDir;
    {
        std::filesystem::path p(filePath);
        ifcDir = p.parent_path().wstring();
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const ZipResourceMap* pZipRes = zipResources.empty() ? nullptr : &zipResources;
    auto texMaps = ParseTextureMaps(mainLoader, ifcDir, content, pZipRes);
    ApplyTextureMaps(texMaps, model);

    // --- Parse indexed colour maps (per-face colours) ---
    ApplyColourMaps(mainLoader, model);

    // --- Parse IFC property sets for hover popup ---
    try
    {
        LoadIfcUnits(loader, model);
        LoadIfcProperties(loader, model);
    }
    catch (const std::bad_alloc&) {}
    catch (...) {}

    CoUninitialize();

    // Release the (potentially large) file content buffer
    content.clear();
    content.shrink_to_fit();

    model.computeBounds();
    model.computeMeshBounds();

    // Detect sharp edges across all meshes (cross-mesh aware).
    ComputeSharpEdges(model);

    return !model.meshes.empty();
}

/* ------------------------------------------------------------------ */
/*  Per-window state                                                  */
/* ------------------------------------------------------------------ */

struct PluginState
{
    IFCModel model;

    // OpenGL context
    HGLRC hGLRC = nullptr;
    HDC   hDC   = nullptr;

    // Appearance
    bool darkMode = true;
    // Visual mode cycled by key G: 0=faces only, 1=faces+sharp edges, 2=wireframe, 3=faces+all edges.
    uint8_t visMode = 0;
    bool ortho = false;

    // Camera
    float rotX = 30.0f, rotY = -45.0f;
    float zoom = 1.0f;
    float panX = 0.0f, panY = 0.0f;
    int   width = 1, height = 1;

    // Drag state
    bool  dragging = false;
    int   dragButton = 0; // 1=left, 2=middle, 3=right
    POINT dragStart{};
    float dragRotX = 0, dragRotY = 0;
    float dragPanX = 0, dragPanY = 0;

    // Background loading
    std::thread loadThread;
    // Load state: 0 = running, 1 = cancel requested (destroyer owns cleanup),
    //             2 = thread done (thread posted message, UI owns cleanup)
    std::atomic<int> loadState{0};
    std::atomic<uint32_t> loadGen{0}; // generation counter to discard stale messages
    bool loading = false;    // true while background thread is running
    bool loadFailed = false; // true if loading finished with no geometry

    // Status bar (toggled by key S)
    bool showStatusBar = false;
    double loadTimeMs = 0.0;
    uint64_t peakMemory = 0;
    uint32_t elementCount = 0;
    uint32_t vertexCount = 0;
    uint32_t triangleCount = 0;

    // Hover/entity inspection
    size_t hoveredMeshIndex = SIZE_MAX;
    bool showPopup = false;            // show property popup on hover (toggle with 'B')
    POINT cursorPos{};
};

/* ------------------------------------------------------------------ */
/*  Statistics helpers                                                */
/* ------------------------------------------------------------------ */

static void ComputeModelStatistics(PluginState* s)
{
    uint32_t vertexCount = 0;
    uint32_t triangleCount = 0;
    uint32_t elementCount = 0;

    for (const auto& mesh : s->model.meshes)
    {
        if (mesh.isPolyline)
        {
            elementCount++;
        }
        else if (!mesh.indices.empty())
        {
            elementCount++;
            vertexCount += static_cast<uint32_t>(mesh.vertices.size() / 6); // 6 floats per vertex (x,y,z, nx,ny,nz)
            triangleCount += static_cast<uint32_t>(mesh.indices.size() / 3);
        }
    }

    s->vertexCount = vertexCount;
    s->triangleCount = triangleCount;
    s->elementCount = elementCount;
}

// Per-mesh sharp-edge + all-edge detection.
// Boundary edges (count==1) are included as sharp — they cover both
// mesh-perimeter edges and cross-mesh edges (e.g. cube faces).
// No position quantization or global map needed.
static void ComputeSharpEdges(IFCModel& model)
{
    constexpr double kSharpAngleDeg = 60.0;
    const double kSharpCos = std::cos(glm::radians(kSharpAngleDeg));

    for (auto& mesh : model.meshes)
    {
        if (mesh.isPolyline || mesh.vertices.empty() || mesh.indices.empty())
            continue;

        size_t vertCount = mesh.vertices.size() / 6;
        size_t triCount = mesh.indices.size() / 3;

        struct EdgeInfo { glm::dvec3 normal{0,0,0}; uint32_t count = 0; bool sharp = false; };
        std::unordered_map<uint64_t, EdgeInfo> edgeMap;
        edgeMap.reserve(triCount * 2);

        for (size_t t = 0; t < triCount; ++t)
        {
            uint32_t i0 = mesh.indices[t * 3 + 0];
            uint32_t i1 = mesh.indices[t * 3 + 1];
            uint32_t i2 = mesh.indices[t * 3 + 2];
            if (i0 >= vertCount || i1 >= vertCount || i2 >= vertCount)
                continue;

            glm::dvec3 p0(mesh.vertices[i0 * 6 + 0], mesh.vertices[i0 * 6 + 1], mesh.vertices[i0 * 6 + 2]);
            glm::dvec3 p1(mesh.vertices[i1 * 6 + 0], mesh.vertices[i1 * 6 + 1], mesh.vertices[i1 * 6 + 2]);
            glm::dvec3 p2(mesh.vertices[i2 * 6 + 0], mesh.vertices[i2 * 6 + 1], mesh.vertices[i2 * 6 + 2]);
            glm::dvec3 fn = glm::cross(p1 - p0, p2 - p0);

            auto addEdge = [&](uint32_t a, uint32_t b)
            {
                uint64_t key = (static_cast<uint64_t>(std::min(a, b)) << 32)
                             | static_cast<uint64_t>(std::max(a, b));
                auto& e = edgeMap[key];
                if (e.count == 0)
                {
                    e.normal = fn;
                }
                else
                {
                    double lenSq1 = glm::dot(e.normal, e.normal);
                    double lenSq2 = glm::dot(fn, fn);
                    if (lenSq1 > 1e-20 && lenSq2 > 1e-20)
                    {
                        double d = glm::dot(glm::normalize(e.normal),
                                            glm::normalize(fn));
                        if (d < kSharpCos)
                            e.sharp = true;
                    }
                }
                e.count++;
            };
            addEdge(i0, i1);
            addEdge(i1, i2);
            addEdge(i2, i0);
        }

        mesh.edgeIndices.clear();
        mesh.allEdgeIndices.clear();
        mesh.edgeIndices.reserve(edgeMap.size() * 2);
        mesh.allEdgeIndices.reserve(edgeMap.size() * 2);

        for (const auto& kv : edgeMap)
        {
            const auto& e = kv.second;
            uint32_t a = static_cast<uint32_t>(kv.first >> 32);
            uint32_t b = static_cast<uint32_t>(kv.first & 0xffffffffu);

            // All deduplicated edges go to allEdgeIndices (visMode 3).
            mesh.allEdgeIndices.push_back(a);
            mesh.allEdgeIndices.push_back(b);

            // Sharp edges: boundary (count==1) OR interior diverging (count>=2 && sharp).
            if (e.count == 1 || e.sharp)
            {
                mesh.edgeIndices.push_back(a);
                mesh.edgeIndices.push_back(b);
            }
        }
    }
}

static uint64_t QueryWorkingSetBytes()
{
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(),
                             reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                             sizeof(pmc)))
    {
        return static_cast<uint64_t>(pmc.WorkingSetSize);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/*  OpenGL helpers                                                    */
/* ------------------------------------------------------------------ */

static void SetupProjection(PluginState* s)
{
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();

    double aspect = (s->height > 0) ? static_cast<double>(s->width) / s->height : 1.0;
    double dist = s->model.radius * 3.0 / s->zoom;
    double nearP = dist * 0.01;
    double farP  = dist * 100.0;

    if (s->ortho)
    {
        double halfH = dist * tan(glm::radians(22.5));
        double halfW = halfH * aspect;
        glOrtho(-halfW, halfW, -halfH, halfH, nearP, farP);
    }
    else
    {
        gluPerspective(45.0, aspect, nearP, farP);
    }

    glMatrixMode(GL_MODELVIEW);
}

static void RenderStatusBar(HWND hwnd, PluginState* s)
{
    const int sbHeight = 23;
    int sbTop = s->height - sbHeight;
    if (sbTop < 0) sbTop = 0;

    // Get DC for this window and render text overlay
    HDC hdc = GetDC(hwnd);
    if (!hdc) return;

    // Background
    HBRUSH sbBg = CreateSolidBrush(
        s->darkMode ? RGB(45, 45, 45) : RGB(240, 240, 240));
    RECT sbRect = {0, sbTop, s->width, s->height};
    FillRect(hdc, &sbRect, sbBg);
    DeleteObject(sbBg);

    // Top border line
    HPEN sbPen = CreatePen(PS_SOLID, 1,
        s->darkMode ? RGB(80, 80, 80) : RGB(180, 180, 180));
    HPEN oldPen = (HPEN)SelectObject(hdc, sbPen);
    MoveToEx(hdc, 0, sbTop, nullptr);
    LineTo(hdc, s->width, sbTop);
    SelectObject(hdc, oldPen);
    DeleteObject(sbPen);

    // Font
    HFONT hFont = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    HFONT oldFont = (HFONT)SelectObject(hdc, hFont);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc,
        s->darkMode ? RGB(200, 200, 200) : RGB(60, 60, 60));

    wchar_t buf[256];

    // Left side: Elements, Vertices, Triangles
    RECT leftRect = {8, sbTop, s->width / 2, s->height};
    int len = swprintf_s(buf, L"Elements: %u  |  Vertices: %u  |  Triangles: %u",
        s->elementCount, s->vertexCount, s->triangleCount);
    DrawTextW(hdc, buf, -1, &leftRect,
        DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    // Right side: Peak Memory, Load Time
    RECT rightRect = {s->width / 2, sbTop, s->width - 8, s->height};
    double memMB = s->peakMemory / (1024.0 * 1024.0);
    swprintf_s(buf, L"Peak Memory: %.1f MB  |  Load Time: %.1f ms",
        memMB, s->loadTimeMs);
    DrawTextW(hdc, buf, -1, &rightRect,
        DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_RIGHT);

    SelectObject(hdc, oldFont);
    ReleaseDC(hwnd, hdc);
}

static void RenderScene(HWND hwnd, PluginState* s, HDC overlayDC = nullptr)
{
    wglMakeCurrent(s->hDC, s->hGLRC);

    glViewport(0, 0, s->width, s->height);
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

    // Upload any pending textures (must happen in GL context)
    for (auto& mesh : s->model.meshes)
    {
        if (!mesh.pendingPixels.empty() && mesh.glTexID == 0)
        {
            GLuint tex = 0;
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA,
                         mesh.pendingTexW, mesh.pendingTexH, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, mesh.pendingPixels.data());
            mesh.glTexID = tex;
            mesh.pendingPixels.clear();
            mesh.pendingPixels.shrink_to_fit();
        }
    }

    const bool wireframe = (s->visMode == 2);
    const bool showSharpEdges = (s->visMode == 1);
    const bool showAllEdges = (s->visMode == 3);

    glPolygonMode(GL_FRONT_AND_BACK, wireframe ? GL_LINE : GL_FILL);
    if (wireframe)
        glLineWidth(1.0f);
    if (!wireframe)
    {
        // Keep filled surfaces slightly behind to reduce edge z-fighting.
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(1.0f, 1.0f);
    }

    // Draw meshes
    for (size_t mi = 0; mi < s->model.meshes.size(); mi++)
    {
        const auto& mesh = s->model.meshes[mi];
        if (mesh.vertices.empty())
            continue;

        if (mesh.isPolyline)
        {
            // Render polyline/curve geometry as GL_LINE_STRIP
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

        if (hasTexture)
        {
            glEnable(GL_TEXTURE_2D);
            glBindTexture(GL_TEXTURE_2D, mesh.glTexID);
            // Let texture modulate with the lighting color
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        }

        bool hasVertColors = !mesh.vertexColors.empty();

        if (hasVertColors)
            glEnableClientState(GL_COLOR_ARRAY);
        else
            glColor4fv(mesh.color);

        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_NORMAL_ARRAY);
        glVertexPointer(3, GL_FLOAT, 6 * sizeof(float), mesh.vertices.data());
        glNormalPointer(GL_FLOAT, 6 * sizeof(float), mesh.vertices.data() + 3);

        if (hasVertColors)
            glColorPointer(4, GL_FLOAT, 0, mesh.vertexColors.data());

        if (hasTexture)
        {
            glEnableClientState(GL_TEXTURE_COORD_ARRAY);
            glTexCoordPointer(2, GL_FLOAT, 0, mesh.texCoords.data());
        }

        glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(mesh.indices.size()),
                       GL_UNSIGNED_INT, mesh.indices.data());

        if (hasTexture)
            glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        if (hasVertColors)
            glDisableClientState(GL_COLOR_ARRAY);
        glDisableClientState(GL_NORMAL_ARRAY);
        glDisableClientState(GL_VERTEX_ARRAY);

        if (hasTexture)
        {
            glBindTexture(GL_TEXTURE_2D, 0);
            glDisable(GL_TEXTURE_2D);
        }
    }

    if (showSharpEdges || showAllEdges)
    {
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

        if (s->darkMode)
            glColor4f(0.08f, 0.08f, 0.08f, 1.0f);
        else
            glColor4f(0.22f, 0.22f, 0.22f, 1.0f);

        for (const auto& mesh : s->model.meshes)
        {
            if (mesh.isPolyline || mesh.vertices.empty())
                continue;

            const auto& indices = showSharpEdges ? mesh.edgeIndices : mesh.allEdgeIndices;
            if (indices.empty())
                continue;

            glEnableClientState(GL_VERTEX_ARRAY);
            glVertexPointer(3, GL_FLOAT, 6 * sizeof(float), mesh.vertices.data());
            glDrawElements(GL_LINES, static_cast<GLsizei>(indices.size()),
                           GL_UNSIGNED_INT, indices.data());
            glDisableClientState(GL_VERTEX_ARRAY);
        }

        glDisable(GL_POLYGON_OFFSET_LINE);
        glDepthMask(GL_TRUE);
        glEnable(GL_BLEND);
    }

    // ---- Hover highlight overlay (green semi-transparent) ----
    if (s->hoveredMeshIndex != SIZE_MAX && s->hoveredMeshIndex < s->model.meshes.size())
    {
        const auto& hmesh = s->model.meshes[s->hoveredMeshIndex];
        if (!hmesh.vertices.empty() && !hmesh.indices.empty() && !hmesh.isPolyline)
        {
            glDisable(GL_LIGHTING);
            glEnable(GL_POLYGON_OFFSET_FILL);
            glPolygonOffset(-1.0f, -1.0f);
            glDepthFunc(GL_LEQUAL);

            // Semi-transparent green fill
            glColor4f(0.0f, 1.0f, 0.0f, 0.25f);
            glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
            glEnableClientState(GL_VERTEX_ARRAY);
            glVertexPointer(3, GL_FLOAT, 6 * sizeof(float), hmesh.vertices.data());
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(hmesh.indices.size()),
                           GL_UNSIGNED_INT, hmesh.indices.data());
            glDisableClientState(GL_VERTEX_ARRAY);

            // Wireframe outline in darker green
            glColor4f(0.0f, 0.78f, 0.0f, 0.7f);
            glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
            glLineWidth(2.0f);
            glEnableClientState(GL_VERTEX_ARRAY);
            glVertexPointer(3, GL_FLOAT, 6 * sizeof(float), hmesh.vertices.data());
            glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(hmesh.indices.size()),
                           GL_UNSIGNED_INT, hmesh.indices.data());
            glDisableClientState(GL_VERTEX_ARRAY);
            glLineWidth(1.0f);

            glDisable(GL_POLYGON_OFFSET_FILL);
            glDepthFunc(GL_LESS);
            glEnable(GL_LIGHTING);
            glPolygonMode(GL_FRONT_AND_BACK, s->wireframe ? GL_LINE : GL_FILL);
        }
    }

    glDisable(GL_LIGHTING);
    glDisable(GL_DEPTH_TEST);

    SwapBuffers(s->hDC);

    // Render status bar overlay if enabled
    if (s->showStatusBar)
        RenderStatusBar(hwnd, s);

    // ---- GDI popup overlay for entity properties ----
    if (overlayDC && s->showPopup && s->hoveredMeshIndex != SIZE_MAX &&
        s->hoveredMeshIndex < s->model.meshes.size())
    {
        const auto& hmesh = s->model.meshes[s->hoveredMeshIndex];
        const int popupW = 320;
        const int lineH = 16;
        const int pad = 8;

        size_t triCount = hmesh.indices.size() / 3;
        size_t vertCount = hmesh.vertices.size() / 6;
        bool hasVCol = !hmesh.vertexColors.empty();

        // Collect property lines to display
        std::vector<std::wstring> lines;
        {
            std::array<wchar_t, 256> buf;
            swprintf_s(buf.data(), buf.size(), L"%hs (#%u)",
                       hmesh.elementType.c_str(), hmesh.expressID);
            lines.push_back(buf.data());

            if (hmesh.isPolyline)
                swprintf_s(buf.data(), buf.size(), L"Type: Polyline  |  Vertices: %zu  |  Mesh: %zu / %zu",
                           vertCount, s->hoveredMeshIndex + 1, s->model.meshes.size());
            else
                swprintf_s(buf.data(), buf.size(), L"Triangles: %zu  |  Vertices: %zu  |  Mesh: %zu / %zu",
                           triCount, vertCount, s->hoveredMeshIndex + 1, s->model.meshes.size());
            lines.push_back(buf.data());

            swprintf_s(buf.data(), buf.size(), L"Color: (%.2f, %.2f, %.2f, %.2f)%s",
                       hmesh.color[0], hmesh.color[1], hmesh.color[2], hmesh.color[3],
                       hasVCol ? L" + per-vertex" : L"");
            lines.push_back(buf.data());

            // IFC property sets
            auto it = s->model.elementProperties.find(hmesh.expressID);
            if (it != s->model.elementProperties.end() && !it->second.empty())
            {
                // Count total properties and limit what we display
                size_t totalProps = 0;
                for (const auto& pset : it->second)
                    totalProps += pset.properties.size();
                const size_t maxProperties = 80;
                size_t shownProps = 0;
                bool truncated = false;

                lines.push_back(L"---");
                for (const auto& pset : it->second)
                {
                    if (truncated) break;

                    std::wstring psetName = Utf8ToWide(pset.name);
                    swprintf_s(buf.data(), buf.size(), L"PSet: %s", psetName.c_str());
                    lines.push_back(buf.data());

                    for (const auto& prop : pset.properties)
                    {
                        if (shownProps >= maxProperties)
                        {
                            truncated = true;
                            break;
                        }
                        shownProps++;

                        std::wstring pname = Utf8ToWide(prop.name);
                        std::wstring pval = Utf8ToWide(prop.value);
                        std::wstring punit = Utf8ToWide(prop.unit);
                        if (!punit.empty())
                            swprintf_s(buf.data(), buf.size(), L"  %s: %s %s",
                                       pname.c_str(), pval.c_str(), punit.c_str());
                        else
                            swprintf_s(buf.data(), buf.size(), L"  %s: %s",
                                       pname.c_str(), pval.c_str());
                        lines.push_back(buf.data());
                    }
                }

                if (truncated)
                {
                    size_t remaining = totalProps - shownProps;
                    swprintf_s(buf.data(), buf.size(), L"... and %zu more", remaining);
                    lines.push_back(buf.data());
                }
            }
        }

        // Cap popup height and indicate clipping with a final "..." line
        int maxH = s->height - 24;
        if (maxH < 80) maxH = 80;
        int maxVisibleLines = (maxH - 2 * pad) / lineH;
        if (maxVisibleLines < 4) maxVisibleLines = 4;
        bool heightClipped = (static_cast<int>(lines.size()) > maxVisibleLines);
        if (heightClipped)
        {
            lines.resize(static_cast<size_t>(maxVisibleLines) - 1);
            lines.push_back(L"...");
        }

        int popupH = pad * 2 + static_cast<int>(lines.size()) * lineH + 4;
        if (popupH > maxH) popupH = maxH;

        int px = s->cursorPos.x + 16;
        int py = s->cursorPos.y + 16;
        if (px + popupW > s->width)  px = s->cursorPos.x - popupW - 8;
        if (py + popupH > s->height) py = s->cursorPos.y - popupH - 8;
        if (px < 4) px = 4;
        if (py < 4) py = 4;

        RECT popupRect = {px, py, px + popupW, py + popupH};

        HBRUSH bgBrush = CreateSolidBrush(s->darkMode ? RGB(35, 35, 45) : RGB(255, 255, 248));
        HPEN borderPen = CreatePen(PS_SOLID, 1, s->darkMode ? RGB(80, 180, 80) : RGB(0, 140, 0));
        HBRUSH oldBr = (HBRUSH)SelectObject(overlayDC, bgBrush);
        HPEN oldPen = (HPEN)SelectObject(overlayDC, borderPen);
        Rectangle(overlayDC, popupRect.left, popupRect.top, popupRect.right, popupRect.bottom);
        SelectObject(overlayDC, oldBr);
        SelectObject(overlayDC, oldPen);
        DeleteObject(bgBrush);
        DeleteObject(borderPen);

        auto hFont = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        auto oldFont = (HFONT)SelectObject(overlayDC, hFont);
        SetBkMode(overlayDC, TRANSPARENT);
        SetTextColor(overlayDC, s->darkMode ? RGB(220, 220, 220) : RGB(30, 30, 30));

        RECT textRect = {px + pad, py + pad, px + popupW - pad, py + popupH - pad};
        for (const auto& line : lines)
        {
            if (textRect.top + lineH > popupRect.bottom - pad)
                break;
            DrawTextW(overlayDC, line.c_str(), static_cast<int>(line.size()), &textRect,
                      DT_TOP | DT_LEFT | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
            textRect.top += lineH;
        }

        SelectObject(overlayDC, oldFont);
    }
}

/* ------------------------------------------------------------------ */
/*  GL context setup / teardown                                       */
/* ------------------------------------------------------------------ */

static bool CreateGLContext(HWND hwnd, PluginState* s)
{
    s->hDC = GetDC(hwnd);
    if (!s->hDC)
        return false;

    PIXELFORMATDESCRIPTOR pfd{};
    pfd.nSize      = sizeof(pfd);
    pfd.nVersion   = 1;
    pfd.dwFlags    = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pfd.cStencilBits = 8;
    pfd.iLayerType = PFD_MAIN_PLANE;

    int fmt = ChoosePixelFormat(s->hDC, &pfd);
    if (!fmt || !SetPixelFormat(s->hDC, fmt, &pfd))
    {
        ReleaseDC(hwnd, s->hDC);
        s->hDC = nullptr;
        return false;
    }

    s->hGLRC = wglCreateContext(s->hDC);
    if (!s->hGLRC)
    {
        ReleaseDC(hwnd, s->hDC);
        s->hDC = nullptr;
        return false;
    }

    wglMakeCurrent(s->hDC, s->hGLRC);
    return true;
}

static void DestroyGLContext(HWND hwnd, PluginState* s)
{
    if (s->hGLRC)
    {
        wglMakeCurrent(nullptr, nullptr);
        wglDeleteContext(s->hGLRC);
        s->hGLRC = nullptr;
    }
    if (s->hDC)
    {
        ReleaseDC(hwnd, s->hDC);
        s->hDC = nullptr;
    }
}

/* ------------------------------------------------------------------ */
/*  Camera reset helper                                               */
/* ------------------------------------------------------------------ */

static void ResetCamera(PluginState* s)
{
    s->rotX = 30.0f;
    s->rotY = -45.0f;
    s->zoom = 1.0f;
    s->panX = 0.0f;
    s->panY = 0.0f;
}

// Ray-AABB intersection (slab test). Returns true and sets tMin if the ray
// intersects the AABB; otherwise returns false.
static bool RayAABBIntersect(const glm::dvec3& origin, const glm::dvec3& dir,
                              const glm::dvec3& bmin, const glm::dvec3& bmax,
                              double& tMin)
{
    double tmin = -1e30, tmax = 1e30;
    for (int i = 0; i < 3; i++)
    {
        double o = (i == 0) ? origin.x : (i == 1) ? origin.y : origin.z;
        double d = (i == 0) ? dir.x : (i == 1) ? dir.y : dir.z;
        double lo = (i == 0) ? bmin.x : (i == 1) ? bmin.y : bmin.z;
        double hi = (i == 0) ? bmax.x : (i == 1) ? bmax.y : bmax.z;
        if (std::abs(d) < 1e-12)
        {
            if (o < lo || o > hi)
                return false;
        }
        else
        {
            double invD = 1.0 / d;
            double t1 = (lo - o) * invD;
            double t2 = (hi - o) * invD;
            if (t1 > t2) std::swap(t1, t2);
            if (t1 > tmin) tmin = t1;
            if (t2 < tmax) tmax = t2;
            if (tmin > tmax) return false;
        }
    }
    tMin = tmin;
    return true;
}

// Hit-test all meshes against the screen-space cursor position.
// Uses gluUnProject to construct a world-space ray, then tests each mesh AABB.
// Returns the index of the closest hit mesh or SIZE_MAX if none.
static size_t HitTest(PluginState* s, int screenX, int screenY)
{
    if (s->model.meshes.empty())
        return SIZE_MAX;

    wglMakeCurrent(s->hDC, s->hGLRC);

    GLint viewport[4];
    GLdouble proj[16], modelview[16];
    glGetIntegerv(GL_VIEWPORT, viewport);
    glGetDoublev(GL_PROJECTION_MATRIX, proj);
    glGetDoublev(GL_MODELVIEW_MATRIX, modelview);

    GLdouble winX = static_cast<GLdouble>(screenX);
    GLdouble winY = static_cast<GLdouble>(viewport[3] - screenY); // flip Y

    GLdouble nearX, nearY, nearZ, farX, farY, farZ;
    gluUnProject(winX, winY, 0.0, modelview, proj, viewport, &nearX, &nearY, &nearZ);
    gluUnProject(winX, winY, 1.0, modelview, proj, viewport, &farX, &farY, &farZ);

    glm::dvec3 origin(nearX, nearY, nearZ);
    glm::dvec3 dir = glm::dvec3(farX - nearX, farY - nearY, farZ - nearZ);
    double dirLen = glm::length(dir);
    if (dirLen < 1e-12)
        return SIZE_MAX;
    dir /= dirLen;

    size_t bestIdx = SIZE_MAX;
    double bestDist = 1e30;

    for (size_t i = 0; i < s->model.meshes.size(); i++)
    {
        const auto& mesh = s->model.meshes[i];
        if (mesh.vertices.empty())
            continue;
        double t;
        if (RayAABBIntersect(origin, dir, mesh.bboxMin, mesh.bboxMax, t))
        {
            if (t > 0.0 && t < bestDist)
            {
                bestDist = t;
                bestIdx = i;
            }
        }
    }

    return bestIdx;
}

/* ------------------------------------------------------------------ */
/*  Window procedure                                                  */
/* ------------------------------------------------------------------ */

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    auto* s = reinterpret_cast<PluginState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));

    switch (msg)
    {
    case WM_SIZE:
    {
        if (!s) break;
        s->width  = LOWORD(lParam);
        s->height = HIWORD(lParam);
        if (s->width < 1) s->width = 1;
        if (s->height < 1) s->height = 1;
        if (s->hGLRC)
        {
            wglMakeCurrent(s->hDC, s->hGLRC);
            glViewport(0, 0, s->width, s->height);
            SetupProjection(s);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        if (s && s->loading)
        {
            RECT rc;
            GetClientRect(hwnd, &rc);
            if (s->darkMode)
            {
                FillRect(hdc, &rc, static_cast<HBRUSH>(GetStockObject(DKGRAY_BRUSH)));
                SetTextColor(hdc, RGB(200, 200, 200));
            }
            else
            {
                FillRect(hdc, &rc, static_cast<HBRUSH>(GetStockObject(LTGRAY_BRUSH)));
                SetTextColor(hdc, RGB(60, 60, 60));
            }
            SetBkMode(hdc, TRANSPARENT);
            DrawTextW(hdc, L"Loading...", -1, &rc,
                      DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            EndPaint(hwnd, &ps);
            return 0;
        }
        if (s && s->hGLRC)
            RenderScene(hwnd, s, hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_ERASEBKGND:
        return 1; // suppress flicker

    case WM_MOUSELEAVE:
        if (s && s->hoveredMeshIndex != SIZE_MAX)
        {
            s->hoveredMeshIndex = SIZE_MAX;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;

    case WM_GETDLGCODE:
        return DLGC_WANTALLKEYS | DLGC_WANTCHARS;

    /* ---- mouse rotation (left drag) ---- */
    case WM_LBUTTONDOWN:
    {
        if (!s) break;
        SetFocus(hwnd);
        s->dragging = true;
        s->dragButton = 1;
        s->dragStart = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        s->dragRotX = s->rotX;
        s->dragRotY = s->rotY;
        SetCapture(hwnd);
        return 0;
    }

    /* ---- mouse pan (middle or right drag) ---- */
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN:
    {
        if (!s) break;
        SetFocus(hwnd);
        s->dragging = true;
        s->dragButton = (msg == WM_MBUTTONDOWN) ? 2 : 3;
        s->dragStart = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        s->dragPanX = s->panX;
        s->dragPanY = s->panY;
        SetCapture(hwnd);
        return 0;
    }

    case WM_MOUSEMOVE:
    {
        if (!s) break;
        int x = GET_X_LPARAM(lParam);
        int y = GET_Y_LPARAM(lParam);
        s->cursorPos = {x, y};

        // Request WM_MOUSELEAVE notification to clear hover on mouse exit
        {
            TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
        }

        // Hover detection when not dragging
        if (!s->dragging && s->hGLRC)
        {
            size_t hit = HitTest(s, x, y);
            if (hit != s->hoveredMeshIndex)
            {
                s->hoveredMeshIndex = hit;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            else if (s->showPopup)
            {
                // Refresh popup position on mouse move
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }

        if (!s->dragging) return 0;

        int dx = x - s->dragStart.x;
        int dy = y - s->dragStart.y;

        if (s->dragButton == 1) // rotation
        {
            s->rotY = s->dragRotY + dx * 0.5f;
            s->rotX = s->dragRotX + dy * 0.5f;
            if (s->rotX > 90.0f) s->rotX = 90.0f;
            if (s->rotX < -90.0f) s->rotX = -90.0f;
        }
        else // pan
        {
            float scale = static_cast<float>(s->model.radius * 2.0 / s->height / s->zoom);
            s->panX = s->dragPanX + dx * scale;
            s->panY = s->dragPanY - dy * scale;
        }
        s->hoveredMeshIndex = SIZE_MAX; // hide hover while dragging
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_LBUTTONUP:
    case WM_MBUTTONUP:
    case WM_RBUTTONUP:
    {
        if (!s) break;
        s->dragging = false;
        ReleaseCapture();
        return 0;
    }

    /* ---- mouse wheel zoom ---- */
    case WM_MOUSEWHEEL:
    {
        if (!s) break;
        int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        float factor = (delta > 0) ? 1.1f : 1.0f / 1.1f;
        s->zoom *= factor;
        if (s->zoom < 0.01f) s->zoom = 0.01f;
        if (s->zoom > 1000.0f) s->zoom = 1000.0f;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    /* ---- double-click: reset view ---- */
    case WM_LBUTTONDBLCLK:
    {
        if (!s) break;
        s->rotX = 30.0f;
        s->rotY = -45.0f;
        s->zoom = 1.0f;
        s->panX = 0.0f;
        s->panY = 0.0f;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }

    case WM_KEYDOWN:
    {
        if (!s) break;
        if (wParam == 'G')
        {
            s->visMode = static_cast<uint8_t>((s->visMode + 1) % 4);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == 'B')
        {
            s->showPopup = !s->showPopup;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == 'O')
        {
            s->ortho = !s->ortho;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_LEFT)
        {
            s->rotY -= 5.0f;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_RIGHT)
        {
            s->rotY += 5.0f;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_UP)
        {
            s->rotX -= 5.0f;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_DOWN)
        {
            s->rotX += 5.0f;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_ADD || wParam == VK_OEM_PLUS)
        {
            s->zoom *= 1.1f;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_SUBTRACT || wParam == VK_OEM_MINUS)
        {
            s->zoom /= 1.1f;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == VK_HOME)
        {
            s->rotX = 30.0f;
            s->rotY = -45.0f;
            s->zoom = 1.0f;
            s->panX = 0.0f;
            s->panY = 0.0f;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        if (wParam == 'S')
        {
            s->showStatusBar = !s->showStatusBar;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        break;
    }

    case WM_IFC_LOAD_DONE:
    {
        if (!s) break;
        // wParam carries the generation of the load that finished.
        // Ignore stale messages from a previous load.
        if (static_cast<uint32_t>(wParam) != s->loadGen.load())
            return 0;

        // Join the background thread
        if (s->loadThread.joinable())
            s->loadThread.join();
        s->loading = false;

        if (s->model.meshes.empty())
        {
            s->loadFailed = true;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        // Now create GL context and render
        if (!s->hGLRC)
        {
            if (!CreateGLContext(hwnd, s))
            {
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
        if (s)
        {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            // Try to transition 0 (running) → 1 (cancel).
            // If successful, the thread will delete s when it finishes.
            int expected = 0;
            if (s->loading && s->loadState.compare_exchange_strong(expected, 1))
            {
                // Thread is still running — detach; thread will delete s.
                // Clean up GL resources now — the thread doesn't own them and
                // the window is about to be destroyed.
                s->model.deleteTextures();
                DestroyGLContext(hwnd, s);
                if (s->loadThread.joinable())
                    s->loadThread.detach();
            }
            else
            {
                // Thread already finished (state==2) or no thread running
                if (s->loadThread.joinable())
                    s->loadThread.join();
                s->model.deleteTextures();
                DestroyGLContext(hwnd, s);
                delete s;
            }
        }
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

/* ------------------------------------------------------------------ */
/*  Window class registration                                         */
/* ------------------------------------------------------------------ */

static void EnsureClassRegistered()
{
    if (g_classRegistered)
        return;

    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS | CS_OWNDC;
    wc.lpfnWndProc   = WndProc;
    wc.hInstance     = g_hInst;
    wc.hCursor       = LoadCursor(nullptr, IDC_ARROW);
    wc.lpszClassName = WND_CLASS;

    if (RegisterClassExW(&wc))
        g_classRegistered = true;
}

/* ------------------------------------------------------------------ */
/*  WLX plugin API                                                    */
/* ------------------------------------------------------------------ */

// Called from DllMain(DLL_PROCESS_DETACH) to safely release the static
// preview thread so its destructor does not call std::terminate.
void CleanupPreviewThread()
{
    if (g_previewThread.joinable())
        g_previewThread.detach();
}

// WLX plugin API — exports controlled via .def file

void __stdcall ListGetDetectString(char* DetectString, int maxlen)
{
    const char* ds = "EXT=\"IFC\" | EXT=\"IFCZIP\"";
    lstrcpynA(DetectString, ds, maxlen);
}

void __stdcall ListSetDefaultParams(ListDefaultParamStruct* /*dps*/)
{
    // No configuration file needed for now
}

// SEH wrapper — cannot coexist with C++ objects that have destructors in
// the same function, so it lives in its own helper.
static bool LoadIfcGeometrySafe(const wchar_t* path, IFCModel& model, HWND listWin = nullptr)
{
    __try
    {
        return LoadIfcGeometry(path, model, listWin);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

static void LoadThreadProc(HWND hwnd, const std::wstring& filePath, PluginState* s, uint32_t gen)
{
    auto startTime = std::chrono::high_resolution_clock::now();
    uint64_t baselineWorkingSet = QueryWorkingSetBytes();
    std::atomic<bool> sampleWorkingSet{true};
    uint64_t peakWorkingSet = baselineWorkingSet;

    std::thread wsSampler([&]() {
        while (sampleWorkingSet.load(std::memory_order_relaxed))
        {
            uint64_t ws = QueryWorkingSetBytes();
            if (ws > peakWorkingSet)
                peakWorkingSet = ws;
            Sleep(20);
        }
        uint64_t ws = QueryWorkingSetBytes();
        if (ws > peakWorkingSet)
            peakWorkingSet = ws;
    });

    try
    {
        LoadIfcGeometrySafe(filePath.c_str(), s->model, hwnd);
    }
    catch (...)
    {
        // Swallow all exceptions so the thread never calls std::terminate
    }

    auto endTime = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::milliseconds>(endTime - startTime);
    s->loadTimeMs = static_cast<double>(duration.count());

    sampleWorkingSet.store(false, std::memory_order_relaxed);
    if (wsSampler.joinable())
        wsSampler.join();

    // Per-load peak memory over baseline so it resets each new load.
    if (peakWorkingSet >= baselineWorkingSet)
        s->peakMemory = peakWorkingSet - baselineWorkingSet;
    else
        s->peakMemory = 0;

    // Try to transition 0 (running) → 2 (done).
    // If the state is already 1 (cancel), the window was destroyed and we own s.
    // If the state is already 2 (ListLoadNextW pre-empted us), do nothing — caller owns s.
    int expected = 0;
    if (s->loadState.compare_exchange_strong(expected, 2))
    {
        // Successfully transitioned to done — post message to UI thread
        PostMessageW(hwnd, WM_IFC_LOAD_DONE, static_cast<WPARAM>(gen), 0);
    }
    else if (expected == 1)
    {
        // State was 1 (cancel) — window is gone, we own s
        delete s;
    }
    // else: state was 2 (ListLoadNextW pre-empted us) — do nothing, caller owns s
}

HWND __stdcall ListLoadW(HWND ParentWin, WCHAR* FileToLoad, int ShowFlags)
{
    EnsureClassRegistered();

    auto* s = new (std::nothrow) PluginState();
    if (!s)
        return nullptr;

    s->darkMode = (ShowFlags & lcp_darkmode) != 0;

    RECT rc;
    GetClientRect(ParentWin, &rc);
    s->width  = rc.right - rc.left;
    s->height = rc.bottom - rc.top;
    if (s->width < 1) s->width = 1;
    if (s->height < 1) s->height = 1;

    HWND hwnd = CreateWindowExW(
        0, WND_CLASS, L"",
        WS_CHILD | WS_VISIBLE,
        0, 0, s->width, s->height,
        ParentWin, nullptr, g_hInst, nullptr);

    if (!hwnd)
    {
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

    return hwnd;
}

HWND __stdcall ListLoad(HWND ParentWin, char* FileToLoad, int ShowFlags)
{
    if (!FileToLoad)
        return nullptr;
    int len = MultiByteToWideChar(CP_ACP, 0, FileToLoad, -1, nullptr, 0);
    std::vector<WCHAR> wpath(len);
    MultiByteToWideChar(CP_ACP, 0, FileToLoad, -1, wpath.data(), len);
    return ListLoadW(ParentWin, wpath.data(), ShowFlags);
}

int __stdcall ListLoadNextW(HWND ParentWin, HWND PluginWin, WCHAR* FileToLoad, int ShowFlags)
{
    (void)ParentWin;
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
    if (s->hGLRC)
    {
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
    uint32_t gen = ++s->loadGen;
    std::wstring path(FileToLoad);
    s->loadThread = std::thread(LoadThreadProc, PluginWin, std::move(path), s, gen);

    SetFocus(PluginWin);
    InvalidateRect(PluginWin, nullptr, FALSE);
    return LISTPLUGIN_OK;
}

int __stdcall ListLoadNext(HWND ParentWin, HWND PluginWin, char* FileToLoad, int ShowFlags)
{
    if (!FileToLoad)
        return LISTPLUGIN_ERROR;
    int len = MultiByteToWideChar(CP_ACP, 0, FileToLoad, -1, nullptr, 0);
    std::vector<WCHAR> wpath(len);
    MultiByteToWideChar(CP_ACP, 0, FileToLoad, -1, wpath.data(), len);
    return ListLoadNextW(ParentWin, PluginWin, wpath.data(), ShowFlags);
}

void __stdcall ListCloseWindow(HWND ListWin)
{
    auto* s = reinterpret_cast<PluginState*>(GetWindowLongPtrW(ListWin, GWLP_USERDATA));
    if (s)
    {
        s->peakMemory = 0;
        s->loadTimeMs = 0.0;
    }
    DestroyWindow(ListWin);
}

int __stdcall ListSendCommand(HWND ListWin, int Command, int Parameter)
{
    (void)Parameter;
    if (!ListWin)
        return LISTPLUGIN_ERROR;

    auto* s = reinterpret_cast<PluginState*>(GetWindowLongPtrW(ListWin, GWLP_USERDATA));
    if (!s)
        return LISTPLUGIN_ERROR;

    switch (Command)
    {
        case lc_copy:
        {
            // Read current OpenGL framebuffer
            wglMakeCurrent(s->hDC, s->hGLRC);
            int w = s->width;
            int h = s->height;
            if (w <= 0 || h <= 0)
                return LISTPLUGIN_ERROR;

            // Allocate a DIB section for clipboard
            BITMAPINFOHEADER bih = {};
            bih.biSize = sizeof(BITMAPINFOHEADER);
            bih.biWidth = w;
            bih.biHeight = h; // bottom-up (matches GL's pixel order)
            bih.biPlanes = 1;
            bih.biBitCount = 24;
            bih.biCompression = BI_RGB;
            bih.biSizeImage = ((w * 3 + 3) & ~3) * h;

            HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + bih.biSizeImage);
            if (!hMem)
                return LISTPLUGIN_ERROR;

            auto* pData = reinterpret_cast<BYTE*>(GlobalLock(hMem));
            memcpy(pData, &bih, sizeof(BITMAPINFOHEADER));

            BYTE* pixels = pData + sizeof(BITMAPINFOHEADER);
            int rowBytes = ((w * 3 + 3) & ~3);
            glPixelStorei(GL_PACK_ALIGNMENT, 4);
            glReadPixels(0, 0, w, h, GL_BGR_EXT, GL_UNSIGNED_BYTE, pixels);

            // glReadPixels row stride may differ from DIB stride — re-pack if needed
            // (with PACK_ALIGNMENT=4, both use the same 4-byte aligned stride, so no repack needed)

            GlobalUnlock(hMem);

            if (OpenClipboard(ListWin))
            {
                EmptyClipboard();
                if (SetClipboardData(CF_DIB, hMem))
                {
                    CloseClipboard();
                    return LISTPLUGIN_OK;
                }
                CloseClipboard();
            }

            GlobalFree(hMem);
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

HBITMAP __stdcall ListGetPreviewBitmapW(WCHAR* FileToLoad, int width, int height,
                                        char* /*contentbuf*/, int /*contentbuflen*/)
{
    if (!FileToLoad || width <= 0 || height <= 0)
        return nullptr;

    // Clamp to reasonable max to avoid excessive memory allocation
    if (width > 4096) width = 4096;
    if (height > 4096) height = 4096;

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
        try { result->success = LoadIfcGeometrySafe(filePath.c_str(), result->model); }
        catch (...) {}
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
    HWND hwnd = CreateWindowExW(
        0, L"STATIC", L"",
        WS_POPUP,
        0, 0, width, height,
        nullptr, nullptr, g_hInst, nullptr);
    if (!hwnd)
        return nullptr;

    HDC hDC = GetDC(hwnd);
    if (!hDC)
    {
        DestroyWindow(hwnd);
        return nullptr;
    }

    PIXELFORMATDESCRIPTOR pfd{};
    pfd.nSize      = sizeof(pfd);
    pfd.nVersion   = 1;
    pfd.dwFlags    = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pfd.cStencilBits = 8;
    pfd.iLayerType = PFD_MAIN_PLANE;

    int fmt = ChoosePixelFormat(hDC, &pfd);
    if (!fmt || !SetPixelFormat(hDC, fmt, &pfd))
    {
        ReleaseDC(hwnd, hDC);
        DestroyWindow(hwnd);
        return nullptr;
    }

    HGLRC hGLRC = wglCreateContext(hDC);
    if (!hGLRC)
    {
        ReleaseDC(hwnd, hDC);
        DestroyWindow(hwnd);
        return nullptr;
    }

    wglMakeCurrent(hDC, hGLRC);

    // Render the scene with default camera
    glViewport(0, 0, width, height);

    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    double aspect = static_cast<double>(width) / height;
    double dist = model.radius * 3.0;
    double nearP = dist * 0.01;
    double farP  = dist * 100.0;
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

    // Upload textures
    for (auto& mesh : model.meshes)
    {
        if (!mesh.pendingPixels.empty() && mesh.glTexID == 0)
        {
            GLuint tex = 0;
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA,
                         mesh.pendingTexW, mesh.pendingTexH, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, mesh.pendingPixels.data());
            mesh.glTexID = tex;
            mesh.pendingPixels.clear();
            mesh.pendingPixels.shrink_to_fit();
        }
    }

    // Draw meshes
    for (const auto& mesh : model.meshes)
    {
        if (mesh.vertices.empty())
            continue;

        if (mesh.isPolyline)
        {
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

        if (hasTexture)
        {
            glEnable(GL_TEXTURE_2D);
            glBindTexture(GL_TEXTURE_2D, mesh.glTexID);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        }

        bool hasVertColors = !mesh.vertexColors.empty();

        if (hasVertColors)
            glEnableClientState(GL_COLOR_ARRAY);
        else
            glColor4fv(mesh.color);

        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_NORMAL_ARRAY);
        glVertexPointer(3, GL_FLOAT, 6 * sizeof(float), mesh.vertices.data());
        glNormalPointer(GL_FLOAT, 6 * sizeof(float), mesh.vertices.data() + 3);

        if (hasVertColors)
            glColorPointer(4, GL_FLOAT, 0, mesh.vertexColors.data());

        if (hasTexture)
        {
            glEnableClientState(GL_TEXTURE_COORD_ARRAY);
            glTexCoordPointer(2, GL_FLOAT, 0, mesh.texCoords.data());
        }

        glDrawElements(GL_TRIANGLES, static_cast<GLsizei>(mesh.indices.size()),
                       GL_UNSIGNED_INT, mesh.indices.data());

        if (hasTexture)
            glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        if (hasVertColors)
            glDisableClientState(GL_COLOR_ARRAY);
        glDisableClientState(GL_NORMAL_ARRAY);
        glDisableClientState(GL_VERTEX_ARRAY);

        if (hasTexture)
        {
            glBindTexture(GL_TEXTURE_2D, 0);
            glDisable(GL_TEXTURE_2D);
        }
    }

    glFinish();

    // Read back pixels (GL returns bottom-up rows in RGBA order)
    std::vector<uint8_t> pixels(width * height * 4);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());

    // Clean up GL resources
    model.deleteTextures();
    wglMakeCurrent(nullptr, nullptr);
    wglDeleteContext(hGLRC);
    ReleaseDC(hwnd, hDC);
    DestroyWindow(hwnd);

    // Create a 32-bit BGRA DIB section for alpha-aware preview.
    // TC uses AlphaBlend to composite if biBitCount==32 and any pixel has non-zero alpha.
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = width;
    bmi.bmiHeader.biHeight      = height; // positive = bottom-up (matches GL row order)
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dibBits = nullptr;
    HBITMAP hBmp = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
    if (!hBmp || !dibBits)
        return nullptr;

    // Convert RGBA (GL) → premultiplied BGRA (DIB), row by row
    uint8_t* dst = static_cast<uint8_t*>(dibBits);
    for (int y = 0; y < height; y++)
    {
        const uint8_t* src = pixels.data() + y * width * 4;
        for (int x = 0; x < width; x++)
        {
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

HBITMAP __stdcall ListGetPreviewBitmap(char* FileToLoad, int width, int height,
                                       char* contentbuf, int contentbuflen)
{
    if (!FileToLoad)
        return nullptr;
    int len = MultiByteToWideChar(CP_ACP, 0, FileToLoad, -1, nullptr, 0);
    std::vector<WCHAR> wpath(len);
    MultiByteToWideChar(CP_ACP, 0, FileToLoad, -1, wpath.data(), len);
    return ListGetPreviewBitmapW(wpath.data(), width, height, contentbuf, contentbuflen);
}
