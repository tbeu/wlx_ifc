/* ifc_shared.h — Shared IFC loading infrastructure used by wlx_ifc and bench_ifc. */

#pragma once

#include <cstdint>
#include <exception>
#include <functional>
#include <string>
#include <vector>

#include <glm/glm.hpp>

// Note: IfcSchemaManager is assumed to be read-only after construction.
// IfcGeometryProcessor may be created per worker thread sharing the same
// schemaManager reference, which requires read-only access for thread safety.
namespace webifc::parsing   { class IfcLoader; }
namespace webifc::schema    { class IfcSchemaManager; }
namespace webifc::geometry  { class IfcGeometryProcessor; }

namespace ifc_shared
{

// --------------------------------------------------------------------------
//  Constants (shared across plugin and benchmark)
// --------------------------------------------------------------------------

constexpr uint32_t TAPE_SIZE        = 67108864;
constexpr uint64_t MEMORY_LIMIT     = 2147483648ULL;
constexpr uint32_t LINEWRITER_BUF   = 10000;
constexpr uint16_t CIRCLE_SEGMENTS  = 12;

// Cap the number of parallel workers to limit peak memory.
constexpr unsigned int MAX_WORKERS = 4;

// --------------------------------------------------------------------------
//  Worker thread infrastructure
// --------------------------------------------------------------------------

/// Holds a callable for a single worker thread.
struct WorkerParam
{
    std::function<void()> fn;
};

/// Thread entry point (unsigned __stdcall).  Calls p->fn() inside a SEH
/// guard, then deletes p.  Suitable for _beginthreadex.
unsigned __stdcall WorkerProc(void* param) noexcept;

// --------------------------------------------------------------------------
//  IFC element batch
// --------------------------------------------------------------------------

struct TypeElementBatch
{
    uint32_t type;
    std::vector<uint32_t> ids;
};

// --------------------------------------------------------------------------
//  Helpers
// --------------------------------------------------------------------------

/// Read a binary file into a string.  Returns false on error.
bool ReadFileIntoString(const wchar_t* path, std::string& out);

/// Create an IfcGeometryProcessor with the project-wide tolerance defaults
/// and export-polylines enabled.
webifc::geometry::IfcGeometryProcessor CreateProcessor(
    webifc::parsing::IfcLoader& loader,
    webifc::schema::IfcSchemaManager& schemaManager,
    bool coordinateToOrigin);

/// Iterate the ifc element list, skip OPENINGELEMENT / ANNOTATION / SPACE,
/// and return batches of (type, ids).  Sets totalElements to the sum of
/// ids across all batches.
std::vector<TypeElementBatch> CollectTypeBatches(
    webifc::schema::IfcSchemaManager& schemaManager,
    webifc::parsing::IfcLoader& loader,
    size_t& totalElements);

/// Walk through the batches to find the first element with non-empty
/// geometry, then extract its coordination (centering) matrix.
/// Returns identity if no element has geometry.
glm::dmat4 ComputeCoordinationMatrix(
    webifc::parsing::IfcLoader& loader,
    webifc::schema::IfcSchemaManager& schemaManager,
    const std::vector<TypeElementBatch>& typeBatches);

/// Round-robin partition of element (type, id) pairs across numWorkers
/// slots.  Returns a vector of length numWorkers.
std::vector<std::vector<std::pair<uint32_t, uint32_t>>> PartitionWork(
    const std::vector<TypeElementBatch>& typeBatches,
    unsigned int numWorkers);

/// Launch one _beginthreadex worker per function in workerFns, wait for
/// all to complete, and rethrow the first non-OOM exception (if any).
/// workerFns[i] is called directly if thread creation fails.
void LaunchAndWaitWorkers(
    std::vector<std::function<void()>> workerFns,
    std::vector<std::exception_ptr>& workerExceptions);

} // namespace ifc_shared
