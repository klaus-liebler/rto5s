// SPDX-License-Identifier: MIT
// The registers of fcu_net: the builder generates register_map*.hpp from this schema
// (tools/builder/rto5s_builder, Steps.RegisterMaps). Modbus, OPC UA, MQTT and BACnet/IP serve the
// same values. The Modbus addresses and OPC UA NodeIds are pinned: the network test
// (emulation/net_test.py) and clients use them.
using UniversalRegisterAccess;

[ModbusRegion("Network example")]
public class Example
{
    /// <summary>The info LED: 0 off, 1 on</summary>
    [ModbusRegister(Access.ReadWrite, Min = 0, Max = 1, Display = "bool"), ModbusMapping(0), OpcUaMapping(5000)]
    [BacnetObject(BacnetObjectType.BinaryOutput, 1, Name = "Led", InactiveText = "off", ActiveText = "on")]
    public ushort Led;

    /// <summary>Seconds since the start</summary>
    [ModbusRegister(Access.ReadOnly, Unit = "s"), ModbusMapping(0), OpcUaMapping(5001)]
    [BacnetObject(BacnetObjectType.AnalogInput, 1, Name = "Uptime", Units = "Seconds", CovIncrement = 5)]
    public uint Uptime;

    /// <summary>Open WebSocket connections</summary>
    [ModbusRegister(Access.ReadOnly), ModbusMapping(2), OpcUaMapping(5002)]
    public ushort WebSocketClients;

    /// <summary>HTTPS requests served (wraps at 65536)</summary>
    [ModbusRegister(Access.ReadOnly), ModbusMapping(3), OpcUaMapping(5003)]
    public ushort HttpsRequests;

    /// <summary>Modbus TCP requests served (wraps at 65536)</summary>
    [ModbusRegister(Access.ReadOnly), ModbusMapping(4), OpcUaMapping(5004)]
    public ushort ModbusRequests;

    /// <summary>OPC UA messages served (wraps at 65536)</summary>
    [ModbusRegister(Access.ReadOnly), ModbusMapping(5), OpcUaMapping(5005)]
    public ushort OpcUaMessages;
}
