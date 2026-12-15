// SPDX-License-Identifier: MIT
// The registers of esp32s3_io (apps/esp32s3/io_demo.cpp): the builder generates register_map*.hpp
// from this schema (tools/builder/rto5s_builder, Steps.RegisterMaps). OPC UA serves them below
// Objects/ESP32S3/Board (namespace 1); the web page's LED plugin sets the same LED registers.
using UniversalRegisterAccess;

[ModbusRegion("On-board I/O")]
public class Board
{
    /// <summary>RGB LED: red 0..255</summary>
    [ModbusRegister(Access.ReadWrite, Min = 0, Max = 255), ModbusMapping(0), OpcUaMapping(5000)]
    public ushort LedRed;

    /// <summary>RGB LED: green 0..255</summary>
    [ModbusRegister(Access.ReadWrite, Min = 0, Max = 255), ModbusMapping(1), OpcUaMapping(5001)]
    public ushort LedGreen;

    /// <summary>RGB LED: blue 0..255</summary>
    [ModbusRegister(Access.ReadWrite, Min = 0, Max = 255), ModbusMapping(2), OpcUaMapping(5002)]
    public ushort LedBlue;

    /// <summary>RGB LED: brightness 0..255 (applied to the colour)</summary>
    [ModbusRegister(Access.ReadWrite, Min = 0, Max = 255), ModbusMapping(3), OpcUaMapping(5003)]
    public ushort LedBrightness;

    /// <summary>BOOT button (GPIO0): 1 pressed</summary>
    [ModbusRegister(Access.ReadOnly, Min = 0, Max = 1, Display = "bool"), ModbusMapping(0), OpcUaMapping(5010)]
    public ushort BootButton;

    /// <summary>Chip temperature (internal sensor) in 0.1 degrees Celsius</summary>
    [ModbusRegister(Access.ReadOnly, Unit = "0.1 °C"), ModbusMapping(1), OpcUaMapping(5011)]
    public short ChipTemperature;

    /// <summary>Seconds since the start</summary>
    [ModbusRegister(Access.ReadOnly, Unit = "s"), ModbusMapping(2), OpcUaMapping(5012)]
    public uint Uptime;
}
