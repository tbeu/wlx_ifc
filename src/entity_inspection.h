#pragma once

#include "ifc_model.h"

#include <windows.h>
#include <GL/gl.h>

#include <cstddef>
#include <string>
#include <string_view>

#include <glm/glm.hpp>

namespace wlx_ifc {

// Convert a UTF-8 encoded std::string to a Windows wide string.
// C0/C1 control characters (e.g. from \X\hh escapes with bytes below 0xA0)
// are dropped so they never render as glyphs.
std::wstring Utf8ToWide(std::string_view utf8);

// Ray-AABB intersection (slab test). Returns true and sets tMin if the ray
// intersects the AABB; otherwise returns false.
bool RayAABBIntersect(const glm::dvec3& origin, const glm::dvec3& dir, const glm::dvec3& bmin, const glm::dvec3& bmax,
                      double& tMin);

// Hit-test all meshes against the screen-space cursor position.
// Uses gluUnProject to construct a world-space ray, then tests each mesh AABB.
// Returns the index of the closest hit mesh or SIZE_MAX if none.
size_t HitTest(HDC hDC, HGLRC hGLRC, IFCModel& model, int screenX, int screenY, int width, int height);

// Render the entity property popup overlay at the cursor position.
// copyFlash highlights the clipboard hint after a successful copy.
// Returns true if anything was drawn.
bool RenderEntityPopup(HDC hdc, const IFCModel& model, const IFCModelMesh& mesh, size_t meshIndex, bool darkMode,
                       const POINT& cursorPos, int width, int height, bool copyFlash);

// Copy the full, untruncated property text of an entity to the Windows
// clipboard (CF_UNICODETEXT). Returns true on success.
bool CopyEntityPropertiesToClipboard(HWND hwnd, const IFCModel& model, const IFCModelMesh& mesh, size_t meshIndex);

} // namespace wlx_ifc
