using PKHeX.Core;

// Generate a fresh directory for one play-world session. Never open a source file for writing.
if (args.Length != 2) {
    Console.Error.WriteLine("Usage: WorldSave <camp-save> <new session directory>");
    return 1;
}
var source = Path.Combine(Path.GetFullPath(args[0]), "save_0");
var session = Path.GetFullPath(args[1]);
if (Directory.Exists(session)) throw new IOException("Session already exists.");
var sav = new SAV8LA(File.ReadAllBytes(Path.Combine(source, "main")));
if (!sav.ChecksumsValid) throw new InvalidDataException("Invalid camp save.");
var random = Random.Shared;
string Pick(string options) {
    var values = options.Split(' ');
    return values[random.Next(values.Length)];
}
sav.Gender = (byte)random.Next(2);
var fashion = sav.Blocks.FashionPlayer;
// PLA uses FNV-1a for the item names in dressup_table_p1/p2.
ulong Item(string id) {
    ulong hash = 0xcbf29ce484222645;
    foreach (char ch in $"p{sav.Gender + 1}_{id}") hash = unchecked((hash ^ ch) * 0x100000001b3);
    return hash;
}
const ulong empty = 0xcbf29ce484222645;
const string dyes = "lightblue scarlet peagreen beige gray pink purple navy orange blue red black white";
var color = Pick("black blond platinumbrown darkbrown gray peach red navy white violet turquoise");
var hair = Pick(sav.Gender == 0
    ? "0001_00_default 0002_00_ponytail 0003_00_bundle 0004_00_buzzcut 0005_00_center 0010_00_perm 0015_00_braids"
    : "0001_00_short 0002_00_default 0003_00_ponytail 0004_00_bundle 0006_00_center 0010_00_twintail 0017_00_braids");
fashion.Hair = Item($"hrs{hair}_{color}");
fashion.Eyebrows = Item($"eyb0001_00_default_{color}");
fashion.Contacts = Item("face0001_00_default_" + Pick("blue green purple brown white gray red yellow"));
fashion.Hat = hair.EndsWith("default") && random.Next(2)==0 ? Item("hdw0001_00_hunting_unique01") : empty;
fashion.Top = fashion.Bottoms = empty;
fashion._38 = Item("drs" + Pick("0002_00_shinobi 0003_00_western 0006_00_karate 0010_00_bandit") + "_" + Pick(dyes));
fashion.Shoes = Item("ftw" + Pick("0004_00_geta 0006_00_cold 0009_00_boots 0010_00_shinobi") + "_" + Pick(dyes));
fashion._48 = Item("bag0001_00_default_original");

// Use native Hisui encounters and let PKHeX generate the moves and personal data.
ushort[] species = [25,35,37,41,54,58,63,74,77,92,100,108,111,114,123,129,133,143,
    155,172,175,185,190,193,198,200,211,214,215,216,220,280,315,339,355,361,
    363,387,390,393,396,399,401,403,406,415,418,420,422,425,427,431,433,434,436,438,
    440,441,443,446,447,449,451,453,455,456,459,501,548,550,570,627,704,712,722];
random.Shuffle(species);
var party = new List<PKM>();
foreach (ushort id in species) {
    var encounters = EncounterMovesetGenerator.GenerateEncounters(
        new PA8 { Species = id }, sav, ReadOnlyMemory<ushort>.Empty, GameVersion.PLA)
        .Where(e => e.Species == id && e is EncounterSlot8a or EncounterStatic8a)
        .OrderBy(_ => random.Next()).Take(8);
    foreach (var encounter in encounters) {
        var pk = encounter.ConvertToPKM(sav);
        if (pk is not PA8 || !new LegalityAnalysis(pk).Valid) continue;
        pk.ResetPartyStats();
        party.Add(pk);
        break;
    }
    if (party.Count == 6) break;
}
if (party.Count != 6) throw new InvalidDataException("Could not generate a full party.");
sav.PartyData = party;
var inventory = sav.Inventory;
var pouch = inventory.Single(p => p.Type == InventoryType.Items);
ushort[] balls = [1710,1711,1712,1713,1746,1747,1748,1749,1750];
ushort[] items = [155,158,1632,1633,1634,1635,1636,1684,1688,1689,1690,1716,1717,1724,1725,1726,1727,1728];
random.Shuffle(balls);
random.Shuffle(items);
foreach (var slot in pouch.Items) slot.Index = slot.Count = 0;
foreach (var id in balls.Take(5).Concat(items.Take(10))) pouch.GiveItem(sav, id, random.Next(15, 91));
sav.Inventory = inventory;
var bytes = sav.Write();
var check = new SAV8LA((byte[])bytes.Clone());
if (!check.ChecksumsValid || check.PartyCount != 6 || check.Gender != sav.Gender ||
    check.PartyData.Any(p => !new LegalityAnalysis(p).Valid))
    throw new InvalidDataException("Generated test save did not round trip.");
var dest = Directory.CreateDirectory(Path.Combine(session, "save_0")).FullName;
File.WriteAllBytes(Path.Combine(dest, "main"), bytes);
File.WriteAllBytes(Path.Combine(dest, "backup"), bytes);
File.Copy(Path.Combine(source, "main2"), Path.Combine(dest, "main2"));
Console.WriteLine($"p{check.Gender+1} {hair} {color} | {string.Join(", ",check.PartyData.Select(p=>p.Nickname))} | {string.Join(" ",check.Inventory[0].Items.Where(i=>i.Index>0).Select(i=>i.Index))}");
return 0;
