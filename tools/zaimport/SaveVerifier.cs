// Save checksum, full Party + Box legality, and exact Party + Box level-cap verifier for PokeLA-Victor Online.
// Modes:
//   zaimport --verify-save <path-to-save_0/main> [maxLevelCap]  (full save check, used client-side)
//   zaimport --verify-pkms <path-to-snapshot.bin> [maxLevelCap] (compact PA8-only snapshot, used host-side)
// Exit codes: 0 = OK <maxLevel>, 2 = FAIL (<reason>), 1 = I/O error.
using PKHeX.Core;

internal static class SaveVerifier
{
    private const int ExactPlaSaveSize = 1289478; // 0x13AD06 bytes (Pokémon Legends: Arceus save_0/main)
    private const int PartyPa8Size = 0x178;
    private const int BoxPa8Size = 0x168;
    private const uint SnapshotMagic = 0x50564C50u; // "PLVP" LE

    private static bool LooksLikeNonSave(byte[] data)
    {
        if (data.Length < 4) return true;
        if (data[0] == 0x4D && data[1] == 0x5A) return true; // PE / MZ (.exe, .dll)
        if (data[0] == 0x7F && data[1] == 'E' && data[2] == 'L' && data[3] == 'F') return true; // ELF
        if (data[0] == 'P' && data[1] == 'K' && (data[2] == 3 || data[2] == 5 || data[2] == 7)) return true; // ZIP/JAR
        if (data[0] == 'R' && data[1] == 'a' && data[2] == 'r' && data[3] == '!') return true; // RAR
        if (data[0] == '7' && data[1] == 'z' && data[2] == 0xBC && data[3] == 0xAF) return true; // 7z
        if (data[0] == '#' && data[1] == '!') return true; // script shebang
        if (data[0] == '<' && (data[1] == '!' || data[1] == '?' || char.ToLowerInvariant((char)data[1]) == 'h')) return true; // HTML/XML/PHP
        return false;
    }

    private static int CheckPkm(PKM pk, string label, int maxLevelCap, ref int maxLv)
    {
        if (pk.Species == 0) return 0;
        string spName = SpeciesName.GetSpeciesName(pk.Species, 2);
        if (!pk.ChecksumValid)
        {
            Console.WriteLine($"FAIL {label} ({spName}): invalid checksum");
            return 2;
        }
        if (!new LegalityAnalysis(pk).Valid)
        {
            Console.WriteLine($"FAIL {label} ({spName}): failed legality check");
            return 2;
        }
        if (pk.CurrentLevel > maxLv) maxLv = pk.CurrentLevel;
        if (maxLevelCap > 0 && pk.CurrentLevel > maxLevelCap)
        {
            Console.WriteLine($"FAIL Over level cap: {label} ({spName}) is Lv.{pk.CurrentLevel} (cap Lv.{maxLevelCap})");
            return 2;
        }
        return 0;
    }

    public static int Run(string path, int maxLevelCap = 0)
    {
        if (!File.Exists(path))
        {
            Console.WriteLine($"error: save file not found: {path}");
            return 1;
        }

        var fi = new FileInfo(path);
        if (fi.Length != ExactPlaSaveSize)
        {
            Console.WriteLine($"FAIL Invalid save file size ({fi.Length} bytes, expected {ExactPlaSaveSize})");
            return 2;
        }

        byte[] data = File.ReadAllBytes(path);
        if (LooksLikeNonSave(data))
        {
            Console.WriteLine("FAIL Rejected non-save payload header");
            return 2;
        }

        var sav = SaveUtil.GetVariantSAV(data);
        if (sav is not SAV8LA la)
        {
            Console.WriteLine("FAIL Not a valid Pokémon Legends: Arceus save file");
            return 2;
        }

        if (!la.ChecksumsValid)
        {
            Console.WriteLine("FAIL Save checksum verification failed");
            return 2;
        }

        int maxLv = 0;
        var party = la.PartyData;
        for (int i = 0; i < party.Count; i++)
        {
            int r = CheckPkm(party[i], $"Party #{i + 1}", maxLevelCap, ref maxLv);
            if (r != 0) return r;
        }

        var boxes = la.BoxData;
        for (int i = 0; i < boxes.Count; i++)
        {
            int r = CheckPkm(boxes[i], $"Box {i / 30 + 1} Slot {i % 30 + 1}", maxLevelCap, ref maxLv);
            if (r != 0) return r;
        }

        Console.WriteLine($"OK {maxLv}");
        return 0;
    }

    // Compact host-side snapshot format:
    //   [0..3]  magic = "PLVP" (0x50564C50 LE)
    //   [4]     version = 1
    //   [5]     party_count (0..6)
    //   [6..7]  box_count (u16 LE, 0..960)
    //   [8..]   party_count * 0x178 bytes + box_count * 0x168 bytes (raw encrypted PA8 slots)
    //   [end]   22-byte profile trailer: tid u32 | mission u8 | star u8 | name 16B (checked by the
    //           caller in net_lobby.c; this verifier only validates the PA8 slots)
    public static int RunSnapshot(string path, int maxLevelCap = 0)
    {
        if (!File.Exists(path))
        {
            Console.WriteLine($"error: snapshot not found: {path}");
            return 1;
        }
        byte[] data = File.ReadAllBytes(path);
        if (data.Length < 8 || BitConverter.ToUInt32(data, 0) != SnapshotMagic || data[4] != 1)
        {
            Console.WriteLine("FAIL Invalid Pokémon snapshot header");
            return 2;
        }
        int partyCount = data[5];
        int boxCount = BitConverter.ToUInt16(data, 6);
        if (partyCount > 6 || boxCount > 960)
        {
            Console.WriteLine("FAIL Invalid Pokémon snapshot counts");
            return 2;
        }
        int expected = 8 + partyCount * PartyPa8Size + boxCount * BoxPa8Size + 22;
        if (data.Length != expected)
        {
            Console.WriteLine($"FAIL Invalid Pokémon snapshot size ({data.Length} bytes, expected {expected})");
            return 2;
        }

        int maxLv = 0;
        int off = 8;
        for (int i = 0; i < partyCount; i++)
        {
            byte[] slot = new byte[PartyPa8Size];
            Buffer.BlockCopy(data, off, slot, 0, PartyPa8Size);
            off += PartyPa8Size;
            var pk = new PA8(slot);
            if (pk.Species == 0) continue;
            int r = CheckPkm(pk, $"Party #{i + 1}", maxLevelCap, ref maxLv);
            if (r != 0) return r;
        }
        for (int i = 0; i < boxCount; i++)
        {
            byte[] slot = new byte[BoxPa8Size];
            Buffer.BlockCopy(data, off, slot, 0, BoxPa8Size);
            off += BoxPa8Size;
            var pk = new PA8(slot);
            if (pk.Species == 0) continue;
            int r = CheckPkm(pk, $"Box Pokémon #{i + 1}", maxLevelCap, ref maxLv);
            if (r != 0) return r;
        }

        Console.WriteLine($"OK {maxLv}");
        return 0;
    }
}
