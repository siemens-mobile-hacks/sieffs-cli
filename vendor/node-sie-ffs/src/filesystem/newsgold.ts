// The records of SGOLD2 and SGOLD2_ELKA filesystems: 32-bit ids, UTF-16 names, a file's data under
// the id after its header's
//
// Header: id, 0xFFFFFFFF, next part, parent id, size, FAT time (32 bits each), attributes, the
//         name's length (16 bits each), the name
// Part:   id, previous part or header, next part (32 bits each)
// Directory entry: id, 0xFFFF0000 | name hash (32 bits each), in records of 256 bytes. An entry
//                  whose upper half of the hash is not 0xFFFF is taken for deleted.

import { concat, decodeUtf16, le16, le32, u16, u32 } from "../bytes.js";
import { FFSError } from "../errors.js";
import { WritableFormat, type Header, type Part } from "./format.js";
import { foldCaseUtf16, nameHashUtf16 } from "./hash.js";
import { NEW_SGOLD_SPACE } from "./space.js";

const HEADER_SIZE       = 28;
// The firmware's copy of a header has room for 129 units, and its paths take names of up to 126
// (sieffs stock-ffs.md F6)
const NAME_LENGTH_MAX   = 126;
// What the firmware reads as a header: a larger record stops it (FUN_a0565080)
const HEADER_SIZE_MAX   = 0x11C;
const ROOT_ID           = 10;
// The firmware's root: a directory, with bit 15 set (F12)
const ROOT_ATTRIBUTES   = 0x8010;
const NONE              = 0xFFFFFFFF;

// Why the firmware would not read the record as a header (sieffs stock-ffs.md F6, stock-journal.md §6)
function headerProblem(data: Uint8Array, idLimit: number): string | undefined {
    if (u32(data, 4) !== NONE) {
        return "is not a header";
    }

    if (data.length > HEADER_SIZE_MAX) {
        return `of ${data.length} bytes is longer than a header`;
    }

    const parent = u32(data, 12);

    if (parent < ROOT_ID || parent >= idLimit) {
        return `is a header of a parent ${parent} the firmware does not take`;
    }

    return undefined;
}

export class NewSgoldFormat extends WritableFormat {
    readonly rootId                 = 10;
    readonly none                   = NONE;
    readonly entrySize              = 8;
    readonly utc                    = true;
    readonly firstId                = 12;
    readonly configId               = 0;
    readonly nextOffset             = 8;
    readonly directoryRecordSize    = 256;
    readonly fileAttributes         = 0x0000;
    readonly directoryAttributes    = 0x0010;
    readonly space                  = NEW_SGOLD_SPACE;

    // As the firmware takes it: a record it would not read as a header stops it when it reads it
    header(id: number): Header | undefined {
        const data = this.record(id, HEADER_SIZE, "header");

        if (data) {
            const problem = headerProblem(data, this.records.knownIdLimit);

            if (problem) {
                throw new FFSError(`record ${id} ${problem}`);
            }
        }

        return data && {
            id:         u32(data, 0),
            nextPart:   u32(data, 8),
            parentId:   u32(data, 12),
            size:       u32(data, 16),
            fatTime:    u32(data, 20),
            attributes: u16(data, 24),
            dataId:     (u32(data, 0) + 1) >>> 0,
            // All of its length, 0s too: the firmware hashes them, and keeps "inbox.lst" and
            // "inbox.lst\0" apart
            name:       data.slice(HEADER_SIZE, HEADER_SIZE + u16(data, 26) * 2),
        };
    }

    part(id: number): Part | undefined {
        const data = this.record(id, 12, "part");

        return data && {
            id:     u32(data, 0),
            prev:   u32(data, 4),
            next:   u32(data, 8),
            dataId: (u32(data, 0) + 1) >>> 0,
        };
    }

    entryId(record: Uint8Array, offset: number): number {
        const id = u32(record, offset);

        return id === NONE || u16(record, offset + 6) === 0xFFFF ? id : 0;
    }

    name(header: Header): string {
        return decodeUtf16(header.name);
    }

    // A path's name may be of any length
    fold(name: string): string {
        let folded = "";

        for (let i = 0; i < name.length; ++i) {
            folded += String.fromCharCode(foldCaseUtf16(name.charCodeAt(i)));
        }

        return folded;
    }

    chunkSize(config: Uint8Array): number {
        return config.length >= 8 ? u32(config, 4) : 0;
    }

    encodeName(name: string): Uint8Array {
        if (!name.isWellFormed()) {
            throw new FFSError(`'${name}' is not valid Unicode`);
        }

        if (name.length > NAME_LENGTH_MAX) {
            throw new FFSError(`Names are up to ${NAME_LENGTH_MAX} UTF-16 characters long`);
        }

        const stored = new Uint8Array(name.length * 2);

        for (let i = 0; i < name.length; ++i) {
            stored[i * 2]       = name.charCodeAt(i) & 0xFF;
            stored[i * 2 + 1]   = name.charCodeAt(i) >>> 8;
        }

        return stored;
    }

    encodeHeader(header: Header): Uint8Array {
        return concat([
            le32(header.id),
            le32(0xFFFFFFFF),
            le32(header.nextPart),
            le32(header.parentId),
            le32(header.size),
            le32(header.fatTime),
            le16(header.attributes),
            le16(header.name.length >>> 1),
            header.name,
        ]);
    }

    encodePart(part: Part): Uint8Array {
        return concat([le32(part.id), le32(part.prev), le32(part.next)]);
    }

    encodeId(id: number): Uint8Array {
        return le32(id);
    }

    encodeEntry(id: number, name: Uint8Array): Uint8Array {
        return concat([le32(id), le32((0xFFFF0000 | nameHashUtf16(decodeUtf16(name))) >>> 0)]);
    }

    // As FFS_ClearDirectoryEntry leaves it: the hash cleared, then the id (sieffs stock-ffs.md D3)
    deletedEntry(record: Uint8Array, offset: number): Uint8Array {
        return concat([le32(0), le32((u32(record, offset + 4) & 0xFFFF0000) >>> 0)]);
    }

    // FFS_FindFreeDirectoryEntrySlot frees the entries whose hash is cleared
    override reusable(record: Uint8Array, offset: number): boolean {
        return u16(record, offset + 4) === 0;
    }

    override readonly replacesInPlace = true;

    // What the firmware's format writes, in its order (sieffs stock-ffs.md M1, stock-journal.md §2):
    // the configuration, record 3 of the time and a 1, records 1 and 4 with nothing written to them,
    // the root's header and its record of entries
    formatRecords(pieceSize: number, fatTime: number): [number, Uint8Array][] {
        // The words of every stock volume's record 0, the last as they have it for their piece size
        const config = concat([le32(0x400), le32(pieceSize), le32(0x001A0100), le32(0x00A0000C), le32(pieceSize === 4096 ? 0x15360080 : 0x0D360080)]);
        const root: Header = { id: ROOT_ID, parentId: ROOT_ID, dataId: ROOT_ID + 1, nextPart: NONE, fatTime, attributes: ROOT_ATTRIBUTES, size: 0, name: this.encodeName("\\") };

        return [
            [0, config],
            [3, concat([le32(fatTime), le32(1)])],
            [1, new Uint8Array(160).fill(0xFF)],
            [4, new Uint8Array(100).fill(0xFF)],
            [ROOT_ID, this.encodeHeader(root)],
            [ROOT_ID + 1, new Uint8Array(this.directoryRecordSize).fill(0xFF)],
        ];
    }
}
