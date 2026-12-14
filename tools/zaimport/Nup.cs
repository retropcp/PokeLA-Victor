// NUP v1. See https://github.com/a55uka/nup/blob/meow/SPEC.md
using System.Security.Cryptography;
using System.Text;
using ZstdSharp;

internal static class Nup
{
    const ulong Arceus = 0x01001f5010dfa000;
    static void Check(bool valid)
    {
        if (!valid) throw new InvalidDataException("Invalid or unsupported NUP. Check your game and update.");
    }

    public static void Import(string source, string output)
    {
        using var input = File.OpenRead(source);
        using var reader = new BinaryReader(input);
        var header = reader.ReadBytes(128);
        Check(header.Length == 128 && BitConverter.ToUInt32(header) == 0x0150554e);
        long start = BitConverter.ToInt64(header, 8), length = BitConverter.ToInt64(header, 16);
        long blobs = BitConverter.ToInt64(header, 56);
        int packages = BitConverter.ToInt32(header, 72);
        Check(start >= 128 && start == BitConverter.ToUInt16(header, 4) && length is >= 48 and <= 268435456 &&
              blobs >= start + length && blobs % 16 == 0 && blobs <= input.Length &&
              BitConverter.ToInt64(header, 64) == input.Length && packages > 0 && BitConverter.ToUInt32(header, 76) == 0);
        input.Position = start;
        var toc = reader.ReadBytes((int)length);
        Check(toc.Length == length && SHA256.HashData(toc).AsSpan().SequenceEqual(header.AsSpan(24, 32)));
        int I(int off) => BitConverter.ToInt32(toc, off);
        long L(int off) => BitConverter.ToInt64(toc, off);
        Check(I(0) == 0x01434f54 && I(4) == packages);
        int dirs = checked((int)L(8)), files = checked((int)L(16)), names = checked((int)L(24));
        int dirBase = checked(48 + packages * 64), fileBase = checked(dirBase + dirs * 24);
        int children = checked(fileBase + files * 80);
        Check(dirs > 0 && files > 0 && names >= children && names <= length && L(32) == length - names);
        int game = -1, patch = -1;
        for (int i = 0; i < packages; i++)
        {
            int p = 48 + i * 64;
            ulong id = BitConverter.ToUInt64(toc, p);
            Check(toc[p + 24] < 5);
            if (id == Arceus && toc[p + 24] == 0) game = p;
            if ((id == Arceus + 0x800 || id == Arceus) && toc[p + 24] == 1 &&
                (patch < 0 || (uint)I(p + 20) > (uint)I(patch + 20))) patch = p;
        }
        if (game < 0) throw new InvalidDataException("Select a Pokémon Legends: Arceus NUP containing the base game.");
        var entries = new Dictionary<string, int>(StringComparer.Ordinal);
        var utf8 = new UTF8Encoding(false, true);
        var visited = new HashSet<int>();
        void Visit(int dir, string path, int depth)
        {
            if (dir == -1 && depth == 0) return;
            Check((uint)dir < dirs && depth < 64 && visited.Add(dir));
            int p = dirBase + dir * 24, first = I(p + 8), count = I(p + 12);
            Check(first >= 0 && count >= 0 && (long)first + count <= (names - children) / 4);
            for (int i = 0; i < count; i++)
            {
                int node = I(children + (first + i) * 4);
                Check((uint)node < dirs + files);
                int n = node < dirs ? dirBase + node * 24 : fileBase + (node - dirs) * 80;
                int off = I(n), size = I(n + 4);
                Check(off >= 0 && size is > 0 and <= 255 && (long)off + size <= length - names);
                string name = utf8.GetString(toc, names + off, size);
                Check(!name.EndsWith('.') && !name.EndsWith(' ') && name.IndexOfAny(Path.GetInvalidFileNameChars()) < 0 &&
                      name.IndexOfAny(new[] {'/', '\\', ':', '\0'}) < 0);
                string child = Path.Combine(path, name);
                Check(child.Length < 1024);
                if (node < dirs) Visit(node, child, depth + 1);
                else entries[child] = n;
            }
        }
        foreach (int p in new[] {game, patch})
        {
            if (p < 0) continue;
            visited.Clear();
            Visit(I(p + 12), "exefs", 0);
            Visit(I(p + 16), "romfs", 0);
        }
        Check(entries.ContainsKey(Path.Combine("exefs", "main")));
        long total = entries.Values.Sum(n => L(n + 8)), done = 0, next = 0;
        Check(total is > 0 and <= (64L << 30));
        var buffer = new byte[256 * 1024];
        foreach (var (relative, n) in entries.OrderBy(e => L(e.Value + 16)))
        {
            long size = L(n + 8), offset = L(n + 16), stored = L(n + 24);
            bool compressed = toc[n + 64] == 1;
            Check(size >= 0 && stored >= 0 && toc[n + 64] <= 1 && toc[n + 65] == 0 &&
                  (compressed || stored == size) && (stored == 0 || (offset >= blobs && offset % 16 == 0 &&
                  offset <= input.Length - stored)));
            string path = Path.Combine(output, relative);
            Directory.CreateDirectory(Path.GetDirectoryName(path)!);
            using var dst = File.Open(path, FileMode.CreateNew, FileAccess.Write);
            using var hash = IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
            if (stored > 0) input.Position = offset;
            using var slice = new Extent(input, stored);
            using var zstd = compressed ? new DecompressionStream(slice) : null;
            Stream src = (Stream?)zstd ?? slice;
            for (long left = size; left > 0;)
            {
                int got = src.Read(buffer, 0, (int)Math.Min(left, buffer.Length));
                Check(got > 0);
                hash.AppendData(buffer, 0, got);
                dst.Write(buffer, 0, got);
                left -= got;
                done += got;
                if (done >= next) { Console.WriteLine($"progress {done} {total}"); next = done + (16 << 20); }
            }
            Check(src.ReadByte() == -1 && hash.GetHashAndReset().AsSpan().SequenceEqual(toc.AsSpan(n + 32, 32)));
        }
    }

    // Keep the Zstandard decoder inside this file even for a truncated frame.
    sealed class Extent(Stream source, long remaining) : Stream
    {
        public override int Read(byte[] b, int at, int count) => Read(b.AsSpan(at, count));
        public override int Read(Span<byte> b)
        {
            int got = source.Read(b[..(int)Math.Min(remaining, b.Length)]);
            remaining -= got;
            return got;
        }
        public override bool CanRead => true;
        public override bool CanSeek => false;
        public override bool CanWrite => false;
        public override void Flush() { }
        public override long Length => throw new NotSupportedException();
        public override long Position { get => throw new NotSupportedException(); set => throw new NotSupportedException(); }
        public override long Seek(long n, SeekOrigin origin) => throw new NotSupportedException();
        public override void SetLength(long n) => throw new NotSupportedException();
        public override void Write(byte[] b, int at, int count) => throw new NotSupportedException();
    }
}
