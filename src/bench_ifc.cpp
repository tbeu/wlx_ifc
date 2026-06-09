// bench_ifc.cpp — Standalone benchmark to profile IFC load phases.
// Usage: bench_ifc.exe <path-to-ifc>

#include <windows.h>
#include <psapi.h>
#include <cstdio>
#include <chrono>
#include <cstring>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>
#include <algorithm>
#include <atomic>
#include <thread>
#include <filesystem>

#pragma comment(lib, "psapi.lib")

#include <spdlog/spdlog.h>

#include "ifc_shared.h"
#include "parsing/IfcLoader.h"
#include "schema/IfcSchemaManager.h"
#include "schema/ifc-schema.h"
#include "geometry/IfcGeometryProcessor.h"
#include "geometry/representation/geometry.h"
#include "geometry/representation/IfcGeometry.h"

using Clock = std::chrono::steady_clock;

static double ms(Clock::time_point start, Clock::time_point end)
{
    return std::chrono::duration<double, std::milli>(end - start).count();
}

int wmain(int argc, wchar_t* argv[])
{
    bool parallelMode = false;
    const wchar_t* filePath = nullptr;

    for (int i = 1; i < argc; i++)
    {
        if (wcscmp(argv[i], L"--parallel") == 0)
            parallelMode = true;
        else
            filePath = argv[i];
    }

    if (!filePath)
    {
        wprintf(L"Usage: bench_ifc.exe [--parallel] <ifc-file>\n");
        return 1;
    }

    spdlog::set_level(spdlog::level::off);

    wprintf(L"Benchmarking: %s\n", filePath);

    // ---- Phase 1: File I/O ----
    auto t0 = Clock::now();
    std::string content;
    if (!ifc_shared::ReadFileIntoString(filePath, content))
    {
        wprintf(L"ERROR: cannot open file\n");
        return 1;
    }
    auto t1 = Clock::now();
    wprintf(L"  File I/O:        %8.1f ms  (%.1f MB)\n",
            ms(t0, t1), content.size() / (1024.0 * 1024.0));

    // ---- Phase 2: Parsing (tokenization) ----
    webifc::schema::IfcSchemaManager schemaManager;
    webifc::parsing::IfcLoader loader(
        ifc_shared::TAPE_SIZE, ifc_shared::MEMORY_LIMIT,
        ifc_shared::LINEWRITER_BUF, schemaManager);

    auto t2 = Clock::now();
    loader.LoadFile([&](char* dest, size_t sourceOffset, size_t destSize) -> uint32_t
    {
        if (sourceOffset >= content.size())
            return 0;
        uint32_t length = static_cast<uint32_t>(
            (std::min)(content.size() - sourceOffset, destSize));
        memcpy(dest, &content[sourceOffset], length);
        return length;
    });
    auto t3 = Clock::now();
    wprintf(L"  Parsing:         %8.1f ms\n", ms(t2, t3));

    // ---- Phase 3: Geometry processing ----
    auto geometryLoader = ifc_shared::CreateProcessor(
        loader, schemaManager, /*coordinateToOrigin=*/true);

    auto t4 = Clock::now();

    size_t totalMeshes = 0;
    size_t totalVertices = 0;
    size_t totalTriangles = 0;
    size_t elementsProcessed = 0;
    std::unordered_map<uint32_t, size_t> geomIDHits;
    std::unordered_map<uint32_t, bool> geomIDCached;

    struct TypeStats {
        uint32_t type;
        size_t count;
        double timeMs;
        size_t verts;
        size_t tris;
    };
    std::vector<TypeStats> typeStats;

    // Per-element timing for the slowest type
    struct ElemTiming {
        uint32_t expressID;
        double timeMs;
        size_t verts;
        size_t tris;
    };
    std::vector<ElemTiming> beamTimings;

    if (parallelMode)
    {
        // ---- Parallel geometry processing ----
        wprintf(L"\n  ---- Parallel mode ----\n");

        // Collect all element (type, id) pairs
        size_t totalElements = 0;
        auto typeBatches = ifc_shared::CollectTypeBatches(
            schemaManager, loader, totalElements);

        // Pre-compute coordination matrix on main thread
        glm::dmat4 coordinationMatrix =
            ifc_shared::ComputeCoordinationMatrix(
                loader, schemaManager, typeBatches);

        unsigned int numWorkers = std::max(1u, std::thread::hardware_concurrency());
        if (numWorkers > ifc_shared::MAX_WORKERS)
            numWorkers = ifc_shared::MAX_WORKERS;

        // Round-robin partition
        struct PerWorker {
            std::vector<std::pair<uint32_t, uint32_t>> work;
            size_t verts = 0, tris = 0, meshes = 0;
        };
        std::vector<PerWorker> perWorker(numWorkers);
        auto partitioned = ifc_shared::PartitionWork(typeBatches, numWorkers);
        for (unsigned int w = 0; w < numWorkers; w++)
            perWorker[w].work = std::move(partitioned[w]);

        auto parStart = Clock::now();
        std::vector<std::exception_ptr> workerExceptions(numWorkers);

        // Build worker functions
        std::vector<std::function<void()>> workerFns(numWorkers);
        for (unsigned int w = 0; w < numWorkers; w++)
        {
            workerFns[w] = [&, w, coordinationMatrix]()
            {
                try
                {
                    std::unique_ptr<webifc::parsing::IfcLoader> wLoader(
                        loader.Clone());

                    auto wProc = ifc_shared::CreateProcessor(
                        *wLoader, schemaManager, false);
                    wProc.SetCoordinationMatrix(coordinationMatrix);

                    for (auto& [type, expressID] : perWorker[w].work)
                    {
                        try
                        {
                            auto flatMesh = wProc.GetFlatMesh(expressID);
                            for (const auto& placed : flatMesh.geometries)
                            {
                                try
                                {
                                    auto& geom = wProc.GetGeometry(
                                        placed.geometryExpressID);
                                    size_t v = geom.vertexData.size() / 6;
                                    size_t t = geom.indexData.size() / 3;
                                    perWorker[w].verts += v;
                                    perWorker[w].tris += t;
                                    perWorker[w].meshes++;
                                }
                                catch (...) {}
                            }
                        }
                        catch (...) {}
                    }
                }
                catch (const std::bad_alloc&) {}
                catch (...) { workerExceptions[w] = std::current_exception(); }
            };
        }

        ifc_shared::LaunchAndWaitWorkers(std::move(workerFns), workerExceptions);

        auto parEnd = Clock::now();
        wprintf(L"  Parallel geometry: %8.1f ms  (%u workers)\n",
                ms(parStart, parEnd), numWorkers);

        size_t pVerts = 0, pTris = 0, pMeshes = 0;
        for (auto& pw : perWorker)
        {
            pVerts += pw.verts;
            pTris += pw.tris;
            pMeshes += pw.meshes;
        }
        wprintf(L"  Vertices:  %zu  Triangles:  %zu  Meshes:  %zu\n",
                pVerts, pTris, pMeshes);
    }
    else
    {
        // ---- Original single-threaded geometry processing ----
        const auto& elementList = schemaManager.GetIfcElementList();
        for (auto type : elementList)
        {
            if (type == webifc::schema::IFCOPENINGELEMENT ||
                type == webifc::schema::IFCANNOTATION ||
                type == webifc::schema::IFCSPACE)
                continue;

            auto elements = loader.GetExpressIDsWithType(type);
            if (elements.empty()) continue;

            auto typeStart = Clock::now();
            size_t typeVerts = 0, typeTris = 0;

            for (auto expressID : elements)
            {
                auto elemStart = Clock::now();
                size_t elemVerts = 0, elemTris = 0;
                try
                {
                    auto flatMesh = geometryLoader.GetFlatMesh(expressID);
                    for (const auto& placed : flatMesh.geometries)
                    {
                        geomIDHits[placed.geometryExpressID]++;
                        bool cached = geomIDCached.count(placed.geometryExpressID) > 0;
                        geomIDCached[placed.geometryExpressID] = true;
                        try
                        {
                            auto& geom = geometryLoader.GetGeometry(placed.geometryExpressID);
                            size_t verts = geom.vertexData.size() / 6;
                            size_t tris = geom.indexData.size() / 3;
                            totalVertices += verts;
                            totalTriangles += tris;
                            typeVerts += verts;
                            typeTris += tris;
                            elemVerts += verts;
                            elemTris += tris;
                            totalMeshes++;
                        }
                        catch (...) {}
                    }
                    elementsProcessed++;
                }
                catch (...) { elementsProcessed++; }

                if (type == webifc::schema::IFCBEAM)
                {
                    auto elemEnd = Clock::now();
                    beamTimings.push_back({expressID, ms(elemStart, elemEnd), elemVerts, elemTris});
                }
            }
            auto typeEnd = Clock::now();
            double typeTime = ms(typeStart, typeEnd);
            if (typeTime > 10.0)
                typeStats.push_back({type, elements.size(), typeTime, typeVerts, typeTris});
        }
    }

    if (parallelMode)
    {
        auto tTotal = Clock::now();
        wprintf(L"\n  TOTAL (incl. parse): %8.1f ms\n", ms(t0, tTotal));
    }
    else
    {
        auto t5 = Clock::now();
        wprintf(L"  Geometry:        %8.1f ms\n", ms(t4, t5));

        // Sort by time descending and report top types
        std::sort(typeStats.begin(), typeStats.end(),
                  [](const TypeStats& a, const TypeStats& b) { return a.timeMs > b.timeMs; });
        wprintf(L"\n  Top geometry hotspots:\n");
        wprintf(L"  %-8s  %6s  %8s  %10s  %10s\n", L"TypeID", L"Count", L"Time(ms)", L"Vertices", L"Triangles");
        for (size_t i = 0; i < typeStats.size() && i < 15; i++)
        {
            auto& s = typeStats[i];
            wprintf(L"  %-8u  %6zu  %8.1f  %10zu  %10zu\n",
                    s.type, s.count, s.timeMs, s.verts, s.tris);
        }

        // Report per-beam timings
        std::sort(beamTimings.begin(), beamTimings.end(),
                  [](const ElemTiming& a, const ElemTiming& b) { return a.timeMs > b.timeMs; });
        wprintf(L"\n  IFCBEAM per-element (top 15 slowest):\n");
        wprintf(L"  %10s  %8s  %8s  %8s\n", L"ExpressID", L"Time(ms)", L"Verts", L"Tris");
        for (size_t i = 0; i < beamTimings.size() && i < 15; i++)
        {
            auto& bt = beamTimings[i];
            wprintf(L"  %10u  %8.1f  %8zu  %8zu\n", bt.expressID, bt.timeMs, bt.verts, bt.tris);
        }
        if (!beamTimings.empty())
        {
            double total = 0, minT = 1e9, maxT = 0;
            for (auto& bt : beamTimings) { total += bt.timeMs; minT = (std::min)(minT, bt.timeMs); maxT = (std::max)(maxT, bt.timeMs); }
            wprintf(L"\n  Beam stats: min=%.1f ms, max=%.1f ms, avg=%.1f ms, total=%.1f ms\n",
                    minT, maxT, total / beamTimings.size(), total);
        }

        // ---- Summary ----
        auto tTotal = Clock::now();
        wprintf(L"  ─────────────────────────────\n");
        wprintf(L"  TOTAL:           %8.1f ms\n", ms(t0, tTotal));
        wprintf(L"\n");
        wprintf(L"  Elements:        %zu\n", elementsProcessed);
        wprintf(L"  Meshes:          %zu\n", totalMeshes);
        wprintf(L"  Vertices:        %zu\n", totalVertices);
        wprintf(L"  Triangles:       %zu\n", totalTriangles);

        // Geometry instancing stats
        size_t uniqueGeoms = geomIDHits.size();
        size_t totalGeomRefs = 0;
        size_t sharedGeoms = 0;
        for (auto& [id, count] : geomIDHits) { totalGeomRefs += count; if (count > 1) sharedGeoms++; }
        wprintf(L"\n  Geometry instancing:\n");
        wprintf(L"    Unique geom IDs:  %zu\n", uniqueGeoms);
        wprintf(L"    Total geom refs:  %zu\n", totalGeomRefs);
        wprintf(L"    Shared (>1 ref):  %zu\n", sharedGeoms);
        wprintf(L"    Instancing ratio: %.1f%%\n",
                uniqueGeoms > 0 ? (1.0 - (double)uniqueGeoms / totalGeomRefs) * 100.0 : 0.0);
    }

    wprintf(L"\n  Peak Working Set: ");

    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc)))
        wprintf(L"%.1f MB\n", pmc.PeakWorkingSetSize / (1024.0 * 1024.0));
    else
        wprintf(L"(unavailable)\n");

    return 0;
}
