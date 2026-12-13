/* SPDX-License-Identifier: MIT */
/*
 * The records of a volume: the blocks with their FIT, the index, and the operations on a record
 * in the order the firmware does them (doc/stock-ffs.md, W1, B1 to B3).
 */
#include <string.h>
#include "sieffs_internal.h"

#ifdef SIEFFS_COUNT_WORK
unsigned long sieffs_work;
#endif

typedef struct entry {
	uint32_t flags;
	uint32_t id;
	uint32_t size;
	uint32_t data;
} entry_t;

/* ---------------------------------------------------------------- flash */

int st_read(const sieffs_volume_t *vol, uint32_t off, void *buf, uint32_t len) {
	sieffs_flash_t *f = (sieffs_flash_t *)vol->flash;
	if (!f->read(f, off, buf, len))
		return SIEFFS_OK;
	((sieffs_volume_t *)vol)->read_errors++;
	return SIEFFS_ERR_IO;
}

int st_program(sieffs_volume_t *vol, uint32_t off, const void *buf, uint32_t len) {
	sieffs_flash_t *f = (sieffs_flash_t *)vol->flash;
	return f->program(f, off, buf, len) ? SIEFFS_ERR_IO : SIEFFS_OK;
}

static uint32_t get32(const uint8_t *b) {
	return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

static uint16_t get16(const uint8_t *b) {
	return (uint16_t)((uint32_t)b[0] | (uint32_t)b[1] << 8);
}

static void put32(uint8_t *b, uint32_t v) {
	b[0] = (uint8_t)v;
	b[1] = (uint8_t)(v >> 8);
	b[2] = (uint8_t)(v >> 16);
	b[3] = (uint8_t)(v >> 24);
}

static uint32_t state_round(uint32_t v);

/* A word of the flash; a read that fails gives *v as all ones, an erased word, and an error. */
static int rd32(const sieffs_volume_t *vol, uint32_t off, uint32_t *v) {
	uint8_t b[4];
	int r = st_read(vol, off, b, 4);
	*v = r ? 0xFFFFFFFFu : get32(b);
	return r;
}

/* Whether the state word at off reads as deleted (W2), after a program of it that failed; a read
 * that fails says no. One that stopped half way is programmed again, whole. */
static int reads_deleted(sieffs_volume_t *vol, uint32_t off) {
	uint32_t v;
	uint8_t b[4] = {0x00, 0xFF, 0xFF, 0xFF};
	if (rd32(vol, off, &v) || state_round(v) != F_DELETED)
		return 0;
	if (v != F_DELETED)
		(void)st_program(vol, off, b, 4);
	return 1;
}

static int block_erase(sieffs_volume_t *vol, uint32_t block) {
	sieffs_flash_t *f = (sieffs_flash_t *)vol->flash;
	return f->erase(f, block) ? SIEFFS_ERR_IO : SIEFFS_OK;
}

static uint32_t block_off(const sieffs_volume_t *vol, uint32_t block) {
	return block * vol->flash->block_size;
}

static int is_elka(const sieffs_volume_t *vol) {
	return vol->layout == SIEFFS_LAYOUT_ELKA;
}

/* The offset of a block's header: the last 32 bytes of the block on ELKA, its first on SGOLD2. */
static uint32_t header_off(const sieffs_volume_t *vol) {
	return is_elka(vol) ? vol->flash->block_size - ELKA_UNIT : 0;
}

/* The size of a FIT slot: 32 bytes with the entry in its first 16 on ELKA, the entry on SGOLD2. */
static uint32_t unit(const sieffs_volume_t *vol) {
	return is_elka(vol) ? ELKA_UNIT : 16u;
}

/* The offset of the FIT's first entry: it grows down from there. */
static uint32_t fit_top(const sieffs_volume_t *vol) {
	uint32_t bs = vol->flash->block_size;
	return is_elka(vol) ? ELKA_FIT_FIRST(bs) : SG2_FIT_FIRST(bs);
}

/* ---------------------------------------------------------------- layout */

/* ELKA: how much of a record lies in the data area; all of it on SGOLD2 (F3). */
static uint32_t head_size(const sieffs_volume_t *vol, uint32_t size) {
	uint32_t tail;
	if (!is_elka(vol))
		return size;
	if (size <= ELKA_INLINE_MAX)
		return 0;
	tail = size & (ELKA_REGION - 1);
	if ((size & 0x1C00u) && tail && tail <= ELKA_INLINE_MAX)
		return size & ~(ELKA_REGION - 1);
	return size;
}

/* What a record takes of the FIT. */
uint32_t st_fit_size(const sieffs_volume_t *vol, uint32_t size) {
	uint32_t head = head_size(vol, size);
	if (!is_elka(vol) || head == size)
		return is_elka(vol) ? ELKA_UNIT : 16;
	return (1 + (size - head + ELKA_DATA - 1) / ELKA_DATA) * ELKA_UNIT;
}

/* What a record takes of the data area. */
static uint32_t data_size(const sieffs_volume_t *vol, uint32_t size) {
	if (!is_elka(vol))
		return (size + 1) & ~1u;   /* the next record starts on a word */
	return (head_size(vol, size) + ELKA_REGION - 1) & ~(ELKA_REGION - 1);
}

/* What a record takes of a block in all. */
uint32_t st_cost(const sieffs_volume_t *vol, uint32_t size) {
	return is_elka(vol) ? st_fit_size(vol, size) + data_size(vol, size) : size + 16;
}

/* Data records leave room for the headers and links that complete a write. */
uint32_t st_data_limit(const sieffs_volume_t *vol) {
	uint32_t reserve = 2 * st_cost(vol, HDR_SIZE + 2 * SIEFFS_NAME_MAX) + 4 * st_cost(vol, PART_SIZE);
	return vol->capacity_usable > reserve ? vol->capacity_usable - reserve : 0;
}

/* Whether a record is the largest the layout takes. */
static int size_ok(const sieffs_volume_t *vol, uint32_t size) {
	return size >= 1 && size <= (is_elka(vol) ? 4 * ELKA_REGION : 0xFFFFu);
}

/* Whether a record lies in its block as it must be to be read: its data in the data area, under
 * the slots its entry and inline bytes take (fit is the entry's offset), in whole 1 KiB regions
 * on ELKA. */
static int entry_in_block(const sieffs_volume_t *vol, const entry_t *e, uint32_t fit) {
	uint32_t below, need;
	if (!size_ok(vol, e->size) || fit < st_fit_size(vol, e->size) || e->data > fit)
		return 0;
	if (!is_elka(vol))
		return e->data >= 16 && e->size <= fit - e->data;
	below = fit - st_fit_size(vol, e->size) + ELKA_UNIT;
	need = data_size(vol, e->size);
	if (need && e->data % ELKA_REGION)
		return 0;
	return need <= below && e->data <= below - need;
}

/*
 * The inline bytes of an ELKA record: runs of up to 16 bytes, each in the first 16 bytes of a
 * 32 byte slot under the entry, the record's first bytes in the lowest slot, right-justified in
 * their slot; the second 16 bytes of every slot stay erased, as the firmware leaves them (F4).
 */
typedef struct run {
	uint32_t off;   /* of the run in the record's inline part */
	uint32_t len;
	uint32_t addr;  /* of the run in the block */
} run_t;

/*
 * The run that holds byte o of the inline part. The bytes are cut into runs of 16 from the
 * record's end, so each run ends where its slot's first 16 bytes end and only the first run is
 * short: the run s slots from the lowest holds the bytes up to n - 16 (m - s - 1).
 */
static void run_of(const sieffs_volume_t *vol, uint32_t fit, uint32_t size, uint32_t o, run_t *r) {
	uint32_t n = size - head_size(vol, size), m = (n + ELKA_DATA - 1) / ELKA_DATA;
	uint32_t s = m - 1 - (n - 1 - o) / ELKA_DATA;   /* the run's number from the lowest */
	r->off = n > ELKA_DATA * (m - s) ? n - ELKA_DATA * (m - s) : 0;
	r->len = n - ELKA_DATA * (m - s - 1) - r->off;
	r->addr = fit - ELKA_UNIT * (m - s) + (r->off ? 0 : ELKA_DATA - r->len);
}

static void first_run(const sieffs_volume_t *vol, uint32_t fit, uint32_t size, run_t *r) {
	run_of(vol, fit, size, 0, r);
}

/* ---------------------------------------------------------------- index */

/* The number of the highest bit set in v, v not 0 (a de Bruijn sequence: C17 has no clz). */
static uint32_t top_bit(uint32_t v) {
	static const uint8_t pos[32] = {0, 9,  1,  10, 13, 21, 2,  29, 11, 14, 16, 18, 22, 25, 3, 30,
	                                8, 12, 20, 28, 15, 17, 24, 7,  19, 27, 23, 6,  26, 5,  4, 31};
	v |= v >> 1;
	v |= v >> 2;
	v |= v >> 4;
	v |= v >> 8;
	v |= v >> 16;
	return pos[(v * 0x07C4ACDDu) >> 27];
}

static uint32_t slot_of(uint32_t id, uint32_t nslots) {
	return id * 2654435761u >> (32 - top_bit(nslots));
}

/* An entry's place in the 32 bits of the index: the block, and the entry's offset in the block,
 * a multiple of 32 on ELKA and any offset on SGOLD2 (up to 1 MiB blocks). */
static uint32_t encode(const sieffs_volume_t *vol, const rec_loc_t *loc) {
	return is_elka(vol) ? loc->block << 16 | loc->fit >> 5 : loc->block << 20 | loc->fit;
}

static void decode(const sieffs_volume_t *vol, uint32_t v, rec_loc_t *loc) {
	v &= ~(REACHED | EXPANDED);
	if (is_elka(vol)) {
		loc->block = v >> 16;
		loc->fit = (v & 0xFFFF) << 5;
	} else {
		loc->block = v >> 20;
		loc->fit = v & 0xFFFFF;
	}
}

/* The key's slot or the first empty slot in its probe sequence. The index
 * is at most three quarters full, so there is always an empty slot. */
static uint32_t index_slot(const sieffs_volume_t *vol, uint32_t id) {
	uint32_t mask = vol->nslots - 1, k = slot_of(id, vol->nslots);
	for (;;) {
		WORK(1);
		if (vol->keys[k] == ID_NONE || index_id(vol->keys[k]) == id)
			return k;
		k = (k + 1) & mask;
	}
}

static int index_get(const sieffs_volume_t *vol, uint32_t id, rec_loc_t *loc) {
	uint32_t k = index_slot(vol, id);
	if (vol->keys[k] == ID_NONE)
		return 0;
	decode(vol, vol->vals[k], loc);
	return 1;
}

/* A reader's tag stays with the key across replacements, moves and probe shifts.
 * Removing the key drops it. Assign tags lazily so writes alone never exhaust them. */
uint32_t st_reader_tag(sieffs_volume_t *vol, uint32_t id, int assign) {
	uint32_t *key = &vol->keys[index_slot(vol, id)];
	if (*key == ID_NONE)
		return 0;
	if (assign && !(*key >> 16)) {
		if (!++vol->reader_tag) {
			/* Invalidate outstanding readers before reusing any tag. */
			vol->reader_epoch += 0x10000u;
			for (uint32_t k = 0; k < vol->nslots; k++)
				vol->keys[k] = index_id(vol->keys[k]);
			vol->reader_tag = 1;
		}
		*key |= (uint32_t)vol->reader_tag << 16;
	}
	return vol->reader_epoch | (*key >> 16);
}

/* During mount there are no readers. Use their tag to count each valid parent
 * slot just once, independently of the reachability marks on stale slots. */
int st_note_entry(sieffs_volume_t *vol, uint32_t id) {
	uint32_t *key = &vol->keys[index_slot(vol, id)];
	if (*key >> 16)
		return 0;
	*key |= 1u << 16;
	return 1;
}

/* The mark of a record the mount's check reached from the root (obj_check): the top bits of the
 * index's value, which no place uses with at most 1024 blocks. REACHED, with the bits given;
 * 1 when the record was not reached before. */
int st_mark(sieffs_volume_t *vol, uint32_t id, uint32_t bits) {
	uint32_t k = index_slot(vol, id);
	if (vol->keys[k] == ID_NONE)
		return 0;
	uint32_t was = vol->vals[k] & REACHED;
	vol->vals[k] |= REACHED | bits;
	return !was;
}

int st_marked(const sieffs_volume_t *vol, uint32_t id) {
	uint32_t k = index_slot(vol, id);
	return vol->keys[k] != ID_NONE && (vol->vals[k] & REACHED);
}

void st_unmark_all(sieffs_volume_t *vol) {
	for (uint32_t k = 0; k < vol->nslots; k++) {
		vol->keys[k] = index_id(vol->keys[k]);
		vol->vals[k] &= ~(REACHED | EXPANDED);
	}
}

static int index_put(sieffs_volume_t *vol, uint32_t id, const rec_loc_t *loc) {
	uint32_t k = index_slot(vol, id);
	if (vol->keys[k] == ID_NONE) {
		if (vol->nrecords >= vol->nslots / 4 * 3)
			return SIEFFS_ERR_OVERFLOW;
		vol->keys[k] = id;
		vol->nrecords++;
	}
	vol->vals[k] = encode(vol, loc);
	return SIEFFS_OK;
}

static void index_remove(sieffs_volume_t *vol, uint32_t id) {
	uint32_t nslots = vol->nslots, hole = index_slot(vol, id);
	if (vol->keys[hole] == ID_NONE)
		return;
	/* The id may be given out again: a walk that found it is no longer sure. */
	vol->cuts++;
	/* With open addressing the entries after the hole, up to the next free slot, may need it:
	 * each moves back when the hole lies between its own slot and where it is. */
	vol->keys[hole] = ID_NONE;
	for (uint32_t k = (hole + 1) & (nslots - 1); k != hole; k = (k + 1) & (nslots - 1)) {
		uint32_t home;
		if (vol->keys[k] == ID_NONE)
			break;
		home = slot_of(index_id(vol->keys[k]), nslots);
		if (((k - home) & (nslots - 1)) >= ((k - hole) & (nslots - 1))) {
			vol->keys[hole] = vol->keys[k];
			vol->vals[hole] = vol->vals[k];
			vol->keys[k] = ID_NONE;
			hole = k;
		}
	}
	vol->nrecords--;
}

/* The index as the tests drive it. */
int st_index_get(const sieffs_volume_t *vol, uint32_t id, rec_loc_t *loc) {
	return index_get(vol, id, loc);
}

int st_index_put(sieffs_volume_t *vol, uint32_t id, const rec_loc_t *loc) {
	return index_put(vol, id, loc);
}

void st_index_remove(sieffs_volume_t *vol, uint32_t id) {
	index_remove(vol, id);
}

/* Where the record of an id is. */
int st_locate(const sieffs_volume_t *vol, uint32_t id, rec_loc_t *loc) {
	uint8_t b[8];
	if (!index_get(vol, id, loc))
		return SIEFFS_ERR_NOENT;
	if (st_read(vol, block_off(vol, loc->block) + loc->fit + 8, b, 8))
		return SIEFFS_ERR_IO;
	loc->size = get32(b);
	loc->data = get32(b + 4);
	loc->id = id;
	return SIEFFS_OK;
}

/* ---------------------------------------------------------------- mount */

/*
 * A state word as the firmware reads it (W2, FUN_a0573020): the state of the pair its highest
 * cleared bit is in, so that a program of a state that a cut of power stopped half way reads as
 * the state it was going to.
 */
static uint32_t state_round(uint32_t v) {
	uint32_t c = ~v;
	int level;
	if (!c)
		return F_FREE;
	level = (int)top_bit(c) | 1;
	return level < 31 ? ~((1u << (level + 1)) - 1u) : 0;
}

static int format_block_as(sieffs_volume_t *vol, uint32_t bi, uint32_t count);
/* What vol->in_gc says of the reclaim running: where the records it moves go (place_moved()). */
#define GC_SPREAD   1u  /* the fullest block that fits each, the empty block last */
#define GC_TO_SPARE 2u  /* the empty block first */

static int reclaim(sieffs_volume_t *vol, uint32_t src, uint32_t mode);
static void level(sieffs_volume_t *vol);

/* Reads a block's header: its name, its erase counter and its state. */
static int header_read(const sieffs_volume_t *vol, uint32_t block, uint8_t name[8], uint32_t *count, uint32_t *state) {
	uint8_t b[16];
	int r = st_read(vol, block_off(vol, block) + header_off(vol), b, 16);
	if (r)
		return r;
	for (uint32_t i = 0; i < 8; i++)
		name[i] = b[i];
	*count = get16(b + 8);
	*state = get32(b + 12);
	return SIEFFS_OK;
}

/* Programs a state word of an entry or a header. */
static int state_program(sieffs_volume_t *vol, uint32_t off, uint32_t state) {
	uint8_t b[4];
	put32(b, state);
	return st_program(vol, off, b, 4);
}

/*
 * Reads the FIT of a formatted block and sums up what it holds, as the firmware's mount reads it
 * (W2, W4): an entry a cut of power left at FC or F0 is deleted, and of two valid records of one
 * id the one found first is kept and the other deleted. With fix, what the firmware's mount
 * writes for these is written; without, they are only counted in vol->repairs. Returns
 * SIEFFS_ERR_ROFS when something in the block lies outside it or is in no state the firmware
 * knows: the volume is then mounted read only.
 */
static int scan_block(sieffs_volume_t *vol, uint32_t bi, int fix) {
	sieffs_block_t *b = &vol->blocks[bi];
	uint32_t base = block_off(vol, bi), off = fit_top(vol);
	int damaged = 0, r = SIEFFS_OK;
	entry_t e;
	uint8_t raw[16];

	b->fit_next = off;
	b->first_fit = off;
	b->data_end = is_elka(vol) ? 0 : 16;
	b->end_pad = 0;
	b->nentries = 0;
	b->valid = 0;
	b->valid_bytes = 0;
	b->dead_bytes = 0;

	while (!r && off + unit(vol) > unit(vol)) {
		uint32_t cost, end, state;
		/* The FIT ends where the data area begins, or at its first erased entry. */
		if (off < b->data_end)
			break;
		if (st_read(vol, base + off, raw, 16))
			return SIEFFS_ERR_IO;
		e.flags = get32(raw);
		e.id = get32(raw + 4);
		e.size = get32(raw + 8);
		e.data = get32(raw + 12);
		state = state_round(e.flags);
		if (state == F_FREE)
			break;
		if (state != e.flags) {
			vol->repairs++;
			if (fix)
				r = state_program(vol, base + off, state);
		}
		e.flags = state;
		if (state == F_WRITING) {
			/* A write a cut of power stopped before its data: nothing is under the entry. The
			 * firmware fills it with zeros and deletes it, which makes it one slot. */
			vol->repairs++;
			if (!fix)
				break;
			{
				uint8_t zero[16] = {0xFC, 0xFF, 0xFF, 0xFF};
				if (!r)
					r = st_program(vol, base + off, zero, 16);
				if (!r)
					r = state_program(vol, base + off, 0xFFFFFF3Cu);
				if (!r)
					r = state_program(vol, base + off, F_DELETED);
			}
			e.flags = F_DELETED;
			e.id = e.size = e.data = 0;
		} else if (state == F_MID && e.id == 0xFFFFFFFFu && e.size == 0xFFFFFFFFu && e.data == 0xFFFFFFFFu) {
			/* F0 with nothing else of the entry written, which the firmware's order never leaves:
			 * mended as an entry at FC is, through 30 (F0 cannot become 3C). */
			vol->repairs++;
			if (!fix)
				break;
			{
				uint8_t zero[16] = {0xF0, 0xFF, 0xFF, 0xFF};
				if (!r)
					r = st_program(vol, base + off, zero, 16);
				if (!r)
					r = state_program(vol, base + off, 0xFFFFFF30u);
				if (!r)
					r = state_program(vol, base + off, F_DELETED);
			}
			e.flags = F_DELETED;
			e.id = e.size = e.data = 0;
		} else if (state == F_MID) {
			/* A write a cut of power stopped in its data: the firmware deletes the entry, its top
			 * bits first, and with it what it took of the block. */
			if (!size_ok(vol, e.size)) {
				damaged = 1;   /* no write leaves it: the firmware stops at it (0x86) */
				break;
			}
			vol->repairs++;
			if (fix && !r)
				r = state_program(vol, base + off, 0xFFFFFF30u);
			if (fix && !r)
				r = state_program(vol, base + off, F_DELETED);
			e.flags = F_DELETED;
		} else if (state != F_VALID && state != F_DELETED) {
			damaged = 1;
			break;
		}
		if (e.size == 0 && e.flags == F_DELETED) {
			/* An entry the firmware filled with zeros: one slot, nothing in the data area. */
			cost = st_cost(vol, 0);
			b->nentries++;
			b->first_fit = off;
			b->dead_bytes += cost;
			off -= st_fit_size(vol, 0);
			continue;
		}
		if ((e.flags == F_VALID && e.id > ID_MAX) || !entry_in_block(vol, &e, off)) {
			damaged = 1;
			break;
		}
		cost = st_cost(vol, e.size);
		/* The next record starts on a word: the S75's firmware packs records byte after byte, and
		 * one of its records may end at an odd offset, where the flash takes no program. */
		end = is_elka(vol) ? e.data + data_size(vol, e.size) : (e.data + e.size + 1) & ~1u;
		if (end <= off && end > b->data_end) {
			b->data_end = end;
			b->end_pad = (uint8_t)(is_elka(vol) ? 0 : end - e.data - e.size);
		}
		b->nentries++;
		b->first_fit = off;
		if (e.flags == F_VALID) {
			rec_loc_t loc = {bi, off, e.size, e.data, e.id}, first;
			if (index_get(vol, e.id, &first)) {
				/* Two records of one id, as a cut of power leaves between a record's C0 and its
				 * old entry's deletion: the one found first is kept, and this one deleted (W4). */
				vol->repairs++;
				if (fix && !r)
					r = state_program(vol, base + off, F_DELETED);
				b->dead_bytes += cost;
			} else {
				int ri = index_put(vol, e.id, &loc);
				if (ri)
					return ri;
				b->valid++;
				b->valid_bytes += cost;
				vol->total_bytes += cost;
			}
		} else {
			b->dead_bytes += cost;
		}
		off -= st_fit_size(vol, e.size);
	}
	if (r)
		return r;
	b->fit_next = b->nentries ? off + unit(vol) : fit_top(vol);
	return damaged ? SIEFFS_ERR_ROFS : SIEFFS_OK;
}

/*
 * Reads the volume as the firmware's mount does (W2, W4, B4): the headers first, then each
 * block's FIT in the order of the phone's block table, the block a cut reclaim left (header C0)
 * last. A block of the run that is not a formatted block of the volume, nor another volume's, is
 * marked to be formatted (SIEFFS_BF_FORMAT), as the firmware formats it; the block being
 * reclaimed is marked SIEFFS_BF_GC and kept in vol->resume. With fix, what the firmware writes
 * for a cut of power is written (scan_block).
 */
int st_scan(sieffs_volume_t *vol, int fix) {
	uint8_t name[8], want[8] = {0, 0, 0, 0, 0, 0, 0, 0};
	uint32_t count, state, n = vol->flash->nblocks, lo = 0xFFFFFFFFu, hi = 0;
	int damaged = 0;

	for (uint32_t i = 0; i < 8 && vol->cfg.name && vol->cfg.name[i]; i++)
		want[i] = (uint8_t)vol->cfg.name[i];
	for (uint32_t i = 0; i < vol->nslots; i++)
		vol->keys[i] = ID_NONE;
	vol->nrecords = 0;
	vol->nformatted = 0;
	vol->capacity = 0;
	vol->total_bytes = 0;
	vol->repairs = 0;
	vol->resume = 0xFFFF;

	for (uint32_t bi = 0; bi < n; bi++) {
		sieffs_block_t *b = &vol->blocks[bi];
		uint32_t st;
		int ours = 1;
		b->flags = 0;
		if (header_read(vol, bi, name, &count, &state))
			return SIEFFS_ERR_IO;
		for (uint32_t i = 0; i < 8; i++)
			if (name[i] != want[i])
				ours = 0;
		st = state_round(state);
		if (st != F_MID && st != F_VALID) {
			/* Erased, or a format or an erase a cut of power stopped: the firmware formats it.
			 * The name may be part way to the volume's, or part way erased from it: every bit
			 * the volume's name has is set. A block of another name is left alone: the
			 * firmware's table says which blocks are the volume's, the run given to the driver
			 * may be wrong. */
			int on_the_way = 1;
			for (uint32_t i = 0; i < 8; i++)
				if ((name[i] & want[i]) != want[i])
					on_the_way = 0;
			if (on_the_way)
				b->flags = SIEFFS_BF_FORMAT;
			continue;
		}
		if (!ours) {
			b->flags = SIEFFS_BF_OTHER;   /* another volume's block: left alone (st_format_all()) */
			continue;
		}
		if (st != state) {
			vol->repairs++;
			if (fix && state_program(vol, block_off(vol, bi) + header_off(vol) + 12, st))
				return SIEFFS_ERR_IO;
		}
		b->flags |= SIEFFS_BF_FORMATTED;
		b->erase_count = count;
		vol->nformatted++;
		vol->capacity += vol->flash->block_size - (is_elka(vol) ? 2 * ELKA_UNIT : 32u);
		if (st == F_VALID) {
			/* A reclaim a cut of power stopped (B4): it is finished after the mount. */
			if (vol->resume != 0xFFFF)
				damaged = 1;
			vol->resume = (uint16_t)bi;
			b->flags |= SIEFFS_BF_GC;
		} else {
			lo = count < lo ? count : lo;
			hi = count > hi ? count : hi;
		}
	}
	/* The erase counter the firmware gives a block it formats at its mount. */
	vol->fresh_count = (uint16_t)(((lo == 0xFFFFFFFFu ? 0 : lo) + hi) >> 1);

	for (uint32_t k = 0; k <= n; k++) {
		uint32_t bi = k < n ? (vol->cfg.scan_first + k) % n : vol->resume;
		int r;
		if (k == n && vol->resume == 0xFFFF)
			break;
		if (!(vol->blocks[bi].flags & SIEFFS_BF_FORMATTED) || (k < n && bi == vol->resume))
			continue;
		r = scan_block(vol, bi, fix);
		if (r == SIEFFS_ERR_OVERFLOW || r == SIEFFS_ERR_IO)
			return r;
		if (r)
			damaged = 1;
	}
	/* A block's worth stays in hand, so that a reclaim always finds where to put what it moves. */
	vol->capacity_usable = vol->capacity > vol->flash->block_size ? vol->capacity - vol->flash->block_size : 0;
	return damaged ? SIEFFS_ERR_ROFS : SIEFFS_OK;
}

/*
 * What the firmware's mount does to the blocks after its scan, on a volume that mounted whole and
 * writable: the blocks marked to be formatted are, with the erase counter it gives them, and a
 * reclaim a cut of power stopped is finished (B4).
 */
int st_repair_blocks(sieffs_volume_t *vol) {
	/* A block the flash does not format stays out of the volume (format_block_as()). */
	for (uint32_t bi = 0; bi < vol->flash->nblocks; bi++) {
		if (!(vol->blocks[bi].flags & SIEFFS_BF_FORMAT))
			continue;
		if (format_block_as(vol, bi, vol->fresh_count)) {
			if (vol->readonly)
				return SIEFFS_ERR_IO;
			continue;
		}
		vol->nformatted++;
		vol->capacity += vol->flash->block_size - (is_elka(vol) ? 2 * ELKA_UNIT : 32u);
	}
	vol->capacity_usable = vol->capacity > vol->flash->block_size ? vol->capacity - vol->flash->block_size : 0;
	if (vol->resume != 0xFFFF) {
		uint32_t src = vol->resume;
		vol->resume = 0xFFFF;
		return reclaim(vol, src, GC_SPREAD);
	}
	return SIEFFS_OK;
}

/* ---------------------------------------------------------------- read */

int st_read_record(const sieffs_volume_t *vol, const rec_loc_t *loc, uint32_t off, void *buf, uint32_t len) {
	uint32_t base = block_off(vol, loc->block), head = head_size(vol, loc->size);
	uint8_t *out = buf;
	int r;

	if (off > loc->size)
		return SIEFFS_ERR_INVAL;
	if (len > loc->size - off)
		len = loc->size - off;
	if (!is_elka(vol) || head == loc->size) {
		/* All of it is one run in the data area. */
		return len ? st_read(vol, base + loc->data + off, out, len) : SIEFFS_OK;
	}
	if (off < head) {
		uint32_t n = len < head - off ? len : head - off;
		r = st_read(vol, base + loc->data + off, out, n);
		if (r)
			return r;
		out += n;
		off += n;
		len -= n;
	}
	/* The inline runs, as many as one read of the span they lie in takes: the erased halves of
	 * the slots between them are read and passed over. */
	while (len) {
		uint8_t span[256];
		uint32_t from = 0, to = 0;
		for (uint32_t o = off - head, left = len; left;) {
			run_t run;
			uint32_t at, n;
			run_of(vol, loc->fit, loc->size, o, &run);
			at = run.addr + (o - run.off);
			n = run.len - (o - run.off) < left ? run.len - (o - run.off) : left;
			if (!to)
				from = at;
			else if (at + n - from > sizeof(span))
				break;
			to = at + n;
			o += n;
			left -= n;
		}
		r = st_read(vol, base + from, span, to - from);
		if (r)
			return r;
		while (len) {
			run_t run;
			uint32_t o = off - head, at, n;
			run_of(vol, loc->fit, loc->size, o, &run);
			at = run.addr + (o - run.off);
			if (at >= to)
				break;
			n = run.len - (o - run.off) < len ? run.len - (o - run.off) : len;
			memcpy(out, span + (at - from), n);
			out += n;
			off += n;
			len -= n;
		}
	}
	return SIEFFS_OK;
}

/* ---------------------------------------------------------------- blocks */

/* Writes a block's header as the firmware does after an erase (F1): the state FC, the name, the
 * erase counter and the state, then F0. count is the erase counter to write. */
static int header_write(sieffs_volume_t *vol, uint32_t bi, uint32_t count) {
	uint32_t hdr = block_off(vol, bi) + header_off(vol);
	uint8_t h[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFC, 0xFF, 0xFF, 0xFF};
	uint32_t n = 0;
	int r;
	while (n < 8 && vol->cfg.name[n])
		n++;
	for (uint32_t i = 0; i < 8; i++)
		h[i] = i < n ? (uint8_t)vol->cfg.name[i] : 0;
	h[8] = (uint8_t)count;
	h[9] = (uint8_t)(count >> 8);
	r = st_program(vol, hdr + 12, h + 12, 4);
	if (!r)
		r = st_program(vol, hdr, h, 16);
	if (!r)
		r = st_program(vol, hdr + 12, (const uint8_t[]){0xF0, 0xFF, 0xFF, 0xFF}, 4);
	return r;
}

/*
 * Erases a block and formats its header, counting its erasures when it was formatted. The block
 * is empty afterwards.
 */
int st_format_block(sieffs_volume_t *vol, uint32_t bi, int count_up) {
	uint8_t name[8];
	uint32_t count = 0, state;
	if (vol->blocks[bi].flags & SIEFFS_BF_FORMATTED && header_read(vol, bi, name, &count, &state) == SIEFFS_OK && count_up)
		count = (count + 1) & 0xFFFF;
	return format_block_as(vol, bi, count);
}

/* Erases a block and formats its header with the erase counter given. */
static int format_block_as(sieffs_volume_t *vol, uint32_t bi, uint32_t count) {
	sieffs_block_t *b = &vol->blocks[bi];
	uint32_t lost = b->valid_bytes;
	int r;

	vol->changes++;

	/* An erase or a header the flash refused, or stopped half way, is tried again: the block's
	 * header would name no volume, and the next mount would leave the block alone. */
	r = SIEFFS_ERR_IO;
	for (int tries = 0; r && tries < 2; tries++) {
		r = block_erase(vol, bi);
		if (!r)
			r = header_write(vol, bi, count);
	}
	if (r) {
		/* The block leaves the volume. Its header's state goes to 0, so that the next mount takes
		 * none of what the erase may have left for records, and tries to format it again. */
		uint32_t off = block_off(vol, bi) + header_off(vol) + 12, state;
		if (state_program(vol, off, 0) &&
		    (rd32(vol, off, &state) || state_round(state) == F_VALID || state_round(state) == F_MID)) {
			/* The next scan could still select this block's old records. */
			vol->readonly = 1;
			return SIEFFS_ERR_IO;
		}
		if (b->flags & SIEFFS_BF_FORMATTED) {
			vol->nformatted--;
			vol->capacity -= vol->flash->block_size - (is_elka(vol) ? 2 * ELKA_UNIT : 32u);
			vol->capacity_usable = vol->capacity > vol->flash->block_size ? vol->capacity - vol->flash->block_size : 0;
		}
	}
	/* What the block held is gone, whatever the erase did: the index and the sums follow. A
	 * block a reclaim emptied holds nothing the index has; else one walk of the index finds its
	 * records, a removal moving the next ones back into the slot looked at. */
	if (lost) {
		WORK(vol->nslots);
		for (uint32_t k = 0; k < vol->nslots;) {
			rec_loc_t loc;
			if (vol->keys[k] != ID_NONE) {
				decode(vol, vol->vals[k], &loc);
				if (loc.block == bi) {
					index_remove(vol, index_id(vol->keys[k]));
					continue;
				}
			}
			k++;
		}
	}
	vol->total_bytes -= lost;
	b->fit_next = fit_top(vol);
	b->first_fit = fit_top(vol) + unit(vol);
	b->data_end = is_elka(vol) ? 0 : 16;
	b->end_pad = 0;
	b->nentries = 0;
	b->valid = 0;
	b->valid_bytes = 0;
	b->dead_bytes = 0;
	b->erase_count = count;
	b->flags = r ? 0 : SIEFFS_BF_FORMATTED;
	return r;
}

/* ---------------------------------------------------------------- place and reclaim */

/* Whether a record of the size fits in what a block has between its data and its FIT. */
static int fits(const sieffs_volume_t *vol, const sieffs_block_t *b, uint32_t size) {
	/* The record's entry and data slots must stay above the data area, with one entry's
	 * place left free: the firmware never fills a block to its last slot (every block of the
	 * stock dumps keeps one slot, 0x20 bytes on the EL71 and 0x10 on the S75), and a block
	 * without it stalls it. */
	/* The entry alone can be more than what is left of the block's index: then the difference
	 * below would wrap, and say the block fits. */
	if (b->fit_next < st_fit_size(vol, size) + unit(vol))
		return 0;
	return b->fit_next - st_fit_size(vol, size) - unit(vol) >= b->data_end + data_size(vol, size);
}

/* The block a reclaim takes (B2): the one with the most to gain, the least erased first of equals;
 * one with nothing live needs nothing moved, so it is taken before any other of equal gain. The
 * number of blocks when no block has anything dead. */
static uint32_t gc_pick(const sieffs_volume_t *vol) {
	uint32_t n = vol->flash->nblocks, src = n;
	WORK(n);
	for (uint32_t bi = 0; bi < n; bi++) {
		const sieffs_block_t *b = &vol->blocks[bi];
		if (!(b->flags & SIEFFS_BF_FORMATTED))
			continue;
		if (src == n || b->dead_bytes > vol->blocks[src].dead_bytes ||
		    (b->dead_bytes == vol->blocks[src].dead_bytes &&
		     (b->valid < vol->blocks[src].valid ||
		      (b->valid == vol->blocks[src].valid && b->erase_count < vol->blocks[src].erase_count))))
			src = bi;
	}
	return src == n || !vol->blocks[src].dead_bytes ? n : src;
}

/*
 * Reclaims a block (gc_pick()). Its live records go to the fullest blocks that take them, as the
 * firmware's own moves find their block (B1), and to the block kept empty for them only when no
 * other does: the room the reclaim makes collects in whole blocks, not in the gaps of many. The
 * block is erased, and is empty from then on. So a volume always has where to move what it
 * erases: with every other block full to its last slot, as a used disk of the stock firmware's
 * is, a record still finds room.
 */
int st_gc(sieffs_volume_t *vol) {
	uint32_t src;
	int r;

	if (vol->in_gc)
		return SIEFFS_ERR_NOSPC;
	/* A reclaim that failed is finished first: its block's header says it is being reclaimed,
	 * and a second such block stops the firmware (W5). */
	if (vol->resume != 0xFFFF) {
		src = vol->resume;
		vol->resume = 0xFFFF;
		return reclaim(vol, src, GC_SPREAD);
	}
	src = gc_pick(vol);
	if (src == vol->flash->nblocks)
		return SIEFFS_ERR_NOSPC;
	r = reclaim(vol, src, GC_SPREAD);
	if (!r)
		level(vol);
	return r;
}

/*
 * Static wear levelling: when the least erased block holding records lags the most erased block
 * by more than the spread, its records move to the empty block, worn by the reclaims, and it takes
 * the writes from then on. Run after a reclaim, so a volume left alone is not erased. Counters
 * further apart than half their range have wrapped, and are left so.
 */
static void level(sieffs_volume_t *vol) {
	uint32_t n = vol->flash->nblocks, spread = vol->cfg.wear_spread ? vol->cfg.wear_spread : SIEFFS_WEAR_SPREAD;
	uint32_t cold = n, hi = 0, empty = 0;
	if (spread == 0xFFFF)
		return;
	WORK(n);
	for (uint32_t bi = 0; bi < n; bi++) {
		const sieffs_block_t *b = &vol->blocks[bi];
		if (!(b->flags & SIEFFS_BF_FORMATTED) || (b->flags & SIEFFS_BF_GC))
			continue;
		hi = b->erase_count > hi ? b->erase_count : hi;
		if (!b->nentries)
			empty++;
		else if (cold == n || b->erase_count < vol->blocks[cold].erase_count)
			cold = bi;
	}
	if (cold == n || !empty || hi - vol->blocks[cold].erase_count <= spread || hi - vol->blocks[cold].erase_count > 0x8000)
		return;
	/* A failure leaves the block to the next reclaim, as any reclaim's does. */
	(void)reclaim(vol, cold, GC_TO_SPARE);
}

/* Moves a block's valid records to the others and erases it (B3); mode says where they go. */
static int reclaim(sieffs_volume_t *vol, uint32_t src, uint32_t mode) {
	uint32_t n = vol->flash->nblocks, hdr = block_off(vol, src) + header_off(vol) + 12;
	sieffs_block_t *b = &vol->blocks[src];
	int r = SIEFFS_OK;

	vol->in_gc = (uint8_t)mode;
	b->flags |= SIEFFS_BF_GC;
	vol->spare = 0xFFFF;
	WORK(n);
	for (uint32_t bi = 0; bi < n; bi++)
		if (bi != src && (vol->blocks[bi].flags & SIEFFS_BF_FORMATTED) && !vol->blocks[bi].nentries &&
		    (vol->spare == 0xFFFF || vol->blocks[bi].erase_count > vol->blocks[vol->spare].erase_count))
			vol->spare = (uint16_t)bi;

	/* The block's header says it is being reclaimed: F0 becomes C0 (B3), unless a reclaim a cut
	 * of power stopped wrote it already. */
	{
		uint32_t state;
		r = rd32(vol, hdr, &state);
		if (!r && state != F_VALID)
			r = state_program(vol, hdr, F_VALID);
	}

	/* Its valid records go to the other blocks, the oldest first; writing each one marks its
	 * old entry deleted (W1, step 6). Moving a record changes no size in this block's FIT, so
	 * one walk down from the top finds every entry. */
	{
		uint32_t base = block_off(vol, src), off = fit_top(vol);
		while (!r && off >= b->data_end) {
			uint8_t e[16];
			uint32_t state, id, size, step;
			r = st_read(vol, base + off, e, 16);
			if (r)
				break;
			state = state_round(get32(e));
			id = get32(e + 4);
			size = get32(e + 8);
			if (state == F_FREE)
				break;
			if (state == F_WRITING || (!size && state == F_DELETED)) {
				/* An entry whose write stopped before its data, as a refused program leaves it:
				 * one slot, as the mount takes it (W2). */
				step = st_fit_size(vol, 0);   /* an entry the mount filled with zeros (W2) */
			} else if (!size_ok(vol, size)) {
				/* An entry with its state alone is the end; anything else is not read. */
				if ((state & F_MID) != F_MID)
					r = SIEFFS_ERR_TOOBIG;
				break;
			} else {
				step = st_fit_size(vol, size);
				if (state == F_VALID) {
					rec_loc_t loc = {src, off, size, get32(e + 12), id};
					if (size > REC_MAX) {
						r = SIEFFS_ERR_TOOBIG;
						break;
					}
					r = st_read_record(vol, &loc, 0, vol->scratch, size);
					if (!r)
						r = st_write_record(vol, id, vol->scratch, size);
				}
			}
			if (step > off)
				break;
			off -= step;
		}
	}
	vol->spare = 0xFFFF;
	vol->in_gc = 0;
	if (!r)
		r = st_format_block(vol, src, 1);
	if (r && (b->flags & SIEFFS_BF_FORMATTED)) {
		/* Not finished: the block stays out of use, and the next reclaim takes it up again. */
		vol->resume = (uint16_t)src;
		return r;
	}
	b->flags &= (uint8_t)~SIEFFS_BF_GC;
	return r;
}

/*
 * A block's free room and live records as the firmware counts them (W6), with a record of size
 * added when bi is the block: free, from the next FIT slot down to the end of the last record's
 * data; live, what its valid records take. A block of the volume not formatted yet is empty to
 * the firmware, which formats it.
 */
static int fw_counts(const sieffs_volume_t *vol, uint32_t x, uint32_t bi, uint32_t size, uint32_t *free,
                     uint32_t *live) {
	const sieffs_block_t *b = &vol->blocks[x];
	uint32_t next, end;
	WORK(1);
	if (!(b->flags & SIEFFS_BF_FORMATTED)) {
		/* Another volume's block in the run is not the firmware's to count. */
		if (!(b->flags & SIEFFS_BF_FORMAT))
			return 0;
		*free = fit_top(vol) - (is_elka(vol) ? 0 : 16);
		*live = 0;
		return 1;
	}
	next = b->nentries ? b->fit_next - unit(vol) : fit_top(vol);
	end = b->data_end - b->end_pad;
	*live = b->valid_bytes;
	if (x == bi) {
		uint32_t rec_end = b->data_end + (is_elka(vol) ? data_size(vol, size) : size);
		next -= st_fit_size(vol, size);
		end = rec_end > end ? rec_end : end;
		*live += st_cost(vol, size);
	}
	*free = next > end ? next - end : 0;
	return 1;
}

/*
 * Whether, with a record of size written to block bi, the firmware still boots: its mount ends
 * by asking that the block with the most free room take the live records of the block it would
 * reclaim next, and stops with 0x97 if not (W6). The driver keeps more: that block can take the
 * live records of any other, so that no deletion, by the driver or by a mount's repairs, nor the
 * firmware's choice of the block to reclaim, can make it fail.
 */
static int fw_room_kept(const sieffs_volume_t *vol, uint32_t bi, uint32_t size) {
	uint32_t n = vol->flash->nblocks, best = n, best_free = 0, free, live, ties = 0;
	for (uint32_t x = 0; x < n; x++) {
		if (!fw_counts(vol, x, bi, size, &free, &live))
			continue;
		if (best == n || free > best_free) {
			best = x;
			best_free = free;
			ties = 0;
		} else if (free == best_free) {
			ties++;
		}
	}
	/* Of blocks with equal room the firmware takes the first in its own order. */
	for (uint32_t x = 0; x < n; x++) {
		if ((x == best && !ties) || !fw_counts(vol, x, bi, size, &free, &live))
			continue;
		if (live > best_free)
			return 0;
	}
	return 1;
}

/* The room an empty block has for records, as fits() counts it. */
static uint32_t empty_room(const sieffs_volume_t *vol) {
	return fit_top(vol) - (is_elka(vol) ? 0 : 16);
}

/* What a record of the size needs of a block's room, as fits() counts it. */
static uint32_t room_needed(const sieffs_volume_t *vol, uint32_t size) {
	return st_fit_size(vol, size) + unit(vol) + data_size(vol, size);
}

/*
 * The block a record a reclaim moves goes to (B3): with GC_TO_SPARE the empty block kept for it,
 * as wear levelling wants; else the fullest block that fits it, the least erased of equals, as the
 * firmware's moves find theirs (B1), and the empty block only when no other fits.
 */
static int place_moved(const sieffs_volume_t *vol, uint32_t size, uint32_t *block) {
	uint32_t n = vol->flash->nblocks, best = n, best_free = 0;
	int spare_fits = vol->spare != 0xFFFF && fits(vol, &vol->blocks[vol->spare], size);
	if (vol->in_gc == GC_TO_SPARE && spare_fits) {
		*block = vol->spare;
		return SIEFFS_OK;
	}
	WORK(n);
	for (uint32_t bi = 0; bi < n; bi++) {
		const sieffs_block_t *b = &vol->blocks[bi];
		uint32_t free;
		if (!(b->flags & SIEFFS_BF_FORMATTED) || (b->flags & SIEFFS_BF_GC) || bi == vol->spare || !fits(vol, b, size))
			continue;
		free = b->fit_next - b->data_end;
		if (best == n || free < best_free || (free == best_free && b->erase_count < vol->blocks[best].erase_count)) {
			best = bi;
			best_free = free;
		}
	}
	if (best == n && !spare_fits)
		return SIEFFS_ERR_NOSPC;
	*block = best != n ? best : vol->spare;
	return SIEFFS_OK;
}

/*
 * Whether the reclaim st_gc() runs next can make room for a record of the size: else it is not
 * run, as it would cost an erase and give nothing. The block it reclaims is empty after; its live
 * records go to the gaps of the other blocks, and what does not fit them to the empty block, which
 * keeps the rest of its room. The record needs that rest, or the whole of an empty block when
 * nothing went to it. The gaps are counted as if the records filled them to their last byte.
 */
static int reclaim_helps(const sieffs_volume_t *vol, uint32_t size) {
	uint32_t n = vol->flash->nblocks, src, spare = n, absorbed = 0, spill, live, room = empty_room(vol);
	uint32_t need = room_needed(vol, size);
	if (vol->resume != 0xFFFF)
		return 1;
	src = gc_pick(vol);
	if (src == n)
		return 0;
	WORK(n);
	/* The empty block the reclaim would move to: the most erased one, as reclaim() takes it. */
	for (uint32_t bi = 0; bi < n; bi++) {
		const sieffs_block_t *b = &vol->blocks[bi];
		if (bi != src && (b->flags & SIEFFS_BF_FORMATTED) && !b->nentries &&
		    (spare == n || b->erase_count > vol->blocks[spare].erase_count))
			spare = bi;
	}
	for (uint32_t bi = 0; bi < n; bi++) {
		const sieffs_block_t *b = &vol->blocks[bi];
		uint32_t gap = b->fit_next - b->data_end;
		if (bi == src || bi == spare || !(b->flags & SIEFFS_BF_FORMATTED) || (b->flags & SIEFFS_BF_GC))
			continue;
		absorbed += gap > unit(vol) ? gap - unit(vol) : 0;
	}
	live = vol->blocks[src].valid_bytes;
	spill = live > absorbed ? live - absorbed : 0;
	if (spare == n)
		return !spill && room >= need;
	return room >= need && room - need >= spill;
}

/*
 * The block a record of the size goes to: the fullest one that fits it, so that the emptier
 * ones stay empty, the least erased of equals (B1). The one empty block of a volume is not taken
 * while another block has dead records to reclaim: it is where a reclaim puts what does not fit
 * elsewhere (B2). When no block fits, blocks are reclaimed until one does, as long as a reclaim
 * can make the room.
 */
static int place(sieffs_volume_t *vol, uint32_t size, uint32_t *block) {
	uint32_t n = vol->flash->nblocks;
	if (vol->in_gc)
		return place_moved(vol, size, block);
	/* Two reclaims may be needed before a block other than the empty one has room: the first
	 * makes a block empty, the second moves the next block's live records into it and erases
	 * that block, which is the empty one from then on. */
	for (int pass = 0; pass < 3; pass++) {
		uint32_t best = n, best_free = 0, empty = 0, dead = 0;
		sieffs_block_t *spare = NULL;
		int r;
		WORK(n);
		for (uint32_t bi = 0; bi < n; bi++) {
			sieffs_block_t *b = &vol->blocks[bi];
			if (!(b->flags & SIEFFS_BF_FORMATTED))
				continue;
			if (b->nentries)
				dead |= b->dead_bytes ? 1u : 0u;
			else {
				empty++;
				spare = b;
			}
		}
		/* The one empty block of the volume is kept while another block has dead records to
		 * reclaim: it is where a reclaim puts what it moves. */
		dead &= empty == 1u;
		/* The fullest block is chosen first and then checked, as the firmware checks the block it
		 * chose (W6): when it keeps the room, it is the one the check of every block would choose
		 * too, the first of the least free room among those that keep it; only when it does not
		 * are the others checked. */
		for (int checked = 0; checked < 2; checked++) {
			best = n;
			WORK(n);
			for (uint32_t bi = 0; bi < n; bi++) {
				sieffs_block_t *b = &vol->blocks[bi];
				uint32_t free;
				if (!(b->flags & SIEFFS_BF_FORMATTED) || (b->flags & SIEFFS_BF_GC) || !fits(vol, b, size))
					continue;
				if (dead && b == spare)
					continue;
				if (checked && !fw_room_kept(vol, bi, size))
					continue;
				free = b->fit_next - b->data_end;
				if (best == n || free < best_free ||
				    (free == best_free && b->erase_count < vol->blocks[best].erase_count)) {
					best = bi;
					best_free = free;
				}
			}
			if (best != n && (checked || fw_room_kept(vol, best, size))) {
				*block = best;
				return SIEFFS_OK;
			}
			if (best == n)
				break;
		}
		if (!reclaim_helps(vol, size))
			return SIEFFS_ERR_NOSPC;
		r = st_gc(vol);
		if (r)
			return r;
	}
	return SIEFFS_ERR_NOSPC;
}

/* ---------------------------------------------------------------- write */

int st_writable(const sieffs_volume_t *vol) {
	if (!vol || !vol->flash)
		return SIEFFS_ERR_INVAL;   /* not mounted */
	return vol->readonly || !vol->nformatted ? SIEFFS_ERR_ROFS : SIEFFS_OK;
}

/* Programs the data of a record of a block: its whole 1 KiB units, then its inline bytes from
 * its first to the end of the slot under its entry, FF where nothing is written (W1, step 3). */
static int program_data(sieffs_volume_t *vol, uint32_t bi, uint32_t fit, uint32_t data_off, uint32_t size, const uint8_t *data) {
	uint32_t base = block_off(vol, bi), head = head_size(vol, size), n = size - head;
	uint8_t *image = vol->scratch + SCRATCH_IMAGE;
	int r = SIEFFS_OK;

	/* On the EL71 the chip programs 1 KiB regions, each at once (F5); on the S75 the whole head
	 * is one program. */
	uint32_t step = is_elka(vol) ? ELKA_REGION : head;

	for (uint32_t o = 0; !r && o < head; o += step) {
		const uint8_t *src = data + o;
		uint32_t len = head - o;
		if (len > step)
			len = step;
		if (len & 1) {
			/* An odd tail is programmed with one erased byte more: the flash takes words. */
			for (uint32_t i = 0; i < len; i++)
				image[i] = src[i];
			image[len] = 0xFF;
			src = image;
			len++;
		}
		r = st_program(vol, base + data_off + o, src, len);
	}
	if (r || !n)
		return r;
	/* One program from the record's first inline byte to the end of the slot under the entry,
	 * FF where nothing is written: as the firmware's. */
	{
		run_t run;
		uint32_t start, span;
		first_run(vol, fit, size, &run);
		/* The image starts at the lowest run's first byte, one earlier when that is odd, so
		 * that every program has an even address and length, as the flash takes them. */
		start = run.addr & ~1u;
		span = fit - start;
		for (uint32_t i = 0; i < span; i++)
			image[i] = 0xFF;
		for (uint32_t o = 0; o < n; o += ELKA_DATA) {
			run_of(vol, fit, size, o, &run);
			for (uint32_t i = 0; i < run.len; i++)
				image[run.addr + i - start] = data[head + run.off + i];
		}
		r = st_program(vol, base + start, image, span);
	}
	return r;
}

/*
 * Writes a record as the firmware does (W1): the entry's state, the entry, F0, the data, C0,
 * and the old record's entry deleted. A record that exists is replaced: the new one is complete
 * before the old one goes, so a cut of power leaves the old or the new.
 */
/* Deletes an entry a refused program left at FC or F0, with the firmware's mount's writes (W2). */
static int retire_slot(sieffs_volume_t *vol, uint32_t off, uint32_t state) {
	static const uint8_t zeros[12] = {0};
	int r = SIEFFS_OK;
	if (state == F_WRITING) {
		r = st_program(vol, off + 4, zeros, 12);
		if (!r)
			r = st_program(vol, off, (const uint8_t[]){0x3C, 0xFF, 0xFF, 0xFF}, 4);
	} else {
		r = st_program(vol, off, (const uint8_t[]){0x30, 0xFF, 0xFF, 0xFF}, 4);
	}
	if (!r)
		r = st_program(vol, off, (const uint8_t[]){0x00, 0xFF, 0xFF, 0xFF}, 4);
	return r;
}

int st_write_record(sieffs_volume_t *vol, uint32_t id, const void *data, uint32_t len) {
	rec_loc_t loc, old;
	int have_old, r;
	uint32_t bi, base, fit, storage = st_cost(vol, len);
	uint8_t ent[16];
	sieffs_block_t *b;

	if (id > ID_MAX || !size_ok(vol, len))
		return SIEFFS_ERR_INVAL;
	r = st_writable(vol);
	if (r)
		return r;
	vol->changes++;
	/* The bytes are often composed in the scratch, which a reclaim uses to move records with:
	 * they wait in their own part of it until the record is written. A reclaim's own records
	 * are not staged: placing them runs no reclaim, and they would wait where the record that
	 * ran the reclaim waits. */
	if (!vol->in_gc && (const uint8_t *)data >= vol->scratch && (const uint8_t *)data < vol->scratch + SCRATCH_IN) {
		memcpy(vol->scratch + SCRATCH_IN, data, len);
		data = vol->scratch + SCRATCH_IN;
	}
	have_old = index_get(vol, id, &old);
	/* A new id needs a slot of the index: refused before anything is written, or the volume
	 * would hold more records than the next mount can index. */
	if (!have_old && vol->nrecords >= vol->nslots / 4 * 3)
		return SIEFFS_ERR_NOSPC;
	/* A block's worth of room stays in hand for the reclaims (B2); a record replaced by a larger
	 * one takes the difference. */
	if (!vol->in_gc) {
		uint32_t before = 0;
		if (have_old) {
			if (st_locate(vol, id, &old))
				return SIEFFS_ERR_IO;
			before = st_cost(vol, old.size);
		}
		uint32_t limit = id & 1 ? st_data_limit(vol) : vol->capacity_usable;
		if (storage > before && vol->total_bytes + (storage - before) > limit)
			return SIEFFS_ERR_NOSPC;
	}
	/* The first entry of a block is the top one; the next goes right under what is there, and
	 * the record's data slots under it. The slot under those is where the firmware's scan of the
	 * block will end (W2): one a fault left written would stop the firmware, and the driver's
	 * mount, once the record is above it. Such a block takes nothing more until it is reclaimed. */
	for (uint32_t tries = 0;; tries++) {
		uint32_t below, word;
		r = tries > vol->flash->nblocks ? SIEFFS_ERR_NOSPC : place(vol, len, &bi);
		if (r)
			return r;
		b = &vol->blocks[bi];
		base = block_off(vol, bi);
		fit = b->nentries ? b->fit_next - unit(vol) : fit_top(vol);
		below = fit - st_fit_size(vol, len);
		if (below < b->data_end + data_size(vol, len))
			break;
		/* A read the flash refuses here refuses the write: it is written nowhere else. */
		if (rd32(vol, base + below, &word))
			return SIEFFS_ERR_IO;
		if (word == F_FREE)
			break;
		b->fit_next = b->data_end;
	}
	/* The reclaim the placing may have run moved the old record. */
	have_old = index_get(vol, id, &old);
	if (have_old && st_locate(vol, id, &old))
		return SIEFFS_ERR_IO;
	put32(ent, F_WRITING);
	put32(ent + 4, id);
	put32(ent + 8, len);
	put32(ent + 12, b->data_end);

	/* 1 and 2: the state, then the entry. */
	r = st_program(vol, base + fit, ent, 4);
	if (!r)
		r = st_program(vol, base + fit, ent, 16);
	/* 3: F0, before the data, as the firmware writes it. */
	if (!r)
		r = st_program(vol, base + fit, (const uint8_t[]){0xF0, 0xFF, 0xFF, 0xFF}, 4);
	/* 4: the data. */
	if (!r)
		r = program_data(vol, bi, fit, b->data_end, len, data);
	/* 5: C0: from here the record is the one that counts. */
	if (!r)
		r = st_program(vol, base + fit, (const uint8_t[]){0xC0, 0xFF, 0xFF, 0xFF}, 4);
	if (r) {
		/* A program the flash refused: the slot is taken as the next mount will read it (W2),
		 * so that nothing is written over it. */
		uint8_t raw[16];
		uint32_t state, erased = 1;
		if (st_read(vol, base + fit, raw, 16)) {
			vol->readonly = 1;
			return r;
		}
		for (uint32_t i = 0; i < 16; i++)
			erased &= raw[i] == 0xFF;
		if (erased)
			return r;   /* nothing was written: the slot is free */
		state = state_round(get32(raw));
		if (state == F_WRITING || state == F_MID) {
			uint32_t size = state == F_MID ? len : 0;
			/* An entry left at FC or F0 with another written under it stops the firmware (0xb1):
			 * it is deleted as the firmware's mount deletes it (W2), or nothing more is written. */
			if (retire_slot(vol, base + fit, state))
				vol->readonly = 1;
			if (!b->nentries)
				b->first_fit = fit;
			b->fit_next = fit - st_fit_size(vol, size) + unit(vol);
			if (size) {
				b->end_pad = (uint8_t)(data_size(vol, len) - (is_elka(vol) ? data_size(vol, len) : len));
				b->data_end += data_size(vol, len);
			}
			b->nentries++;
			b->dead_bytes += st_cost(vol, size);
			return r;
		}
		if (state != F_VALID) {
			vol->readonly = 1;   /* a slot in no state a write leaves: nothing more until a mount */
			return r;
		}
		/* C0 is there, or a program of it that stopped half way, which reads as C0 (W2): the
		 * record is complete, and its state is written whole. */
		r = SIEFFS_OK;
		if (get32(raw) != F_VALID && state_program(vol, base + fit, F_VALID))
			vol->readonly = 1;
	}
	if (!b->nentries)
		b->first_fit = fit;
	/* What the block holds ends at this record's lowest slot. */
	b->fit_next = fit - st_fit_size(vol, len) + unit(vol);
	b->end_pad = (uint8_t)(data_size(vol, len) - (is_elka(vol) ? data_size(vol, len) : len));
	b->data_end += data_size(vol, len);
	b->nentries++;
	b->valid++;
	b->valid_bytes += storage;
	vol->total_bytes += storage;
	loc.block = bi;
	loc.fit = fit;
	/* 6: the old record's entry. */
	if (have_old) {
		sieffs_block_t *ob = &vol->blocks[old.block];
		uint32_t cost = st_cost(vol, old.size);
		uint32_t old_off = block_off(vol, old.block) + old.fit;
		r = st_program(vol, old_off, (const uint8_t[]){0x00, 0xFF, 0xFF, 0xFF}, 4);
		/* A program stopped half way reads as the state it was going to (W2). */
		if (r && reads_deleted(vol, old_off))
			r = SIEFFS_OK;
		if (r) {
			/* The old record stays, and the new one goes: it is deleted in turn, so that one
			 * valid record of the id is left. */
			int r2 = st_program(vol, base + fit, (const uint8_t[]){0x00, 0xFF, 0xFF, 0xFF}, 4);
			if (r2 && !reads_deleted(vol, base + fit)) {
				/* Two valid records of the id: the next mount keeps one (W4), and until then
				 * nothing is written, as a reclaim would move the old one back over the new. */
				vol->readonly = 1;
				(void)index_put(vol, id, &loc);
				return r;
			}
			b->valid--;
			b->valid_bytes -= storage;
			b->dead_bytes += storage;
			vol->total_bytes -= storage;
			return r;
		}
		ob->valid--;
		ob->valid_bytes -= cost;
		ob->dead_bytes += cost;
		vol->total_bytes -= cost;
	}
	return index_put(vol, id, &loc);
}

/* Marks a record deleted: its entry's state FFFFFF00. */
int st_delete_record(sieffs_volume_t *vol, const rec_loc_t *loc) {
	sieffs_block_t *b = &vol->blocks[loc->block];
	uint32_t cost = st_cost(vol, loc->size);
	int r = st_writable(vol);
	if (r)
		return r;
	vol->changes++;
	r = st_program(vol, block_off(vol, loc->block) + loc->fit, (const uint8_t[]){0x00, 0xFF, 0xFF, 0xFF}, 4);
	/* A program stopped half way reads as the state it was going to (W2). */
	if (r && !reads_deleted(vol, block_off(vol, loc->block) + loc->fit))
		return r;
	index_remove(vol, loc->id);
	b->valid--;
	b->valid_bytes -= cost;
	b->dead_bytes += cost;
	vol->total_bytes -= cost;
	return SIEFFS_OK;
}

/* Programs bytes in place, widened to whole words with the bytes around them as they are: a
 * record the S75's firmware wrote may start at an odd offset, and the flash takes words. */
static int program_words(sieffs_volume_t *vol, uint32_t off, const uint8_t *bytes, uint32_t len) {
	uint8_t w[34];
	while (len) {
		uint32_t start = off & ~1u, n = len < 32 ? len : 32, span = (off + n + 1 - start) & ~1u;
		int r = SIEFFS_ERR_IO;
		/* Bits a program may only clear: one the flash refused, or stopped half way, is tried
		 * again, as it leaves what the next mount cannot tell from a cut of power. */
		for (int tries = 0; r && tries < 2; tries++) {
			if (start == off && !(n & 1)) {
				r = st_program(vol, off, bytes, n);
			} else {
				r = st_read(vol, start, w, span);
				for (uint32_t i = 0; !r && i < n; i++)
					w[off - start + i] = bytes[i];
				if (!r)
					r = st_program(vol, start, w, span);
			}
		}
		if (r)
			return r;
		off += n;
		bytes += n;
		len -= n;
	}
	return SIEFFS_OK;
}

/*
 * Changes bytes of a record where they are, which may only clear bits: what the flash takes.
 * Used for a directory's entries and for the next of a chain (F7).
 */
int st_patch_record(sieffs_volume_t *vol, const rec_loc_t *loc, uint32_t off, const void *data, uint32_t len) {
	uint32_t base = block_off(vol, loc->block), head = head_size(vol, loc->size);
	const uint8_t *bytes = data;
	uint8_t *image = vol->scratch + SCRATCH_IMAGE;
	int r = st_writable(vol);
	if (r)
		return r;
	if (off > loc->size || len > loc->size - off)
		return SIEFFS_ERR_INVAL;
	vol->changes++;
	r = st_read_record(vol, loc, off, image, len);
	if (r)
		return r;
	for (uint32_t i = 0; i < len; i++)
		if ((image[i] & bytes[i]) != bytes[i])
			return SIEFFS_ERR_IO;

	if (!is_elka(vol))
		return program_words(vol, base + loc->data + off, data, len);
	/* The EL71's data area takes one program a region until it is erased (F4): what lies there
	 * is not patched. */
	if (off < head)
		return SIEFFS_ERR_INVAL;
	while (len) {
		run_t run;
		uint32_t o = off - head, n;
		run_of(vol, loc->fit, loc->size, o, &run);
		n = run.len - (o - run.off);
		if (n > len)
			n = len;
		r = program_words(vol, base + run.addr + (o - run.off), bytes, n);
		if (r)
			return r;
		bytes += n;
		off += n;
		len -= n;
	}
	return SIEFFS_OK;
}

/* ---------------------------------------------------------------- format */

/* Formats every block, counting the erasures of those that were formatted (F1). A block the flash
 * does not format is left out, as long as two are left: one for records, one for reclaims. The
 * blocks of another volume are left alone when no block of the run is this one's. */
int st_format_all(sieffs_volume_t *vol) {
	int r = SIEFFS_OK;
	uint32_t formatted = 0, other = 0, ours = 0;
	vol->readonly = 0;
	vol->resume = 0xFFFF;
	for (uint32_t i = 0; i < vol->nslots; i++)
		vol->keys[i] = ID_NONE;
	for (uint32_t bi = 0; bi < vol->flash->nblocks; bi++) {
		vol->blocks[bi].valid_bytes = 0;
		ours += (vol->blocks[bi].flags & SIEFFS_BF_FORMATTED) != 0;
	}
	/* Blocks of another name in a run that holds blocks of the volume are its own, which a format
	 * an erase tore left half named (the name of another volume may be a bit-superset of this
	 * one's: FFS_1 of FFS_0). A run with none of the volume's is another volume's. */
	for (uint32_t bi = 0; bi < vol->flash->nblocks; bi++) {
		if (!ours && (vol->blocks[bi].flags & SIEFFS_BF_OTHER))
			other++;
		else
			formatted += st_format_block(vol, bi, 1) ? 0 : 1;
		if (vol->readonly) {
			r = SIEFFS_ERR_IO;
			break;
		}
	}
	if (!r && formatted < 2)
		r = formatted + other >= 2 ? SIEFFS_ERR_EXIST : SIEFFS_ERR_IO;
	vol->nrecords = 0;
	vol->nformatted = r ? 0 : (uint16_t)formatted;
	vol->total_bytes = 0;
	vol->capacity = (uint32_t)vol->nformatted * (vol->flash->block_size - (is_elka(vol) ? 2 * ELKA_UNIT : 32u));
	vol->capacity_usable = vol->capacity > vol->flash->block_size ? vol->capacity - vol->flash->block_size : 0;
	vol->last_id = FIRST_ID - 2;   /* the first id given out is then FIRST_ID, as the firmware's */
	return r;
}
