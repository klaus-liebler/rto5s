// SPDX-License-Identifier: MIT
using System.Globalization;
using System.Text;
using UniversalRegisterAccess.Model;

namespace UniversalRegisterAccess.Generators;

/// <summary>Generates the BACnet objects of the register map for rtoos (register_map_bacnet.hpp,
/// rtos/bacnet/objects.hpp): one rtos::bacnet::PointDef per register with [BacnetObject] (opt-in),
/// its intrinsic reporting ([BacnetAlarm]) and the Trend Logs ([BacnetTrend]). The Notification
/// Class objects the alarms refer to are the firmware's (device configuration, not registers).
///
/// Everything a BACnet object needs that the register map already has is taken from it: the table
/// (ReadOnly -> input, ReadWrite -> holding), address, width and signedness, the description, and
/// Min/Max, which bound Min_Pres_Value/Max_Pres_Value of an analog object (else the type's range).
/// The C++ side static_asserts rtos::bacnet::points_valid() on the result.</summary>
public static class BacnetGenerator
{
    /// <summary>The names of rtos::bacnet::Units (rtos/bacnet/types.hpp).</summary>
    public static readonly IReadOnlySet<string> UnitNames = new HashSet<string>(StringComparer.Ordinal)
    {
        "Milliamperes", "Amperes", "Volts", "KilowattHours", "Hertz", "PercentRelativeHumidity", "Millimeters",
        "Meters", "Luxes", "Kilograms", "Watts", "Kilowatts", "Pascals", "Kilopascals", "Bars", "DegreesCelsius",
        "Minutes", "Seconds", "DegreesAngular", "NoUnits", "Percent", "RevolutionsPerMinute", "Centimeters",
        "Millivolts", "Milliwatts", "Millibars", "Milliseconds", "Grams",
    };

    /// <summary>The fault reliabilities a fault register may report (rtos::bacnet::Reliability).</summary>
    public static readonly IReadOnlySet<string> FaultReliabilities = new HashSet<string>(StringComparer.Ordinal)
    {
        "NoSensor", "OverRange", "UnderRange", "UnreliableOther", "CommunicationFailure",
    };

    public static string Generate(IReadOnlyList<RegionDef> regions)
    {
        var registers = regions.SelectMany(r => r.Registers).ToList();
        var byName = registers.ToDictionary(r => r.Name, StringComparer.Ordinal);
        // Object_List order: by object type, then instance
        var points = registers.Where(r => r.Bacnet is not null).OrderBy(r => r.Bacnet!.Type).ThenBy(r => r.Bacnet!.Instance).ToList();
        Validate(points, byName);

        var sb = new StringBuilder();
        sb.AppendLine(GeneratedFileHeader.CppText);
        sb.AppendLine("#pragma once");
        sb.AppendLine();
        sb.AppendLine("#include <array>");
        sb.AppendLine("#include <cstddef>");
        sb.AppendLine("#include <cstdint>");
        sb.AppendLine("#include <string_view>");
        sb.AppendLine();
        sb.AppendLine("#include \"rtos/bacnet/objects.hpp\"");
        sb.AppendLine();
        sb.AppendLine("namespace register_map::bacnet {");
        sb.AppendLine();
        sb.AppendLine("namespace bn = rtos::bacnet;");
        sb.AppendLine("using rtos::modbus::Table;");
        sb.AppendLine();

        // multi-state texts and register values
        foreach (var r in points.Where(r => r.Bacnet!.States is not null))
        {
            var b = r.Bacnet!;
            var id = Naming.Snake(r.Name);
            sb.AppendLine($"inline constexpr std::array<std::string_view, {b.States!.Count}> {id}_states{{{string.Join(", ", b.States.Select(Str))}}};");
            if (b.StateValues is not null)
            {
                sb.AppendLine($"inline constexpr std::array<std::uint16_t, {b.StateValues.Count}> {id}_state_values{{{string.Join(", ", b.StateValues)}}};");
            }
        }
        if (points.Any(r => r.Bacnet!.States is not null)) sb.AppendLine();

        sb.AppendLine("/// The register-backed objects (Object_List order after the Device object).");
        sb.AppendLine($"inline constexpr std::array<bn::PointDef, {points.Count}> points{{{{");
        foreach (var r in points)
        {
            sb.AppendLine(Point(r, byName));
        }
        sb.AppendLine("}};");
        sb.AppendLine("static_assert(bn::points_valid(points));");
        sb.AppendLine();

        var trends = points.Where(r => r.BacnetTrend is not null).OrderBy(r => r.BacnetTrend!.Instance).ToList();
        sb.AppendLine("/// Polled Trend Logs of the objects' Present_Value.");
        sb.AppendLine($"inline constexpr std::array<bn::TrendLogDef, {trends.Count}> trend_logs{{{{");
        foreach (var r in trends)
        {
            var b = r.Bacnet!;
            var t = r.BacnetTrend!;
            var name = b.Name ?? r.Name;
            sb.AppendLine($"    {{.instance = {t.Instance}, .name = {Str(t.Name ?? $"{name} Trend")}, .description = {Str($"Trend {name}")}, " +
                          $".monitored = {{bn::ObjectType::{b.Type}, {b.Instance}}}, .interval_s = {t.IntervalS}, .records = {t.Records}}},");
        }
        sb.AppendLine("}};");
        sb.AppendLine();
        sb.AppendLine("/// Records of all trend logs (rtos::bacnet::DeviceStorage).");
        sb.AppendLine($"inline constexpr std::size_t trend_records = {trends.Sum(r => r.BacnetTrend!.Records)};");
        sb.AppendLine();
        sb.AppendLine("}  // namespace register_map::bacnet");
        return sb.ToString();
    }

    private static string Point(RegisterDef r, IReadOnlyDictionary<string, RegisterDef> byName)
    {
        var b = r.Bacnet!;
        var id = Naming.Snake(r.Name);
        var f = new List<string>
        {
            $".type = bn::ObjectType::{b.Type}",
            $".instance = {b.Instance}",
            $".name = {Str(b.Name ?? r.Name)}",
            $".description = {Str(OneLine(r.Description))}",
            $".value = {Ref(r)}",
        };
        if (IsAnalog(b.Type))
        {
            var (lo, hi) = RawRange(r);
            var a = lo * b.Scale + b.Offset;
            var z = hi * b.Scale + b.Offset;
            f.Add($".units = bn::Units::{b.Units ?? "NoUnits"}");
            f.Add($".scale = {Flt(b.Scale)}");
            f.Add($".offset = {Flt(b.Offset)}");
            f.Add($".min_value = {Flt(Math.Min(a, z))}");
            f.Add($".max_value = {Flt(Math.Max(a, z))}");
            f.Add($".cov_increment = {Flt(b.CovIncrement)}");
        }
        if (b.InactiveText is not null) f.Add($".inactive_text = {Str(b.InactiveText)}");
        if (b.ActiveText is not null) f.Add($".active_text = {Str(b.ActiveText)}");
        if (b.States is not null) f.Add($".states = {id}_states");
        if (b.StateValues is not null) f.Add($".state_values = {id}_state_values");
        if (b.FaultRegister is not null)
        {
            f.Add(".has_fault = true");
            f.Add($".fault = {Ref(byName[b.FaultRegister])}");
            f.Add($".fault_reliability = bn::Reliability::{b.FaultReliability ?? "NoSensor"}");
        }
        if (b.RelinquishDefault != 0) f.Add($".relinquish_default = {Flt(b.RelinquishDefault)}");
        if (r.BacnetAlarm is { } al)
        {
            var g = new List<string>
            {
                ".enabled = true",
                $".notification_class = {al.NotificationClass}",
            };
            if (al.Event) g.Add(".notify_type = bn::NotifyType::Event");
            if (al.TimeDelay != 0) g.Add($".time_delay_s = {al.TimeDelay}");
            if (IsAnalog(b.Type))
            {
                if (al.HighLimit is { } h) g.Add($".high_limit = {Flt(h)}");
                if (al.LowLimit is { } l) g.Add($".low_limit = {Flt(l)}");
                g.Add($".deadband = {Flt(al.Deadband)}");
                var enable = new List<string>();
                if (al.LowLimit is not null) enable.Add("bn::limit_enable::low");
                if (al.HighLimit is not null) enable.Add("bn::limit_enable::high");
                g.Add($".limit_enable = {string.Join(" | ", enable)}");
            }
            else if (IsBinary(b.Type))
            {
                g.Add($".alarm_values = {al.AlarmValue}");
            }
            else
            {
                var mask = al.AlarmStates!.Aggregate(0u, (m, s) => m | (1u << (s - 1)));
                g.Add($".alarm_values = 0x{mask:X}u");
            }
            f.Add($".alarm = {{{string.Join(", ", g)}}}");
        }
        return $"    {{{string.Join(", ", f)}}},  // {r.Name}";
    }

    private static void Validate(IReadOnlyList<RegisterDef> points, IReadOnlyDictionary<string, RegisterDef> byName)
    {
        var ids = new HashSet<(BacnetObjectType, int)>();
        var names = new HashSet<string>(StringComparer.Ordinal);
        var trends = new HashSet<int>();
        foreach (var r in points)
        {
            var b = r.Bacnet!;
            var label = $"[BacnetObject] an \"{r.Name}\"";
            if (b.Instance < 0 || b.Instance >= 0x3F_FFFF)
                throw new SchemaException($"{label}: Instanz {b.Instance} ausserhalb 0..4194302.");
            if (!ids.Add((b.Type, b.Instance)))
                throw new SchemaException($"{label}: {b.Type} {b.Instance} gibt es schon.");
            if (!names.Add(b.Name ?? r.Name))
                throw new SchemaException($"{label}: Object_Name \"{b.Name ?? r.Name}\" gibt es schon.");
            if (r.ValueKind == RegisterValueKind.Struct)
                throw new SchemaException($"{label}: ein Struct-Register kann kein BACnet-Objekt sein.");
            if (IsOutput(b.Type) && r.Access != Access.ReadWrite)
                throw new SchemaException($"{label}: {b.Type} ist kommandierbar und braucht ein ReadWrite-Register.");
            if (b.Scale == 0)
                throw new SchemaException($"{label}: Scale darf nicht 0 sein.");
            if (b.Units is not null && (!IsAnalog(b.Type) || !UnitNames.Contains(b.Units)))
                throw new SchemaException($"{label}: Units = \"{b.Units}\" (nur analog; gueltig: {string.Join(", ", UnitNames.Order())}).");
            if (IsMultiState(b.Type))
            {
                if (b.States is null || b.States.Count == 0 || b.States.Count > 32)
                    throw new SchemaException($"{label}: ein Multi-State-Objekt braucht 1..32 States.");
                if (b.StateValues is not null && (b.StateValues.Count != b.States.Count || b.StateValues.Any(v => v is < 0 or > 0xFFFF)))
                    throw new SchemaException($"{label}: StateValues braucht einen Registerwert (0..65535) je State.");
            }
            else if (b.States is not null || b.StateValues is not null)
            {
                throw new SchemaException($"{label}: States/StateValues nur fuer Multi-State-Objekte.");
            }
            if ((b.ActiveText is not null || b.InactiveText is not null) && !IsBinary(b.Type))
                throw new SchemaException($"{label}: ActiveText/InactiveText nur fuer Binary-Objekte.");
            if (b.FaultRegister is not null)
            {
                if (!byName.TryGetValue(b.FaultRegister, out var fault) || fault.ValueKind == RegisterValueKind.Struct)
                    throw new SchemaException($"{label}: FaultRegister \"{b.FaultRegister}\" ist kein Register des Schemas.");
                if (b.FaultReliability is not null && !FaultReliabilities.Contains(b.FaultReliability))
                    throw new SchemaException($"{label}: FaultReliability \"{b.FaultReliability}\" (gueltig: {string.Join(", ", FaultReliabilities)}).");
            }
            if (r.BacnetAlarm is { } al)
            {
                if (b.Type is BacnetObjectType.BinaryOutput or BacnetObjectType.MultiStateOutput)
                    throw new SchemaException($"{label}: [BacnetAlarm] wird fuer {b.Type} nicht unterstuetzt (COMMAND_FAILURE).");
                if (IsAnalog(b.Type) && al.HighLimit is null && al.LowLimit is null)
                    throw new SchemaException($"{label}: [BacnetAlarm] braucht HighLimit und/oder LowLimit.");
                if (IsBinary(b.Type) && al.AlarmValue is not (0 or 1))
                    throw new SchemaException($"{label}: AlarmValue ist 0 oder 1.");
                if (IsMultiState(b.Type) && (al.AlarmStates is null || al.AlarmStates.Count == 0 ||
                                             al.AlarmStates.Any(s => s < 1 || s > b.States!.Count)))
                    throw new SchemaException($"{label}: AlarmStates braucht Zustaende 1..{b.States!.Count}.");
                if (al.TimeDelay is < 0 or > 0xFFFF)
                    throw new SchemaException($"{label}: TimeDelay 0..65535 s.");
            }
            if (r.BacnetTrend is { } t)
            {
                if (!trends.Add(t.Instance))
                    throw new SchemaException($"[BacnetTrend] an \"{r.Name}\": Trend Log {t.Instance} gibt es schon.");
                if (t.Records <= 0 || t.IntervalS <= 0)
                    throw new SchemaException($"[BacnetTrend] an \"{r.Name}\": Records und IntervalS muessen > 0 sein.");
            }
        }
    }

    private static bool IsAnalog(BacnetObjectType t) => t is BacnetObjectType.AnalogInput or BacnetObjectType.AnalogOutput or BacnetObjectType.AnalogValue;
    private static bool IsBinary(BacnetObjectType t) => t is BacnetObjectType.BinaryInput or BacnetObjectType.BinaryOutput or BacnetObjectType.BinaryValue;
    private static bool IsMultiState(BacnetObjectType t) => t is BacnetObjectType.MultiStateInput or BacnetObjectType.MultiStateOutput or BacnetObjectType.MultiStateValue;
    private static bool IsOutput(BacnetObjectType t) => t is BacnetObjectType.AnalogOutput or BacnetObjectType.BinaryOutput or BacnetObjectType.MultiStateOutput;

    private static string Ref(RegisterDef r) =>
        $"{{Table::{(r.Access == Access.ReadOnly ? "Input" : "Holding")}, {r.Address}, {r.WordCount}, {(r.IsSigned ? "true" : "false")}}}";

    /// <summary>The raw range: Min/Max of the schema, else the type's.</summary>
    private static (double Lo, double Hi) RawRange(RegisterDef r)
    {
        var (lo, hi) = r.ValueKind switch
        {
            RegisterValueKind.Int16 => (-32768.0, 32767.0),
            RegisterValueKind.UInt32 => (0.0, 4294967295.0),
            RegisterValueKind.Int32 => (-2147483648.0, 2147483647.0),
            _ => (0.0, 65535.0),
        };
        return (r.Min ?? lo, r.Max ?? hi);
    }

    private static string Flt(double v)
    {
        var s = ((float)v).ToString("R", CultureInfo.InvariantCulture);
        if (!s.Contains('.') && !s.Contains('E')) s += ".0";
        return s + "f";
    }

    private static string OneLine(string? text) =>
        text is null ? "" : string.Join(" ", text.Split((char[])['\r', '\n', '\t'], StringSplitOptions.RemoveEmptyEntries).Select(p => p.Trim()));

    private static string Str(string s) => "\"" + s.Replace("\\", "\\\\").Replace("\"", "\\\"") + "\"";
}
