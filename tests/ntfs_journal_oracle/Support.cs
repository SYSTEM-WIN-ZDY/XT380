// SPDX-License-Identifier: Apache-2.0
// Original host-only byte/geometry adapter. The fetched journal sources retain MIT headers.
using System.Buffers.Binary;
namespace DiscUtils.Streams
{
    internal static class EndianUtilities
    {
        public static ushort ToUInt16LittleEndian(byte[] p, int at) => BinaryPrimitives.ReadUInt16LittleEndian(p.AsSpan(at));
        public static uint ToUInt32LittleEndian(byte[] p, int at) => BinaryPrimitives.ReadUInt32LittleEndian(p.AsSpan(at));
        public static ulong ToUInt64LittleEndian(byte[] p, int at) => BinaryPrimitives.ReadUInt64LittleEndian(p.AsSpan(at));
        public static void WriteBytesLittleEndian(ushort n, byte[] p, int at) => BinaryPrimitives.WriteUInt16LittleEndian(p.AsSpan(at), n);
        public static void WriteBytesLittleEndian(uint n, byte[] p, int at) => BinaryPrimitives.WriteUInt32LittleEndian(p.AsSpan(at), n);
        public static void WriteBytesLittleEndian(ulong n, byte[] p, int at) => BinaryPrimitives.WriteUInt64LittleEndian(p.AsSpan(at), n);
    }
}
namespace DiscUtils.Ntfs
{
    internal class InvalidFileSystemException(string message) : IOException(message) { }
    internal class BiosParameterBlock
    {
        byte[] p;
        public static BiosParameterBlock FromBytes(byte[] p) => new() { p = p };
        public bool IsValidOemId() => System.Text.Encoding.ASCII.GetString(p, 3, 8) == "NTFS    ";
        public int BytesPerSector => BinaryPrimitives.ReadUInt16LittleEndian(p.AsSpan(11));
        public int SectorsPerCluster => p[13];
        public int TotalSectors16 => BinaryPrimitives.ReadUInt16LittleEndian(p.AsSpan(19));
        public uint TotalSectors32 => BinaryPrimitives.ReadUInt32LittleEndian(p.AsSpan(32));
        public long TotalSectors64 => BinaryPrimitives.ReadInt64LittleEndian(p.AsSpan(40));
        public long MftCluster => BinaryPrimitives.ReadInt64LittleEndian(p.AsSpan(48));
        public long MftMirrorCluster => BinaryPrimitives.ReadInt64LittleEndian(p.AsSpan(56));
        public byte RawMftRecordSize => p[64];
        public byte RawIndexBufferSize => p[68];
    }
}
