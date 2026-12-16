<!-- SPDX-License-Identifier: MIT -->
# Builder: code generators of rto5s (C#, .NET 10)

Code generation that runs before compiling, shared by every rto5s firmware (FCU, sensact,
labathome). Plan and state: `docs/build-pipeline.md`.

| Directory | What |
|---|---|
| `universal_register_access/` | Register schema as C# classes -> C++ register map, OPC UA address space, BACnet, EtherCAT, CANopen, TypeScript, Markdown |
| `best_binary_buffers/` | WebSocket protocol schema -> C++ and TypeScript |
| `rto5s_builder/` | The builder of rto5s itself: `[BuildStep]`s `Generate`, `GenerateRegisterMaps`, `InstallWebPackages`, `BuildWebApps`, `GenerateBuildInfo`, `ReadBoard`, `CalibrateBoard`, `GenerateBoardProfile`, `GenerateBoardCertificate`, `Compile`, `Build` (`dotnet run --project tools/builder/rto5s_builder -- Build --preset arm-h743`) |
| `firmware_builder_common/` | Build steps (`[BuildStep]`, `BuildStepRunner`), board archive (`board_info.json`), STM32 and ESP32 identity, certificates, git info, web build, display fonts, terminal catalog |

The three were separate repositories (`C:\repos\dotnet_libs\*`, GitHub `klaus-liebler/*`) until
2026-12-14; their history is merged into rto5s. Licence: MIT, as all of rto5s.

    dotnet test tools/builder/builder.slnx

`python tools/test.py` runs these tests when something under `tools/builder/` changed.
