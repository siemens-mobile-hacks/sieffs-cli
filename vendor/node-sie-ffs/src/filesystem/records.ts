// The records of one partition: data kept under an id. Every flash block of the partition has a
// file index table (FIT) growing from its end, with an entry per record: its state, id, size and
// where its data is.
//
// On SGOLD2 and ELKA the blocks are read as the firmware's mount reads them (sieffs doc/stock-ffs.md
// W2, W4, B4): state words rounded, the blocks in the order of the phone's block table with the one
// being reclaimed last, and of two valid records of one id the first found kept. Before the first
// write what the firmware's mount would repair is: blocks holding entries a cut of power left
// half written, a second record of an id, or state words to round are rewritten with their valid
// records, and a reclaim a cut stopped is finished. Every operation then leaves, as the firmware's
// boot asks (W6), a block with room for the live records of any other.
//
// Records are only ever appended, deleted by clearing bits of their FIT entry's flags, or changed
// in place where that only clears bits, which is what the flash allows. When no block has room
// left, a block is compacted: rewritten with its valid records only, as the firmware's reclaim
// would, with its erase counter incremented. So are the blocks an operation wrote to once it is
// done, as the firmware leaves next to no deleted records: an ELKA phone reclaims them all when it
// boots, which takes it minutes. One block without valid records is left alone, for the firmware
// to reclaim into. A partition without one gets one on its first write, as the firmware's reclaim
// would: the records of the block they take up the least of are moved to the others. Without it,
// the firmware finds nowhere to reclaim into once the blocks are full, and exits at boot.

import { concat, hex, le16, le32, u16, u32 } from "../bytes.js";
import { FFSError } from "../errors.js";
import type { Platform } from "../fullflash/detector.js";
import { EGOLD_DELETED, EGOLD_FIT_ENTRY_SIZE, EGOLD_HEADER_SIZE, EGOLD_VALID, egoldLayout, roundState, type Block, type Partition } from "../fullflash/partitions.js";
import type { Image } from "../image.js";
import type { Usage } from "./space.js";
import type { Space } from "./volume.js";

const FLAGS_FREE    = 0xFFFFFFFF;
const FLAGS_VALID   = 0xFFFFFFC0;
const FLAGS_DELETED = 0xFFFFFF00;
// The states of an entry being written, before and after its data
const FLAGS_WRITING = 0xFFFFFFFC;
const FLAGS_WRITTEN = 0xFFFFFFF0;

const MAX_ID = 0xFFFE;
// The first id handed out on SGOLD2 and ELKA: 0 to 11 are the firmware's own and the root's
const FIRST_ID = 12;

const BLOCK_FORMATTED  = 0xFFFFFFF0;
const BLOCK_RECLAIMING = 0xFFFFFFC0;

interface Entry {
    fitOffset: number;
    flags: number;
    id: number;
    size: number;
    // where its data is: in the block, or on EGOLD in the fullflash
    offset: number;
    // EGOLD's byte after the id, which a moved record keeps
    tag?: number;
}

interface RecordsBlock {
    addr: number;
    size: number;
    entries: Entry[];
    // where the FIT entry of the next record goes; the FIT ends with a free entry here
    fitNext: number;
    // where the data of the next record goes
    dataEnd: number;
    // Of SGOLD2 and ELKA: whether the firmware's mount would write to it, and the library rewrites
    // it before it writes anything
    dirty: boolean;
    // its header says the firmware was reclaiming it
    reclaiming: boolean;
}

export interface RecordsOptions {
    // The ids the firmware's index of the drive holds (sieffs stock-ffs.md F14): a record of an id
    // at or past it stops its boot
    idLimit?: number;
    // Whether the limit is the firmware's, read from its drive table, and not a guess that keeps ids
    // low: only then is what lies past it taken for broken
    idLimitKnown?: boolean;
}

export abstract class Records {
    // What is wrong with the records: duplicate ids, records outside their block. The partition is
    // not written to.
    readonly problems: string[] = [];
    // What is wrong but does not keep the library from writing
    readonly warnings: string[] = [];

    // Whether the blocks are read and written as the SGOLD2 and ELKA firmware's mount asks
    protected readonly firmwareRules: boolean;
    // Ids are below it
    readonly idLimit: number;
    // Ids at or past it are taken for broken: the firmware's limit where it is known
    readonly knownIdLimit: number;
    // The last id handed out, after which the next is looked for, as the firmware does (F10)
    private lastGiven = FIRST_ID - 2;
    private formatting = false;

    protected readonly blocks: RecordsBlock[];

    // id -> block and entry of its valid record
    private readonly index = new Map<number, [number, number]>();

    // ids that are taken: by a valid record, by an operation that has not written them yet, because
    // the firmware's own records mention them, or because the filesystem names them without a record
    private readonly used       = new Uint8Array(MAX_ID + 2);
    private readonly pending    = new Uint8Array(MAX_ID + 2);
    private readonly excluded   = new Uint8Array(MAX_ID + 2);
    private readonly reserved   = new Uint8Array(MAX_ID + 2);
    // every pair below it is taken
    private freeHint = 0;

    // a block without valid records that is never written to
    private spare = -1;

    private inTransaction = false;
    // the original content of the blocks the operation wrote to, by block
    private readonly savedBlocks = new Map<number, Uint8Array>();

    // `base` is where the fullflash starts in the phone's address space, by which EGOLD's FITs
    // address records
    static open(platform: Platform, image: Image, partition: Partition, base: number, options: RecordsOptions = {}): Records {
        switch (platform) {
            case "SGOLD":       return new LinearRecords(image, partition, false, options);
            case "SGOLD2":      return new LinearRecords(image, partition, true, options);
            case "SGOLD2_ELKA": return new ElkaRecords(image, partition, options);
            case "EGOLD_CE":
            case "EGOLD":       return new EgoldRecords(image, partition, base, egoldLayout(platform).header);
        }
    }

    // The firmware's own records are the first ids from `idOffset` on
    protected constructor(protected readonly image: Image, private readonly partition: string, blocks: readonly Block[], private readonly idOffset = 0, firmwareRules = false, options: RecordsOptions = {}) {
        this.blocks         = blocks.map((block) => ({ addr: block.addr, size: block.size, entries: [], fitNext: 0, dataEnd: 0, dirty: false, reclaiming: false }));
        this.firmwareRules  = firmwareRules;
        this.idLimit        = Math.min(options.idLimit ?? MAX_ID + 1, MAX_ID + 1);
        this.knownIdLimit   = options.idLimitKnown === false ? MAX_ID + 2 : this.idLimit;
    }

    // Reads the FITs and indexes the valid records. Called by the layouts once they are built.
    protected scan(): void {
        this.index.clear();
        this.problems.length = 0;
        this.warnings.length = 0;

        this.used.fill(0);
        this.pending.fill(0);
        this.excluded.fill(0);

        this.freeHint = 0;

        // As its header says, which a failed operation may have put back
        if (this.firmwareRules) {
            for (const block of this.blocks) {
                block.reclaiming = roundState(u32(this.image.data, this.headerAddress(block) + 12)) === BLOCK_RECLAIMING;
            }
        }

        const reclaiming = this.blocks.filter((block) => block.reclaiming).length;

        if (reclaiming > 1) {
            this.problems.push(`${this.partition}: ${reclaiming} blocks are being reclaimed`);
        }

        for (const i of this.scanOrder()) {
            this.scanBlock(this.blocks[i]);
            this.indexBlock(i);
        }

        // The firmware hands out the first free id after the last it gave, which after a boot
        // follows the highest the partition has
        this.lastGiven = FIRST_ID - 2;

        for (const id of this.index.keys()) {
            if (id < this.idLimit && id > this.lastGiven) {
                this.lastGiven = id & ~1;
            }
        }

        // The firmware's own records list ids: of the operations it logged, of the files it keeps
        // open. Whatever they mention is never handed out. They are read as 16-bit words: on SGOLD2
        // and ELKA, whose ids are 32-bit, that takes in every id they list below 0x10000, the only
        // ones handed out, and some small numbers besides.
        for (let id = this.idOffset + 1; id <= this.idOffset + 5; ++id) {
            if (!this.has(id)) {
                continue;
            }

            const data = this.read(id);

            for (let offset = 0; offset + 2 <= data.length; offset += 2) {
                const mentioned = u16(data, offset) + this.idOffset;

                if (mentioned <= MAX_ID) {
                    this.excluded[mentioned] = 1;
                }
            }
        }

        // An erased block if there is one, else one whose records are all deleted
        if (this.spare < 0) {
            for (let i = 0; i < this.blocks.length; ++i) {
                const entries = this.blocks[i].entries;

                if (entries.some((entry) => entry.flags === FLAGS_VALID)) {
                    continue;
                }

                if (!entries.length) {
                    this.spare = i;

                    break;
                }

                if (this.spare < 0) {
                    this.spare = i;
                }
            }
        }
    }

    // The table's order, and on SGOLD2 and ELKA the block being reclaimed last, as the firmware's
    // mount reads them
    private scanOrder(): number[] {
        const order = this.blocks.map((_, i) => i);

        return [...order.filter((i) => !this.blocks[i].reclaiming), ...order.filter((i) => this.blocks[i].reclaiming)];
    }

    private indexBlock(blockIndex: number): void {
        const block = this.blocks[blockIndex];

        for (let i = 0; i < block.entries.length; ++i) {
            const entry = block.entries[i];

            if (entry.flags !== FLAGS_VALID) {
                continue;
            }

            if (!this.inBlock(block, entry)) {
                this.problems.push(`${this.partition}: record ${entry.id} of the block at ${hex(block.addr)} lies outside it`);

                continue;
            }

            // The first is kept. The SGOLD2 and ELKA firmware deletes the other at its boot (W4),
            // which the library does before it writes.
            if (this.index.has(entry.id)) {
                if (this.firmwareRules) {
                    entry.flags = FLAGS_DELETED;
                    block.dirty = true;
                } else {
                    this.problems.push(`${this.partition}: two records with id ${entry.id}`);
                }

                continue;
            }

            if (this.firmwareRules && entry.id >= this.knownIdLimit) {
                this.warnings.push(`${this.partition}: record ${entry.id} is past the ids of its drive, ${this.idLimit}, which stops the phone's boot`);
            }

            this.index.set(entry.id, [blockIndex, i]);
            this.markUsed(entry.id, true);
        }
    }

    has(id: number): boolean {
        return this.index.has(id);
    }

    // The record's data, which may be a view of the fullflash: it is only valid until the next write
    read(id: number): Uint8Array {
        const [block, entry] = this.locate(id);

        return this.readEntry(block, entry);
    }

    size(id: number): number {
        return this.locate(id)[1].size;
    }

    // Where its valid record is: the block's index in the partition, and its FIT entry's offset
    location(id: number): { block: number, fit: number } | undefined {
        const location = this.index.get(id);

        return location && { block: location[0], fit: this.blocks[location[0]].entries[location[1]].fitOffset };
    }

    // How many blocks the firmware's mount would change, which the library rewrites before it writes
    get repairs(): number {
        return this.blocks.filter((block) => block.dirty || block.reclaiming).length;
    }

    // The ids of the valid records
    ids(): number[] {
        return [...this.index.keys()];
    }

    // A new record, of an id that has none
    add(id: number, data: Uint8Array): void {
        if (this.has(id)) {
            throw new FFSError(`${this.partition}: record ${id} exists already`);
        }

        if (this.spare < 0 && this.blocks.length > 1) {
            this.makeSpare();
        }

        const blockIndex    = this.findBlock(data.length);
        const block         = this.blocks[blockIndex];

        this.touch(blockIndex);
        this.append(block, id, data);

        this.index.set(id, [blockIndex, block.entries.length - 1]);
        this.markUsed(id, true);
    }

    // Overwrites bytes of a record in place, which may only clear bits
    patch(id: number, offset: number, bytes: Uint8Array): void {
        const [block, entry] = this.locate(id);

        if (offset + bytes.length > entry.size) {
            throw new FFSError(`${this.partition}: patch of ${bytes.length} bytes at ${offset} is beyond record ${id} of ${entry.size} bytes`);
        }

        this.touch(this.index.get(id)![0]);

        for (let i = 0; i < bytes.length; ++i) {
            const address = this.entryAddress(block, entry, offset + i);

            if ((this.image.data[address] & bytes[i]) !== bytes[i]) {
                throw new FFSError(`${this.partition}: changing record ${id} in place would set bits the flash cannot`);
            }

            this.write(address, bytes.subarray(i, i + 1));
        }
    }

    remove(id: number): void {
        const [block, entry] = this.locate(id);

        this.touch(this.index.get(id)![0]);
        this.markDeleted(block, entry);

        entry.flags = FLAGS_DELETED;

        this.index.delete(id);
        this.markUsed(id, false);
    }

    // The lowest free even id from `minId` on whose next id is free too: the firmware keeps a
    // file's data under the id after its header's
    allocatePair(minId: number): number {
        if (this.firmwareRules) {
            return this.allocateAfterLast(minId);
        }

        let id = Math.max(minId, this.freeHint);

        id += id & 1;

        while (this.taken(id) || this.taken(id + 1)) {
            if (id + 1 >= MAX_ID) {
                throw new FFSError(`${this.partition} has no free ids left`);
            }

            id += 2;
        }

        this.pending[id]     = 1;
        this.pending[id + 1] = 1;
        this.freeHint        = id + 2;

        return id;
    }

    // As the SGOLD2 and ELKA firmware does (F10): the first free even id from the last one given
    // plus 2, on from the first when the drive's ids end (F14)
    private allocateAfterLast(minId: number): number {
        let id = this.lastGiven + 2;

        for (let tries = 0; tries <= this.idLimit >>> 1; ++tries, id += 2) {
            if (id < minId || id + 1 >= this.idLimit) {
                id = minId + (minId & 1);
            }

            if (this.taken(id) || this.taken(id + 1)) {
                continue;
            }

            this.pending[id]     = 1;
            this.pending[id + 1] = 1;
            this.lastGiven       = id;

            return id;
        }

        throw new FFSError(`${this.partition} has no free ids left`);
    }

    // Not handed out until the operation ends: an id it removes the record of to write it again
    claim(id: number): void {
        if (id <= MAX_ID) {
            this.pending[id] = 1;
        }
    }

    // Never handed out: what a directory entry, header or part names but no record has, which a new
    // record would join to whatever names it
    reserve(id: number): void {
        if (id <= MAX_ID) {
            this.reserved[id] = 1;
        }
    }

    // What the blocks but the one left alone, or to be, can hold, and how much of it the valid
    // records leave: what compacting every block would leave free
    space(): Space {
        const spare = this.spareToBe();
        let   size  = 0;

        for (let i = 0; i < this.blocks.length; ++i) {
            if (i !== spare) {
                size += this.capacity(this.blocks[i]);
            }
        }

        return { size, free: Math.max(size - this.validCost(), 0) };
    }

    usage(): Usage {
        const first = this.blocks[0];

        return { blocks: this.blocks.length, blockSize: first.size, room: this.capacity(first), used: this.validCost() };
    }

    // What the valid records take up of the blocks, their FIT entries included
    private validCost(): number {
        let used = 0;

        for (const block of this.blocks) {
            for (const entry of block.entries) {
                if (entry.flags === FLAGS_VALID && this.inBlock(block, entry)) {
                    used += this.cost(entry.size);
                }
            }
        }

        return used;
    }

    // Everything the operation writes, or on an error nothing. They do not nest: the operation
    // starts no other.
    transaction(operation: () => void): void {
        const spare = this.spare;

        const lastGiven = this.lastGiven;

        this.inTransaction = true;
        this.savedBlocks.clear();

        try {
            if (this.firmwareRules && !this.formatting) {
                this.repair();
            }

            operation();
            this.tidy();

            if (this.firmwareRules) {
                this.checkRoomKept();
            }
        } catch (e) {
            for (const [blockIndex, saved] of this.savedBlocks) {
                this.image.writable().set(saved, this.blocks[blockIndex].addr);
            }

            this.spare = spare;
            this.scan();
            this.lastGiven = Math.max(this.lastGiven, lastGiven);

            throw e;
        } finally {
            this.inTransaction = false;
            this.savedBlocks.clear();
            this.pending.fill(0);
        }
    }

    private locate(id: number): [RecordsBlock, Entry] {
        const location = this.index.get(id);

        if (!location) {
            throw new FFSError(`${this.partition}: record ${id} not found`);
        }

        const block = this.blocks[location[0]];

        return [block, block.entries[location[1]]];
    }

    private taken(id: number): boolean {
        if (id > MAX_ID || id >= this.idLimit) {
            return true;
        }

        return this.used[id] !== 0 || this.pending[id] !== 0 || this.excluded[id] !== 0 || this.reserved[id] !== 0;
    }

    private markUsed(id: number, isUsed: boolean): void {
        if (id > MAX_ID) {
            return;
        }

        this.used[id]    = isUsed ? 1 : 0;
        this.pending[id] = 0;

        if (!isUsed && id < this.freeHint) {
            this.freeHint = id & ~1;
        }
    }

    private touch(blockIndex: number): void {
        if (!this.inTransaction || this.savedBlocks.has(blockIndex)) {
            return;
        }

        const block = this.blocks[blockIndex];

        this.savedBlocks.set(blockIndex, this.image.data.slice(block.addr, block.addr + block.size));
    }

    private deadSpace(block: RecordsBlock): number {
        let size = 0;

        for (const entry of block.entries) {
            if (entry.flags !== FLAGS_VALID) {
                size += entry.size + 16;
            }
        }

        return size;
    }

    private findBlock(size: number): number {
        // The block that fits it most tightly, so that the emptier blocks stay empty
        let best        = -1;
        let bestFree    = Infinity;

        for (let i = 0; i < this.blocks.length; ++i) {
            if (i === this.spare || this.blocks[i].reclaiming || !this.fits(this.blocks[i], size)) {
                continue;
            }

            const free = this.blocks[i].fitNext - this.blocks[i].dataEnd;

            if (free < bestFree) {
                best     = i;
                bestFree = free;
            }
        }

        if (best >= 0) {
            return best;
        }

        const candidates: number[] = [];

        for (let i = 0; i < this.blocks.length; ++i) {
            if (i !== this.spare && !this.blocks[i].reclaiming && this.deadSpace(this.blocks[i]) !== 0) {
                candidates.push(i);
            }
        }

        candidates.sort((a, b) => this.deadSpace(this.blocks[b]) - this.deadSpace(this.blocks[a]));

        for (const candidate of candidates) {
            this.compact(candidate);

            if (this.fits(this.blocks[candidate], size)) {
                return candidate;
            }
        }

        throw new FFSError(`Not enough free space in ${this.partition}`);
    }

    // The block left alone, else the one the first write empties: of the blocks, the one whose valid
    // records take up the least. -1 for a partition of one block.
    private spareToBe(): number {
        if (this.spare >= 0 || this.blocks.length < 2) {
            return this.spare;
        }

        let   spare = -1;
        let   least = Infinity;
        const taken = (block: RecordsBlock) => block.entries.reduce((cost, entry) => entry.flags === FLAGS_VALID ? cost + this.cost(entry.size) : cost, 0);

        for (let i = 0; i < this.blocks.length; ++i) {
            const cost = taken(this.blocks[i]);

            if (this.blocks[i].reclaiming) {
                continue;
            }

            if (cost < least) {
                least = cost;
                spare = i;
            }
        }

        return spare;
    }

    // Moves the valid records of the block to be left alone to the others, which leaves it to be
    // erased once the operation is done
    private makeSpare(): void {
        this.spare = this.spareToBe();

        const block = this.blocks[this.spare];

        this.touch(this.spare);

        for (const entry of block.entries) {
            if (entry.flags !== FLAGS_VALID) {
                continue;
            }

            const data          = this.readEntry(block, entry).slice();
            const targetIndex   = this.findBlock(data.length);
            const target        = this.blocks[targetIndex];

            this.touch(targetIndex);
            this.append(target, entry.id, data, entry);
            this.markDeleted(block, entry);

            entry.flags = FLAGS_DELETED;

            this.index.set(entry.id, [targetIndex, target.entries.length - 1]);
        }
    }

    // What the firmware's mount would write, done before the first write as the library would rather:
    // a reclaim a cut of power stopped is finished, and every block the mount would change is
    // rewritten with its valid records (B4, W2, W4). The block left alone is erased, so that it has
    // room for any block's records (W6).
    private repair(): void {
        for (let i = 0; i < this.blocks.length; ++i) {
            const block = this.blocks[i];

            if (!block.reclaiming) {
                continue;
            }

            this.touch(i);

            for (const entry of block.entries) {
                if (entry.flags !== FLAGS_VALID || this.index.get(entry.id)?.[0] !== i) {
                    continue;
                }

                const data          = this.readEntry(block, entry).slice();
                const targetIndex   = this.findBlock(data.length);
                const target        = this.blocks[targetIndex];

                this.touch(targetIndex);
                this.append(target, entry.id, data, entry);

                entry.flags = FLAGS_DELETED;

                this.index.set(entry.id, [targetIndex, target.entries.length - 1]);
            }

            this.erase(block);
            block.reclaiming = false;
        }

        for (let i = 0; i < this.blocks.length; ++i) {
            const block = this.blocks[i];

            if (block.dirty) {
                this.touch(i);

                if (block.entries.some((entry) => entry.flags === FLAGS_VALID)) {
                    this.compact(i);
                } else {
                    this.erase(block);
                }
            }
        }

        if (this.spare >= 0 && this.blocks[this.spare].entries.length) {
            this.touch(this.spare);
            this.erase(this.blocks[this.spare]);
        }
    }

    // As the firmware's mount counts them (W6): from where the next FIT entry would go down to the
    // end of the data, and what the valid records take
    private room(block: RecordsBlock): { free: number, live: number } {
        let live = 0;

        for (const entry of block.entries) {
            if (entry.flags === FLAGS_VALID) {
                live += this.cost(entry.size);
            }
        }

        return { free: Math.max(block.fitNext - block.dataEnd, 0), live };
    }

    // The firmware's boot stops (0x97) unless its block with the most free room can take the live
    // records of the block it would reclaim next. Which one that is a deletion can change, so the
    // library asks it of every block, as sieffs does (fw_room_kept): what does not leave it so is
    // not written.
    private checkRoomKept(): void {
        const rooms = this.blocks.map((block) => this.room(block));
        const best  = Math.max(...rooms.map((room) => room.free));
        const ties  = rooms.filter((room) => room.free === best).length;

        for (const room of rooms) {
            if ((room.free !== best || ties > 1) && room.live > best) {
                throw new FFSError(`Not enough free space in ${this.partition}: no block would be left with room for another's records`);
            }
        }
    }

    // Formats the partition as the SGOLD2 and ELKA firmware does (M1): every block erased, then the
    // records given written in their order
    format(records: readonly [number, Uint8Array][]): void {
        this.formatting = true;

        try {
            this.formatTransaction(records);
        } finally {
            this.formatting = false;
        }
    }

    private formatTransaction(records: readonly [number, Uint8Array][]): void {
        this.transaction(() => {
            for (let i = 0; i < this.blocks.length; ++i) {
                this.touch(i);
                this.erase(this.blocks[i]);
                this.blocks[i].reclaiming = false;
                this.blocks[i].dirty = false;
            }

            this.index.clear();
            this.used.fill(0);
            this.excluded.fill(0);
            this.reserved.fill(0);
            this.spare      = -1;
            this.lastGiven  = FIRST_ID - 2;

            for (const [id, data] of records) {
                this.add(id, data);
            }
        });
    }

    // Leaves no deleted records in the blocks the operation wrote to
    private tidy(): void {
        for (const i of this.savedBlocks.keys()) {
            const block = this.blocks[i];

            if (block.entries.every((entry) => entry.flags === FLAGS_VALID)) {
                continue;
            }

            if (block.entries.some((entry) => entry.flags === FLAGS_VALID)) {
                this.compact(i);
            } else {
                this.erase(block);
            }
        }
    }

    private compact(blockIndex: number): void {
        const block = this.blocks[blockIndex];
        const valid: [Entry, Uint8Array][] = [];

        for (const entry of block.entries) {
            if (entry.flags === FLAGS_VALID) {
                valid.push([entry, this.readEntry(block, entry).slice()]);
            }
        }

        this.touch(blockIndex);
        this.erase(block);

        for (const [entry, data] of valid) {
            this.append(block, entry.id, data, entry);

            this.index.set(entry.id, [blockIndex, block.entries.length - 1]);
        }
    }

    protected write(address: number, data: Uint8Array): void {
        this.image.writable().set(data, address);
    }

    protected fill(address: number, size: number): void {
        this.image.writable().fill(0xFF, address, address + size);
    }

    protected markDeleted(block: RecordsBlock, entry: Entry): void {
        this.write(block.addr + entry.fitOffset, le32(FLAGS_DELETED));
    }

    protected incrementEraseCounter(address: number): void {
        const counter = u16(this.image.data, address);

        if (counter !== 0xFFFF) {
            this.write(address, Uint8Array.of((counter + 1) & 0xFF, (counter + 1) >>> 8));
        }
    }

    // An SGOLD2 or ELKA block's header after an erase, as the firmware writes it (F1): the
    // partition's name, the erase counter, two zero bytes and the formatted state
    protected writeBlockHeader(address: number): void {
        if (!this.firmwareRules) {
            return;
        }

        const header = new Uint8Array(16);

        for (let i = 0; i < 8 && i < this.partition.length; ++i) {
            header[i] = this.partition.charCodeAt(i);
        }

        const counter = u16(this.image.data, address + 8);

        header.set(le16(counter === 0xFFFF ? 0 : counter), 8);
        header.set(le32(BLOCK_FORMATTED), 12);

        this.write(address, header);
    }

    // As the firmware's mount reads an entry's state (W2): rounded, and an entry a cut of power left
    // half written read as deleted, which the library repairs before it writes. Undefined at the
    // end of the FIT.
    protected entryState(block: RecordsBlock, entry: Entry): number | undefined {
        if (!this.firmwareRules) {
            return entry.flags === FLAGS_FREE ? undefined : entry.flags;
        }

        const state = roundState(entry.flags);

        if (state === FLAGS_FREE) {
            return undefined;
        }

        if (state !== entry.flags) {
            block.dirty = true;
        }

        switch (state) {
            case FLAGS_VALID:
            case FLAGS_DELETED:
                return state;

            case FLAGS_WRITING:
            case FLAGS_WRITTEN:
                block.dirty = true;

                return FLAGS_DELETED;

            default:
                this.problems.push(`${this.partition}: an entry of the block at ${hex(block.addr)} is in state ${hex(entry.flags)}, which stops the phone's boot`);

                return FLAGS_DELETED;
        }
    }

    protected fitEntry(block: RecordsBlock, fitOffset: number): Entry {
        const data = this.image.data;
        const addr = block.addr + fitOffset;

        return { fitOffset, flags: u32(data, addr), id: u32(data, addr + 4), size: u32(data, addr + 8), offset: u32(data, addr + 12) };
    }

    protected writeFitEntry(block: RecordsBlock, id: number, size: number): void {
        const addr = block.addr + block.fitNext;

        this.write(addr + 4, concat([le32(id), le32(size), le32(block.dataEnd)]));
        // Valid only once the rest is written
        this.write(addr, le32(FLAGS_VALID));

        block.entries.push({ fitOffset: block.fitNext, flags: FLAGS_VALID, id, size, offset: block.dataEnd });
    }

    // What differs between the layouts of the blocks
    protected abstract scanBlock(block: RecordsBlock): void;
    // Where an SGOLD2 or ELKA block's header is
    protected headerAddress(block: RecordsBlock): number {
        return block.addr;
    }
    // Whether the valid record's data is in its block, as it must be to be read
    protected abstract inBlock(block: RecordsBlock, entry: Entry): boolean;
    protected abstract readEntry(block: RecordsBlock, entry: Entry): Uint8Array;
    // Where byte `offset` of a record is in the fullflash
    protected abstract entryAddress(block: RecordsBlock, entry: Entry, offset: number): number;
    protected abstract fits(block: RecordsBlock, size: number): boolean;
    // How much of an erased block records can take up, and how much of that one of the size takes
    protected abstract capacity(block: RecordsBlock): number;
    protected abstract cost(size: number): number;
    // Writes the record and its FIT entry, and moves fitNext and dataEnd on. `from` is the entry of
    // the record it moves.
    protected abstract append(block: RecordsBlock, id: number, data: Uint8Array, from?: Entry): void;
    // Everything but the block's header back to 0xFF, as an erase leaves it
    protected abstract erase(block: RecordsBlock): void;
}

// =========================================================================

const LINEAR_HEADER_SIZE    = 16;
const LINEAR_FIT_ENTRY_SIZE = 16;

// SGOLD and SGOLD2: a 16 byte header at the start of the block, the data packed after it and the
// FIT's 16 byte entries growing down from the block's end
class LinearRecords extends Records {
    constructor(image: Image, partition: Partition, firmwareRules: boolean, options: RecordsOptions) {
        super(image, partition.name, partition.blocks, 0, firmwareRules, options);

        this.scan();
    }

    protected scanBlock(block: RecordsBlock): void {
        block.entries = [];
        block.dataEnd = LINEAR_HEADER_SIZE;
        block.dirty   = false;

        let offset = block.size - LINEAR_FIT_ENTRY_SIZE;

        while (offset > 0) {
            const entry = this.fitEntry(block, offset);
            const state = this.entryState(block, entry);

            if (state === undefined) {
                break;
            }

            const written = entry.flags;

            entry.flags = state;
            block.entries.push(entry);

            // An entry whose write a cut of power stopped before its size ends what can be read
            if (this.firmwareRules && written !== state && entry.size > 0xFFFF) {
                offset -= LINEAR_FIT_ENTRY_SIZE;

                break;
            }

            const end = entry.offset + entry.size;

            if (end <= block.size) {
                block.dataEnd = Math.max(block.dataEnd, end);
            }

            offset -= LINEAR_FIT_ENTRY_SIZE;
        }

        block.fitNext = Math.max(offset, 0);
    }

    protected inBlock(block: RecordsBlock, entry: Entry): boolean {
        return entry.offset + entry.size <= block.size;
    }

    protected readEntry(block: RecordsBlock, entry: Entry): Uint8Array {
        const start = block.addr + entry.offset;

        return this.image.data.subarray(start, start + entry.size);
    }

    protected entryAddress(block: RecordsBlock, entry: Entry, offset: number): number {
        return block.addr + entry.offset + offset;
    }

    protected fits(block: RecordsBlock, size: number): boolean {
        // The entry, and the free entry that ends the FIT after it
        return block.dataEnd + size + LINEAR_FIT_ENTRY_SIZE <= block.fitNext;
    }

    protected capacity(block: RecordsBlock): number {
        return block.size - LINEAR_HEADER_SIZE - LINEAR_FIT_ENTRY_SIZE;
    }

    protected cost(size: number): number {
        return size + LINEAR_FIT_ENTRY_SIZE;
    }

    protected append(block: RecordsBlock, id: number, data: Uint8Array): void {
        this.write(block.addr + block.dataEnd, data);
        this.writeFitEntry(block, id, data.length);

        block.dataEnd += data.length;
        block.fitNext -= LINEAR_FIT_ENTRY_SIZE;
    }

    protected erase(block: RecordsBlock): void {
        this.incrementEraseCounter(block.addr + 8);
        this.writeBlockHeader(block.addr);
        this.fill(block.addr + LINEAR_HEADER_SIZE, block.size - LINEAR_HEADER_SIZE);

        block.entries = [];
        block.dataEnd = LINEAR_HEADER_SIZE;
        block.fitNext = block.size - LINEAR_FIT_ENTRY_SIZE;
    }
}

// =========================================================================

const ELKA_SLOT_SIZE        = 32;
const ELKA_SLOT_DATA_SIZE   = 16;
// The header takes the block's last slot, the FIT starts in the one below
const ELKA_HEADER_OFFSET    = ELKA_SLOT_SIZE;
const ELKA_FIT_OFFSET       = 2 * ELKA_SLOT_SIZE;
const ELKA_INLINE_MAX       = 0x200;
const ELKA_DATA_UNIT        = 0x400;
const ELKA_RECORD_MAX       = 0x1000;

const enum Kind {
    // In the FIT, under its entry
    INLINE,
    // The 1 KiB units in the data area, the rest inline
    SPLIT,
    DATA_AREA,
}

function kind(size: number): Kind {
    const tail = size & (ELKA_DATA_UNIT - 1);

    if (size <= ELKA_INLINE_MAX) {
        return Kind.INLINE;
    }

    if ((size & 0x1C00) && tail > 0 && tail <= ELKA_INLINE_MAX) {
        return Kind.SPLIT;
    }

    return Kind.DATA_AREA;
}

function inlineSlots(size: number): number {
    return Math.ceil(size / ELKA_SLOT_DATA_SIZE);
}

// The part of a record in the data area
function head(size: number): number {
    switch (kind(size)) {
        case Kind.INLINE:   return 0;
        case Kind.SPLIT:    return (size & ~(ELKA_DATA_UNIT - 1)) >>> 0;
        default:            return size;
    }
}

// How much of an ELKA FIT a record takes
export function fitSize(size: number): number {
    return kind(size) === Kind.DATA_AREA ? ELKA_SLOT_SIZE : (1 + inlineSlots(size - head(size))) * ELKA_SLOT_SIZE;
}

// How much of the data area a record takes
function dataAreaSize(size: number): number {
    return Math.ceil(head(size) / ELKA_DATA_UNIT) * ELKA_DATA_UNIT;
}

// SGOLD2_ELKA, whose flash programs 1 KiB regions either in control mode, where only the first 16
// bytes of every 32 hold data but can be programmed again, or in object mode, all of it, once. The
// header is at the block's end, the FIT grows down from below it in 32 byte slots with records up
// to 512 bytes inline under their entry, and larger records go to the data area growing up from
// the block's start in 1 KiB units. A record ending in up to 512 bytes past a 1 KiB multiple keeps
// that tail inline.
class ElkaRecords extends Records {
    constructor(image: Image, partition: Partition, options: RecordsOptions) {
        super(image, partition.name, partition.blocks, 0, true, options);

        this.scan();
    }

    protected scanBlock(block: RecordsBlock): void {
        block.entries = [];
        block.dataEnd = 0;
        block.dirty   = false;

        let offset = block.size - ELKA_FIT_OFFSET;

        while (offset > 0) {
            const entry = this.fitEntry(block, offset);
            const state = this.entryState(block, entry);

            if (state === undefined) {
                // The firmware's FIT ends at a free state; what follows it must be erased to be written
                if (entry.id !== 0xFFFFFFFF || entry.size !== 0xFFFFFFFF || entry.offset !== 0xFFFFFFFF) {
                    block.dirty = true;
                }

                break;
            }

            const written = entry.flags;

            entry.flags = state;
            block.entries.push(entry);

            // An entry whose write a cut of power stopped before its size ends what can be read
            if (written !== state && entry.size > ELKA_RECORD_MAX) {
                offset -= ELKA_SLOT_SIZE;

                break;
            }

            // An inline record notes where the data area ended when it was written
            const dataEnd = entry.offset + dataAreaSize(entry.size);

            if (dataEnd <= offset) {
                block.dataEnd = Math.max(block.dataEnd, dataEnd);
            }

            offset -= fitSize(entry.size);
        }

        block.fitNext = Math.max(offset, 0);
    }

    protected inBlock(block: RecordsBlock, entry: Entry): boolean {
        return entry.offset + head(entry.size) <= block.size &&
               entry.fitOffset >= inlineSlots(entry.size - head(entry.size)) * ELKA_SLOT_SIZE;
    }

    // The slot right under the entry holds the last 16 bytes, the lowest one the first bytes,
    // aligned to the end of its 16
    private inlineAddress(block: RecordsBlock, fitOffset: number, size: number, offset: number): number {
        const slot = Math.floor((size - 1 - offset) / ELKA_SLOT_DATA_SIZE);

        return block.addr + fitOffset - ELKA_SLOT_SIZE * (slot + 1) + ELKA_SLOT_DATA_SIZE - (size - ELKA_SLOT_DATA_SIZE * slot - offset);
    }

    // A slot's bytes are contiguous, and only the first slot's are fewer than 16
    private *inlineChunks(size: number): Generator<[number, number]> {
        for (let offset = 0; offset < size;) {
            const chunk = (size - offset) % ELKA_SLOT_DATA_SIZE || ELKA_SLOT_DATA_SIZE;

            yield [offset, chunk];

            offset += chunk;
        }
    }

    protected readEntry(block: RecordsBlock, entry: Entry): Uint8Array {
        const size      = entry.size;
        const headSize  = head(size);
        const data      = new Uint8Array(size);
        const start     = block.addr + entry.offset;

        data.set(this.image.data.subarray(start, start + headSize));

        for (const [offset, chunk] of this.inlineChunks(size - headSize)) {
            const address = this.inlineAddress(block, entry.fitOffset, size - headSize, offset);

            data.set(this.image.data.subarray(address, address + chunk), headSize + offset);
        }

        return data;
    }

    protected entryAddress(block: RecordsBlock, entry: Entry, offset: number): number {
        const headSize = head(entry.size);

        if (offset < headSize) {
            return block.addr + entry.offset + offset;
        }

        return this.inlineAddress(block, entry.fitOffset, entry.size - headSize, offset - headSize);
    }

    protected fits(block: RecordsBlock, size: number): boolean {
        if (size > ELKA_RECORD_MAX) {
            return false;
        }

        const fit = fitSize(size);

        // The free entry that ends the FIT after it must stay above the data area
        return fit <= block.fitNext && block.fitNext - fit >= block.dataEnd + dataAreaSize(size);
    }

    protected capacity(block: RecordsBlock): number {
        return block.size - ELKA_FIT_OFFSET;
    }

    protected cost(size: number): number {
        return fitSize(size) + dataAreaSize(size);
    }

    protected append(block: RecordsBlock, id: number, data: Uint8Array): void {
        const size      = data.length;
        const headSize  = head(size);

        this.write(block.addr + block.dataEnd, data.subarray(0, headSize));

        for (const [offset, chunk] of this.inlineChunks(size - headSize)) {
            this.write(this.inlineAddress(block, block.fitNext, size - headSize, offset), data.subarray(headSize + offset, headSize + offset + chunk));
        }

        this.writeFitEntry(block, id, size);

        block.dataEnd += dataAreaSize(size);
        block.fitNext -= fitSize(size);
    }

    protected override headerAddress(block: RecordsBlock): number {
        return block.addr + block.size - ELKA_HEADER_OFFSET;
    }

    protected erase(block: RecordsBlock): void {
        this.incrementEraseCounter(block.addr + block.size - ELKA_HEADER_OFFSET + 8);
        this.writeBlockHeader(block.addr + block.size - ELKA_HEADER_OFFSET);
        this.fill(block.addr, block.size - ELKA_HEADER_OFFSET);

        block.entries = [];
        block.dataEnd = 0;
        block.fitNext = block.size - ELKA_FIT_OFFSET;
    }
}

// =========================================================================

// EGOLD keeps every record under its id plus this
export const EGOLD_ID_OFFSET = 6000;

// Of the records the firmware writes, what it does with this is not known
const EGOLD_NEW_TAG         = 0x02;
// What the firmware leaves free between the data and the FIT at the least, its free entry included
const EGOLD_RESERVE         = 32;

function align2(size: number): number {
    return (size + 1) & ~1;
}

// EGOLD: a 16 byte header, at 0x80 with Card-Explorer and at 0x10 without, the data packed after it
// at 2 byte boundaries, and the FIT's 12 byte entries growing down from the block's end: the state,
// 0, the size, the address in the phone, the id, a tag and the state again. An erase leaves the
// header as it is: what the firmware keeps in it besides the partition's name and the block's number
// is not known.
class EgoldRecords extends Records {
    // Where a block's records start
    private readonly firstRecord: number;

    constructor(image: Image, partition: Partition, private readonly base: number, private readonly header: number) {
        super(image, partition.name, partition.blocks, EGOLD_ID_OFFSET);

        this.firstRecord = header + EGOLD_HEADER_SIZE;
        this.scan();
    }

    protected scanBlock(block: RecordsBlock): void {
        const data = this.image.data;

        block.entries = [];
        block.dataEnd = this.firstRecord;

        let offset = block.size - EGOLD_FIT_ENTRY_SIZE;

        for (; offset > 0; offset -= EGOLD_FIT_ENTRY_SIZE) {
            const addr = block.addr + offset;

            if (u16(data, addr) === 0xFFFF) {
                break;
            }

            const entry: Entry = {
                fitOffset:  offset,
                flags:      data[addr] === EGOLD_VALID ? FLAGS_VALID : FLAGS_DELETED,
                size:       u16(data, addr + 2),
                offset:     u32(data, addr + 4) - this.base,
                id:         u16(data, addr + 8),
                tag:        data[addr + 10],
            };

            block.entries.push(entry);

            if (this.inBlock(block, entry)) {
                block.dataEnd = Math.max(block.dataEnd, align2(entry.offset - block.addr + entry.size));
            }
        }

        block.fitNext = Math.max(offset, 0);
    }

    protected inBlock(block: RecordsBlock, entry: Entry): boolean {
        return entry.offset >= block.addr + this.firstRecord && entry.offset + entry.size <= block.addr + block.size;
    }

    protected readEntry(_block: RecordsBlock, entry: Entry): Uint8Array {
        return this.image.data.subarray(entry.offset, entry.offset + entry.size);
    }

    protected entryAddress(_block: RecordsBlock, entry: Entry, offset: number): number {
        return entry.offset + offset;
    }

    protected fits(block: RecordsBlock, size: number): boolean {
        return size <= 0xFFFF && block.fitNext - (block.dataEnd + size) >= EGOLD_RESERVE;
    }

    protected capacity(block: RecordsBlock): number {
        return block.size - this.firstRecord - EGOLD_RESERVE;
    }

    protected cost(size: number): number {
        return align2(size) + EGOLD_FIT_ENTRY_SIZE;
    }

    protected append(block: RecordsBlock, id: number, data: Uint8Array, from?: Entry): void {
        const entry: Entry = {
            fitOffset:  block.fitNext,
            flags:      FLAGS_VALID,
            size:       data.length,
            offset:     block.addr + block.dataEnd,
            id,
            tag:        from?.tag ?? EGOLD_NEW_TAG,
        };

        const addr = block.addr + entry.fitOffset;

        this.write(entry.offset, data);
        this.write(addr + 1, concat([Uint8Array.of(0), le16(entry.size), le32(entry.offset + this.base), le16(id), Uint8Array.of(entry.tag!)]));
        // Valid only once the rest is written
        this.write(addr, Uint8Array.of(EGOLD_VALID));
        this.write(addr + 11, Uint8Array.of(EGOLD_VALID));

        block.entries.push(entry);
        block.dataEnd = align2(block.dataEnd + data.length);
        block.fitNext -= EGOLD_FIT_ENTRY_SIZE;
    }

    protected override markDeleted(block: RecordsBlock, entry: Entry): void {
        this.write(block.addr + entry.fitOffset, Uint8Array.of(EGOLD_DELETED));
        this.write(block.addr + entry.fitOffset + 11, Uint8Array.of(EGOLD_DELETED));
    }

    protected erase(block: RecordsBlock): void {
        this.fill(block.addr, this.header);
        this.fill(block.addr + this.firstRecord, block.size - this.firstRecord);

        block.entries = [];
        block.dataEnd = this.firstRecord;
        block.fitNext = block.size - EGOLD_FIT_ENTRY_SIZE;
    }
}
