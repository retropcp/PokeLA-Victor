// Run with Node and @resvg/resvg-js installed. The release builds use checked-in outputs.
const { Resvg } = require("@resvg/resvg-js");
const fs = require("node:fs");
const path = require("node:path");
const dir = path.resolve(__dirname, "../../docs/icon");
const svg = fs.readFileSync(path.join(dir, "icon.svg"));
function png(width) {
    return new Resvg(svg, { fitTo: { mode: "width", value: width } }).render().asPng();
}
function save(file, bytes) {
    fs.writeFileSync(path.join(dir, file), bytes);
}
save("icon_1024.png", png(1024));
const sizes = [16, 24, 32, 48, 64, 128, 256];
const table = Buffer.alloc(6 + sizes.length * 16);
table.writeUInt16LE(1, 2);
table.writeUInt16LE(sizes.length, 4);
let offset = table.length;
const frames = sizes.map((size, i) => {
    const bytes = png(size);
    const pos = 6 + i * 16;
    table[pos] = table[pos + 1] = size & 255;
    table.writeUInt16LE(1, pos + 4);
    table.writeUInt16LE(32, pos + 6);
    table.writeUInt32LE(bytes.length, pos + 8);
    table.writeUInt32LE(offset, pos + 12);
    offset += bytes.length;
    return bytes;
});
const ico = Buffer.concat([table, ...frames]);
save("icon.ico", ico);
fs.writeFileSync(path.resolve(__dirname, "../PokeL-Extractor/icon.ico"), ico);
function chunk(id, payload) {
    const header = Buffer.alloc(8);
    header.write(id);
    header.writeUInt32BE(payload.length + 8, 4);
    return Buffer.concat([header, payload]);
}
const types = ["icp4", "icp5", "icp6", "ic07", "ic08", "ic09", "ic10"];
save("icon.icns", chunk("icns", Buffer.concat(types.map((id, i) => chunk(id, png(16 << i))))));
