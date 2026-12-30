// SPDX-License-Identifier: MIT
using System.Globalization;
using System.Text;
using UniversalRegisterAccess.Model;

namespace UniversalRegisterAccess.Generators;

/// <summary>The CANopen side of a device that also speaks EtherCAT: node, bit rate and the defaults of
/// the communication objects. Identity (1018h), device name and the application objects come from the
/// <see cref="EtherCatOptions"/> and the register map, so both buses describe the same device.</summary>
public sealed record CanOpenOptions(
    byte NodeId = 0x20,
    int BitrateKbit = 500,
    ushort HeartbeatMs = 1000,
    ushort TpdoEventMs = 100,           // 1800h:05 of every TPDO
    byte TransmissionType = 254,        // 1400h:02 / 1800h:02, event-driven (manufacturer)
    int ValidPdosPerDirection = 4,      // the pre-defined connection set: TPDO/RPDO 1..4
    string VendorName = "",
    string HardwareVersion = "",        // 1009h
    string SoftwareVersion = "",        // 100Ah
    string FileDate = "01-01-2026",     // EDS [FileInfo] (MM-DD-YYYY): fixed, so the file only changes with the device
    int ErrorHistory = 8,               // 1003h entries
    int HeartbeatConsumers = 4);        // 1016h entries

/// <summary>Generates the CANopen description of the register map for rtoos and for CANopen tools:
/// <list type="bullet">
/// <item>register_map_canopen.hpp: the application objects (2000h-9FFFh) of the CoE dictionary - the same
/// entry tables, the same indexes (EtherCatGenerator) - and the PDO defaults (rtos/canopen/pdo.hpp).</item>
/// <item>the EDS (CiA 306 4.0) of the same device.</item>
/// </list>
/// PDOs: each object of inputs (TPDO) or outputs (RPDO) in pieces of at most 8 bytes, the entries in
/// declaration order, a piece ends before the entry that would not fit; an octet string is SDO only. The
/// PDOs are numbered in index order of their objects; the first <c>ValidPdosPerDirection</c> of each
/// direction are valid with the COB-IDs of the pre-defined connection set, the others carry COB-ID
/// 80000000h (not valid) until a master configures them.</summary>
public static class CanOpenGenerator
{
    public sealed record Pdo(int Number, bool Tx, EtherCatGenerator.Obj Source, IReadOnlyList<EtherCatGenerator.Entry> Entries)
    {
        public int FunctionCode => (Tx ? 0x180 : 0x200) + 0x100 * (Number - 1);
        public string Name => $"{(Tx ? "TPDO" : "RPDO")} mapping parameter {Number} ({Source.Name})";
    }

    public static (IReadOnlyList<EtherCatGenerator.Obj> Objects, IReadOnlyList<Pdo> Rpdos, IReadOnlyList<Pdo> Tpdos) Model(IReadOnlyList<RegionDef> regions)
    {
        var (objects, _) = EtherCatGenerator.Model(regions);
        var app = objects.Where(o => o.Index is >= 0x2000 and < 0xA000).ToList();
        var rpdos = Pieces(app, EtherCatGenerator.Class.Output, tx: false);
        var tpdos = Pieces(app, EtherCatGenerator.Class.Input, tx: true);
        if (rpdos.Count > 512 || tpdos.Count > 512) throw new SchemaException("CANopen: mehr als 512 PDOs in einer Richtung.");
        return (app, rpdos, tpdos);
    }

    private static List<Pdo> Pieces(List<EtherCatGenerator.Obj> objects, EtherCatGenerator.Class cls, bool tx)
    {
        var pdos = new List<Pdo>();
        foreach (var o in objects.Where(o => o.Class == cls))
        {
            var current = new List<EtherCatGenerator.Entry>();
            var bytes = 0;
            foreach (var e in o.Entries.Where(e => e.Mappable))
            {
                if (bytes + e.Bits / 8 > 8)
                {
                    pdos.Add(new Pdo(pdos.Count + 1, tx, o, current));
                    current = [];
                    bytes = 0;
                }
                current.Add(e);
                bytes += e.Bits / 8;
            }
            if (current.Count > 0) pdos.Add(new Pdo(pdos.Count + 1, tx, o, current));
        }
        return pdos;
    }

    private static uint MapValue(Pdo p, EtherCatGenerator.Entry e) => ((uint)p.Source.Index << 16) | ((uint)e.SubIndex << 8) | (uint)e.Bits;

    // ---- C++ ----------------------------------------------------------------------------------------
    public static string Generate(IReadOnlyList<RegionDef> regions, CanOpenOptions o)
    {
        var (objects, rpdos, tpdos) = Model(regions);
        var sb = new StringBuilder();
        sb.Append(GeneratedFileHeader.CppText);
        sb.Append("""

            // The CANopen description of the register map (universal_register_access CanOpenGenerator): the
            // application objects of the CoE dictionary (register_map_ethercat.hpp, the same entry tables and
            // indexes) and the PDO defaults (rtos/canopen/pdo.hpp). Joined in the firmware with
            // rtos::canopen::standard_objects(); the slave serves the communication objects itself (slave_object()).
            #pragma once

            #include <array>
            #include <cstdint>

            #include "register_map_ethercat.hpp"
            #include "rtos/canopen/pdo.hpp"
            #include "rtos/ethercat/object_dictionary.hpp"

            namespace register_map::canopen {

            namespace ec = rtos::ethercat;
            namespace co = rtos::canopen;


            """);
        sb.Append("/// Node and bit rate after power-on, the communication defaults (also in the EDS).\n");
        sb.Append($"inline constexpr std::uint8_t default_node_id = 0x{o.NodeId:X2};\n");
        sb.Append($"inline constexpr std::uint32_t bitrate = {o.BitrateKbit * 1000};\n");
        sb.Append($"inline constexpr std::uint16_t heartbeat_ms = {o.HeartbeatMs};\n");
        sb.Append($"inline constexpr std::size_t error_history = {o.ErrorHistory}, heartbeat_consumers = {o.HeartbeatConsumers};\n\n");

        sb.Append("/// The application objects (sorted by index): the CoE dictionary's entries.\n");
        sb.Append($"inline constexpr std::array<ec::OdObject, {objects.Count}> objects{{{{\n");
        foreach (var obj in objects)
        {
            sb.Append($"    ec::OdObject{{.index = 0x{obj.Index:X4}, .code = ec::object_record, .name = {Str(obj.Name)}, .entries = register_map::ethercat::entries_{obj.Index:x4}}},\n");
        }
        sb.Append("}};\n\n");

        // the mapping entries of every PDO in one pool (RPDOs first); each PDO a header of 10 bytes
        var pool = new List<string>();
        var firsts = new List<int>();
        foreach (var p in rpdos.Concat(tpdos))
        {
            firsts.Add(pool.Count);
            pool.AddRange(p.Entries.Select(e => $"0x{MapValue(p, e):X8}"));
        }
        sb.Append("/// The mapping entries of all PDOs (index << 16 | subindex << 8 | bits), RPDOs first.\n");
        sb.Append($"inline constexpr std::array<std::uint32_t, {pool.Count}> pdo_map{{{{\n");
        for (var i = 0; i < pool.Count; i += 6)
        {
            sb.Append("    ").Append(string.Join(", ", pool.Skip(i).Take(6))).Append(",\n");
        }
        sb.Append("}};\n\n");

        void Table(string name, IReadOnlyList<Pdo> pdos, bool tx, int offset)
        {
            sb.Append($"inline constexpr std::array<co::PdoDefault, {pdos.Count}> {name}{{{{\n");
            for (var k = 0; k < pdos.Count; k++)
            {
                var p = pdos[k];
                var valid = p.Number <= o.ValidPdosPerDirection;
                var code = valid ? $".function_code = 0x{p.FunctionCode:X3}, " : "";
                var timing = tx ? $", .event_ms = {o.TpdoEventMs}" : "";
                sb.Append($"    co::PdoDefault{{{code}.transmission = {o.TransmissionType}, .count = {p.Entries.Count}{timing}, .first = {firsts[offset + k]}}},  " +
                          $"// {p.Number}: {Comment(p.Source.Name)}\n");
            }
            sb.Append("}};\n\n");
        }
        sb.Append("/// RPDOs (1400h/1600h + n - 1): the outputs. The first ones valid (200h..500h + node).\n");
        Table("rpdos", rpdos, false, 0);
        sb.Append("/// TPDOs (1800h/1A00h + n - 1): the inputs. The first ones valid (180h..480h + node).\n");
        Table("tpdos", tpdos, true, rpdos.Count);
        sb.Append("/// The PDO defaults for rtos::canopen::Slave (they stay in flash).\n");
        sb.Append("inline constexpr co::PdoTables pdos{.rpdo = rpdos, .tpdo = tpdos, .map = pdo_map};\n");
        sb.Append("static_assert(co::valid_pdos(pdos));\n\n");
        sb.Append("}  // namespace register_map::canopen\n");
        return sb.ToString();
    }

    // ---- EDS ----------------------------------------------------------------------------------------
    private const int U8 = 0x05, U16 = 0x06, U32 = 0x07, VS = 0x09;

    private static int EdsType(string dataType) => dataType switch
    {
        "uint16" => 0x06,
        "int16" => 0x03,
        "uint32" => 0x07,
        "int32" => 0x04,
        _ => 0x0A,  // octet_string
    };

    /// <summary>The EDS (CiA 306 4.0) of the device: identity from <paramref name="ec"/>, the communication
    /// objects of the rtoos slave, the PDOs and the application objects of <see cref="Model"/>.</summary>
    public static string GenerateEds(IReadOnlyList<RegionDef> regions, EtherCatOptions ec, CanOpenOptions o)
    {
        var (objects, rpdos, tpdos) = Model(regions);
        var sections = new List<string>();
        var mandatory = new List<int>();
        var optional = new List<int>();
        var manufacturer = new List<int>();

        static string H(long v, int digits = 4) => "0x" + v.ToString("X" + digits, CultureInfo.InvariantCulture);
        void Section(string name, IEnumerable<(string Key, object Value)> kv) =>
            sections.Add($"[{name}]\n" + string.Join("\n", kv.Select(x => $"{x.Key}={x.Value}")));
        void Listed(int index)
        {
            if (index is 0x1000 or 0x1001 or 0x1018) mandatory.Add(index);
            else if (index is >= 0x2000 and < 0x6000) manufacturer.Add(index);
            else optional.Add(index);
        }
        void Var(int index, string name, int type, string access, object def, int pdo = 0)
        {
            Listed(index);
            Section(H(index)[2..], [("ParameterName", name), ("ObjectType", "0x7"), ("DataType", H(type)), ("AccessType", access),
                                    ("DefaultValue", def), ("PDOMapping", pdo)]);
        }
        void Record(int index, string name, string objectType, IReadOnlyList<(string Name, int Type, string Access, object Default, int Pdo)> subs)
        {
            Listed(index);
            Section(H(index)[2..], [("ParameterName", name), ("ObjectType", objectType), ("SubNumber", subs.Count)]);
            for (var i = 0; i < subs.Count; i++)
            {
                var s = subs[i];
                Section($"{H(index)[2..]}sub{i:X}", [("ParameterName", s.Name), ("ObjectType", "0x7"), ("DataType", H(s.Type)),
                                                    ("AccessType", s.Access), ("DefaultValue", s.Default), ("PDOMapping", s.Pdo)]);
            }
        }

        // ---- communication area ----
        // Names in plain German (ASCII, umlauts written out) instead of the CiA 301 terms: a CANopen tool shows
        // ParameterName as it is, and "RPDO 3 Kommunikation: Motor-PWM" says more than "RPDO communication
        // parameter 3". The indexes, types and defaults are those of CiA 301; only the names differ.
        const string Highest = "Anzahl Eintraege";
        Var(0x1000, "Geraetetyp (Profilnummer, 0 = kein Profil)", U32, "ro", "0x00000000");
        Var(0x1001, "Fehlerregister (ein Bit je Fehlerart, 0 = kein Fehler)", U8, "ro", "0x00", 1);
        Record(0x1003, "Fehlerspeicher (letzte EMCY-Codes, neuester zuerst)", "0x8",
            [("Anzahl Fehler (0 schreiben loescht)", U8, "rw", 0, 0),
             .. Enumerable.Range(1, o.ErrorHistory).Select(i => (i == 1 ? "Fehler 1 (neuester)" : $"Fehler {i}", U32, "ro", (object)"0x00000000", 0))]);
        Var(0x1005, "COB-ID SYNC", U32, "rw", "0x00000080");
        Var(0x1006, "SYNC-Zykluszeit in us (0 = sendet kein SYNC)", U32, "rw", 0);
        Var(0x1008, "Geraetename", VS, "const", ec.Name);
        Var(0x1009, "Hardware-Version", VS, "const", o.HardwareVersion);
        Var(0x100A, "Software-Version", VS, "const", o.SoftwareVersion);
        Record(0x1010, "Parameter speichern", "0x8", [(Highest, U8, "ro", 1, 0), ("Alle speichern ('save' schreiben)", U32, "rw", "0x00000001", 0)]);
        Record(0x1011, "Werkseinstellung laden", "0x8",
            [(Highest, U8, "ro", 1, 0), ("Alle zuruecksetzen ('load' schreiben, wirkt nach Neustart)", U32, "rw", "0x00000001", 0)]);
        Var(0x1014, "COB-ID EMCY (Fehlerbotschaft)", U32, "rw", "$NODEID+0x80");
        Record(0x1016, "Heartbeat-Ueberwachung anderer Knoten", "0x8",
            [(Highest, U8, "ro", o.HeartbeatConsumers, 0),
             .. Enumerable.Range(1, o.HeartbeatConsumers).Select(i => ($"Ueberwachung {i}: Node-ID (Bit 16-23), Hoechstabstand in ms (Bit 0-15)", U32, "rw", (object)"0x00000000", 0))]);
        Var(0x1017, "Heartbeat-Abstand in ms (0 = aus)", U16, "rw", o.HeartbeatMs);
        Record(0x1018, "Identitaet", "0x9",
            [(Highest, U8, "ro", 4, 0), ("Hersteller-ID", U32, "ro", H(ec.VendorId, 8), 0), ("Produktcode", U32, "ro", H(ec.ProductCode, 8), 0),
             ("Revisionsnummer", U32, "ro", H(ec.Revision, 8), 0), ("Seriennummer", U32, "ro", "0x00000000", 0)]);
        Record(0x1029, "Fehlerverhalten", "0x8", [(Highest, U8, "ro", 1, 0), ("Bei Kommunikationsfehler (0 = Pre-Operational)", U8, "rw", 0, 0)]);
        Record(0x1200, "SDO-Server", "0x9",
            [(Highest, U8, "ro", 2, 0), ("COB-ID Anfrage (Client an Server)", U32, "ro", "$NODEID+0x600", 0),
             ("COB-ID Antwort (Server an Client)", U32, "ro", "$NODEID+0x580", 0)]);

        string Cob(Pdo p) => p.Number <= o.ValidPdosPerDirection ? $"$NODEID+{H(p.FunctionCode, 3)}" : "0x80000000";
        string CobName(Pdo p) => p.Number <= o.ValidPdosPerDirection ? "COB-ID" : "COB-ID (Bit 31 gesetzt = abgeschaltet)";
        string Transmission(bool tx) => tx ? "Uebertragungsart (254 = bei Aenderung und nach Ereignis-Timer)" : "Uebertragungsart (254 = wirkt sofort)";
        // All 8 entries the slave serves (dynamic mapping, rtos::canopen::Slave: 1600h/1A00h sub 1-8), the
        // unused ones as 0: a master that configures PDOs from the EDS sees how many objects it may map.
        const int MappingEntries = 8;
        List<(string, int, string, object, int)> Mapping(Pdo p) =>
            [("Anzahl abgebildeter Werte", U8, "rw", p.Entries.Count, 0),
             .. p.Entries.Select((e, k) => ($"Wert {k + 1}: {Naming.ScreamingSnake(e.Register.Name)}", U32, "rw", (object)H(MapValue(p, e), 8), 0)),
             .. Enumerable.Range(p.Entries.Count + 1, MappingEntries - p.Entries.Count)
                 .Select(k => ($"Wert {k}: frei", U32, "rw", (object)"0x00000000", 0))];
        foreach (var p in rpdos)
        {
            Record(0x1400 + p.Number - 1, $"RPDO {p.Number} Kommunikation: {Region(p)}", "0x9",
                [(Highest, U8, "ro", 2, 0), (CobName(p), U32, "rw", Cob(p), 0), (Transmission(false), U8, "rw", o.TransmissionType, 0)]);
            Record(0x1600 + p.Number - 1, $"RPDO {p.Number} Abbildung: {Region(p)}", "0x9", Mapping(p));
        }
        foreach (var p in tpdos)
        {
            Record(0x1800 + p.Number - 1, $"TPDO {p.Number} Kommunikation: {Region(p)}", "0x9",
                [(Highest, U8, "ro", 5, 0), (CobName(p), U32, "rw", Cob(p), 0), (Transmission(true), U8, "rw", o.TransmissionType, 0),
                 ("Sperrzeit in 100 us", U16, "rw", 0, 0), ("reserviert", U8, "rw", 0, 0), ("Ereignis-Timer in ms (spaetestens dann senden)", U16, "rw", o.TpdoEventMs, 0)]);
            Record(0x1A00 + p.Number - 1, $"TPDO {p.Number} Abbildung: {Region(p)}", "0x9", Mapping(p));
        }

        // ---- application area (as CoE) ----
        foreach (var obj in objects)
        {
            var rw = obj.Class != EtherCatGenerator.Class.Input;
            var mappable = obj.Class is EtherCatGenerator.Class.Input or EtherCatGenerator.Class.Output;
            Record(obj.Index, Ascii(obj.Name), "0x9",
                [(Highest, U8, "ro", obj.Entries.Count, 0),
                 .. obj.Entries.Select(e => (Naming.ScreamingSnake(e.Register.Name), EdsType(e.DataType), rw ? "rw" : "ro",
                                             (object)(e.Mappable ? "0" : ""), mappable && e.Mappable ? 1 : 0))]);
        }

        var sb = new StringBuilder();
        sb.Append("; ").Append(GeneratedFileHeader.PlainText.Replace("\n", "\n; ")).Append('\n');
        sb.Append("; EDS (CiA 306) of the register map (universal_register_access CanOpenGenerator): the application\n");
        sb.Append("; objects with the indexes and names of the EtherCAT object dictionary, PDOs in pieces of at most 8 bytes.\n");
        Block(sb, "FileInfo", [("FileName", $"{ec.TypeName}.eds"), ("FileVersion", 1), ("FileRevision", 0), ("EDSVersion", "4.0"),
                               ("Description", ec.Name), ("CreationTime", "12:00PM"), ("CreationDate", o.FileDate),
                               ("CreatedBy", "UniversalRegisterAccess CanOpenGenerator"), ("ModificationTime", "12:00PM"),
                               ("ModificationDate", o.FileDate), ("ModifiedBy", "UniversalRegisterAccess CanOpenGenerator")]);
        int[] rates = [10, 20, 50, 125, 250, 500, 800, 1000];
        Block(sb, "DeviceInfo", [("VendorName", o.VendorName), ("VendorNumber", H(ec.VendorId, 8)), ("ProductName", ec.Name),
                                 ("ProductNumber", H(ec.ProductCode, 8)), ("RevisionNumber", H(ec.Revision, 8)), ("OrderCode", ""),
                                 .. rates.Select(r => ($"BaudRate_{r}", (object)(r == o.BitrateKbit ? 1 : 0))),
                                 ("SimpleBootUpMaster", 0), ("SimpleBootUpSlave", 1), ("Granularity", 8), ("DynamicChannelsSupported", 0),
                                 ("GroupMessaging", 0), ("NrOfRXPDO", rpdos.Count), ("NrOfTXPDO", tpdos.Count), ("LSS_Supported", 0)]);
        Block(sb, "DummyUsage", Enumerable.Range(1, 7).Select(i => ($"Dummy{i:D4}", (object)0)).ToList());
        Block(sb, "Comments", [("Lines", 2), ("Line1", "Application area with the indexes and names of the EtherCAT object dictionary"),
                               ("Line2", $"Node-ID {H(o.NodeId, 2)}, {o.BitrateKbit} kbit/s")]);
        Block(sb, "MandatoryObjects", ListOf(mandatory));
        Block(sb, "OptionalObjects", ListOf(optional.Order().ToList()));
        Block(sb, "ManufacturerObjects", ListOf(manufacturer));
        sb.Append(string.Join("\n\n", sections)).Append('\n');
        return sb.ToString();

        static List<(string, object)> ListOf(List<int> ids) =>
            [("SupportedObjects", ids.Count), .. ids.Select((id, i) => ((i + 1).ToString(CultureInfo.InvariantCulture), (object)H(id)))];
    }

    private static void Block(StringBuilder sb, string name, IReadOnlyList<(string Key, object Value)> kv)
    {
        sb.Append($"[{name}]\n");
        foreach (var (k, v) in kv) sb.Append($"{k}={v}\n");
        sb.Append('\n');
    }

    /// <summary>The region of a PDO for its name, without the class suffix: "Pneumatikventile (outputs)" -> "Pneumatikventile".</summary>
    private static string Region(Pdo p) => Ascii(System.Text.RegularExpressions.Regex.Replace(p.Source.Name, @"\s*\((inputs|outputs)\)$", ""));

    /// <summary>Names as in the C++ dictionary (VISIBLE_STRING: ASCII, anything else '?').</summary>
    private static string Ascii(string s) => new(s.Select(ch => ch < 0x20 || ch > 0x7E ? '?' : ch).ToArray());

    private static string Comment(string s) => s.Replace("*/", "*\\/");

    private static string Str(string s)
    {
        var sb = new StringBuilder("\"");
        foreach (var ch in s)
        {
            if (ch == '"' || ch == '\\') sb.Append('\\').Append(ch);
            else if (ch < 0x20 || ch > 0x7E) sb.Append('?');
            else sb.Append(ch);
        }
        return sb.Append('"').ToString();
    }
}
