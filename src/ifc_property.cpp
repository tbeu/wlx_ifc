#include "ifc_property.h"

#include <algorithm>
#include <string_view>
#include <unordered_map>

#include "schema/IfcSchemaManager.h"
#include "schema/ifc-schema.h"

namespace wlx_ifc {

// Read a string argument if the current token is a STRING, otherwise return empty.
std::string ReadOptionalStringArg(const webifc::parsing::IfcLoader& loader) {
    auto tt = loader.GetTokenType();
    if (tt == webifc::parsing::IfcTokenType::STRING) {
        loader.StepBack();
        return loader.GetDecodedStringArgument();
    }
    return {};
}

// Read an IFC value at the current read position and advance past it.
// Strips common IFC type wrappers (IFCLABEL, IFCIDENTIFIER, IFCBOOLEAN, ...)
// and formats booleans / empty values for display.
std::string ReadIfcValueArg(const webifc::parsing::IfcLoader& loader) {
    auto tt = loader.GetTokenType();
    switch (tt) {
    case webifc::parsing::IfcTokenType::SET_BEGIN: {
        // Recursively read all values inside the set
        std::string inner;
        bool first = true;
        while (true) {
            auto elemTT = loader.GetTokenType();
            if (elemTT == webifc::parsing::IfcTokenType::SET_END)
                break;
            if (!first)
                inner += ", ";
            first = false;
            loader.StepBack();
            inner += ReadIfcValueArg(loader);
        }
        return "(" + inner + ")";
    }
    case webifc::parsing::IfcTokenType::STRING: {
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
    case webifc::parsing::IfcTokenType::ENUM: {
        loader.StepBack();
        std::string e = std::string(loader.GetDecodedStringArgument());
        if (e == ".T." || e == "T")
            return "\xE2\x9C\x94"; // heavy check mark
        if (e == ".F." || e == "F")
            return "\xE2\x9C\x96"; // heavy multiplication x
        if (e == ".U.")
            return "?";
        return e;
    }
    case webifc::parsing::IfcTokenType::LABEL: {
        loader.StepBack();
        std::string labelName(loader.GetStringArgument());
        std::string inner = ReadIfcValueArg(loader); // reads the following value/set

        // Strip surrounding parentheses from typed values like IFCLABEL('X')
        if (!inner.empty() && inner.front() == '(' && inner.back() == ')')
            inner = inner.substr(1, inner.size() - 2);

        if (inner.empty() || inner == "()" || inner == "-" || inner == "?")
            return "\xF0\x9F\x9B\x87";

        if (labelName == "IFCBOOLEAN") {
            if (inner == "\xE2\x9C\x94" || inner == ".T." || inner == "T")
                return "\xE2\x9C\x94";
            if (inner == "\xE2\x9C\x96" || inner == ".F." || inner == "F")
                return "\xE2\x9C\x96";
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
std::string MapSiUnitName(std::string_view name) {
    constexpr std::pair<std::string_view, std::string_view> kUnits[] = {
        {"AMPERE", "A"},
        {"BECQUEREL", "Bq"},
        {"CANDELA", "cd"},
        {"CANDELA_PER_SQUARE_METRE", "cd/m\xC2\xB2"},
        {"COULOMB", "C"},
        {"CUBIC_METRE", "m\xC2\xB3"},
        {"CUBIC_METRE_PER_SECOND", "m\xC2\xB3/s"},
        {"DEGREE_CELSIUS", "\xC2\xB0"
                           "C"},
        {"FARAD", "F"},
        {"GRAM", "g"},
        {"GRAY", "Gy"},
        {"HENRY", "H"},
        {"HERTZ", "Hz"},
        {"JOULE", "J"},
        {"KELVIN", "K"},
        {"KILOGRAM", "kg"},
        {"LITRE", "l"},
        {"LUMEN", "lm"},
        {"LUX", "lx"},
        {"METRE", "m"},
        {"METRE_PER_SECOND", "m/s"},
        {"METRE_PER_SECOND_SQUARED", "m/s\xC2\xB2"},
        {"MOLE", "mol"},
        {"NEWTON", "N"},
        {"OHM", "\xCE\xA9"},
        {"PASCAL", "Pa"},
        {"RADIAN", "rad"},
        {"SECOND", "s"},
        {"SIEMENS", "S"},
        {"SIEVERT", "Sv"},
        {"SQUARE_METRE", "m\xC2\xB2"},
        {"STERADIAN", "sr"},
        {"TESLA", "T"},
        {"VOLT", "V"},
        {"WATT", "W"},
        {"WATT_PER_SQUARE_METRE", "W/m\xC2\xB2"},
        {"WEBER", "Wb"},
    };
    auto it = std::lower_bound(std::begin(kUnits), std::end(kUnits), name,
                               [](const auto& p, std::string_view s) { return p.first < s; });
    if (it != std::end(kUnits) && it->first == name)
        return std::string(it->second);
    return std::string(name);
}

// Map an IFC SI prefix enum name (e.g. "MILLI", "KILO") to a display prefix.
std::string MapSiPrefix(std::string_view prefix) {
    constexpr std::pair<std::string_view, std::string_view> kPrefixes[] = {
        {"ATTO", "a"}, {"CENTI", "c"}, {"DECA", "da"}, {"DECI", "d"}, {"EXA", "E"},          {"FEMTO", "f"},
        {"GIGA", "G"}, {"HECTO", "h"}, {"KILO", "k"},  {"MEGA", "M"}, {"MICRO", "\xC2\xB5"}, {"MILLI", "m"},
        {"NANO", "n"}, {"PETA", "P"},  {"PICO", "p"},  {"TERA", "T"},
    };
    auto it = std::lower_bound(std::begin(kPrefixes), std::end(kPrefixes), prefix,
                               [](const auto& p, std::string_view s) { return p.first < s; });
    if (it != std::end(kPrefixes) && it->first == prefix)
        return std::string(it->second);
    return std::string(prefix);
}

// Read an IFC enum argument and return its raw text (without dots).
std::string ReadEnumArg(const webifc::parsing::IfcLoader& loader) {
    auto tt = loader.GetTokenType();
    if (tt == webifc::parsing::IfcTokenType::ENUM) {
        loader.StepBack();
        return std::string(loader.GetDecodedStringArgument());
    }
    if (tt == webifc::parsing::IfcTokenType::EMPTY)
        return {};
    // Some files use STRING for names; accept that too
    if (tt == webifc::parsing::IfcTokenType::STRING) {
        loader.StepBack();
        return loader.GetDecodedStringArgument();
    }
    return {};
}

// Derive the IFC UnitType enum name (e.g. PLANEANGLEUNIT) from a measure type
std::string MeasureTypeToUnitType(std::string_view measureType) {
    if (measureType.size() < 3 || measureType.substr(0, 3) != "IFC")
        return {};
    auto rest = measureType.substr(3);
    auto pos = rest.rfind("MEASURE");
    if (pos != std::string_view::npos) {
        std::string s(rest.substr(0, pos));
        s += "UNIT";
        return s;
    }
    return {};
}

// Infer a display unit from a typed measure name (e.g. IFCTHERMALTRANSMITTANCEMEASURE)
// when the property's explicit Unit reference is empty.
std::string InferUnitFromMeasureType(std::string_view measureType) {
    constexpr std::pair<std::string_view, std::string_view> kInferred[] = {
        {"IFCABSORBEDDOSEMEASURE", "Gy"},
        {"IFCACCELERATIONMEASURE", "m/s\xC2\xB2"},
        {"IFCANGULARVELOCITYMEASURE", "rad/s"},
        {"IFCAREADENSITYMEASURE", "kg/m\xC2\xB2"},
        {"IFCAREAMEASURE", "m\xC2\xB2"},
        {"IFCCOUNTMEASURE", ""},
        {"IFCDISTANCEMEASURE", "m"},
        {"IFCDOSEEQUIVALENTMEASURE", "Sv"},
        {"IFCDYNAMICVISCOSITYMEASURE", "Pa\xC2\xB7s"},
        {"IFCELECTRICCAPACITANCEMEASURE", "F"},
        {"IFCELECTRICCHARGEMEASURE", "C"},
        {"IFCELECTRICCONDUCTANCEMEASURE", "S"},
        {"IFCELECTRICCURRENTMEASURE", "A"},
        {"IFCELECTRICINDUCTANCEMEASURE", "H"},
        {"IFCELECTRICRESISTANCEMEASURE", "\xCE\xA9"},
        {"IFCELECTRICVOLTAGEMEASURE", "V"},
        {"IFCENERGYMEASURE", "J"},
        {"IFCFORCEMEASURE", "N"},
        {"IFCFREQUENCYMEASURE", "Hz"},
        {"IFCHEATFLUXDENSITYMEASURE", "W/m\xC2\xB2"},
        {"IFCHEATINGVALUEMEASURE", "J/kg"},
        {"IFCILLUMINANCEMEASURE", "lx"},
        {"IFCKINEMATICVISCOSITYMEASURE", "m\xC2\xB2/s"},
        {"IFCLENGTHMEASURE", "m"},
        {"IFCLINEARFORCEMEASURE", "N/m"},
        {"IFCLINEARMOMENTMEASURE", "N\xC2\xB7m"},
        {"IFCLINEARSTIFFNESSMEASURE", "N/m"},
        {"IFCLINEARVELOCITYMEASURE", "m/s"},
        {"IFCLUMINOUSFLUXMEASURE", "lm"},
        {"IFCLUMINOUSINTENSITYDISTRIBUTIONMEASURE", "cd/m\xC2\xB2"},
        {"IFCLUMINOUSINTENSITYMEASURE", "cd"},
        {"IFCMAGNETICFLUXDENSITYMEASURE", "T"},
        {"IFCMAGNETICFLUXMEASURE", "Wb"},
        {"IFCMASSFLOWRATEMEASURE", "kg/s"},
        {"IFCMASSMEASURE", "kg"},
        {"IFCMASSDENSITYMEASURE", "kg/m\xC2\xB3"},
        {"IFCMASSPERLENGTHMEASURE", "kg/m"},
        {"IFCMODULUSOFELASTICITYMEASURE", "Pa"},
        {"IFCMOLECULARWEIGHTMEASURE", "g/mol"},
        {"IFCMOMENTOFINERTIAMEASURE", "m\xE2\x81\xB4"},
        {"IFCMONETARYMEASURE", ""},
        {"IFCNONNEGATIVELENGTHMEASURE", "m"},
        {"IFCNORMALISEDRATIOMEASURE", ""},
        {"IFCNUMERICMEASURE", ""},
        {"IFCPHMEASURE", ""},
        {"IFCPLANARFORCEMEASURE", "N/m"},
        {"IFCPLANEANGLEMEASURE", "rad"},
        {"IFCPOSITIVEAREAMEASURE", "m\xC2\xB2"},
        {"IFCPOSITIVELENGTHMEASURE", "m"},
        {"IFCPOSITIVEMASSMEASURE", "kg"},
        {"IFCPOSITIVEPLANEANGLEMEASURE", "rad"},
        {"IFCPOSITIVEPRESSUREMEASURE", "Pa"},
        {"IFCPOSITIVERATIOMEASURE", ""},
        {"IFCPOSITIVEVOLUMEMEASURE", "m\xC2\xB3"},
        {"IFCPOWERMEASURE", "W"},
        {"IFCPRESSUREMEASURE", "Pa"},
        {"IFCRADIOACTIVITYMEASURE", "Bq"},
        {"IFCRATIOMEASURE", ""},
        {"IFCROTATIONALFREQUENCYMEASURE", "Hz"},
        {"IFCROTATIONALSTIFFNESSMEASURE", "N\xC2\xB7m/rad"},
        {"IFCSECTIONMODULUSMEASURE", "m\xC2\xB3"},
        {"IFCSHEARMODULUSMEASURE", "Pa"},
        {"IFCSOLIDANGLEMEASURE", "sr"},
        {"IFCSOUNDPOWERMEASURE", "W"},
        {"IFCSOUNDPRESSUREMEASURE", "Pa"},
        {"IFCSPECIFICHEATCAPACITYMEASURE", "J/(kg\xC2\xB7K)"},
        {"IFCTEMPERATUREGRADIENTMEASURE", "K/m"},
        {"IFCTEMPERATURERATEOFCHANGEMEASURE", "K/s"},
        {"IFCTEMPERATUREMEASURE", "\xC2\xB0"
                                  "C"},
        {"IFCTHERMALADMITTANCEMEASURE", "W/(m\xC2\xB2\xC2\xB7K)"},
        {"IFCTHERMALCONDUCTIVITYMEASURE", "W/(m\xC2\xB7K)"},
        {"IFCTHERMALEXPANSIONCOEFFICIENTMEASURE", "1/K"},
        {"IFCTHERMALRESISTANCEMEASURE", "m\xC2\xB2\xC2\xB7K/W"},
        {"IFCTHERMALTRANSMITTANCEMEASURE", "W/(m\xC2\xB2\xC2\xB7K)"},
        {"IFCTHERMODYNAMICTEMPERATUREMEASURE", "K"},
        {"IFCTIMEMEASURE", "s"},
        {"IFCTORQUEMEASURE", "N\xC2\xB7m"},
        {"IFCVOLUMEMEASURE", "m\xC2\xB3"},
        {"IFCVOLUMETRICFLOWRATEMEASURE", "m\xC2\xB3/s"},
    };
    auto it = std::lower_bound(std::begin(kInferred), std::end(kInferred), measureType,
                               [](const auto& p, std::string_view s) { return p.first < s; });
    if (it != std::end(kInferred) && it->first == measureType)
        return std::string(it->second);
    return {};
}

// Parse IFC unit entities (IfcSIUnit, IfcConversionBasedUnit, IfcDerivedUnit)
// and build model.unitMap keyed by unit expressID. Also parses IfcUnitAssignment
// to build model.projectUnits (UnitType -> display unit).
void LoadIfcUnits(const webifc::parsing::IfcLoader& loader, IFCModel& model) {
    model.unitMap.clear();
    model.projectUnits.clear();

    // IfcSIUnit: Arg2=Prefix, Arg3=Name
    auto siUnitIDs = loader.GetExpressIDsWithType(webifc::schema::IFCSIUNIT);
    for (uint32_t uid : siUnitIDs) {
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
    for (uint32_t uid : convUnitIDs) {
        loader.MoveToArgumentOffset(uid, 2);
        std::string name = ReadOptionalStringArg(loader);
        if (name == "DEGREE") {
            name = "\xC2\xB0";
        } else if (name.empty()) {
            name = "unit";
        }
        model.unitMap[uid] = name;
    }

    // IfcDerivedUnit: Arg2=Name(string, optional)
    auto derivedUnitIDs = loader.GetExpressIDsWithType(webifc::schema::IFCDERIVEDUNIT);
    for (uint32_t uid : derivedUnitIDs) {
        loader.MoveToArgumentOffset(uid, 2);
        std::string name = ReadOptionalStringArg(loader);
        if (name.empty()) {
            loader.MoveToArgumentOffset(uid, 1);
            name = ReadEnumArg(loader);
        }
        if (name.empty())
            name = "derived unit";
        model.unitMap[uid] = name;
    }

    // IfcMonetaryUnit: Arg0=Currency (enum)
    auto monUnitIDs = loader.GetExpressIDsWithType(webifc::schema::IFCMONETARYUNIT);
    for (uint32_t uid : monUnitIDs) {
        loader.MoveToArgumentOffset(uid, 0);
        std::string currency = ReadEnumArg(loader);
        if (currency.empty())
            currency = "?";
        model.unitMap[uid] = currency;
    }

    // IfcUnitAssignment: Arg0=Units (set of unit refs) -> build UnitType -> unit map
    auto unitAssignmentIDs = loader.GetExpressIDsWithType(webifc::schema::IFCUNITASSIGNMENT);
    for (uint32_t uaID : unitAssignmentIDs) {
        loader.MoveToArgumentOffset(uaID, 0);
        auto unitOffsets = loader.GetSetArgument();
        for (uint32_t off : unitOffsets) {
            if (loader.GetTokenType(off) != webifc::parsing::IfcTokenType::REF)
                continue;
            uint32_t unitID = loader.GetRefArgument(off);
            if (!loader.IsValidExpressID(unitID))
                continue;

            uint32_t uType = loader.GetLineType(unitID);
            if (uType == webifc::schema::IFCMONETARYUNIT) {
                auto it = model.unitMap.find(unitID);
                if (it != model.unitMap.end())
                    model.projectUnits["MONETARYUNIT"] = it->second;
                continue;
            }
            if (uType != webifc::schema::IFCSIUNIT && uType != webifc::schema::IFCCONVERSIONBASEDUNIT &&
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
void LoadIfcProperties(const webifc::parsing::IfcLoader& loader, IFCModel& model) {
    model.elementProperties.clear();

    auto relIDs = loader.GetExpressIDsWithType(webifc::schema::IFCRELDEFINESBYPROPERTIES);
    for (uint32_t relID : relIDs) {
        // Arg 4 = RelatedObjects (set of element refs)
        loader.MoveToArgumentOffset(relID, 4);
        auto relatedOffsets = loader.GetSetArgument();
        if (relatedOffsets.empty())
            continue;

        std::vector<uint32_t> relatedObjects;
        relatedObjects.reserve(relatedOffsets.size());
        for (uint32_t off : relatedOffsets) {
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
        for (uint32_t off : propOffsets) {
            if (loader.GetTokenType(off) == webifc::parsing::IfcTokenType::REF)
                propIDs.push_back(loader.GetRefArgument(off));
        }

        IFCPropertySet pset;
        pset.name = psName;

        // Recursively walk property definitions. IfcComplexProperty is a container
        // (Arg 0 = Name, Arg 2 = UsageName, Arg 3 = HasProperties) that nests other
        // IfcProperty instances. Without this the whole property set would collapse
        // to an empty list and the popup would show "PSet: Dokumente" with no children.
        //
        // The result is stored as a real nested tree (IFCProperty.children) so the
        // entity-inspection popup can render it like BimVision, with one indent
        // level per nesting depth instead of a flat "A > B > C" string.
        std::function<IFCProperty(uint32_t, int)> ReadProperty = [&](uint32_t propID, int depth) -> IFCProperty {
            IFCProperty node;
            if (depth > 20 || !loader.IsValidExpressID(propID))
                return node;
            uint32_t propType = loader.GetLineType(propID);

            if (propType == webifc::schema::IFCPROPERTYSINGLEVALUE) {
                // Arg 0 = Name
                loader.MoveToArgumentOffset(propID, 0);
                node.name = ReadOptionalStringArg(loader);
                if (node.name.empty())
                    node.name = "Property";

                // Arg 2 = NominalValue
                loader.MoveToArgumentOffset(propID, 2);
                std::string inferredUnit;
                auto valTT = loader.GetTokenType();
                if (valTT == webifc::parsing::IfcTokenType::LABEL) {
                    loader.StepBack();
                    std::string measureType(loader.GetStringArgument());
                    inferredUnit = InferUnitFromMeasureType(measureType);
                    // Override with the project's unit for this measure type if available
                    std::string unitTypeName = MeasureTypeToUnitType(measureType);
                    if (!unitTypeName.empty()) {
                        auto puIt = model.projectUnits.find(unitTypeName);
                        if (puIt != model.projectUnits.end())
                            inferredUnit = puIt->second;
                    }
                    loader.MoveToArgumentOffset(propID, 2);
                }
                node.value = ReadIfcValueArg(loader);

                // Arg 3 = Unit (optional ref)
                loader.MoveToArgumentOffset(propID, 3);
                auto unitTT = loader.GetTokenType();
                if (unitTT == webifc::parsing::IfcTokenType::REF) {
                    loader.StepBack();
                    uint32_t unitID = loader.GetRefArgument();
                    auto uIt = model.unitMap.find(unitID);
                    if (uIt != model.unitMap.end()) {
                        node.unit = uIt->second;
                    } else {
                        node.unit = "*";
                    }
                }
                if (node.unit.empty() && !inferredUnit.empty())
                    node.unit = inferredUnit;
            } else if (propType == webifc::schema::IFCPROPERTYENUMERATEDVALUE) {
                loader.MoveToArgumentOffset(propID, 0);
                node.name = ReadOptionalStringArg(loader);
                if (node.name.empty())
                    node.name = "Property";
                node.value = "(enumerated)";
            } else if (propType == webifc::schema::IFCPROPERTYBOUNDEDVALUE) {
                loader.MoveToArgumentOffset(propID, 0);
                node.name = ReadOptionalStringArg(loader);
                if (node.name.empty())
                    node.name = "Property";
                node.value = "(bounded)";
            } else if (propType == webifc::schema::IFCPROPERTYLISTVALUE) {
                loader.MoveToArgumentOffset(propID, 0);
                node.name = ReadOptionalStringArg(loader);
                if (node.name.empty())
                    node.name = "Property";
                node.value = "(list)";
            } else if (propType == webifc::schema::IFCCOMPLEXPROPERTY) {
                // Arg 0 = Name, Arg 2 = UsageName, Arg 3 = HasProperties (set of refs)
                loader.MoveToArgumentOffset(propID, 0);
                node.name = ReadOptionalStringArg(loader);
                if (node.name.empty())
                    node.name = "ComplexProperty";

                loader.MoveToArgumentOffset(propID, 3);
                auto nestedOffsets = loader.GetSetArgument();
                for (uint32_t off : nestedOffsets) {
                    if (loader.GetTokenType(off) != webifc::parsing::IfcTokenType::REF)
                        continue;
                    uint32_t nestedID = loader.GetRefArgument(off);
                    node.children.push_back(ReadProperty(nestedID, depth + 1));
                }
            }
            return node;
        };

        for (uint32_t propID : propIDs) {
            pset.properties.push_back(ReadProperty(propID, 0));
        }

        // Attach the parsed property set to every related element
        for (uint32_t elemID : relatedObjects) {
            model.elementProperties[elemID].push_back(pset);
        }
    }
}

// Expand a compressed 22-character IFC GUID (6 bits per character, 132 bits
// with 4 leading padding bits) into the original 128-bit UUID string
// "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx". Returns an empty string if the
// input is not a valid compressed GUID.
static std::string ExpandIfcGuid(std::string_view guid) {
    static constexpr char kBase16[] = "0123456789ABCDEF";
    auto base64Value = [](char c) -> int {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'A' && c <= 'Z')
            return c - 'A' + 10;
        if (c >= 'a' && c <= 'z')
            return c - 'a' + 36;
        if (c == '_')
            return 62;
        if (c == '$')
            return 63;
        return -1;
    };

    if (guid.size() != 22)
        return {};

    // Each pair of characters (12 bits) expands to 3 hex digits, yielding
    // 33 hex digits in total. The first digit is the 4-bit zero padding, so
    // the original UUID is the remaining 32 hex digits.
    char hex[34];
    int oi = 0;
    for (size_t i = 0; i < 22; i += 2) {
        int hi = base64Value(guid[i]);
        int lo = base64Value(guid[i + 1]);
        if (hi < 0 || lo < 0)
            return {};
        int n = (hi << 6) | lo;
        hex[oi + 0] = kBase16[(n >> 8) & 0xF];
        hex[oi + 1] = kBase16[(n >> 4) & 0xF];
        hex[oi + 2] = kBase16[n & 0xF];
        oi += 3;
    }

    std::string uuid;
    uuid.reserve(36);
    uuid.append(hex + 1, 8);
    uuid += '-';
    uuid.append(hex + 9, 4);
    uuid += '-';
    uuid.append(hex + 13, 4);
    uuid += '-';
    uuid.append(hex + 17, 4);
    uuid += '-';
    uuid.append(hex + 21, 12);
    return uuid;
}

// Parse Name, GlobalId and the expanded 128-bit UUID for every element that
// has a mesh and store them in model.elementIdentities keyed by expressID.
void LoadIfcIdentities(const webifc::parsing::IfcLoader& loader, IFCModel& model) {
    model.elementIdentities.clear();

    for (const auto& mesh : model.meshes) {
        uint32_t expressID = mesh.expressID;
        if (expressID == 0 || model.elementIdentities.count(expressID))
            continue;

        IFCIdentity ident;
        // IfcRoot: Arg 0 = GlobalId, Arg 2 = Name. Non-root entities (e.g.
        // geometry resources) have no such attributes and yield empty strings.
        loader.MoveToArgumentOffset(expressID, 0);
        std::string rawGlobalId = ReadOptionalStringArg(loader);
        ident.originalGuid = ExpandIfcGuid(rawGlobalId);
        if (!ident.originalGuid.empty())
            ident.globalId = std::move(rawGlobalId);

        loader.MoveToArgumentOffset(expressID, 2);
        ident.name = ReadOptionalStringArg(loader);

        if (ident.name.empty() && ident.globalId.empty())
            continue;
        model.elementIdentities.emplace(expressID, std::move(ident));
    }
}

} // namespace wlx_ifc
