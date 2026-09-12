#pragma once

#include "ifc_model.h"

#include <string>
#include <string_view>

#include "parsing/IfcLoader.h"

namespace wlx_ifc {

// Read a string argument if the current token is a STRING, otherwise return empty.
std::string ReadOptionalStringArg(const webifc::parsing::IfcLoader& loader);

// Read an IFC value at the current read position and advance past it.
// Strips common IFC type wrappers (IFCLABEL, IFCIDENTIFIER, IFCBOOLEAN, ...)
// and formats booleans / empty values for display.
std::string ReadIfcValueArg(const webifc::parsing::IfcLoader& loader);

// Read an IFC enum argument and return its raw text (without dots).
std::string ReadEnumArg(const webifc::parsing::IfcLoader& loader);

// Map an IFC SI-unit enum name (e.g. "METRE", "SQUARE_METRE") to a display symbol.
std::string MapSiUnitName(std::string_view name);

// Map an IFC SI prefix enum name (e.g. "MILLI", "KILO") to a display prefix.
std::string MapSiPrefix(std::string_view prefix);

// Derive the IFC UnitType enum name (e.g. PLANEANGLEUNIT) from a measure type
// name (e.g. IFCPLANEANGLEMEASURE).
std::string MeasureTypeToUnitType(std::string_view measureType);

// Infer a display unit from a typed measure name (e.g. IFCTHERMALTRANSMITTANCEMEASURE)
// when the property's explicit Unit reference is empty.
std::string InferUnitFromMeasureType(std::string_view measureType);

// Parse IFC unit entities (IfcSIUnit, IfcConversionBasedUnit, IfcDerivedUnit)
// and build model.unitMap keyed by unit expressID. Also parses IfcUnitAssignment
// to build model.projectUnits (UnitType -> display unit).
void LoadIfcUnits(const webifc::parsing::IfcLoader& loader, IFCModel& model);

// Parse IFC property sets attached to elements via IfcRelDefinesByProperties
// and store them in model.elementProperties keyed by element expressID.
void LoadIfcProperties(const webifc::parsing::IfcLoader& loader, IFCModel& model);

// Parse Name, GlobalId and the expanded 128-bit UUID for every element that
// has a mesh in the model and store them in model.elementIdentities keyed by
// element expressID.
void LoadIfcIdentities(const webifc::parsing::IfcLoader& loader, IFCModel& model);

} // namespace wlx_ifc
