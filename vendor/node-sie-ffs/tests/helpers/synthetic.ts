// Fullflashes made up for the tests, of every platform: what the detector looks for, a partition
// table the search finds, formatted blocks, and filesystems with what the loaders have to cope with.
// They are small, and not the phones' firmware, so they can be part of the repository's tests.

import { concat, le16, le32 } from "../../src/bytes.js";
import { encodeName } from "../../src/filesystem/codepage.js";
import { nameHash7bit, nameHash8bit, nameHashUtf16 } from "../../src/filesystem/hash.js";
import { fitSize, Records } from "../../src/filesystem/records.js";
import type { Platform } from "../../src/fullflash/detector.js";
import { EGOLD_HEADER_SIZE, egoldLayout } from "../../src/fullflash/partitions.js";
import { Image } from "../../src/image.js";

function setU16(data: Uint8Array, offset: number, value: number): void {
    data[offset]     = value & 0xFF;
    data[offset + 1] = (value >>> 8) & 0xFF;
}

function setU32(data: Uint8Array, offset: number, value: number): void {
    setU16(data, offset, value & 0xFFFF);
    setU16(data, offset + 2, (value >>> 16) & 0xFFFF);
}

function setString(data: Uint8Array, offset: number, str: string): void {
    data.set(Buffer.from(str, "latin1"), offset);
}

export function fatTime(year: number, month: number, day: number, hour: number, minute: number, second: number): number {
    return (((year - 1980) << 25) | (month << 21) | (day << 16) | (hour << 11) | (minute << 5) | (second >> 1)) >>> 0;
}

// =========================================================================
// Partition tables and formatted blocks

interface PartitionLayout {
    name: string;
    blocks: number;
    // indexes of blocks left unformatted
    unformatted?: number[];
    // EGOLD: a multiple of 32 KiB, else the layout's
    blockSize?: number;
}

export interface ImageLayout {
    platform: Platform;
    size: number;
    blockSize: number;
    partitions: PartitionLayout[];
    model?: string;
    // no "OTP\0" pointing at the table, which is then searched for by its pattern
    noPointer?: boolean;
    // where the blocks start in the image, and what the table adds to their addresses
    blocksAddr?: number;
    blockAddressOffset?: number;
    // the model and the IMEI written somewhere else than the detector reads them first
    detectorFallbacks?: boolean;
    // EGOLD: where the image starts in the phone's address space, 16 MiB before its end by default
    base?: number;
}

const POINTER_ADDR  = 0x1000;
const TABLE_ADDR    = 0x2000;
const NAMES_ADDR    = 0x3000;
const LISTS_ADDR    = 0x3800;
const DRIVES_ADDR   = 0x8000;
const BLOCKS_ADDR   = 0x100000;

// An image with the partition table, and each partition's blocks erased and formatted
function formattedImage(layout: ImageLayout): Uint8Array {
    const data   = new Uint8Array(layout.size);
    const elka   = layout.platform === "SGOLD2_ELKA";
    const model  = layout.model ?? "SYN";
    const imei   = "490154203237518";

    switch (layout.platform) {
        case "SGOLD": {
            setString(data, 0x870, "BC65");
            setString(data, 0x210, model);
            // The x65's IMEI, or the x7x's
            setString(data, layout.detectorFallbacks ? 0x660 : 0x65C, imei);

            break;
        }

        case "SGOLD2": {
            setString(data, 0x870, "BC75");
            setString(data, 0x210, layout.detectorFallbacks ? "\x01" : model);
            setString(data, 0x660, imei);

            break;
        }

        case "EGOLD_CE":
        case "EGOLD": {
            // The flash configuration block: the language pack, the model and the vendor
            setString(data, 0x80000 - 0xA0, "lg1");
            setString(data, 0x80000 - 0x90, model);
            setString(data, 0x80000 - 0x80, "SIEMENS");

            egoldTable(data, layout);

            return data;
        }

        case "SGOLD2_ELKA": {
            setString(data, 0xC70, "BC85");

            // An unprintable model and IMEI, with the model and IMEI 16 bytes further on
            if (layout.detectorFallbacks) {
                setString(data, 0x3E000, "\x02\x03");
                setString(data, 0x3E010, model);
                setString(data, 0x3E410, "\x04");
                setString(data, 0x3E420, imei);
            } else {
                setString(data, 0x3E000, model);
                setString(data, 0x3E410, imei);
            }

            break;
        }
    }

    // "OTP\0" and where the table is
    if (!layout.noPointer) {
        setString(data, POINTER_ADDR, "OTP\0");
        setU32(data, POINTER_ADDR + 4, 0xA0000000 | TABLE_ADDR);
    }

    const structSize = layout.platform === "SGOLD" ? 0x2C : 0x34;
    let   blockAddr  = layout.blocksAddr ?? BLOCKS_ADDR;

    layout.partitions.forEach((partition, i) => {
        const entry     = TABLE_ADDR + i * structSize;
        const nameAddr  = NAMES_ADDR + i * 16;
        const listAddr  = LISTS_ADDR + i * 0x100;

        setString(data, nameAddr, `${partition.name}\0`);

        if (layout.platform === "SGOLD") {
            // name, 0, 0, pointer, 0, table size, table, ?, pointer, pointer, ?
            setU32(data, entry + 0x00, 0xA0000000 | nameAddr);
            setU32(data, entry + 0x0C, 0xA0000000);
            setU32(data, entry + 0x14, partition.blocks);
            setU32(data, entry + 0x18, 0xA0000000 | listAddr);
            setU32(data, entry + 0x20, 0xA0000000);
            setU32(data, entry + 0x24, 0xA0000000);
        } else {
            // name, 0, 0, ?, ?, ?, pointer, 0, table size, table, ?, pointer, ?
            setU32(data, entry + 0x00, 0xA0000000 | nameAddr);
            setU32(data, entry + 0x18, 0xA0000000);
            setU32(data, entry + 0x20, partition.blocks);
            setU32(data, entry + 0x24, 0xA0000000 | listAddr);
            setU32(data, entry + 0x2C, 0xA0000000);
        }

        for (let j = 0; j < partition.blocks; ++j) {
            setU32(data, listAddr + j * 8, (0xA0000000 | ((layout.blockAddressOffset ?? 0) + blockAddr)) >>> 0);
            setU32(data, listAddr + j * 8 + 4, layout.blockSize);

            data.fill(0xFF, blockAddr, blockAddr + layout.blockSize);

            if (!partition.unformatted?.includes(j)) {
                const header = elka ? blockAddr + layout.blockSize - 0x20 : blockAddr;

                data.fill(0, header, header + 8);
                setString(data, header, partition.name.slice(0, 8));
                setU16(data, header + 8, 1 + j);
                setU16(data, header + 10, 0);
                setU32(data, header + 12, 0xFFFFFFF0);
            }

            blockAddr += layout.blockSize;
        }
    });

    return data;
}

function egoldBase(layout: ImageLayout): number {
    return layout.base ?? 0x1000000 - layout.size;
}

// EGOLD's: a pointer to a table of records of blocks, each with where the block's address is, whose
// header names the partition: at 0x80 with Card-Explorer, at 0x10 without
function egoldTable(data: Uint8Array, layout: ImageLayout): void {
    const base      = egoldBase(layout);
    const blocks    = layout.partitions.flatMap((partition) => Array.from({ length: partition.blocks }, (_, i) => ({ name: partition.name, number: i, size: partition.blockSize ?? layout.blockSize })));
    const header    = layout.platform === "EGOLD_CE" ? 0x80 : 0x10;
    let   blockAddr = layout.blocksAddr ?? BLOCKS_ADDR;

    // Addresses are segment:offset, with 16 KiB segments
    const segment = (offset: number): number => {
        const page = base + offset;

        return ((Math.floor(page / 0x4000) << 16) | (page % 0x4000)) >>> 0;
    };

    setU32(data, POINTER_ADDR, blocks.length);
    setU16(data, POINTER_ADDR + 4, 1);
    setU32(data, POINTER_ADDR + 6, segment(TABLE_ADDR));

    blocks.forEach((block, i) => {
        // Of sectors of 128, 64 or 32 KiB, whose size in KiB the table has
        const sector = [0x20000, 0x10000, 0x8000].find((size) => block.size % size === 0)!;

        setU16(data, TABLE_ADDR + i * 6, block.size / sector);
        setU32(data, TABLE_ADDR + i * 6 + 2, segment(LISTS_ADDR + i * 6));
        setU32(data, LISTS_ADDR + i * 6, base + blockAddr);
        setU16(data, LISTS_ADDR + i * 6 + 4, sector / 0x400);

        data.fill(0xFF, blockAddr, blockAddr + block.size);

        // FE FE, the name, 1, the block's number, what the phones have there, FE FE
        setU16(data, blockAddr + header, 0xFEFE);
        data.fill(0, blockAddr + header + 2, blockAddr + header + 8);
        setString(data, blockAddr + header + 2, block.name);
        setU16(data, blockAddr + header + 8, 1);
        setU16(data, blockAddr + header + 10, block.number);
        setU16(data, blockAddr + header + 12, 0xFFA0);
        setU16(data, blockAddr + header + 14, 0xFEFE);

        blockAddr += block.size;
    });
}

// Of an EGOLD image made by formattedImage(), as a dump of the flash from after it has it
export function removeEgoldTable(data: Uint8Array): void {
    data.fill(0, POINTER_ADDR, POINTER_ADDR + 10);
}

// Of an SGOLD, SGOLD2 or ELKA image made by formattedImage(): the partition's blocks listed in
// another order by its table, as the S75's FFS_0 is
export function reorderTable(data: Uint8Array, partitionIndex: number, order: readonly number[]): void {
    const list  = LISTS_ADDR + partitionIndex * 0x100;
    const old   = data.slice(list, list + order.length * 8);

    order.forEach((from, to) => data.set(old.subarray(from * 8, from * 8 + 8), list + to * 8));
}

// Of an SGOLD2 or ELKA image made by formattedImage(): a firmware's drive table, of the ids each
// partition's drive holds (sieffs stock-ffs.md F14)
export function addDriveTable(data: Uint8Array, limits: Record<string, number>, pieceSize = 1024): void {
    Object.entries(limits).forEach(([name, limit], i) => {
        const entry = DRIVES_ADDR + i * 0x20;

        setU16(data, entry, i);
        data[entry + 2] = name.charCodeAt(name.length - 1);
        setString(data, entry + 3, name);
        setU32(data, entry + 12, 0xA0000000 | (DRIVES_ADDR + 0x100));
        setU32(data, entry + 16, 1);
        setU32(data, entry + 20, limit);
        setU32(data, entry + 24, pieceSize);
    });
}

// Of an SGOLD, SGOLD2 or ELKA image made by formattedImage(): the table "OTP\0" points to is zeros
export function breakTable(data: Uint8Array): void {
    data.fill(0, TABLE_ADDR, NAMES_ADDR);
}

// An image made by formattedImage(), and records added to its partitions' formatted blocks, where
// the library would write them
export class RecordsBuilder {
    private readonly image: Image;
    private readonly records = new Map<string, Records>();

    constructor(private readonly layout: ImageLayout) {
        this.image = new Image(formattedImage(layout));
    }

    add(partition: string, id: number, data: Uint8Array): void {
        let records = this.records.get(partition);

        if (!records) {
            const unformatted   = this.layout.partitions.find((p) => p.name === partition)?.unformatted ?? [];
            const blocks        = layoutBlocks(this.layout, partition).filter((_, i) => !unformatted.includes(i));

            records = Records.open(this.layout.platform, this.image, { name: partition, blocks }, egoldBase(this.layout));
            this.records.set(partition, records);
        }

        records.add(id, data);
    }

    // Gives every block of the partition without records one of these, from the id on, which leaves
    // it without a block for the firmware to reclaim into, as the firmware leaves some. The library
    // keeps one such block empty, so it is written through another partition's erased block, which it
    // takes for that one instead.
    fillEmptyBlocks(partition: string, other: string, id: number, data: Uint8Array): void {
        const { platform } = this.layout;
        const decoy = layoutBlocks(this.layout, other).find((block) => isErased(this.image.data, platform, block))!;

        for (const block of layoutBlocks(this.layout, partition)) {
            if (isErased(this.image.data, platform, block)) {
                Records.open(platform, this.image, { name: partition, blocks: [decoy, block] }, egoldBase(this.layout)).add(id, data);
                id += 2;
            }
        }

        this.records.delete(partition);
    }

    build(): Uint8Array {
        return this.image.data;
    }
}

// Changes a FIT entry of a record in any of the blocks: its flags, or its id, e.g. to one another
// record has
export function patchFitEntry(image: Uint8Array, platform: Platform, blocks: { addr: number, size: number }[], id: number, field: "flags" | "id" | "size", value: number): void {
    const elka = platform === "SGOLD2_ELKA";

    // The state, 0, the size, the address, the id, a tag and the state again
    if (platform === "EGOLD_CE" || platform === "EGOLD") {
        for (const block of blocks) {
            for (let at = block.addr + block.size - 12; at > block.addr && image[at] !== 0xFF; at -= 12) {
                if ((image[at + 8] | (image[at + 9] << 8)) !== id || image[at] !== 0xFC) {
                    continue;
                }

                if (field === "flags") {
                    image[at]      = value;
                    image[at + 11] = value;
                } else {
                    setU16(image, at + (field === "id" ? 8 : 2), value);
                }

                return;
            }
        }

        throw new Error(`No record ${id}`);
    }

    for (const block of blocks) {
        let offset = block.size - (elka ? 64 : 16);

        while (offset > 0) {
            const view      = new DataView(image.buffer, image.byteOffset + block.addr + offset, 16);
            const entryId   = view.getUint32(4, true);
            const size      = view.getUint32(8, true);

            if (view.getUint32(0, true) === 0xFFFFFFFF && (!elka || entryId === 0xFFFFFFFF)) {
                break;
            }

            if (entryId === id && view.getUint32(0, true) === 0xFFFFFFC0) {
                view.setUint32(field === "flags" ? 0 : field === "id" ? 4 : 8, value >>> 0, true);

                return;
            }

            offset -= elka ? fitSize(size) : 16;
        }
    }

    throw new Error(`No record ${id}`);
}

// Whether the block holds nothing but its header, as an erase leaves it
export function isErased(image: Uint8Array, platform: Platform, block: { addr: number, size: number }): boolean {
    const elka      = platform === "SGOLD2_ELKA";
    const egold     = platform === "EGOLD_CE" || platform === "EGOLD";
    const header    = elka ? block.size - 0x20 : egold ? egoldLayout(platform).header : 0;
    const end       = elka ? block.size : header + (egold ? EGOLD_HEADER_SIZE : 16);

    return image.subarray(block.addr, block.addr + block.size).every((byte, i) => byte === 0xFF || (i >= header && i < end));
}

// The blocks of a partition of an image made by formattedImage()
export function layoutBlocks(layout: ImageLayout, partition: string): { addr: number, size: number }[] {
    let addr = layout.blocksAddr ?? BLOCKS_ADDR;

    for (const p of layout.partitions) {
        const size = p.blockSize ?? layout.blockSize;

        if (p.name === partition) {
            return Array.from({ length: p.blocks }, (_, i) => ({ addr: addr + i * size, size }));
        }

        addr += p.blocks * size;
    }

    throw new Error(`No partition ${partition}`);
}

// =========================================================================
// Filesystems

export interface FsFile {
    // a string, or the name's bytes as the header keeps them
    name: string | Uint8Array;
    attributes?: number;
    fat?: number;
    data?: Uint8Array;
    children?: FsFile[];
    // what goes wrong with it
    noData?: boolean;
    brokenPart?: boolean;
    headerId?: number;
}

interface FsOptions {
    chunkSize: number;
    // added to every record's id, as SGOLD prototypes and EGOLD have them
    idOffset?: number;
    // EGOLD's headers and parts, of 16 bytes or of 20
    headerSize?: number;
    // EGOLD's version 1, the S46's: directory entries without the names' hashes
    egoldVersion?: 1 | 2;
}

export interface FatOptions {
    // where the partition starts, behind a partition table, or 0 for none
    start?: number;
    clusterSectors?: number;
    // of more than 4084 clusters, which makes it FAT16
    fat16?: boolean;
}

// The x45's LBA_FS: a FAT12 or FAT16 disk of 512-byte sectors, each a record under its number.
// Directories have a long name's entries before their short one where a short name will not do, and
// the root a volume label and a deleted entry. A file's name given as bytes is its short name, of 11
// bytes. What goes wrong: noData leaves a file's sectors out, brokenPart has its chain lead out of
// the FAT12 disk after its first cluster, and headerId is the cluster a directory's entry has. The
// sectors never written are left out.
export function fatRecords(root: FsFile[], options: FatOptions = {}): Map<number, Uint8Array> {
    const start         = options.start ?? 32;
    const clusterSectors = options.clusterSectors ?? 1;
    const clusterBytes  = clusterSectors * 512;
    const fat16         = options.fat16 ?? false;
    const total         = fat16 ? 4200 : 736;
    const fatSectors    = fat16 ? 17 : 3;
    const chainEnd      = fat16 ? 0xFFFF : 0xFFF;
    const rootSectors   = 32;
    const rootStart     = start + 1 + 2 * fatSectors;
    const dataStart     = rootStart + rootSectors;
    const clusters      = Math.floor((start + total - dataStart) / clusterSectors);
    const sectors       = new Map<number, Uint8Array>();
    const fat           = new Array<number>(clusters + 2).fill(0);
    let   nextCluster   = 2;

    const sector = (n: number): Uint8Array => {
        if (!sectors.has(n)) {
            sectors.set(n, new Uint8Array(512));
        }

        return sectors.get(n)!;
    };

    // A chain of clusters, whose last one is marked as the end
    const allocate = (count: number): number[] => {
        const chain = Array.from({ length: count }, (_, i) => nextCluster + i);

        chain.forEach((cluster, i) => fat[cluster] = chain[i + 1] ?? chainEnd);
        nextCluster += count;

        return chain;
    };

    const store = (chain: number[], data: Uint8Array): void => {
        for (let i = 0; i * 512 < data.length; ++i) {
            const cluster = chain[Math.floor(i / clusterSectors)];

            sector(dataStart + (cluster - 2) * clusterSectors + i % clusterSectors).set(data.subarray(i * 512, (i + 1) * 512));
        }
    };

    const entry = (name: Uint8Array, attributes: number, cluster: number, size = 0, time = fatTime(2008, 1, 2, 3, 4, 6), caseFlags = 0): Uint8Array => {
        const data = new Uint8Array(32);

        data.set(name);
        data[11] = attributes;
        data[12] = caseFlags;
        setU16(data, 22, time & 0xFFFF);
        setU16(data, 24, time >>> 16);
        setU16(data, 26, cluster);
        setU32(data, 28, size);

        return data;
    };

    // The short name and the flags that show it in lower case, unless it takes a long name
    const shortName = (name: string): { stored: Uint8Array, caseFlags: number } | undefined => {
        const match = /^([A-Za-z0-9_~-]{1,8})(?:\.([A-Za-z0-9_~-]{1,3}))?$/.exec(name);
        const lower = (part: string) => part !== part.toUpperCase() && part === part.toLowerCase();
        const mixed = (part: string) => part !== part.toUpperCase() && part !== part.toLowerCase();

        if (!match || mixed(match[1]) || mixed(match[2] ?? "")) {
            return undefined;
        }

        return {
            stored:     Uint8Array.from(Buffer.from(match[1].toUpperCase().padEnd(8) + (match[2] ?? "").toUpperCase().padEnd(3), "latin1")),
            caseFlags:  (lower(match[1]) ? 0x08 : 0) | (lower(match[2] ?? "") ? 0x10 : 0),
        };
    };

    // The entries of a long name, from its last part on, and the short name they go with
    const longName = (name: string, index: number): { entries: Uint8Array[], stored: Uint8Array } => {
        const stored    = Uint8Array.from(Buffer.from(`LFN~${index}`.padEnd(11), "latin1"));
        const checksum  = stored.reduce((sum, byte) => ((((sum & 1) << 7) | (sum >>> 1)) + byte) & 0xFF, 0);
        const units     = Array.from({ length: name.length }, (_, i) => name.charCodeAt(i));
        const parts     = Math.ceil(units.length / 13);

        // A 0 after the name where there is room, then 0xFFFF
        if (units.length % 13) {
            units.push(0);
        }

        while (units.length < parts * 13) {
            units.push(0xFFFF);
        }

        const entries = Array.from({ length: parts }, (_, i) => {
            const part = parts - i;
            const data = new Uint8Array(32);
            const at   = [1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30];

            data[0]  = part | (part === parts ? 0x40 : 0);
            data[11] = 0x0F;
            data[13] = checksum;
            at.forEach((offset, j) => setU16(data, offset, units[(part - 1) * 13 + j]));

            return data;
        });

        return { entries, stored };
    };

    const entriesOf = (files: FsFile[]): number => files.reduce((count, file, i) => {
        const long = typeof file.name === "string" && !shortName(file.name) ? longName(file.name, i).entries.length : 0;

        return count + 1 + long;
    }, 2);

    const directory = (files: FsFile[], cluster: number, parent: number): Uint8Array[] => {
        const entries = cluster ? [entry(Buffer.from(".          ", "latin1"), 0x10, cluster), entry(Buffer.from("..         ", "latin1"), 0x10, parent)] : [];

        files.forEach((file, i) => {
            const short = typeof file.name === "string" ? shortName(file.name) : { stored: file.name, caseFlags: 0 };
            const long  = typeof file.name === "string" && !short ? longName(file.name, i) : undefined;
            let   first = 0;

            if (file.children) {
                if (file.headerId !== undefined) {
                    first = file.headerId;
                } else {
                    const chain = allocate(Math.max(1, Math.ceil(entriesOf(file.children) * 32 / clusterBytes)));

                    first = chain[0];
                    store(chain, concat(directory(file.children, first, cluster)));
                }
            } else if (file.data?.length) {
                const chain = allocate(Math.ceil(file.data.length / clusterBytes));

                first = chain[0];

                if (!file.noData) {
                    store(chain, file.data);
                }

                if (file.brokenPart) {
                    fat[chain[0]] = 0x777;
                }
            }

            const attributes = (file.children ? 0x10 : 0) | (file.attributes ?? 0);

            entries.push(...(long?.entries ?? []), entry(long?.stored ?? short!.stored, attributes, first, file.data?.length ?? 0, file.fat ?? fatTime(2009, 5, 6, 7, 8, 10), short?.caseFlags ?? 0));
        });

        return entries;
    };

    // The volume label, and a deleted file's entry
    const deleted = entry(Buffer.from("\xE5ONE    BIN", "latin1"), 0, 0);
    const rootDir = concat([entry(Buffer.from("SANVOL     ", "latin1"), 0x08, 0), deleted, ...directory(root, 0, 0)]);

    for (let i = 0; i * 512 < rootDir.length; ++i) {
        sector(rootStart + i).set(rootDir.subarray(i * 512, (i + 1) * 512));
    }

    // Twice
    fat[0] = chainEnd & ~7;
    fat[1] = chainEnd;

    for (let copy = 0; copy < 2; ++copy) {
        const table = new Uint8Array(fatSectors * 512);

        fat.forEach((value, cluster) => {
            const at = cluster + (cluster >>> 1);

            if (fat16) {
                setU16(table, cluster * 2, value);
            } else if (cluster & 1) {
                table[at]     |= (value << 4) & 0xF0;
                table[at + 1]  = value >>> 4;
            } else {
                table[at]      = value & 0xFF;
                table[at + 1] |= value >>> 8;
            }
        });

        for (let i = 0; i < fatSectors; ++i) {
            sector(start + 1 + copy * fatSectors + i).set(table.subarray(i * 512, (i + 1) * 512));
        }
    }

    // The boot sector: a jump, the OEM name, the sectors' size, the clusters', the reserved sectors,
    // the FATs, the root's entries, the sectors, the media, the FATs' size
    const boot = sector(start);

    boot.set([0xEB, 0x3C, 0x90]);
    setString(boot, 3, "MSDOS5.0");
    setU16(boot, 11, 512);
    boot[13] = clusterSectors;
    setU16(boot, 14, 1);
    boot[16] = 2;
    setU16(boot, 17, rootSectors * 16);
    setU16(boot, 19, total);
    boot[21] = 0xF8;
    setU16(boot, 22, fatSectors);
    setU16(boot, 510, 0xAA55);

    // The partition table: its first partition's type, where it starts, and its sectors
    if (start) {
        const mbr = sector(0);

        mbr.set([0xFA, 0x33, 0xC0]);
        mbr[446 + 4] = 0x01;
        setU32(mbr, 446 + 8, start);
        setU32(mbr, 446 + 12, total);
        setU16(mbr, 510, 0xAA55);
    }

    return sectors;
}

interface Ids {
    next: number;
}

// The records of a filesystem, id by id, in the format of the platform
export function filesystemRecords(platform: Platform, root: FsFile[], options: FsOptions): Map<number, Uint8Array> {
    const records   = new Map<number, Uint8Array>();
    const egold     = platform === "EGOLD_CE" || platform === "EGOLD";
    const sgold     = platform === "SGOLD" || egold;
    const hashless  = options.egoldVersion === 1;
    // EGOLD's headers and parts end in 0xFF
    const padding   = new Uint8Array((options.headerSize ?? 16) - 16).fill(0xFF);
    const idOffset  = options.idOffset ?? (egold ? 6000 : 0);
    const rootId    = sgold ? 6 : 10;
    const ids: Ids  = { next: sgold ? 10 : 12 };
    const none      = sgold ? 0xFFFF : 0xFFFFFFFF;
    const chunk     = options.chunkSize;

    const allocate = (): number => {
        const id = ids.next;

        ids.next += 2;

        return id;
    };

    const storedName = (name: string | Uint8Array): Uint8Array => {
        if (typeof name !== "string") {
            return name;
        }

        if (sgold) {
            return encodeName(name);
        }

        return Uint8Array.from(Buffer.from(name, "utf16le"));
    };

    const header = (id: number, parentId: number, dataId: number, nextPart: number, size: number, fat: number, attributes: number, name: Uint8Array): Uint8Array => {
        if (sgold) {
            return concat([le16(id), le16(parentId), le32(fat), le16(dataId), le32((0xFFFF0000 | attributes) >>> 0), le16(nextPart), padding, name, Uint8Array.of(0)]);
        }

        return concat([le32(id), le32(0xFFFFFFFF), le32(nextPart), le32(parentId), le32(size), le32(fat), le16(attributes), le16(name.length >> 1), name]);
    };

    const part = (id: number, dataId: number, prev: number, next: number, owner: { parentId: number, fat: number, attributes: number }): Uint8Array => {
        if (sgold) {
            return concat([le16(id), le16(owner.parentId), le32(owner.fat), le16(dataId), le16(owner.attributes), le16(prev), le16(next), padding]);
        }

        return concat([le32(id), le32(prev), le32(next)]);
    };

    // Data in pieces: the first under the data id, the others under parts
    const store = (id: number, pieces: Uint8Array[], owner: { parentId: number, fat: number, attributes: number }, brokenPart: boolean): number => {
        const partIds = pieces.slice(1).map(() => allocate());

        if (pieces.length) {
            records.set(id + 1, pieces[0]);
        }

        partIds.forEach((partId, i) => {
            const next = i + 1 < partIds.length ? partIds[i + 1] : none;

            records.set(partId, part(partId, partId + 1, i ? partIds[i - 1] : id, brokenPart && i === partIds.length - 1 ? 0x7777 : next, owner));
            records.set(partId + 1, pieces[i + 1]);
        });

        return partIds.length ? partIds[0] : none;
    };

    const directory = (id: number, parentId: number, children: FsFile[], fat: number, attributes: number, name: Uint8Array): void => {
        const entrySize = hashless ? 2 : sgold ? 4 : 8;
        const perRecord = hashless ? 32 : (sgold ? 128 : 256) / entrySize;
        const entries: Uint8Array[] = [];

        for (const child of children) {
            const childId = child.headerId ?? allocate();
            const stored  = storedName(child.name);
            const hash    = egold ? nameHash7bit(stored) : sgold ? nameHash8bit(stored) : nameHashUtf16(String.fromCharCode(...Array.from({ length: stored.length >> 1 }, (_, i) => stored[i * 2] | (stored[i * 2 + 1] << 8))));

            entries.push(hashless ? le16(childId) : sgold ? concat([le16(childId), le16(hash)]) : concat([le32(childId), le32((0xFFFF0000 | hash) >>> 0)]));

            if (child.children) {
                directory(childId, id, child.children, child.fat ?? fatTime(2008, 1, 2, 3, 4, 6), 0x10 | (child.attributes ?? 0), stored);
            } else {
                const data      = child.data ?? new Uint8Array(0);
                const pieces    = child.noData ? [] : Array.from({ length: Math.ceil(data.length / chunk) }, (_, i) => data.subarray(i * chunk, (i + 1) * chunk));
                const owner     = { parentId: id, fat: child.fat ?? fatTime(2009, 5, 6, 7, 8, 10), attributes: child.attributes ?? 0 };
                const nextPart  = store(childId, pieces, owner, child.brokenPart ?? false);

                records.set(childId, header(childId, id, childId + 1, nextPart, data.length, owner.fat, owner.attributes, stored));
            }
        }

        // Entries in records of a fixed size, 0xFF where they are free
        const pieces: Uint8Array[] = [];

        for (let i = 0; i === 0 || i < entries.length; i += perRecord) {
            const record = new Uint8Array(perRecord * entrySize).fill(0xFF);

            entries.slice(i, i + perRecord).forEach((entry, j) => record.set(entry, j * entrySize));
            pieces.push(record);
        }

        const owner    = { parentId, fat, attributes };
        const nextPart = store(id, pieces, owner, false);

        records.set(id, header(id, parentId, id + 1, nextPart, 0, fat, attributes, name));
    };

    // The configuration record: the chunk size, and EGOLD's the other sizes as the phones have them
    if (hashless) {
        records.set(0, concat([le16(0x100), le16(chunk), le16(0x20), le16(options.headerSize ?? 16), le16(0x3C)]));
        records.set(1, new Uint8Array(0x3C).fill(0xFF));
    } else if (egold) {
        records.set(0, concat([le16(0x200), le16(chunk), le16(0x20), le16(0x80), le16(options.headerSize ?? 16), le16(0x3C), le16(0x80)]));
        records.set(1, new Uint8Array(0x3C).fill(0xFF));
    } else if (sgold) {
        records.set(0, concat([le16(1), le16(chunk), new Uint8Array(12)]));
    } else {
        // As the firmware's format leaves them (sieffs stock-ffs.md M1, F11)
        records.set(0, concat([le32(0x400), le32(chunk), le32(0x001A0100), le32(0x00A0000C), le32(chunk === 4096 ? 0x15360080 : 0x0D360080)]));
        records.set(3, concat([le32(fatTime(2007, 6, 5, 4, 3, 2)), le32(1)]));
        records.set(1, new Uint8Array(160).fill(0xFF));
        records.set(4, new Uint8Array(100).fill(0xFF));
    }

    // The SGOLD2 and ELKA firmware's root is a directory with bit 15 set, named "\"
    directory(rootId, rootId, root, fatTime(2007, 6, 5, 4, 3, 2), sgold ? 0x10 : 0x8010, sgold ? new Uint8Array(0) : Uint8Array.of(0x5C, 0));

    if (idOffset) {
        return new Map([...records].map(([id, data]) => [id + idOffset, data]));
    }

    return records;
}
