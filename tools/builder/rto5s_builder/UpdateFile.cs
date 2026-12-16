// SPDX-License-Identifier: MIT
// Update files of rto5s (include/rtos/update/update_file.hpp): one container for a firmware image,
// data packages or both. The builder writes them; the device checks and streams them into its
// slots (rtos::update::Receiver).
//
//   dotnet run --project tools/builder/rto5s_builder -- MakeUpdate --preset esp32s3 --out x.rto5supd
//       --product rto5s-webmanager --chip esp32s3 --version 0.1.1 [--firmware app.img]
//       [--section 0x0001=data.bin ...] [--target node-id] [--label text] [--magic SNSCTPKG]
//
// The compat id is, for now, the product's name zero padded (as apps/esp32s3/webmanager.cpp has
// it); the hash of what firmware and packages share replaces it in a later step.
using System.Security.Cryptography;
using System.Text;
using FirmwareBuilder.Common;

namespace Rto5s.Builder
{
    public static class UpdateFile
    {
        public const int HeaderBytes = 128;
        public const int SectionBytes = 48;
        public const ushort FormatVersion = 1;
        public const ushort FirmwareSection = 0x00F0;
        public const ushort FirmwareInfoSection = 0x00F1;

        public static byte[] Fixed(string text, int size)
        {
            var bytes = Encoding.UTF8.GetBytes(text);
            if (bytes.Length > size) throw new ArgumentException($"'{text}' is longer than {size} bytes");
            var b = new byte[size];
            bytes.CopyTo(b, 0);
            return b;
        }

        /// <summary>The file: header, section table, the sections in the order given (a firmware_info
        /// before the firmware: the device checks it before it writes).</summary>
        public static byte[] Build(string magic, string target, byte[] compat, string label, long createdUnix,
                                   IReadOnlyList<(ushort Type, byte[] Data)> sections)
        {
            if (Encoding.ASCII.GetByteCount(magic) != 8) throw new ArgumentException("the magic has 8 characters");
            if (compat.Length != 32) throw new ArgumentException("compat id: 32 bytes");
            var table = HeaderBytes + sections.Count * SectionBytes;
            using var ms = new MemoryStream();
            using var w = new BinaryWriter(ms);
            w.Write(Encoding.ASCII.GetBytes(magic));
            w.Write(FormatVersion);
            w.Write((ushort)sections.Count);
            w.Write((uint)table);
            w.Write(Fixed(target, 32));
            w.Write(compat);
            w.Write((ulong)createdUnix);
            w.Write(Fixed(label, 40));
            var offset = (uint)table;
            foreach (var (type, data) in sections)
            {
                w.Write(type);
                w.Write((ushort)0);
                w.Write(offset);
                w.Write((uint)data.Length);
                w.Write(0u);
                w.Write(SHA256.HashData(data));
                offset += (uint)data.Length;
            }
            foreach (var (_, data) in sections) w.Write(data);
            return ms.ToArray();
        }

        public static byte[] FirmwareInfo(string product, string version, string date, string chip) =>
            [.. Fixed(product, 32), .. Fixed(version, 32), .. Fixed(date, 24), .. Fixed(chip, 16)];

        public static byte[] CompatOf(string product) => Fixed(product, 32);
    }
}
