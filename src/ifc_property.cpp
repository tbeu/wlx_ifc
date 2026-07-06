#include "ifc_property.h"

#include <unordered_map>

#include "schema/IfcSchemaManager.h"
#include "schema/ifc-schema.h"

namespace wlx_ifc
{

// Read a string argument if the current token is a STRING, otherwise return empty.
std::string ReadOptionalStringArg(webifc::parsing::IfcLoader& loader)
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
std::string ReadIfcValueArg(webifc::parsing::IfcLoader& loader)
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
std::string MapSiUnitName(const std::string& name)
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
std::string MapSiPrefix(const std::string& prefix)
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
std::string ReadEnumArg(webifc::parsing::IfcLoader& loader)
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
std::string MeasureTypeToUnitType(const std::string& measureType)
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
std::string InferUnitFromMeasureType(const std::string& measureType)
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
void LoadIfcUnits(webifc::parsing::IfcLoader& loader, IFCModel& model)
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
void LoadIfcProperties(webifc::parsing::IfcLoader& loader, IFCModel& model)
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

} // namespace wlx_ifc
