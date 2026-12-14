// SPDX-License-Identifier: MIT
using UniversalRegisterAccess.Model;
using UniversalRegisterAccess.Parsing;

namespace UniversalRegisterAccess.Tests;

// Address and NodeId assignment and the generated C++: the wire contract of every register map.
public class SchemaTests
{
    private static IReadOnlyList<RegionDef> Parse(string source)
    {
        var path = Path.Combine(Path.GetTempPath(), $"ura_{Guid.NewGuid():N}.cs");
        File.WriteAllText(path, source);
        try
        {
            var regions = SchemaParser.Parse([path]);
            AddressAssignment.Assign(regions);
            return regions;
        }
        finally
        {
            File.Delete(path);
        }
    }

    private const string Example = """
        using UniversalRegisterAccess;
        [ModbusRegion("Example")]
        public class Example
        {
            /// <summary>The LED</summary>
            [ModbusRegister(Access.ReadWrite)] public ushort Led;
            [ModbusRegister(Access.ReadOnly)] public uint Uptime;
            [ModbusRegister(Access.ReadOnly)] public ushort Clients;
            [ModbusRegister(Access.ReadWrite)] public int Target;
        }
        """;

    [Fact]
    public void InputAndHoldingAreSeparateSequences()
    {
        var regs = Parse(Example).Single().Registers;
        Assert.Equal([0, 0, 2, 1], regs.Select(r => r.Address));
        Assert.Equal([1, 2, 1, 2], regs.Select(r => r.WordCount));
    }

    [Fact]
    public void NodeIdsFollowDeclarationOrderFrom5000()
    {
        var regs = Parse(Example).Single().Registers;
        Assert.Equal([5000, 5001, 5002, 5003], regs.Select(r => r.NodeId));
    }

    [Fact]
    public void PinsMoveTheCounterOn()
    {
        var regs = Parse("""
            using UniversalRegisterAccess;
            [ModbusRegion] public class R
            {
                [ModbusRegister(Access.ReadOnly), ModbusMapping(10), OpcUaMapping(6000)] public ushort A;
                [ModbusRegister(Access.ReadOnly)] public ushort B;
            }
            """).Single().Registers;
        Assert.Equal([10, 11], regs.Select(r => r.Address));
        Assert.Equal([6000, 6001], regs.Select(r => r.NodeId));
    }

    [Fact]
    public void OverlappingPinIsAnError()
    {
        var e = Assert.Throws<SchemaException>(() => Parse("""
            using UniversalRegisterAccess;
            [ModbusRegion] public class R
            {
                [ModbusRegister(Access.ReadOnly)] public uint A;
                [ModbusRegister(Access.ReadOnly), ModbusMapping(1)] public ushort B;
            }
            """));
        Assert.Contains("1", e.Message);
    }

    [Fact]
    public void CppHasAddressesAndTableSizes()
    {
        var path = Path.Combine(Path.GetTempPath(), $"ura_{Guid.NewGuid():N}.cs");
        File.WriteAllText(path, Example);
        try
        {
            var (cpp, _, opcUa) = SchemaCompiler.Generate([path], "Root");
            Assert.Contains("inline constexpr std::uint16_t led = 0;", cpp);
            Assert.Contains("inline constexpr std::uint16_t clients = 2;", cpp);
            Assert.Contains("inline constexpr std::size_t input_count = 3;", cpp);
            Assert.Contains("inline constexpr std::size_t holding_count = 3;", cpp);
            Assert.Contains("ua::QualifiedName(1, \"Root\")", opcUa);
            Assert.Contains(".writeCallback = &ua::registers::WriteUInt16", opcUa);
        }
        finally
        {
            File.Delete(path);
        }
    }
}
