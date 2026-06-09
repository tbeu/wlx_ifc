/* ifc_shared.cpp — Implementation of shared IFC loading helpers. */

#include "ifc_shared.h"

#include <cstring>
#include <fstream>
#include <memory>
#include <process.h>
#include <vector>

#include <spdlog/spdlog.h>

#include "geometry/IfcGeometryProcessor.h"
#include "parsing/IfcLoader.h"
#include "schema/IfcSchemaManager.h"
#include "schema/ifc-schema.h"

namespace ifc_shared
{

// --------------------------------------------------------------------------
//  WorkerProc
// --------------------------------------------------------------------------

unsigned __stdcall WorkerProc(void* param) noexcept
{
    auto p = static_cast<WorkerParam*>(param);
    __try
    {
        p->fn();
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        SPDLOG_WARN("Worker thread crashed with structured exception");
    }
    delete p;
    return 0;
}

// --------------------------------------------------------------------------
//  ReadFileIntoString
// --------------------------------------------------------------------------

bool ReadFileIntoString(const wchar_t* path, std::string& out)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return false;

    file.seekg(0, std::ios::end);
    auto size = file.tellg();
    if (size <= 0)
        return false;
    file.seekg(0, std::ios::beg);

    out.resize(static_cast<size_t>(size));
    if (!file.read(out.data(), size))
        return false;

    return true;
}

// --------------------------------------------------------------------------
//  CreateProcessor
// --------------------------------------------------------------------------

webifc::geometry::IfcGeometryProcessor CreateProcessor(
    webifc::parsing::IfcLoader& loader,
    webifc::schema::IfcSchemaManager& schemaManager,
    bool coordinateToOrigin)
{
    webifc::geometry::IfcGeometryProcessor proc(
        loader, schemaManager,
        CIRCLE_SEGMENTS,
        coordinateToOrigin,
        /*TOLERANCE_PLANE_INTERSECTION=*/1.0E-01,
        /*TOLERANCE_PLANE_DEVIATION=*/3.0E-04,
        /*TOLERANCE_BACK_DEVIATION_DISTANCE=*/3.0E-04,
        /*TOLERANCE_INSIDE_OUTSIDE_PERIMETER=*/1.0E-10,
        /*TOLERANCE_SCALAR_EQUALITY=*/1.0E-04,
        /*PLANE_REFIT_ITERATIONS=*/10,
        /*BOOLEAN_UNION_THRESHOLD=*/150);
    proc.SetExportPolylines(true);
    return proc;
}

// --------------------------------------------------------------------------
//  CollectTypeBatches
// --------------------------------------------------------------------------

std::vector<TypeElementBatch> CollectTypeBatches(
    webifc::schema::IfcSchemaManager& schemaManager,
    webifc::parsing::IfcLoader& loader,
    size_t& totalElements)
{
    std::vector<TypeElementBatch> batches;
    totalElements = 0;

    const auto& elementList = schemaManager.GetIfcElementList();
    for (auto type : elementList)
    {
        if (type == webifc::schema::IFCOPENINGELEMENT ||
            type == webifc::schema::IFCANNOTATION ||
            type == webifc::schema::IFCSPACE)
            continue;

        auto ids = loader.GetExpressIDsWithType(type);
        if (ids.empty())
            continue;

        totalElements += ids.size();
        batches.push_back({type, std::move(ids)});
    }

    return batches;
}

// --------------------------------------------------------------------------
//  ComputeCoordinationMatrix
// --------------------------------------------------------------------------

glm::dmat4 ComputeCoordinationMatrix(
    webifc::parsing::IfcLoader& loader,
    webifc::schema::IfcSchemaManager& schemaManager,
    const std::vector<TypeElementBatch>& typeBatches)
{
    glm::dmat4 matrix(1.0);

    // Create a temporary processor with coordinateToOrigin=true so it
    // computes the centering offset from the first element's geometry.
    auto coordProc = CreateProcessor(loader, schemaManager, true);

    bool found = false;
    for (auto& tb : typeBatches)
    {
        for (auto id : tb.ids)
        {
            try
            {
                auto flatMesh = coordProc.GetFlatMesh(id);
                if (!flatMesh.geometries.empty())
                {
                    found = true;
                    break;
                }
            }
            catch (...)
            {
            }
        }
        if (found)
            break;
    }

    if (found)
        matrix = coordProc.GetCoordinationMatrix();

    return matrix;
}

// --------------------------------------------------------------------------
//  PartitionWork
// --------------------------------------------------------------------------

std::vector<std::vector<std::pair<uint32_t, uint32_t>>> PartitionWork(
    const std::vector<TypeElementBatch>& typeBatches,
    unsigned int numWorkers)
{
    std::vector<std::vector<std::pair<uint32_t, uint32_t>>> perWorker(numWorkers);
    size_t idx = 0;
    for (auto& tb : typeBatches)
        for (auto id : tb.ids)
            perWorker[idx++ % numWorkers].push_back({tb.type, id});
    return perWorker;
}

// --------------------------------------------------------------------------
//  LaunchAndWaitWorkers
// --------------------------------------------------------------------------

void LaunchAndWaitWorkers(
    std::vector<std::function<void()>> workerFns,
    std::vector<std::exception_ptr>& workerExceptions)
{
    unsigned int numWorkers = static_cast<unsigned int>(workerFns.size());
    std::vector<HANDLE> handles(numWorkers, nullptr);

    for (unsigned int w = 0; w < numWorkers; w++)
    {
        auto param = std::make_unique<WorkerParam>();
        param->fn = std::move(workerFns[w]);

        HANDLE h = reinterpret_cast<HANDLE>(
            _beginthreadex(nullptr, 2 * 1024 * 1024, WorkerProc,
                           param.get(), 0, nullptr));
        if (h)
        {
            param.release(); // ownership transferred to thread
            handles[w] = h;
        }
        else
        {
            // Thread creation failed — run inline on the calling thread
            auto err = errno;
            SPDLOG_WARN("_beginthreadex failed (errno={}) — running inline", err);
            param->fn();
        }
    }

    // Wait for all worker threads
    for (auto h : handles)
    {
        if (h)
        {
            WaitForSingleObject(h, INFINITE);
            CloseHandle(h);
        }
    }

    // Log first non-OOM exception (if any)
    for (auto& ex : workerExceptions)
        if (ex)
        {
            try { std::rethrow_exception(ex); }
            catch (const std::exception& e) { SPDLOG_ERROR("Worker exception: {}", e.what()); }
            catch (...) { SPDLOG_ERROR("Worker threw unknown exception"); }
            break;
        }
}

} // namespace ifc_shared
