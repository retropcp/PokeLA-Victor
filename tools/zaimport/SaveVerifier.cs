// PKHeX.Core save checksum & full Pokémon legality verifier for PokeLA-Victor Online.
// Usage: zaimport --verify-save <path-to-save_0/main>
// Exit codes: 0 = OK, 2 = FAIL (checksum or illegal Pokémon), 1 = I/O or non-PLA file.
using PKHeX.Core;

internal static class SaveVerifier
{
    public static int Run(string path)
    {
        if (!File.Exists(path))
        {
            Console.WriteLine($"error: save file not found: {path}");
            return 1;
        }

        byte[] data = File.ReadAllBytes(path);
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

        var party = la.PartyData;
        for (int i = 0; i < party.Count; i++)
        {
            var pk = party[i];
            if (pk.Species == 0) continue;
            if (!pk.ChecksumValid)
            {
                Console.WriteLine($"FAIL Party #{i + 1} ({SpeciesName.GetSpeciesName(pk.Species, 2)}): invalid checksum");
                return 2;
            }
            var chk = new LegalityAnalysis(pk);
            if (!chk.Valid)
            {
                Console.WriteLine($"FAIL Party #{i + 1} ({SpeciesName.GetSpeciesName(pk.Species, 2)}): failed legality check");
                return 2;
            }
        }

        var boxes = la.BoxData;
        for (int i = 0; i < boxes.Count; i++)
        {
            var pk = boxes[i];
            if (pk.Species == 0) continue;
            if (!pk.ChecksumValid)
            {
                Console.WriteLine($"FAIL Box {i / 30 + 1} Slot {i % 30 + 1} ({SpeciesName.GetSpeciesName(pk.Species, 2)}): invalid checksum");
                return 2;
            }
            var chk = new LegalityAnalysis(pk);
            if (!chk.Valid)
            {
                Console.WriteLine($"FAIL Box {i / 30 + 1} Slot {i % 30 + 1} ({SpeciesName.GetSpeciesName(pk.Species, 2)}): failed legality check");
                return 2;
            }
        }

        Console.WriteLine("OK");
        return 0;
    }
}
