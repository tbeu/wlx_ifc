#include "entity_inspection.h"

#include <windows.h>
#include <windowsx.h>
#include <GL/gl.h>
#include <GL/glu.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <vector>

#include <gsl/gsl>
#include <glm/glm.hpp>

namespace wlx_ifc {

// Convert a UTF-8 encoded std::string to a Windows wide string.
// C0/C1 control characters (e.g. from \X\hh escapes with bytes below 0xA0)
// are dropped so they never render as glyphs in the popup.
std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty())
        return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0)
        return {};
    std::wstring wide(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), len);
    wide.erase(std::remove_if(wide.begin(), wide.end(), [](wchar_t c) { return c < 0x20 || (c >= 0x7F && c <= 0x9F); }),
               wide.end());
    return wide;
}

// Ray-AABB intersection (slab test). Returns true and sets tMin if the ray
// intersects the AABB; otherwise returns false.
bool RayAABBIntersect(const glm::dvec3& origin, const glm::dvec3& dir, const glm::dvec3& bmin, const glm::dvec3& bmax,
                      double& tMin) {
    double tmin = -1e30;
    double tmax = 1e30;
    for (int i = 0; i < 3; i++) {
        double o = (i == 0) ? origin.x : (i == 1) ? origin.y : origin.z;
        double d = (i == 0) ? dir.x : (i == 1) ? dir.y : dir.z;
        double lo = (i == 0) ? bmin.x : (i == 1) ? bmin.y : bmin.z;
        double hi = (i == 0) ? bmax.x : (i == 1) ? bmax.y : bmax.z;
        if (std::abs(d) < 1e-12) {
            if (o < lo || o > hi)
                return false;
        } else {
            double invD = 1.0 / d;
            double t1 = (lo - o) * invD;
            double t2 = (hi - o) * invD;
            if (t1 > t2)
                std::swap(t1, t2);
            tmin = std::max(t1, tmin);
            tmax = std::min(t2, tmax);
            if (tmin > tmax)
                return false;
        }
    }
    tMin = tmin;
    return true;
}

// Hit-test all meshes against the screen-space cursor position.
// Uses gluUnProject to construct a world-space ray, then tests each mesh AABB.
// Returns the index of the closest hit mesh or SIZE_MAX if none.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
size_t HitTest(HDC hDC, HGLRC hGLRC, IFCModel& model, int screenX, int screenY, [[maybe_unused]] int width,
               [[maybe_unused]] int height) {
    if (model.meshes.empty())
        return SIZE_MAX;

    wglMakeCurrent(hDC, hGLRC);

    GLint viewport[4];
    GLdouble proj[16];
    GLdouble modelview[16];
    glGetIntegerv(GL_VIEWPORT, viewport);
    glGetDoublev(GL_PROJECTION_MATRIX, proj);
    glGetDoublev(GL_MODELVIEW_MATRIX, modelview);

    auto winX = static_cast<GLdouble>(screenX);
    auto winY = static_cast<GLdouble>(viewport[3] - screenY); // flip Y

    GLdouble nearX;
    GLdouble nearY;
    GLdouble nearZ;
    GLdouble farX;
    GLdouble farY;
    GLdouble farZ;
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

    for (size_t i = 0; i < model.meshes.size(); i++) {
        const auto& mesh = model.meshes[i];
        if (mesh.vertices.empty())
            continue;
        double t;
        if (RayAABBIntersect(origin, dir, mesh.bboxMin, mesh.bboxMax, t)) {
            if (t > 0.0 && t < bestDist) {
                bestDist = t;
                bestIdx = i;
            }
        }
    }

    return bestIdx;
}

// Build the property lines for an entity, shared by the popup overlay and the
// clipboard export. maxProperties limits how many leaf properties are shown
// (negative = unlimited, used for the clipboard export).
static void BuildEntityLines(const IFCModel& model, const IFCModelMesh& mesh, size_t meshIndex, int maxProperties,
                             std::vector<std::wstring>& lines) {
    std::array<wchar_t, 256> buf;

    swprintf_s(buf.data(), buf.size(), L"%hs (#%u)", mesh.elementType.c_str(), mesh.expressID);
    lines.emplace_back(buf.data());

    // IFC identity: Name, compressed GUID and the original 128-bit UUID
    auto idIt = model.elementIdentities.find(mesh.expressID);
    if (idIt != model.elementIdentities.end()) {
        const IFCIdentity& ident = idIt->second;
        if (!ident.name.empty())
            lines.emplace_back(L"Name: " + Utf8ToWide(ident.name));
        if (!ident.globalId.empty())
            lines.emplace_back(L"IFC GUID: " + Utf8ToWide(ident.globalId));
        if (!ident.originalGuid.empty())
            lines.emplace_back(L"Original GUID: " + Utf8ToWide(ident.originalGuid));
    }

    size_t triCount = mesh.indices.size() / 3;
    size_t vertCount = mesh.vertices.size() / 6;
    bool hasVCol = !mesh.vertexColors.empty();

    if (mesh.isPolyline) {
        swprintf_s(buf.data(), buf.size(), L"Type: Polyline  |  Vertices: %zu  |  Mesh: %zu / %zu", vertCount,
                   meshIndex + 1, model.meshes.size());
    } else {
        swprintf_s(buf.data(), buf.size(), L"Triangles: %zu  |  Vertices: %zu  |  Mesh: %zu / %zu", triCount, vertCount,
                   meshIndex + 1, model.meshes.size());
    }
    lines.emplace_back(buf.data());

    swprintf_s(buf.data(), buf.size(), L"Color: (%.2f, %.2f, %.2f, %.2f)%s", mesh.color[0], mesh.color[1],
               mesh.color[2], mesh.color[3], hasVCol ? L" + per-vertex" : L"");
    lines.emplace_back(buf.data());

    // IFC property sets
    auto it = model.elementProperties.find(mesh.expressID);
    if (it != model.elementProperties.end() && !it->second.empty()) {
        lines.emplace_back(L"---");

        size_t shownProps = 0;
        size_t totalProps = 0;
        bool truncated = false;

        if (maxProperties >= 0) {
            // Count total leaf properties for the truncation hint
            std::function<void(const IFCProperty&)> countLeaves = [&](const IFCProperty& p) {
                if (p.children.empty()) {
                    totalProps++;
                } else {
                    for (const auto& c : p.children)
                        countLeaves(c);
                }
            };
            for (const auto& pset : it->second) {
                for (const auto& p : pset.properties)
                    countLeaves(p);
            }
        }

        for (const auto& pset : it->second) {
            if (truncated)
                break;

            lines.emplace_back(L"PSet: " + Utf8ToWide(pset.name));

            // Walk the property tree depth-first, rendering one indent level per
            // nesting depth (like BimVision) instead of a flat "A > B > C" string.
            std::function<void(const IFCProperty&, int)> renderProp = [&](const IFCProperty& p, int depth) {
                if (truncated)
                    return;
                if (p.children.empty()) {
                    if (maxProperties >= 0 && shownProps >= static_cast<size_t>(maxProperties)) {
                        truncated = true;
                        return;
                    }
                    shownProps++;

                    std::wstring pname = Utf8ToWide(p.name);
                    std::wstring pval = Utf8ToWide(p.value);
                    std::wstring punit = Utf8ToWide(p.unit);
                    // 2 spaces per indent level, plus 2 base indent
                    std::wstring indent(static_cast<size_t>(depth) * 2 + 2, L' ');
                    std::wstring line = indent + pname + L": " + pval;
                    if (!punit.empty())
                        line += L" " + punit;
                    lines.push_back(std::move(line));
                } else {
                    // Container node: render its own name as a header line,
                    // then recurse into the children.
                    std::wstring pname = Utf8ToWide(p.name);
                    std::wstring indent(static_cast<size_t>(depth) * 2 + 2, L' ');
                    lines.push_back(indent + pname);
                    for (const auto& c : p.children)
                        renderProp(c, depth + 1);
                }
            };

            for (const auto& p : pset.properties)
                renderProp(p, 0);
        }

        if (truncated) {
            size_t remaining = totalProps - shownProps;
            swprintf_s(buf.data(), buf.size(), L"... and %zu more", remaining);
            lines.emplace_back(buf.data());
        }
    }
}

// Render the entity property popup overlay at the cursor position.
// Returns true if anything was drawn.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
bool RenderEntityPopup(HDC hdc, const IFCModel& model, const IFCModelMesh& mesh, size_t meshIndex, bool darkMode,
                       const POINT& cursorPos, int width, int height, bool copyFlash) {
    if (!hdc)
        return false;

    int dpiY = GetDeviceCaps(hdc, LOGPIXELSY);
    double dpiScale = dpiY / 96.0;
    const int lineH = static_cast<int>(16 * dpiScale);
    const int pad = static_cast<int>(8 * dpiScale);
    const int minPopupW = static_cast<int>(320 * dpiScale);

    // Collect property lines to display
    std::vector<std::wstring> lines;
    BuildEntityLines(model, mesh, meshIndex, /*maxProperties=*/80, lines);

    // Cap popup height and indicate clipping with a "..." line. The last line
    // is reserved for the clipboard hint so it always stays visible.
    int maxH = height - static_cast<int>(24 * dpiScale);
    maxH = std::max(maxH, static_cast<int>(80 * dpiScale));
    int maxVisibleLines = (maxH - 2 * pad) / lineH;
    maxVisibleLines = std::max(maxVisibleLines, 4);
    const int contentBudget = maxVisibleLines - 1;
    bool heightClipped = static_cast<int>(lines.size()) > contentBudget;
    if (heightClipped) {
        lines.resize(static_cast<size_t>(contentBudget) - 1);
        lines.emplace_back(L"...");
    }
    lines.emplace_back(copyFlash ? L"Properties copied to clipboard" : L"Middle-click: Copy full properties");

    // Dynamically size the popup width to the widest line, but keep a usable
    // minimum and never overflow the viewport (leaving a small margin).
    auto hFont0 = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    auto oldFont0 = (HFONT)SelectObject(hdc, hFont0);
    int maxTextW = 0;
    for (const auto& line : lines) {
        SIZE sz;
        GetTextExtentPointW(hdc, line.c_str(), static_cast<int>(line.size()), &sz);
        maxTextW = std::max<LONG>(sz.cx, maxTextW);
    }
    SelectObject(hdc, oldFont0);

    const int margin = static_cast<int>(16 * dpiScale);
    int popupW = std::max(minPopupW, maxTextW + 2 * pad + static_cast<int>(4 * dpiScale));
    popupW = std::min(popupW, std::max(minPopupW, width - 2 * margin));

    int popupH = pad * 2 + static_cast<int>(lines.size()) * lineH + static_cast<int>(4 * dpiScale);
    popupH = std::min(popupH, maxH);

    int px = cursorPos.x + static_cast<int>(16 * dpiScale);
    int py = cursorPos.y + static_cast<int>(16 * dpiScale);
    if (px + popupW > width)
        px = cursorPos.x - popupW - static_cast<int>(8 * dpiScale);
    if (py + popupH > height)
        py = cursorPos.y - popupH - static_cast<int>(8 * dpiScale);
    px = std::max(px, static_cast<int>(4 * dpiScale));
    py = std::max(py, static_cast<int>(4 * dpiScale));

    RECT popupRect = {px, py, px + popupW, py + popupH};

    HBRUSH bgBrush = CreateSolidBrush(darkMode ? RGB(35, 35, 45) : RGB(255, 255, 248));
    HPEN borderPen = CreatePen(PS_SOLID, 1, darkMode ? RGB(80, 180, 80) : RGB(0, 140, 0));
    auto oldBr = (HBRUSH)SelectObject(hdc, bgBrush);
    HPEN oldPen = (HPEN)SelectObject(hdc, borderPen);
    auto restoreGdi = gsl::finally([&]() {
        SelectObject(hdc, oldBr);
        SelectObject(hdc, oldPen);
        DeleteObject(bgBrush);
        DeleteObject(borderPen);
    });
    Rectangle(hdc, popupRect.left, popupRect.top, popupRect.right, popupRect.bottom);

    auto hFont = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
    auto oldFont = (HFONT)SelectObject(hdc, hFont);
    auto restoreFont = gsl::finally([&]() { SelectObject(hdc, oldFont); });
    SetBkMode(hdc, TRANSPARENT);

    RECT textRect = {px + pad, py + pad, px + popupW - pad, py + popupH - pad};
    for (size_t i = 0; i < lines.size(); i++) {
        if (textRect.top + lineH > popupRect.bottom - pad)
            break;
        // Render the clipboard hint line dimmed
        SetTextColor(hdc, i + 1 == lines.size() ? (darkMode ? RGB(130, 130, 130) : RGB(120, 120, 120))
                                                : (darkMode ? RGB(220, 220, 220) : RGB(30, 30, 30)));
        DrawTextW(hdc, lines[i].c_str(), static_cast<int>(lines[i].size()), &textRect,
                  DT_TOP | DT_LEFT | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
        textRect.top += lineH;
    }

    return true;
}

// Build the full, untruncated plain-text representation of an entity's
// properties for the clipboard.
static std::wstring BuildEntityPropertiesText(const IFCModel& model, const IFCModelMesh& mesh, size_t meshIndex) {
    std::vector<std::wstring> lines;
    BuildEntityLines(model, mesh, meshIndex, /*maxProperties=*/-1, lines);
    std::wstring text;
    for (size_t i = 0; i < lines.size(); i++) {
        if (i)
            text += L"\r\n";
        text += lines[i];
    }
    return text;
}

// Copy the full property text of an entity to the Windows clipboard
// (CF_UNICODETEXT). Returns true on success.
bool CopyEntityPropertiesToClipboard(HWND hwnd, const IFCModel& model, const IFCModelMesh& mesh, size_t meshIndex) {
    std::wstring text = BuildEntityPropertiesText(model, mesh, meshIndex);
    if (text.empty())
        return false;

    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!hMem)
        return false;
    void* pMem = GlobalLock(hMem);
    if (!pMem) {
        GlobalFree(hMem);
        return false;
    }
    memcpy(pMem, text.c_str(), bytes);
    GlobalUnlock(hMem);

    if (!OpenClipboard(hwnd)) {
        GlobalFree(hMem);
        return false;
    }
    EmptyClipboard();
    HANDLE hRes = SetClipboardData(CF_UNICODETEXT, hMem);
    CloseClipboard();
    if (!hRes) {
        GlobalFree(hMem);
        return false;
    }
    return true;
}

} // namespace wlx_ifc
