IFC Viewer plugin 1.3.1.0 for Total Commander
===============================================

 * License:
-----------

Copyright (C) 2026 by Thomas Beutlich

Permission to use, copy, modify, and/or distribute this software for any
purpose with or without fee is hereby granted.

THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.


 * Installation:
----------------

Open the plugin archive using Total Commander and installation will start.


 * Description:
---------------

IFC Viewer is a lister plugin (WLX) for Total Commander to display IFC
(Industry Foundation Classes) building model files as interactive 3-D views
using OpenGL.

Supported file formats:
 o IFC (STEP Physical File)
 o IFCZIP (ZIP-compressed IFC)

Features:
 o 3-D OpenGL rendering of IFC geometry with lighting
 o Texture support (IfcImageTexture, IfcBlobTexture, IfcPixelTexture)
 o Entity tree panel showing the spatial structure of the model
   (Project > Site > Building > Storey > elements); single-click highlights
   an element in orange, double-click or Enter zooms the view to it. The
   panel width is adjustable by dragging the splitter seam between the
   3-D view and the panel.
 o Mouse interaction: left-drag to rotate, right-drag to pan, wheel to zoom
 o Double-click to reset the view
 o Keyboard shortcuts for toggling diagnostics (D), view modes (G),
   projections (O), properties overlay (B), status bar (S) and entity
   tree (T)


 * ChangeLog:
-------------

 o Version 1.3.1.0 (21.09.2026)
   - updated engine_web-ifc to v0.0.78
 o Version 1.3.0.0 (13.09.2026)
   - added entity tree panel (press T)
   - added property copy text to clipboard via middle-click
   - improved property overlay to display name and guid
   - fixed engine_web-ifc:
     - geometry: #569, #2154, #2160, #2165, #2167
     - revolved solids: #2164 (closed solids with voids and correct placements)
     - profiles: #2139 (hollow rectangle wall thickness), #2141 (T profile
       flange thickness), #2143 (derived profile voids)
     - boolean operations: #2156 (intersection of overlapping boxes),
       #2158 (CSG primitive and faceted BRep voids)
     - text/string parsing: #2146 (STEP text changes on save/reopen),
       #2148 (IfcInteger 32-bit truncation), #2150 (unbounded malformed
       tokens and indices), #2152 (STEP BINARY pixel values)
 o Version 1.2.0.0 (19.08.2026)
   - added diagnostics overlay (press D)
   - fixed property extraction for IfcComplexProperty
   - fixed engine_web-ifc:
     - geometry: #1922, #1995, #2090, #2097, #2098
     - curves: #2083 (missing triangles in BSpline surface with knots)
     - boolean void operations: #1206, #1932 (missing triangles)
     - text/string parsing: #986 (special-character decoding)
 o Version 1.1.0.0 (06.07.2026)
   - added entity properties overlay (press B)
   - added status bar with element/vertex/triangle count and memory usage (press S)
   - improved edge rendering
   - improved load performance
   - updated fast_float to v8.2.10
   - updated minizip-ng to v4.2.2
 o Version 1.0.2.0 (19.05.2026)
   - added wireframe toggle (press G)
   - added orthographic/perspective projection toggle (press O)
   - added keyboard navigation: arrow keys for rotation, +/- for zoom, Home to reset view
   - added copy to clipboard
   - added loading progress indicator
   - added default colors by IFC entity type
   - fixed tokenizer crash
   - updated CDT to v1.4.4
   - updated spdlog to v1.17.0
 o Version 1.0.1.0 (18.05.2026)
   - fixed crashes
   - fixed texture handling
   - added dark mode support
   - added per-face color support (IfcIndexedColourMap)
   - added fallback geometry loading via IfcRepresentationMap
   - added polyline/curve rendering (alignment geometry)
   - added IfcSegmentedReferenceCurve support
   - changed preview bitmap to 32-bit BGRA with transparency
   - increased timeout for ListGetPreviewBitmapW to 30 s
 o Version 1.0.0.1 (13.05.2026)
   - first public version
   - built with web-ifc v0.0.77, minizip-ng v4.2.1, zlib-ng v2.3.3,
     GLM v1.0.3, spdlog v1.15.1, fast_float v8.2.5, earcut.hpp v2.2.4,
     CDT v1.2.0+, stduuid v1.2.3


 * References:
--------------

 o web-ifc: IFC geometry engine
   - https://github.com/ThatOpen/engine_web-ifc
 o minizip-ng: ZIP reading library
   - https://github.com/zlib-ng/minizip-ng
 o zlib-ng: Compression library
   - https://github.com/zlib-ng/zlib-ng
 o GLM: OpenGL Mathematics
   - https://github.com/g-truc/glm
 o spdlog: Fast C++ logging library
   - https://github.com/gabime/spdlog
 o fast_float: Fast floating-point number parsing
   - https://github.com/fastfloat/fast_float
 o earcut.hpp: Polygon triangulation
   - https://github.com/mapbox/earcut.hpp
 o CDT: Constrained Delaunay Triangulation
   - https://github.com/artem-ogre/CDT
 o tinynurbs: NURBS library
   - https://github.com/pradeep-pyro/tinynurbs
 o stduuid: UUID library
   - https://github.com/mariusbancila/stduuid
 o WLX Writer's Reference by Christian Ghisler
   - https://ghisler.github.io/WLX-SDK/

See the Licenses directory for the license terms of each dependency.


 * Trademark and Copyright Statements:
--------------------------------------

 o Total Commander is Copyright (C) 1993-2026 by Christian Ghisler, Ghisler Software GmbH.
   - https://www.ghisler.com


 * Feedback:
------------

If you have problems, questions, suggestions please contact Thomas Beutlich.
 o Email: support@tbeu.de
 o URL: http://tbeu.totalcmd.net
