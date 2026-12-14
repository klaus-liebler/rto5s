// SPDX-License-Identifier: MIT
namespace UniversalRegisterAccess;

// These attributes are recognized by SchemaParser purely by NAME (syntax-only Roslyn parsing, no
// semantic model/compilation, same rationale as BestBinaryBuffers) -- referencing this assembly from a
// schema project is optional and only buys IntelliSense/red-squiggles while authoring.

public enum Access { ReadOnly, ReadWrite }

/// <summary>The class of a holding register (ReadWrite), for a controller that owns the outputs (an IEC
/// 61131-3 program): Output = a level it writes every cycle (valve, PWM, target position); Command = a
/// handshake the firmware answers in the same register (start homing: 1, answer 0/2/3) - written only
/// on an edge, never cyclically; Parameter = a configuration value that stays writable from outside.</summary>
public enum RegisterKind { Output, Command, Parameter }

/// <summary>Marks a class as one region (a named group of registers). Registers inside get consecutive
/// addresses (per Access -- ReadOnly/Input and ReadWrite/Holding are independent address sequences)
/// following declaration order across ALL region files, unless pinned via <see cref="ModbusMappingAttribute"/>.</summary>
[AttributeUsage(AttributeTargets.Class)]
public sealed class ModbusRegionAttribute(string? title = null) : Attribute
{
    public string? Title { get; } = title;
}

/// <summary>Marks a field as one register (or, for a multi-word field type, a contiguous run of
/// registers). ReadOnly -> Modbus Input-Register (FC04); ReadWrite -> Holding-Register (FC03/06/16).</summary>
[AttributeUsage(AttributeTargets.Field)]
public sealed class ModbusRegisterAttribute(Access access) : Attribute
{
    public Access Access { get; } = access;
    public string? Unit { get; init; }
    public string? Gpio { get; init; }
    public string? I2cBus { get; init; }
    public string? I2cIrqPin { get; init; }
    // int.MinValue is the "unset" sentinel -- Min/Max are always small non-negative register values in
    // this domain, so it can never collide with a real value (int? is not a legal attribute parameter type).
    public int Min { get; init; } = int.MinValue;
    public int Max { get; init; } = int.MinValue;
    // Overrides the auto-picked web-UI display kind ("decimal"/"hex"/"binary"/"bool"/"bool-error"/
    // "status"/"range"/"index-rgb565"); default is "decimal", except a [ModbusType] bitfield-enum field
    // which defaults to "binary". "index-rgb565" (uint only): high word an index, low word an RGB565
    // colour - the web UI shows an index field and a colour picker.
    public string? Display { get; init; }
    // Holding registers only (Access.ReadWrite); default Output.
    public RegisterKind Kind { get; init; } = RegisterKind.Output;
}

/// <summary>Pins a fixed, explicit Modbus address instead of letting it be auto-assigned from
/// declaration order -- the numeric-constant pinning mechanism, no persisted address-map file.</summary>
[AttributeUsage(AttributeTargets.Field)]
public sealed class ModbusMappingAttribute(int address) : Attribute
{
    public int Address { get; } = address;
}

/// <summary>Pins a fixed OPC UA NodeId (namespace 1) for this register's generated Variable node,
/// instead of letting it be auto-assigned. Every register gets an OPC UA node by default (in addition
/// to its Modbus exposure) whether or not this attribute is present.</summary>
[AttributeUsage(AttributeTargets.Field)]
public sealed class OpcUaMappingAttribute(int nodeId) : Attribute
{
    public int NodeId { get; } = nodeId;
}

/// <summary>Marks a reusable field type: either a `ushort`-backed enum (documents named bit positions
/// of a 1-register bitfield, e.g. HealthBits -- the register's raw value is NOT interpreted as this
/// enum, it stays a plain bitmask) or a struct of `uint`/`int` fields (a fixed-size multi-word value
/// with no matching built-in primitive size, e.g. a 96-bit chip UID as three uint words).</summary>
[AttributeUsage(AttributeTargets.Enum | AttributeTargets.Struct)]
public sealed class ModbusTypeAttribute : Attribute;

// ---- BACnet (rtoos rtos/bacnet: register_map_bacnet.hpp) -----------------------------------------

/// <summary>The BACnet object types a register can be (ANSI/ASHRAE 135 Clause 12). Outputs
/// (AnalogOutput, BinaryOutput, MultiStateOutput) are commandable (priority array) and need a
/// ReadWrite register; Values of ReadWrite registers are written directly.</summary>
public enum BacnetObjectType
{
    AnalogInput, AnalogOutput, AnalogValue,
    BinaryInput, BinaryOutput, BinaryValue,
    MultiStateInput, MultiStateOutput, MultiStateValue,
}

/// <summary>Exposes the register as a BACnet object (opt-in: only annotated registers become
/// objects). Present_Value: analog = raw * Scale + Offset (REAL, in <see cref="Units"/>),
/// binary = raw != 0, multi-state = state n (1..States.Length) for raw StateValues[n-1] (default
/// n-1). Min/Max of the register bound the analog value. FaultRegister: the name of another
/// register of the schema whose value != 0 sets Reliability (FaultReliability, default NoSensor).</summary>
[AttributeUsage(AttributeTargets.Field)]
public sealed class BacnetObjectAttribute(BacnetObjectType type, int instance) : Attribute
{
    public BacnetObjectType Type { get; } = type;
    public int Instance { get; } = instance;
    public string? Name { get; init; }             // Object_Name (default: the field name)
    public string? Units { get; init; }            // BACnetEngineeringUnits, rtos::bacnet::Units name ("DegreesCelsius")
    public double Scale { get; init; } = 1;
    public double Offset { get; init; }
    public double CovIncrement { get; init; } = 1;
    public double RelinquishDefault { get; init; }  // outputs: engineering value, 0/1, state number
    public string[]? States { get; init; }
    public int[]? StateValues { get; init; }
    public string? ActiveText { get; init; }
    public string? InactiveText { get; init; }
    public string? FaultRegister { get; init; }
    public string? FaultReliability { get; init; }  // rtos::bacnet::Reliability name, default "NoSensor"
}

/// <summary>Intrinsic reporting of a BACnet object (13.3): analog OUT_OF_RANGE with
/// HighLimit/LowLimit (each only if given), Deadband; binary CHANGE_OF_STATE at AlarmValue (0/1);
/// multi-state CHANGE_OF_STATE at the states AlarmStates (1-based). Notifications go to the
/// recipients of Notification Class <c>notificationClass</c> (defined in the firmware).</summary>
[AttributeUsage(AttributeTargets.Field)]
public sealed class BacnetAlarmAttribute(int notificationClass) : Attribute
{
    public int NotificationClass { get; } = notificationClass;
    public double HighLimit { get; init; }
    public double LowLimit { get; init; }
    public double Deadband { get; init; }
    public int TimeDelay { get; init; }      // seconds
    public int AlarmValue { get; init; } = 1;
    public int[]? AlarmStates { get; init; }
    public bool Event { get; init; }         // Notify_Type EVENT instead of ALARM
}

/// <summary>A polled Trend Log (12.25) of the object's Present_Value: every IntervalS seconds into
/// a ring buffer of Records records.</summary>
[AttributeUsage(AttributeTargets.Field)]
public sealed class BacnetTrendAttribute(int instance) : Attribute
{
    public int Instance { get; } = instance;
    public string? Name { get; init; }
    public int IntervalS { get; init; } = 60;
    public int Records { get; init; } = 256;
}
