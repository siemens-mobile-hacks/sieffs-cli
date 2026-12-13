import type { Platform } from "./detector.js";
import { LBA_FS } from "./partitions.js";

// A drive's name, and how its firmware keeps it
interface Drive {
    name: string;
    stored: Uint8Array;
}

// The firmwares of SGOLD, SGOLD2 and ELKA phones name their drives 0:, 1: and 2: Data, Cache and
// Config, which their OBEX servers list in the root. They keep the names as UTF-16 strings after
// their length.
function named(name: string): Drive {
    const text      = `\\${name}`;
    const stored    = new Uint8Array(2 + 2 * text.length);

    stored[0] = text.length;

    for (let i = 0; i < text.length; ++i) {
        stored[2 + 2 * i] = text.charCodeAt(i);
    }

    return { name, stored };
}

// EGOLD firmwares know their drives by letters alone, and keep their roots as C strings: "A:\"
function lettered(letter: string): Drive {
    return { name: letter, stored: Uint8Array.from(`\0${letter}:\\\0`, (c) => c.charCodeAt(0)) };
}

const DATA      = named("Data");
const CACHE     = named("Cache");
const CONFIG    = named("Config");
const A         = lettered("A");
const B         = lettered("B");

// The drive each partition is. The FFS_C of EGOLD phones with Card-Explorer is drive 3:, which has no
// letter.
const DRIVES: Record<Platform, Record<string, Drive>> = {
    SGOLD:          { FFS: DATA, FFS_B: CACHE, FFS_C: CONFIG },
    SGOLD2:         { FFS_0: DATA, FFS_1: CACHE, FFS_2: CONFIG },
    SGOLD2_ELKA:    { FFS_0: DATA, FFS_1: CACHE, FFS_2: CONFIG },
    EGOLD_CE:       { FFS: A, FFS_B: B },
    EGOLD:          { FFS: A, [LBA_FS]: A },
};

function contains(data: Uint8Array, needle: Uint8Array): boolean {
    // Looked for by its first byte that is not 0, as a flash has many
    const anchor = needle.findIndex((byte) => byte !== 0);

    for (let at = data.indexOf(needle[anchor], anchor); at >= 0; at = data.indexOf(needle[anchor], at + 1)) {
        const start = at - anchor;
        let   i     = 0;

        while (i < needle.length && data[start + i] === needle[i]) {
            ++i;
        }

        if (i === needle.length) {
            return true;
        }
    }

    return false;
}

// Where the partition's drive comes among the platform's, from 0: or A: on, and a partition of no
// drive after them
export function driveOrder(platform: Platform, partition: string): number {
    const order = Object.keys(DRIVES[platform]).indexOf(partition);

    return order < 0 ? Number.MAX_SAFE_INTEGER : order;
}

export interface DriveTableEntry {
    // How many ids the drive's index holds: a record of an id at or past it stops the firmware's boot
    idLimit: number;
    pieceSize: number;
}

const DRIVE_NAME_SIZE   = 9;
const ID_LIMIT_MAX      = 0x10000;

// Of the drive of an SGOLD2 or ELKA partition, as its firmware's drive table has it (sieffs
// stock-ffs.md F14): entries of 32 bytes, a 16-bit index, the drive's letter ("0" for FFS_0), its
// name in 9 bytes, a pointer, then ACount, ASize and the piece size, 32 bits each. The index holds
// ACount × ASize ids: 0xC400, 0x3000 and 0x2000 for FFS_0, FFS_1 and FFS_2 on the EL71, 0xFFFA,
// 0xC00 and 0x1800 on the S75.
export function driveTableEntry(data: Uint8Array, partition: string): DriveTableEntry | undefined {
    const match = /^FFS_(\d)$/.exec(partition);

    if (!match) {
        return undefined;
    }

    const needle = new Uint8Array(1 + DRIVE_NAME_SIZE);

    needle[0] = match[1].charCodeAt(0);

    for (let i = 0; i < partition.length; ++i) {
        needle[1 + i] = partition.charCodeAt(i);
    }

    for (let at = data.indexOf(needle[0]); at >= 0 && at + 2 + needle.length + 16 <= data.length; at = data.indexOf(needle[0], at + 1)) {
        if (!needle.every((byte, i) => data[at + i] === byte)) {
            continue;
        }

        const fields    = new DataView(data.buffer, data.byteOffset + at + needle.length, 20);
        const pointer   = fields.getUint32(0, true);
        const count     = fields.getUint32(4, true);
        const size      = fields.getUint32(8, true);
        const pieceSize = fields.getUint32(12, true);

        if ((pointer >>> 28) !== 0xA || !count || !size || count * size > ID_LIMIT_MAX || pieceSize < 256 || pieceSize > 4096 || (pieceSize & (pieceSize - 1))) {
            continue;
        }

        return { idLimit: count * size, pieceSize };
    }

    return undefined;
}

export function driveIdLimit(data: Uint8Array, partition: string): number | undefined {
    return driveTableEntry(data, partition)?.idLimit;
}

// The name the phone knows a partition by, where its firmware has one for the partition's drive
export function diskName(data: Uint8Array, platform: Platform, partition: string): string | undefined {
    const drive = DRIVES[platform][partition];

    return drive && contains(data, drive.stored) ? drive.name : undefined;
}
