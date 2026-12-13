/* SPDX-License-Identifier: MIT */
/*
 * Files and directories: headers, chains of parts, directory entries, and the API on them
 * (doc/stock-ffs.md, F5 to F9, D1, D2).
 */
#include "sieffs_internal.h"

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

static void put16(uint8_t *b, uint16_t v) {
	b[0] = (uint8_t)v;
	b[1] = (uint8_t)(v >> 8);
}

/* ---------------------------------------------------------------- headers */

int obj_hdr_read(const sieffs_volume_t *vol, uint32_t id, sieffs_hdr_t *hdr) {
	rec_loc_t loc;
	uint8_t *b = vol->scratch + SCRATCH_IMAGE;
	int r = st_locate(vol, id, &loc);
	if (r)
		return r;
	if (loc.size < HDR_SIZE || loc.size > HDR_SIZE + 2 * SIEFFS_NAME_MAX)
		return SIEFFS_ERR_INVAL;
	r = st_read_record(vol, &loc, 0, b, HDR_SIZE);
	if (r)
		return r;
	hdr->id = get32(b);
	hdr->next = get32(b + 8);
	hdr->parent = get32(b + 12);
	hdr->size = get32(b + 16);
	hdr->time = get32(b + 20);
	hdr->attr = get16(b + 24);
	hdr->name.len = get16(b + 26);
	/* A header is 28 bytes and its name, without a terminator (F5). */
	if (hdr->id != id || get32(b + 4) != ID_NONE || hdr->name.len > SIEFFS_NAME_MAX ||
	    HDR_SIZE + 2u * hdr->name.len != loc.size)
		return SIEFFS_ERR_INVAL;
	r = st_read_record(vol, &loc, HDR_SIZE, b, 2u * hdr->name.len);
	for (uint32_t i = 0; i < hdr->name.len; i++)
		hdr->name.units[i] = get16(b + 2 * i);
	return r;
}

/* Writes the header as a new record; the old one's entry is marked deleted with it (W1). */
int obj_hdr_write(sieffs_volume_t *vol, const sieffs_hdr_t *hdr) {
	uint8_t *b = vol->scratch;
	put32(b, hdr->id);
	put32(b + 4, ID_NONE);
	put32(b + 8, hdr->next);
	put32(b + 12, hdr->parent);
	put32(b + 16, hdr->size);
	put32(b + 20, hdr->time);
	put16(b + 24, hdr->attr);
	put16(b + 26, hdr->name.len);
	for (uint32_t i = 0; i < hdr->name.len; i++)
		put16(b + HDR_SIZE + 2 * i, hdr->name.units[i]);
	return st_write_record(vol, hdr->id, b, HDR_SIZE + 2u * hdr->name.len);
}

/* Whether an id is a file's that a writing open created and has not written yet. */
static int reserved(const sieffs_volume_t *vol, uint32_t id) {
	for (uint32_t i = 0; i < SIEFFS_WRITERS; i++)
		if (vol->writers[i] && vol->writers[i]->id == (id & ~1u))
			return 1;
	return 0;
}

/* A new pair of ids: even, both free, the first from the last one given out (F9). The index has
 * room for both, or none is given. */
uint32_t obj_new_id(sieffs_volume_t *vol) {
	rec_loc_t loc;
	uint32_t id = vol->last_id + 2, end = vol->cfg.id_limit ? vol->cfg.id_limit : ID_MAX + 1;
	if (vol->nrecords + 2 > vol->nslots / 4 * 3)
		return ID_NONE;
	for (uint32_t tries = 0; tries < (end - FIRST_ID) / 2; tries++, id += 2) {
		if (id < FIRST_ID || id + 1 >= end)
			id = FIRST_ID;
		if (st_index_get(vol, id, &loc) || st_index_get(vol, id + 1, &loc) || reserved(vol, id))
			continue;
		vol->last_id = id;
		return id;
	}
	return ID_NONE;
}

/* ---------------------------------------------------------------- chains */

typedef struct part {
	uint32_t id;
	uint32_t prev;
	uint32_t next;
} part_t;

static int part_read(const sieffs_volume_t *vol, uint32_t id, part_t *p) {
	rec_loc_t loc;
	uint8_t b[PART_SIZE];
	int r = st_locate(vol, id, &loc);
	if (r)
		return r;
	if (loc.size != PART_SIZE)
		return SIEFFS_ERR_INVAL;
	r = st_read_record(vol, &loc, 0, b, PART_SIZE);
	if (r)
		return r;
	p->id = get32(b);
	p->prev = get32(b + 4);
	p->next = get32(b + 8);
	return p->id == id ? SIEFFS_OK : SIEFFS_ERR_INVAL;
}

uint32_t obj_piece_record(const sieffs_volume_t *vol, const sieffs_hdr_t *hdr, uint32_t piece, uint32_t *part) {
	uint32_t next = hdr->next, cur = ID_NONE, data = hdr->id + 1;
	part_t p;
	if (part)
		*part = ID_NONE;
	for (uint32_t k = 1; k <= piece; k++) {
		if (next > ID_MAX || part_read(vol, next, &p))
			return ID_NONE;
		cur = next;
		next = p.next;
	}
	if (piece) {
		if (part)
			*part = cur;
		data = cur + 1;
	}
	rec_loc_t loc;
	return st_locate(vol, data, &loc) == SIEFFS_OK ? data : ID_NONE;
}

/* Patches the next of a header or a part, at the same offset in both (F5, F6), to a part's id. */
static int patch_link(sieffs_volume_t *vol, const rec_loc_t *loc, uint32_t part) {
	uint8_t b[4];
	put32(b, part);
	return st_patch_record(vol, loc, 8, b, 4);
}

static int delete_if_present(sieffs_volume_t *vol, uint32_t id) {
	rec_loc_t loc;
	int r = st_locate(vol, id, &loc);
	if (r == SIEFFS_ERR_NOENT)
		return SIEFFS_OK;
	return r ? r : st_delete_record(vol, &loc);
}

/* Deletes every record of a chain: the header, then the data and parts (F6). */
int obj_records_delete(sieffs_volume_t *vol, const sieffs_hdr_t *hdr) {
	uint32_t next = hdr->next;
	part_t p;
	int r = delete_if_present(vol, hdr->id);
	if (!r)
		r = delete_if_present(vol, hdr->id + 1);
	for (uint32_t k = 0; !r && k < 0x10000 && next <= ID_MAX; k++) {
		r = part_read(vol, next, &p);
		if (r)
			return r == SIEFFS_ERR_NOENT || r == SIEFFS_ERR_INVAL ? SIEFFS_OK : r;
		r = delete_if_present(vol, p.id);
		if (!r)
			r = delete_if_present(vol, p.id + 1);
		next = p.next;
	}
	return r;
}

/* ---------------------------------------------------------------- directories */



int dir_load(dir_it_t *it, uint32_t data_id) {
	rec_loc_t loc;
	int r = st_locate(it->vol, data_id, &loc);
	if (r)
		return r;
	if (loc.size != DIR_RECORD)
		return SIEFFS_ERR_INVAL;
	r = st_read_record(it->vol, &loc, 0, it->rec, DIR_RECORD);
	if (!r)
		it->data_id = data_id;
	return r;
}

int dir_start(const sieffs_volume_t *vol, const sieffs_hdr_t *dir, dir_it_t *it) {
	it->vol = vol;
	it->part = dir->id;
	it->next_part = dir->next;
	it->entry = 0;
	it->records = 1;
	it->err = 0;
	return dir_load(it, dir->id + 1);
}

/* The next entry's place, or 0 at the end: free and deleted entries included. A chain that ends
 * in a record that does not read, or loops, ends with it->err set. */
int dir_next(dir_it_t *it, uint32_t *data_id, uint32_t *slot) {
	while (it->entry >= DIR_ENTRIES) {
		part_t p;
		if (it->next_part == ID_NONE)
			return 0;
		if (it->next_part > ID_MAX || ++it->records > 0x10000 || part_read(it->vol, it->next_part, &p) ||
		    dir_load(it, p.id + 1)) {
			it->err = 1;
			return 0;
		}
		it->part = p.id;
		it->next_part = p.next;
		it->entry = 0;
	}
	*data_id = it->data_id;
	*slot = it->entry++;
	return 1;
}

/* A directory entry: the header's id, and the name's hash with 0xFFFF above it (F7). */
int entry_taken(const dir_it_t *it, uint32_t slot) {
	uint32_t id = get32(it->rec + slot * ENTRY_SIZE);
	return id <= ID_MAX && id >= FIRST_ID;
}

static int entry_free(const dir_it_t *it, uint32_t slot) {
	return get32(it->rec + slot * ENTRY_SIZE) == F_FREE;
}

/* An entry whose write a cut of power tore: its id neither erased, cleared nor an object's. */
static int entry_torn(const dir_it_t *it, uint32_t slot) {
	uint32_t id = get32(it->rec + slot * ENTRY_SIZE);
	return id != F_FREE && id != 0 && !entry_taken(it, slot);
}

/* Writes or clears an entry where it is: 8 bytes that may only clear bits. */
int entry_write(sieffs_volume_t *vol, uint32_t data_id, uint32_t slot, uint32_t id, const sieffs_name_t *name) {
	rec_loc_t loc;
	uint8_t e[ENTRY_SIZE];
	int r = st_locate(vol, data_id, &loc);
	if (r)
		return r;
	if (!name && !id) {
		/* Cleared as the firmware clears it (FFS_ClearDirectoryEntry): the hash's low half, then
		 * the id, leaving FFFF0000. A cut between the two leaves the hash at 0, a slot the
		 * firmware frees; the other way round, an id 0 under a live hash, it does not, and can
		 * then write a new entry over slot 0 of the record. */
		static const uint8_t zero[4] = {0};
		r = st_patch_record(vol, &loc, slot * ENTRY_SIZE + 4, zero, 2);
		return r ? r : st_patch_record(vol, &loc, slot * ENTRY_SIZE, zero, 4);
	}
	put32(e, id);
	put32(e + 4, name ? 0xFFFF0000u | nm_hash(name->units, name->len) : 0);
	return st_patch_record(vol, &loc, slot * ENTRY_SIZE, e, ENTRY_SIZE);
}

static int has_entry(const sieffs_volume_t *vol, const sieffs_hdr_t *dir, uint32_t child, uint32_t word);

/*
 * Whether an entry, of hash word WORD in the directory DIR_ID, that leads to the header HDR is one
 * a rename a cut of power stopped left behind (D1): the header names another directory, or a name
 * of another hash, and the entry the header asks for is there. The file is listed and found by
 * that one. Without it, the file stays where its old entry is, under its new name, until a mount
 * mends its entries (check_entries()).
 */
int entry_stale(const sieffs_volume_t *vol, uint32_t dir_id, uint32_t word, const sieffs_hdr_t *hdr) {
	sieffs_hdr_t owner;
	uint32_t want = 0xFFFF0000u | nm_hash(hdr->name.units, hdr->name.len);
	if (hdr->parent == dir_id && word == want)
		return 0;
	if (obj_hdr_read(vol, hdr->parent, &owner) || !is_dir(&owner))
		return 0;
	return has_entry(vol, &owner, hdr->id, want) == 1;
}

/* Whether the record of entries the walk holds has cleared entries the firmware frees (D3): an
 * entry of id 0, and an entry whose hash's low half is 0. */
static int reusable(const dir_it_t *it) {
	int cleared = 0, zero_hash = 0;
	for (uint32_t k = 0; k < DIR_ENTRIES; k++) {
		cleared |= get32(it->rec + k * ENTRY_SIZE) == 0;
		zero_hash |= get16(it->rec + k * ENTRY_SIZE + 4) == 0;
	}
	return cleared && zero_hash;
}

/*
 * One walk of a directory's entries for the entry of NAME: by the hash the entry was given, as the
 * firmware looks a name up (D2), or with by_hash 0 by the header's name alone (see dir_find). On
 * the way SPOT, when given, notes where a new entry could go. NAME NULL looks for nothing: the
 * walk ends at the first free entry. 1 when found, 0 when not, or an error.
 */
static int dir_walk(const sieffs_volume_t *vol, const sieffs_hdr_t *dir, const sieffs_name_t *name, int by_hash,
                    uint32_t *data_id, uint32_t *slot, uint32_t *child, dir_spot_t *spot) {
	dir_it_t it;
	uint32_t d, s, hash = name ? nm_hash(name->units, name->len) : 0;
	int r, unread = 0;
	if (spot) {
		spot->free_data = spot->reuse_data = ID_NONE;
		spot->last = dir->id;
		spot->whole = 0;
	}
	r = dir_start(vol, dir, &it);
	if (r)
		return r == SIEFFS_ERR_NOENT ? 0 : r;
	while (dir_next(&it, &d, &s)) {
		uint32_t id = get32(it.rec + s * ENTRY_SIZE), word = get32(it.rec + s * ENTRY_SIZE + 4);
		sieffs_hdr_t hdr;
		if (spot) {
			if (!s) {
				spot->last = it.part;
				if (spot->reuse_data == ID_NONE && reusable(&it))
					spot->reuse_data = d;
			}
			if (spot->free_data == ID_NONE && entry_free(&it, s)) {
				spot->free_data = d;
				spot->free_slot = s;
				if (!name)
					return 0;
			}
		}
		if (!name || !entry_taken(&it, s) || word == 0xFFFF0000u)
			continue;
		if (by_hash && ((word >> 16) != 0xFFFF || (uint16_t)word != hash))
			continue;
		/* Found by its hash, as the firmware finds it; then by its name (D2). */
		r = obj_hdr_read(vol, id, &hdr);
		unread |= r == SIEFFS_ERR_IO;
		if (r || !nm_equal(hdr.name.units, hdr.name.len, name->units, name->len) || entry_stale(vol, dir->id, word, &hdr))
			continue;
		*data_id = d;
		*slot = s;
		*child = id;
		return 1;
	}
	if (spot)
		spot->whole = !it.err;
	/* A name not found where something could not be read may be there. */
	return it.err || unread ? SIEFFS_ERR_IO : 0;
}

/*
 * An entry of a directory by name. The hash comes first, as the firmware looks a name up (D2).
 * A cut of power in a rename, between its new header and its new entry (D1), leaves the file
 * under its new name with its old entry only, whose hash is the old name's: the entry is then
 * found by the header's name alone, or the file would be listed and could not be opened. SPOT,
 * when given, is where a new entry of the name could go when it is not found.
 */
int dir_find(const sieffs_volume_t *vol, const sieffs_hdr_t *dir, const sieffs_name_t *name, uint32_t *data_id,
             uint32_t *slot, uint32_t *child, dir_spot_t *spot) {
	int r = dir_walk(vol, dir, name, 1, data_id, slot, child, spot);
	if (r)
		return r;
	/* Only while something may be left so: the mount's check mends it (check_entries). */
	return vol->by_name ? dir_walk(vol, dir, name, 0, data_id, slot, child, NULL) : 0;
}

/* Whether a directory holds nothing but free and deleted entries: 1 or 0, or an error when an entry
 * or a record of entries did not read, which may be a file's. */
int dir_empty(const sieffs_volume_t *vol, const sieffs_hdr_t *dir) {
	dir_it_t it;
	uint32_t d, s, errors = vol->read_errors;
	int r = dir_start(vol, dir, &it);
	if (r)
		return r == SIEFFS_ERR_IO ? r : 0;
	while (dir_next(&it, &d, &s)) {
		sieffs_hdr_t hdr;
		if (!entry_taken(&it, s) || get32(it.rec + s * ENTRY_SIZE + 4) == 0xFFFF0000u)
			continue;
		r = obj_hdr_read(vol, get32(it.rec + s * ENTRY_SIZE), &hdr);
		if (!r)
			return 0;
		if (r == SIEFFS_ERR_IO)
			return r;
	}
	return vol->read_errors != errors ? SIEFFS_ERR_IO : 1;
}

/* Adds a record of entries to a directory's chain for its first new entry (F7), hung from LAST,
 * the chain's last record. */
static int dir_grow(sieffs_volume_t *vol, sieffs_hdr_t *dir, uint32_t last, uint32_t child, const sieffs_name_t *name) {
	uint32_t part = obj_new_id(vol);
	uint8_t *b = vol->scratch;
	rec_loc_t loc;
	part_t p;
	int r;
	if (part == ID_NONE)
		return SIEFFS_ERR_NOSPC;
	for (uint32_t i = 0; i < DIR_RECORD; i++)
		b[i] = 0xFF;
	put32(b, child);
	put32(b + 4, 0xFFFF0000u | nm_hash(name->units, name->len));
	r = st_write_record(vol, part + 1, b, DIR_RECORD);
	if (!r) {
		p.id = part;
		p.prev = last;
		p.next = ID_NONE;
		put32(b, p.id);
		put32(b + 4, p.prev);
		put32(b + 8, p.next);
		r = st_write_record(vol, part, b, PART_SIZE);
	}
	if (r)
		return r;
	/* The chain's last record points at the new part. */
	if (last == dir->id) {
		dir->next = part;
		return obj_hdr_write(vol, dir);
	}
	r = st_locate(vol, last, &loc);
	if (r)
		return r;
	return patch_link(vol, &loc, part);
}

/*
 * Frees a record's cleared entries for new ones, as the firmware's search for a free entry does
 * when none is left (D3): the record of entries is written anew with every entry whose hash is 0
 * made erased, and the lowest of them is the free one.
 */
static int dir_reuse(sieffs_volume_t *vol, uint32_t data_id, uint32_t *slot) {
	uint32_t lowest = DIR_ENTRIES;
	uint8_t *b = vol->scratch;
	rec_loc_t loc;
	int r = st_locate(vol, data_id, &loc);
	if (!r && loc.size != DIR_RECORD)
		r = SIEFFS_ERR_INVAL;
	if (!r)
		r = st_read_record(vol, &loc, 0, b, DIR_RECORD);
	if (r)
		return r;
	for (uint32_t k = DIR_ENTRIES; k-- > 0;) {
		if (get16(b + k * ENTRY_SIZE + 4))
			continue;
		for (uint32_t i = 0; i < ENTRY_SIZE; i++)
			b[k * ENTRY_SIZE + i] = 0xFF;
		lowest = k;
	}
	if (lowest == DIR_ENTRIES)
		return SIEFFS_ERR_IO;
	*slot = lowest;
	return st_write_record(vol, data_id, b, DIR_RECORD);
}

/* Lists a child in a directory where a walk of it found room (dir_walk()): its first free entry,
 * a cleared one freed, or a new record of entries. */
int dir_add_at(sieffs_volume_t *vol, sieffs_hdr_t *dir, const dir_spot_t *spot, uint32_t child, const sieffs_name_t *name) {
	uint32_t slot;
	int r;
	if (spot->free_data != ID_NONE)
		return entry_write(vol, spot->free_data, spot->free_slot, child, name);
	if (spot->reuse_data != ID_NONE) {
		r = dir_reuse(vol, spot->reuse_data, &slot);
		return r ? r : entry_write(vol, spot->reuse_data, slot, child, name);
	}
	/* A chain that does not read to its end: where it ends is not known. */
	if (!spot->whole)
		return SIEFFS_ERR_IO;
	return dir_grow(vol, dir, spot->last, child, name);
}

int dir_add(sieffs_volume_t *vol, sieffs_hdr_t *dir, uint32_t child, const sieffs_name_t *name) {
	dir_spot_t spot;
	uint32_t d, s, c;
	int r = dir_walk(vol, dir, NULL, 1, &d, &s, &c, &spot);
	if (r < 0)
		return r;
	return dir_add_at(vol, dir, &spot, child, name);
}

/* ---------------------------------------------------------------- paths */

int nm_from_utf8_n(const char *utf8, uint32_t len, sieffs_name_t *name);

int is_dir(const sieffs_hdr_t *hdr) {
	return (hdr->attr & ATTR_DIR) != 0;
}

/* Where a path leads: the directory of its last name, and that name. Every name before it must
 * be a directory that is there (D2). */
int resolve(sieffs_volume_t *vol, const char *path, path_t *p) {
	sieffs_hdr_t hdr;
	const char *s = path;
	int r;
	if (!path)
		return SIEFFS_ERR_INVAL;
	for (uint32_t n = 0; path[n]; n++)
		if (n + 1 >= SIEFFS_PATH_MAX)
			return SIEFFS_ERR_NAMETOOLONG;
	while (*s == '/')
		s++;
	r = obj_hdr_read(vol, ROOT_ID, &hdr);
	if (r)
		return r;
	if (!is_dir(&hdr))
		return SIEFFS_ERR_NOTDIR;
	if (!*s)
		return SIEFFS_ERR_ISDIR;
	for (uint32_t depth = 0; ; depth++) {
		const char *e = s;
		uint32_t child, d, sl;
		while (*e && *e != '/')
			e++;
		r = nm_from_utf8_n(s, (uint32_t)(e - s), &p->name);
		if (r)
			return r;
		if (!obj_valid_name(&p->name))
			return SIEFFS_ERR_INVAL;
		while (*e == '/')
			e++;
		if (!*e) {
			p->dir = hdr.id;
			return SIEFFS_OK;
		}
		if (depth >= PATH_DEPTH)
			return SIEFFS_ERR_INVAL;
		r = dir_find(vol, &hdr, &p->name, &d, &sl, &child, NULL);
		if (r <= 0)
			return r ? r : SIEFFS_ERR_NOENT;
		r = obj_hdr_read(vol, child, &hdr);
		if (r)
			return r;
		if (!is_dir(&hdr))
			return SIEFFS_ERR_NOTDIR;
		s = e;
	}
}

/* The header of the path's target, through its directory, and where its entry is. SPOT, when
 * given, is where a new entry of the name could go when it is not found (dir_find()). */
int lookup(sieffs_volume_t *vol, const path_t *p, sieffs_hdr_t *hdr, uint32_t *data_id, uint32_t *slot, dir_spot_t *spot) {
	sieffs_hdr_t dir;
	uint32_t d, s, child;
	int r = obj_hdr_read(vol, p->dir, &dir);
	if (r)
		return r;
	r = dir_find(vol, &dir, &p->name, &d, &s, &child, spot);
	if (r <= 0)
		return r ? r : SIEFFS_ERR_NOENT;
	if (data_id)
		*data_id = d;
	if (slot)
		*slot = s;
	return obj_hdr_read(vol, child, hdr);
}

/* A file a writing open created in the directory under the name, not written yet. */
int pending_name(const sieffs_volume_t *vol, uint32_t dir, const sieffs_name_t *name) {
	for (uint32_t i = 0; i < SIEFFS_WRITERS; i++) {
		const sieffs_file_t *f = vol->writers[i];
		if (f && f->unlisted && f->parent == dir && nm_equal(f->name, f->name_len, name->units, name->len))
			return 1;
	}
	return 0;
}

/* A new file or directory: its records, then its entry (D1 has the firmware's order for a
 * rename; the firmware writes a file's data before its header, and its header before its entry).
 * One walk of the directory finds whether the name is taken and where its entry goes. */
int create(sieffs_volume_t *vol, const path_t *p, uint16_t attr, sieffs_hdr_t *hdr) {
	sieffs_hdr_t dir;
	dir_spot_t spot;
	uint32_t d, s, child;
	int r = obj_hdr_read(vol, p->dir, &dir);
	if (r)
		return r;
	if (!is_dir(&dir))
		return SIEFFS_ERR_NOTDIR;
	r = dir_find(vol, &dir, &p->name, &d, &s, &child, &spot);
	if (r < 0)
		return r;
	if (r || pending_name(vol, p->dir, &p->name))
		return SIEFFS_ERR_EXIST;
	hdr->id = obj_new_id(vol);
	if (hdr->id == ID_NONE)
		return SIEFFS_ERR_NOSPC;
	hdr->next = ID_NONE;
	hdr->parent = p->dir;
	hdr->size = 0;
	hdr->time = vol->time;
	hdr->attr = attr;
	hdr->name = p->name;
	if (attr & ATTR_DIR) {
		/* A directory always has a record of entries, all free. */
		for (uint32_t i = 0; i < DIR_RECORD; i++)
			vol->scratch[i] = 0xFF;
		r = st_write_record(vol, hdr->id + 1, vol->scratch, DIR_RECORD);
		if (r)
			return r;
	}
	r = obj_hdr_write(vol, hdr);
	if (r)
		return r;
	r = dir_add_at(vol, &dir, &spot, hdr->id, &p->name);
	if (r) {
		/* Nothing leads to the records: they are lost until a reclaim takes them. */
		obj_records_delete(vol, hdr);
		return r;
	}
	return SIEFFS_OK;
}

/* Removes a file or an empty directory whose entry is at data_id and slot (lookup()): its entry
 * first, so that nothing leads to its records, then the records. */
int remove_object(sieffs_volume_t *vol, uint32_t data_id, uint32_t slot, const sieffs_hdr_t *hdr) {
	int r = entry_write(vol, data_id, slot, 0, NULL);
	if (r)
		return r;
	return obj_records_delete(vol, hdr);
}

/* Clears the entry at a place of a directory. */
int remove_entry(sieffs_volume_t *vol, uint32_t data_id, uint32_t slot) {
	return entry_write(vol, data_id, slot, 0, NULL);
}

/* ---------------------------------------------------------------- files */

/* The length of a file's piece: the last may be shorter. */
static uint32_t piece_len(const sieffs_volume_t *vol, uint32_t size, uint32_t piece) {
	uint32_t n = size - piece * vol->chunk_size;
	return n < vol->chunk_size ? n : vol->chunk_size;
}

static int check_file(sieffs_file_t *file, int writing) {
	if (!file || file->open != 1 || !handle_live(file->vol, file->gen))
		return SIEFFS_ERR_INVAL;
	if (!file->writing && file->incarnation != st_reader_tag(file->vol, file->id, 0))
		return SIEFFS_ERR_NOENT;
	if (writing && !file->writing)
		return SIEFFS_ERR_INVAL;
	return SIEFFS_OK;
}

static int file_hdr(sieffs_file_t *file, sieffs_hdr_t *hdr, int writing) {
	int r = check_file(file, writing);
	if (r)
		return r;
	if (writing) {
		r = st_writable(file->vol);
		if (r)
			return r;
	}
	if (file->unlisted) {
		/* Not on the flash yet: an empty file, as its header will be until it is written. */
		hdr->id = file->id;
		hdr->next = ID_NONE;
		hdr->parent = file->parent;
		hdr->size = 0;
		hdr->time = file->vol->time;
		hdr->attr = file->attributes;
		hdr->name.len = file->name_len;
		for (uint32_t i = 0; i < file->name_len; i++)
			hdr->name.units[i] = file->name[i];
		return SIEFFS_OK;
	}
	r = obj_hdr_read(file->vol, file->id, hdr);
	if (r)
		return r;
	return is_dir(hdr) ? SIEFFS_ERR_ISDIR : SIEFFS_OK;
}

/* The part of a file's last piece of SIZE, P_(pieces-1), found from the header's next: none for a
 * file of a piece or none. */
static int last_part(sieffs_volume_t *vol, uint32_t next, uint32_t size, part_t *last) {
	uint32_t pieces = (size + vol->chunk_size - 1) / vol->chunk_size, part = next;
	last->id = last->prev = last->next = ID_NONE;
	if (pieces < 2)
		return SIEFFS_OK;
	for (uint32_t k = 1; k < pieces - 1 && part <= ID_MAX; k++) {
		if (part_read(vol, part, last))
			return SIEFFS_ERR_IO;
		part = last->next;
	}
	if (part > ID_MAX || part_read(vol, part, last))
		return SIEFFS_ERR_IO;
	return SIEFFS_OK;
}

/*
 * Ends a file's chain at SIZE, its header written with that size and the chain as it will be: the
 * last kept part, LAST (last_part()), ends the chain; the parts after it and their data go, from
 * OLD_NEXT, the header's next before; the last piece's record is cut to where the file ends.
 */
static int chain_end(sieffs_volume_t *vol, uint32_t hdr_id, uint32_t old_next, uint32_t size, const part_t *last) {
	uint32_t pieces = (size + vol->chunk_size - 1) / vol->chunk_size, drop = old_next, last_data = hdr_id + 1;
	rec_loc_t loc;
	part_t p;
	int r = SIEFFS_OK;
	if (pieces >= 2) {
		drop = last->next;
		last_data = last->id + 1;
		if (last->next != ID_NONE) {
			uint8_t *b = vol->scratch;
			put32(b, last->id);
			put32(b + 4, last->prev);
			put32(b + 8, ID_NONE);
			r = st_write_record(vol, last->id, b, PART_SIZE);
			if (r)
				return r;
		}
	}
	/* What nothing leads to any more is the next mount's to delete when this stops. */
	for (uint32_t k = 0; k < 0x10000 && drop <= ID_MAX && !r; k++) {
		int pr = part_read(vol, drop, &p);
		if (pr) {
			/* A part that is not there ends the chain; one that does not read hides the rest. */
			r = pr == SIEFFS_ERR_IO ? pr : SIEFFS_OK;
			break;
		}
		r = st_locate(vol, p.id + 1, &loc);
		if (!r)
			r = st_delete_record(vol, &loc);
		else if (r == SIEFFS_ERR_NOENT)
			r = SIEFFS_OK;
		if (!r && !(r = st_locate(vol, p.id, &loc)))
			r = st_delete_record(vol, &loc);
		drop = p.next;
	}
	if (r)
		return r;
	r = st_locate(vol, last_data, &loc);
	if (r == SIEFFS_ERR_NOENT)
		return SIEFFS_OK;
	if (r)
		return r;
	if (!pieces)
		return st_delete_record(vol, &loc);
	/* The last piece kept ends where the file now does: its record is cut to that length, as the
	 * firmware's shrink cuts it. Left longer, the firmware's later growth of the file refuses it
	 * (the record must be shorter than the size it grows to). */
	{
		uint32_t keep = size - (pieces - 1) * vol->chunk_size;
		if (loc.size <= keep)
			return SIEFFS_OK;
		r = st_read_record(vol, &loc, 0, vol->scratch, keep);
		return r ? r : st_write_record(vol, last_data, vol->scratch, keep);
	}
}

/*
 * Cuts a file down on the flash, to a shorter size: the header first, with the chain as it will
 * be, then the end of that chain, then the records nothing leads to any more. A cut of power
 * leaves the short file, or a short file with records to reclaim, which the next mount ends as
 * this would (obj_check). The header on the flash is then the file's (HDR gives and takes the
 * chain); what the handle shows of the file, its size and position, is left to the caller: a
 * truncation sets them, a write that goes on keeps them.
 */
static int shrink(sieffs_file_t *file, sieffs_hdr_t *hdr, uint32_t size) {
	sieffs_volume_t *vol = file->vol;
	uint32_t old_next = hdr->next;
	part_t last;
	int r;
	file->walk_piece = 0;
	vol->cuts++;
	/* The chain is cut after the last kept part, found before anything is written. */
	r = last_part(vol, old_next, size, &last);
	if (r)
		return r;
	hdr->size = size;
	hdr->time = vol->time;
	hdr->next = size > vol->chunk_size ? old_next : ID_NONE;
	r = obj_hdr_write(vol, hdr);
	if (r)
		return r;
	file->trunc = 0;   /* The header committed, even if disposing of the old chain fails. */
	file->next = hdr->next;
	file->size = size;
	file->dirty = 0;
	return chain_end(vol, hdr->id, old_next, size, &last);
}

/*
 * What SIEFFS_O_TRUNC left to do, before a piece of the file goes to the flash: the file's size
 * is then what it will be. A file rewritten to the same length in one piece keeps its header, as
 * the firmware replaces a small file: the piece's new record stands in for the old one, and a cut
 * of power leaves the new file or the old one, whole. Anything else is cut to nothing first: a cut
 * leaves the old file or an empty one, never a mix of both. A file of more pieces than one is cut
 * before its chain is walked for a write (sieffs_write()); one piece by itself when it is written.
 */
static int truncate_first(sieffs_file_t *file) {
	sieffs_hdr_t old;
	uint32_t size = file->size;
	int r;
	if (!file->trunc)
		return SIEFFS_OK;
	r = file_hdr(file, &old, 1);
	if (r)
		return r;
	if (size <= file->vol->chunk_size && old.size == size && old.next == ID_NONE)
		return SIEFFS_OK;   /* put_piece commits the replacement. */
	/* The old file is cut to nothing; the handle's size is what is being written. */
	r = shrink(file, &old, 0);
	file->size = size;
	return r;
}

/*
 * Writes n bytes at in_piece of a piece as the piece's new record (W1), with what it held and
 * what waits in the file (SRC NULL: zeros): what is composed is its whole new content, plen
 * bytes. A piece beyond the chain's end gets its data record, then its part, then the link from
 * the record before, and
 * NEW_PART is its part's id. HDR is the file's header as far as its id goes; LINK and LINK_NEXT
 * are the chain where the piece hangs: the record whose next points to the part, and the part's
 * id when there is one, with its data record DATA_ID when it has one (HAVE). A truncation the
 * file was opened with has been ended before the chain was walked.
 */
static int put_piece(sieffs_file_t *file, const sieffs_hdr_t *hdr, uint32_t piece, uint32_t plen, uint32_t in_piece,
                     const uint8_t *src, uint32_t n, uint32_t link, uint32_t link_next, uint32_t part,
                     uint32_t data_id, int have, uint32_t old_size, uint32_t *new_part) {
	sieffs_volume_t *vol = file->vol;
	uint8_t *b = vol->scratch;
	rec_loc_t loc;
	int r;
	*new_part = ID_NONE;
	(void)link_next;
	/* A piece of a file that is one piece long ends the file's truncation here, at its final
	 * size; what the piece held is gone from the flash if it was cut away. */
	if (file->trunc) {
		r = truncate_first(file);
		if (r)
			return r;
		if (!piece) {
			r = st_locate(vol, data_id, &loc);
			if (r && r != SIEFFS_ERR_NOENT)
				return r;
			have = !r;
		}
	}
	/* The piece as it will be: what it held, zeros where it held nothing, what waits, the new bytes. */
	for (uint32_t i = 0; i < plen; i++)
		file->piece[i] = 0;
	/* Of what the record holds, only the file's bytes: past the file's size it may hold what a
	 * cut of power left of a write, or of a truncation, which reads as zeros. */
	if (have && old_size > piece * vol->chunk_size) {
		uint32_t keep = old_size - piece * vol->chunk_size;
		if (keep > plen)
			keep = plen;
		r = st_locate(vol, data_id, &loc);
		if (!r)
			r = st_read_record(vol, &loc, 0, file->piece, loc.size < keep ? loc.size : keep);
		if (r)
			return r;
	}
	if (file->pend_len && file->pend_piece == piece)
		for (uint32_t i = 0; i < file->pend_len && file->pend_off + i < plen; i++)
			file->piece[file->pend_off + i] = file->piece[vol->chunk_size + i];
	for (uint32_t i = 0; i < n; i++)
		file->piece[in_piece + i] = src ? src[i] : 0;
	if (have) {
		r = st_write_record(vol, data_id, file->piece, plen);
	} else if (!piece) {
		r = st_write_record(vol, hdr->id + 1, file->piece, plen);
	} else {
		/* A new piece: its data, then its part, then the link from the record before. */
		part = obj_new_id(vol);
		if (part == ID_NONE)
			return SIEFFS_ERR_NOSPC;
		*new_part = part;
		r = st_write_record(vol, part + 1, file->piece, plen);
		if (!r) {
			put32(b, part);
			put32(b + 4, link);
			put32(b + 8, ID_NONE);
			r = st_write_record(vol, part, b, PART_SIZE);
		}
		/* A file's header not written yet is written with its chain. */
		if (!r && !(file->unlisted && link == hdr->id))
			r = st_locate(vol, link, &loc);
		if (!r && !(file->unlisted && link == hdr->id))
			r = patch_link(vol, &loc, part);
		/* Not linked, the piece goes again: nothing would lead to it. */
		if (r) {
			*new_part = ID_NONE;
			if (!st_locate(vol, part, &loc))
				(void)st_delete_record(vol, &loc);
			if (!st_locate(vol, part + 1, &loc))
				(void)st_delete_record(vol, &loc);
		}
	}
	if (!r)
		file->trunc = 0;
	return r;
}

/* A handle's walk, kept for the file's next handle while no id is freed and no chain cut: a
 * part's id stays the part's until then, and a chain only grows. */
static void hint_put(sieffs_file_t *file) {
	sieffs_volume_t *vol = file->vol;
	struct sieffs_walk_hint *h = NULL;
	if (!file->walk_piece || file->walk_cuts != vol->cuts)
		return;
	for (uint32_t i = 0; i < 4 && !h; i++)
		if (vol->hints[i].id == file->id)
			h = &vol->hints[i];
	if (!h)
		h = &vol->hints[vol->hint_next++ % 4];
	else if (h->cuts == vol->cuts && h->piece >= file->walk_piece)
		return;   /* the furthest walk is kept: a part before it is no help to an append */
	h->id = file->id;
	h->piece = file->walk_piece;
	h->part = file->walk_part;
	h->cuts = vol->cuts;
}

void obj_hint_get(sieffs_file_t *file) {
	const sieffs_volume_t *vol = file->vol;
	file->walk_piece = 0;
	for (uint32_t i = 0; i < 4; i++) {
		const struct sieffs_walk_hint *h = &vol->hints[i];
		if (h->id == file->id && h->cuts == vol->cuts && h->piece) {
			file->walk_piece = h->piece;
			file->walk_part = h->part;
			file->walk_cuts = h->cuts;
		}
	}
}

/*
 * The data record of a file's piece, as obj_piece_record() finds it, and where it is (LOC). The
 * walk goes on from the piece the file's last read or write found when that is not past this one,
 * and back along the parts' prev (F7) when this one is nearer to it than to the chain's start: a
 * file read or written from its start to its end walks its chain once. A walk found before an id
 * was freed or a chain cut (vol->cuts), or a part found there no more, sends the walk back to the
 * start. The piece found becomes the file's.
 */
static uint32_t file_piece_record(sieffs_file_t *file, const sieffs_hdr_t *hdr, uint32_t piece, rec_loc_t *loc) {
	sieffs_volume_t *vol = file->vol;
	uint32_t k = 0, part = ID_NONE, next = hdr->next;
	part_t p;
	if (!piece)
		return st_locate(vol, hdr->id + 1, loc) == SIEFFS_OK ? hdr->id + 1 : ID_NONE;
	if (file->walk_piece && file->walk_cuts == vol->cuts && !part_read(vol, file->walk_part, &p)) {
		if (file->walk_piece <= piece) {
			k = file->walk_piece;
			part = file->walk_part;
			next = p.next;
		} else if (file->walk_piece - piece < piece) {
			/* Each part on the way back must lead to the one it was reached from. */
			uint32_t at = file->walk_piece, cur = file->walk_part;
			part_t back;
			while (at > piece && p.prev <= ID_MAX && !part_read(vol, p.prev, &back) && back.next == cur) {
				cur = p.prev;
				p = back;
				at--;
			}
			if (at == piece) {
				k = piece;
				part = cur;
				next = p.next;
			}
		}
	}
	for (; k < piece; k++) {
		if (next > ID_MAX || part_read(vol, next, &p))
			return ID_NONE;
		part = next;
		next = p.next;
	}
	file->walk_piece = piece;
	file->walk_part = part;
	file->walk_cuts = vol->cuts;
	hint_put(file);
	return st_locate(vol, part + 1, loc) == SIEFFS_OK ? part + 1 : ID_NONE;
}

int sieffs_read(sieffs_file_t *file, void *buf, uint32_t len) {
	sieffs_volume_t *vol;
	sieffs_hdr_t hdr;
	uint8_t *out = buf;
	uint32_t left;
	int r = check_file(file, 0);
	if (r)
		return r;
	vol = file->vol;
	/* A writer's chain is the handle's, which its header on the flash is behind while it is dirty.
	 * A reader's is the header's: another handle may have cut the file, and the ids it freed may
	 * be another file's by now. What a reader read stands while nothing on the volume changes. */
	if (file->writing || !file->seen_ok || file->seen != vol->changes) {
		r = file_hdr(file, &hdr, 0);
		if (r)
			return r;
		if (!file->writing) {
			file->size = hdr.size;
			file->next = hdr.next;
			file->seen_ok = 1;
			file->seen = vol->changes;
		}
		file->seen_piece = ID_NONE;
	}
	hdr.id = file->id;
	hdr.next = file->next;
	if (!len || file->pos >= file->size)
		return 0;
	left = file->size - file->pos < len ? file->size - file->pos : len;
	while (left) {
		uint32_t piece = file->pos / vol->chunk_size, in = file->pos % vol->chunk_size;
		uint32_t n = piece_len(vol, file->size, piece) - in, data_id;
		rec_loc_t loc;
		if (piece == file->seen_piece) {
			data_id = file->seen_data;
			loc.block = file->seen_block;
			loc.fit = file->seen_fit;
			loc.size = file->seen_size;
			loc.data = file->seen_off;
			loc.id = data_id;
		} else {
			uint32_t errors = vol->read_errors;
			data_id = file_piece_record(file, &hdr, piece, &loc);
			/* Not found because something could not be read is not a piece that is not there. */
			if (data_id == ID_NONE && vol->read_errors != errors)
				return SIEFFS_ERR_IO;
			if (!file->writing) {
				file->seen_piece = piece;
				file->seen_data = data_id;
				file->seen_block = loc.block;
				file->seen_fit = loc.fit;
				file->seen_size = loc.size;
				file->seen_off = loc.data;
			}
		}
		if (n > left)
			n = left;
		if (data_id == ID_NONE) {
			/* A piece that is not there reads as zeros. */
			for (uint32_t i = 0; i < n; i++)
				out[i] = 0;
		} else {
			uint32_t got = loc.size > in ? (loc.size - in < n ? loc.size - in : n) : 0;
			if (got) {
				r = st_read_record(vol, &loc, in, out, got);
				if (r)
					return r;
			}
			/* A record shorter than its piece ends in zeros. */
			for (uint32_t i = got; i < n; i++)
				out[i] = 0;
		}
		/* The piece waiting in a writer's buffer is read from there: what it held past the
		 * file's size before is not the file's, and reads as zeros. */
		if (file->writing && file->pend_len && piece == file->pend_piece) {
			for (uint32_t i = 0; i < n; i++) {
				uint32_t at = in + i;
				if (at >= file->pend_off && at < file->pend_off + file->pend_len)
					out[i] = file->piece[vol->chunk_size + at - file->pend_off];
				else if (piece * vol->chunk_size + at >= file->pend_old)
					out[i] = 0;
			}
		}
		out += n;
		file->pos += n;
		left -= n;
	}
	return (int)(out - (uint8_t *)buf);
}

/*
 * Writes at the file's position. Every piece the write touches is written as a new record with
 * what it held, what is written to it and what waited in it, as the firmware writes a range of an
 * object (W1); a piece beyond the file's end is a new record, and its part is linked into the
 * chain. A piece the write leaves short of its end waits in the buffer instead, until a write
 * completes it (W3): a file written in small calls costs a record a piece, not a call. The
 * header is written by obj_flush().
 */
static int grow(sieffs_file_t *file, uint32_t size);
static int flush_piece(sieffs_file_t *file, const sieffs_hdr_t *hdr);

int sieffs_write(sieffs_file_t *file, const void *buf, uint32_t len) {
	sieffs_volume_t *vol;
	sieffs_hdr_t hdr;
	uint32_t first, last, newsize, written = 0, part_of_1, link, link_next, np, start, old_size;
	uint32_t walk_piece = 0, walk_part = ID_NONE, cuts;
	const uint8_t *in = buf;
	int r = file_hdr(file, &hdr, 1);
	if (r)
		return r;
	vol = file->vol;
	if (!len)
		return 0;
	if ((uint64_t)file->pos + len > 0x7FFFFFFFull)
		return SIEFFS_ERR_RANGE;
	/* What waits goes to the flash first when the write does not go on where the waiting ended;
	 * the header waits for the flush. */
	if (file->pend_len && file->pos != file->pend_piece * vol->chunk_size + file->pend_off + file->pend_len) {
		r = flush_piece(file, &hdr);
		if (r)
			return r;
		r = file_hdr(file, &hdr, 1);
		if (r)
			return r;
	}
	/* The pieces between the file's end and a write past it are written as zeros first: a
	 * file's chain has a part for every piece. */
	if (file->pos / vol->chunk_size * vol->chunk_size > file->size) {
		uint32_t pos = file->pos;
		r = grow(file, file->pos / vol->chunk_size * vol->chunk_size);
		file->pos = pos;
		if (r)
			return r;
		r = file_hdr(file, &hdr, 1);
		if (r)
			return r;
	}
	old_size = file->size;
	newsize = file->pos + len > file->size ? file->pos + len : file->size;
	/* A truncation the file was opened with ends before the chain is walked for a file of more
	 * pieces than one; a file of one piece is cut, or kept, when its piece is written. */
	if (newsize > vol->chunk_size) {
		/* truncate_first() takes the size being written; the file's stays until it is written. */
		file->size = newsize;
		r = truncate_first(file);
		file->size = old_size;
		if (r)
			return r;
	}
	first = file->pos / vol->chunk_size;
	last = (file->pos + len - 1) / vol->chunk_size;
	/* The chain as the file has it now: the header on the flash is older where it is dirty. */
	hdr.size = file->size;
	hdr.next = file->next;
	part_of_1 = hdr.next <= ID_MAX ? hdr.next : ID_NONE;
	/* The record whose next links to a piece's part: the header for the first, else the part
	 * of the piece before. */
	link = hdr.id;
	link_next = hdr.next;
	/* The walk goes on from the piece the last read or write found, when that is before the first
	 * piece written. Afterwards the file keeps the part of the piece before the last written,
	 * which is there whether the last is written or waits. */
	start = 0;
	cuts = vol->cuts;
	if (file->walk_piece && file->walk_cuts == cuts && file->walk_piece <= first) {
		part_t at;
		if (!part_read(vol, file->walk_part, &at)) {
			if (file->walk_piece < first) {
				start = file->walk_piece + 1;
				link = file->walk_part;
				link_next = at.next;
			} else if (first == 1 ? at.prev == hdr.id : at.prev >= FIRST_ID && at.prev <= ID_MAX && !(at.prev & 1)) {
				/* The walk found the first piece written: the record before is its part's prev. */
				start = first;
				link = at.prev;
				link_next = file->walk_part;
			}
		}
	}
	file->walk_piece = 0;

	for (uint32_t piece = start; piece <= last; piece++) {
		uint32_t part = ID_NONE, data_id = ID_NONE, have = 0, plen = piece_len(vol, newsize, piece);
		part_t p;
		rec_loc_t probe;
		if (piece == last && piece >= 2) {
			walk_piece = piece - 1;
			walk_part = link;
		}
		r = SIEFFS_ERR_NOENT;
		if (!piece) {
			data_id = hdr.id + 1;
			r = st_locate(vol, data_id, &probe);
		} else if (link_next <= ID_MAX) {
			if (part_read(vol, link_next, &p))
				return SIEFFS_ERR_IO;
			part = link_next;
			data_id = part + 1;
			r = st_locate(vol, data_id, &probe);
		}
		if (r && r != SIEFFS_ERR_NOENT)
			return r;
		have = !r;
		r = SIEFFS_OK;
		if (piece >= first) {
			uint32_t in_piece = piece == first ? file->pos % vol->chunk_size : 0, n;
			n = plen - in_piece < len - written ? plen - in_piece : len - written;
			if (piece == last && in_piece + n < vol->chunk_size) {
				/* The piece is not complete: its new bytes wait for the rest of it, after those
				 * that wait already when the write goes on where they ended. */
				if (!file->pend_len)
					file->pend_old = old_size;
				for (uint32_t i = 0; i < n; i++)
					file->piece[vol->chunk_size + file->pend_len + i] = in ? in[written + i] : 0;
				file->pend_off = in_piece - file->pend_len;
				file->pend_len += n;
				file->pend_piece = piece;
				file->pend_size = plen;
				file->pend_part = part;
				file->pend_data = data_id;
				file->pend_link = link;
				file->pend_link_next = link_next;
				file->pend_have = (uint8_t)have;
				file->pos += len;
				file->size = newsize;
				file->next = part_of_1;
				file->dirty = 1;
				file->walk_piece = walk_piece;
				file->walk_part = walk_part;
				file->walk_cuts = cuts;
				hint_put(file);
				return (int)len;   /* written needs no counting: the last piece takes the rest */
			}
			r = put_piece(file, &hdr, piece, plen, in_piece, in ? in + written : NULL, n, link, link_next, part, data_id, have,
			              old_size, &np);
			if (r) {
				/* The file is what was written of it: its pieces up to this one, linked. */
				uint32_t end = written ? file->pos + written : 0;
				file->size = old_size > end ? old_size : end;
				file->next = part_of_1;
				file->dirty = 1;
				return r;
			}
			written += n;
			file->pend_len = 0;
			if (np != ID_NONE)
				part = np;
			if (piece == 1)
				part_of_1 = part;
		}
		if (!piece) {
			link = hdr.id;
			link_next = hdr.next;
		} else {
			/* A part just created ends the chain; an old one leads on. */
			link = part;
			link_next = ID_NONE;
			if (piece < first || have) {
				if (part_read(vol, part, &p))
					return SIEFFS_ERR_IO;
				link_next = p.next;
			}
		}
	}
	file->size = newsize;
	file->next = part_of_1;
	file->dirty = 1;
	file->pos += len;
	file->walk_piece = walk_piece;
	file->walk_part = walk_part;
	file->walk_cuts = cuts;
	hint_put(file);
	return (int)len;
}

/*
 * Drops the piece waiting in the buffer: the file is what the flash holds, a new piece is not
 * there and one that was keeps its record, so that the header obj_flush() writes next agrees with
 * the chain.
 */
static void drop_piece(sieffs_file_t *file) {
	sieffs_volume_t *vol = file->vol;
	uint32_t base = file->pend_piece * vol->chunk_size;
	file->pend_len = 0;
	file->dirty = 1;
	if (file->size <= base + vol->chunk_size) {
		uint32_t keep = 0;
		rec_loc_t loc;
		if (file->pend_have && file->pend_old > base && !st_locate(vol, file->pend_data, &loc))
			keep = loc.size < file->pend_old - base ? loc.size : file->pend_old - base;
		file->size = base + keep;
	}
}

/* Writes the piece waiting in the buffer, not the header. Refused, the piece is dropped. */
static int flush_piece(sieffs_file_t *file, const sieffs_hdr_t *hdr) {
	sieffs_volume_t *vol = file->vol;
	uint32_t np;
	int r;
	if (!file->pend_len)
		return SIEFFS_OK;
	r = put_piece(file, hdr, file->pend_piece, file->pend_size, file->pend_off, file->piece + vol->chunk_size, file->pend_len,
	              file->pend_link, file->pend_link_next, file->pend_part, file->pend_data, file->pend_have, file->pend_old, &np);
	if (r) {
		drop_piece(file);
		return r;
	}
	file->pend_len = 0;
	file->dirty = 1;
	/* A new part for piece 1 starts the chain; a piece that was there keeps it. */
	if (file->pend_piece == 1 && np != ID_NONE)
		file->next = np;
	return SIEFFS_OK;
}

/*
 * Writes what waits in a file open for writing to the flash (W3): the piece that is not
 * complete, a truncation nothing was written after, and the header.
 */
int obj_flush(sieffs_file_t *file) {
	sieffs_hdr_t hdr;
	int r = file_hdr(file, &hdr, 1), refused;
	if (r)
		return r;
	refused = flush_piece(file, &hdr);
	if (file->trunc) {
		if (refused)
			return refused;
		if (hdr.size)
			return shrink(file, &hdr, 0);
		file->trunc = 0;
	}
	if (file->unlisted) {
		/* A new file: its data is written, then its header, then its entry. */
		sieffs_hdr_t dir;
		hdr.size = file->size;
		hdr.next = file->next;
		r = obj_hdr_write(file->vol, &hdr);
		if (!r)
			r = obj_hdr_read(file->vol, file->parent, &dir);
		if (!r)
			r = dir_add(file->vol, &dir, file->id, &hdr.name);
		if (!r) {
			file->unlisted = 0;
			file->dirty = 0;
		}
		return refused ? refused : r;
	}
	if (!file->dirty)
		return refused;
	if (hdr.size == file->size && hdr.next == file->next && hdr.time == file->vol->time) {
		file->dirty = 0;
		return refused;
	}
	hdr.size = file->size;
	hdr.next = file->next;
	hdr.time = file->vol->time;
	r = obj_hdr_write(file->vol, &hdr);
	if (!r)
		file->dirty = 0;
	return refused ? refused : r;
}

/* A writer's last flush. A new file it could not list goes: nothing would lead to what was
 * written of it, which the next mount would delete. */
int obj_close(sieffs_file_t *file) {
	int r = obj_flush(file);
	if (r && file->unlisted) {
		sieffs_hdr_t hdr = {.id = file->id, .next = file->next};
		(void)obj_records_delete(file->vol, &hdr);
	}
	return r;
}

int sieffs_seek(sieffs_file_t *file, int32_t off, int whence) {
	int64_t pos;
	int r = check_file(file, 0);
	if (r)
		return r;
	switch (whence) {
		case SIEFFS_SEEK_SET:
			pos = off;
			break;
		case SIEFFS_SEEK_CUR:
			pos = (int64_t)file->pos + off;
			break;
		case SIEFFS_SEEK_END:
			if (!file->writing) {
				/* A reader's size is its header's (sieffs_read()). */
				sieffs_hdr_t hdr;
				r = file_hdr(file, &hdr, 0);
				if (r)
					return r;
				file->size = hdr.size;
				file->next = hdr.next;
			}
			pos = (int64_t)file->size + off;
			break;
		default:
			return SIEFFS_ERR_INVAL;
	}
	if (pos < 0 || pos > 0x7FFFFFFF)
		return SIEFFS_ERR_RANGE;
	file->pos = (uint32_t)pos;
	return (int)pos;
}

/*
 * Sets a file's size. Growing it writes what the new pieces hold, zeros, through write().
 * Shrinking is shrink(). What waits in the file goes to the flash first.
 */
/* Grows a file to size with zeros, a piece at a time: write() takes a NULL buffer as zeros. The
 * position is the caller's to set again. */
static int grow(sieffs_file_t *file, uint32_t size) {
	sieffs_volume_t *vol = file->vol;
	file->pos = file->size;
	while (file->size < size) {
		uint32_t to_end = vol->chunk_size - file->pos % vol->chunk_size, n = size - file->pos;
		int r;
		if (n > to_end)
			n = to_end;
		r = sieffs_write(file, NULL, n);
		if (r <= 0)
			return r ? r : SIEFFS_ERR_IO;
	}
	return SIEFFS_OK;
}

int sieffs_truncate(sieffs_file_t *file, uint32_t size) {
	sieffs_hdr_t hdr;
	int r = file_hdr(file, &hdr, 1);
	if (r)
		return r;
	/* A waiting piece the truncation cuts away whole is not written. */
	if (file->pend_len && size <= file->pend_piece * file->vol->chunk_size)
		drop_piece(file);
	/* What the handle has and the flash not yet, so that the header read is the file's. */
	if (file->pend_len || file->trunc || file->dirty || file->unlisted) {
		r = obj_flush(file);
		if (!r)
			r = file_hdr(file, &hdr, 1);
		if (r)
			return r;
	}
	if (size == file->size)
		return SIEFFS_OK;
	/* The position stays where it is, past the end too, as ftruncate() leaves it. */
	if (size > file->size) {
		uint32_t saved = file->pos;
		r = grow(file, size);
		file->pos = saved;
		return r ? r : obj_flush(file);
	}
	return shrink(file, &hdr, size);
}

/* ---------------------------------------------------------------- the mount's check */

/* Whether the firmware's journal has an operation in progress (J1): its next boot completes it or
 * rolls it back from what is on the flash, which the check then leaves as it is. */
static int journal_busy(const sieffs_volume_t *vol) {
	rec_loc_t loc;
	uint8_t e[2];
	if (st_locate(vol, 1, &loc) || loc.size != 160)
		return 0;
	for (uint32_t i = 0; i < 20; i++) {
		if (st_read_record(vol, &loc, 8 * i, e, 2))
			return 1;
		if (get16(e))
			return get16(e) == 0x3333;
	}
	return 0;
}

/* The files the firmware's record 4 lists as open for writing (J1): ids up to the first FFFFFFFF.
 * Returns how many are in list, none when the record is not there or does not read. */
static uint32_t open_files(const sieffs_volume_t *vol, uint32_t list[25]) {
	rec_loc_t loc;
	uint8_t b[100];
	uint32_t n = 0;
	if (st_locate(vol, 4, &loc) || loc.size != 100 || st_read_record(vol, &loc, 0, b, 100))
		return 0;
	for (uint32_t i = 0; i < 25 && get32(b + 4 * i) != ID_NONE; i++)
		list[n++] = get32(b + 4 * i);
	return n;
}

static int listed(const uint32_t *list, uint32_t n, uint32_t id) {
	for (uint32_t i = 0; i < n; i++)
		if (list[i] == id)
			return 1;
	return 0;
}

/*
 * The firmware's boot gives every file of record 4 the size its chain's data records add up to,
 * a missing one counting 0 (op 1): its header is written every few pieces only while it is
 * written. Done so here, with FIX; returns 1 for a file whose size is not that, or an error.
 */
static int sync_size(sieffs_volume_t *vol, uint32_t id, int fix) {
	sieffs_hdr_t hdr;
	rec_loc_t loc;
	part_t p;
	uint32_t sum = 0, next;
	int r = obj_hdr_read(vol, id, &hdr);
	if (r == SIEFFS_ERR_NOENT || r == SIEFFS_ERR_INVAL || (!r && is_dir(&hdr)))
		return 0;
	if (r)
		return r;
	next = hdr.next;
	r = st_locate(vol, id + 1, &loc);
	if (!r)
		sum = loc.size;
	for (uint32_t k = 0; !r || r == SIEFFS_ERR_NOENT; k++) {
		if (next == ID_NONE || k >= 0x10000)
			break;
		r = next < FIRST_ID || next > ID_MAX ? SIEFFS_ERR_NOENT : part_read(vol, next, &p);
		if (r)
			break;   /* a torn link: the chain ends there for the sum */
		r = st_locate(vol, p.id + 1, &loc);
		if (!r)
			sum += loc.size;
		next = p.next;
	}
	if (r && r != SIEFFS_ERR_NOENT && r != SIEFFS_ERR_INVAL)
		return r;
	if (sum == hdr.size)
		return 0;
	if (fix) {
		hdr.size = sum;
		r = obj_hdr_write(vol, &hdr);
		if (r)
			return r;
	}
	return 1;
}

/* Marks a header's chain reached and looked at: its data or entries, its parts and theirs. A chain
 * that does not read to its end makes the check unsure. Returns 1 for a file whose chain goes past
 * its size, or whose last piece's record is longer than the size leaves it: a write or a truncation
 * that stopped, which end_chain() ends. */
static int mark_chain(sieffs_volume_t *vol, const sieffs_hdr_t *hdr, int *unsure) {
	uint32_t next = hdr->next, parts = 0, last_data = hdr->id + 1, pieces;
	rec_loc_t loc;
	part_t p;
	st_mark(vol, hdr->id + 1, EXPANDED);
	for (; next != ID_NONE; parts++) {
		int r;
		if (parts >= 0x10000) {
			*unsure = 1;
			return 0;
		}
		/* A link no part answers to: a patch of it a cut of power tore (fix_link()). */
		r = next < FIRST_ID || next > ID_MAX ? SIEFFS_ERR_NOENT : part_read(vol, next, &p);
		if (r == SIEFFS_ERR_NOENT || r == SIEFFS_ERR_INVAL)
			return 1;
		if (r) {
			*unsure = 1;
			return 0;
		}
		st_mark(vol, p.id, EXPANDED);
		st_mark(vol, p.id + 1, EXPANDED);
		last_data = p.id + 1;
		next = p.next;
	}
	if (is_dir(hdr))
		return 0;
	pieces = (hdr->size + vol->chunk_size - 1) / vol->chunk_size;
	if (parts + 1 > (pieces ? pieces : 1))
		return 1;
	if (parts + 1 < pieces)
		return 0;
	if (st_locate(vol, last_data, &loc))
		return 0;
	return loc.size > hdr->size - (pieces ? pieces - 1 : 0) * vol->chunk_size;
}

/*
 * Mends a link of a chain that leads to no part. A link is patched only from erased to a new part
 * whose prev is the record the link is in: the part the torn bits fit is that one, and the patch
 * is completed; with none, the record is written again ending the chain there.
 */
static int fix_link(sieffs_volume_t *vol, sieffs_hdr_t *hdr) {
	uint32_t holder = hdr->id, holder_prev = ID_NONE, next = hdr->next;
	part_t p;
	for (uint32_t k = 0; k < 0x10000 && next != ID_NONE; k++) {
		int r = next < FIRST_ID || next > ID_MAX ? SIEFFS_ERR_NOENT : part_read(vol, next, &p);
		if (!r) {
			holder_prev = holder;
			holder = next;
			next = p.next;
			continue;
		}
		if (r != SIEFFS_ERR_NOENT && r != SIEFFS_ERR_INVAL)
			return r;
		for (uint32_t i = 0; i < vol->nslots; i++) {
			uint32_t id = index_id(vol->keys[i]);
			rec_loc_t loc;
			if (id == ID_NONE || (id & 1) || id < FIRST_ID || (next & id) != id)
				continue;
			r = part_read(vol, id, &p);
			if (r && r != SIEFFS_ERR_NOENT && r != SIEFFS_ERR_INVAL)
				return r;
			if (r || p.prev != holder)
				continue;
			r = st_locate(vol, holder, &loc);
			return r ? r : patch_link(vol, &loc, id);
		}
		if (holder == hdr->id) {
			hdr->next = ID_NONE;
			return obj_hdr_write(vol, hdr);
		}
		{
			uint8_t *b = vol->scratch;
			put32(b, holder);
			put32(b + 4, holder_prev);
			put32(b + 8, ID_NONE);
			return st_write_record(vol, holder, b, PART_SIZE);
		}
	}
	return SIEFFS_OK;
}

/* Ends a file's chain at its size (mark_chain()): its header's next, then chain_end(). */
static int end_chain(sieffs_volume_t *vol, sieffs_hdr_t *hdr) {
	uint32_t old_next = hdr->next;
	part_t last;
	int r = last_part(vol, old_next, hdr->size, &last);
	if (r)
		return r;
	if (hdr->size <= vol->chunk_size && hdr->next != ID_NONE) {
		hdr->next = ID_NONE;
		r = obj_hdr_write(vol, hdr);
		if (r)
			return r;
	}
	return chain_end(vol, hdr->id, old_next, hdr->size, &last);
}

/* Whether a directory has an entry of the child under the hash its name has now: 1 or 0, or -1 when
 * it does not read. */
static int has_entry(const sieffs_volume_t *vol, const sieffs_hdr_t *dir, uint32_t child, uint32_t word) {
	dir_it_t it;
	uint32_t d, s;
	if (dir_start(vol, dir, &it))
		return -1;
	while (dir_next(&it, &d, &s))
		if (get32(it.rec + s * ENTRY_SIZE) == child && get32(it.rec + s * ENTRY_SIZE + 4) == word)
			return 1;
	return it.err ? -1 : 0;
}

/*
 * The entries of a directory a cut of power left in an operation (the driver's own; a firmware's
 * cut is its journal's, J1): an entry whose clear stopped half way (its hash cleared, D3) is
 * cleared; one whose file was renamed and whose new entry was not written (D1) gets that entry,
 * then is cleared; one of a header that is not there is cleared. The firmware lists the first two
 * and cannot open them.
 */
static int check_entries(sieffs_volume_t *vol, const sieffs_hdr_t *dir, int fix) {
	dir_it_t it;
	uint32_t d, s;
	int n = 0, r;
	if (dir_start(vol, dir, &it))
		return 0;
	while (dir_next(&it, &d, &s)) {
		uint32_t id = get32(it.rec + s * ENTRY_SIZE), word = get32(it.rec + s * ENTRY_SIZE + 4);
		sieffs_hdr_t child, owner;
		rec_loc_t loc;
		int clear = 0, lr, has;
		if (entry_torn(&it, s)) {
			n++;
			if (fix && (r = entry_write(vol, d, s, 0, NULL)))
				return r;
			continue;
		}
		if (!entry_taken(&it, s))
			continue;
		lr = st_locate(vol, id, &loc);
		if (lr == SIEFFS_ERR_NOENT) {
			clear = 1;
		} else if (lr) {
			continue;
		} else if (obj_hdr_read(vol, id, &child)) {
			continue;
		} else if (word == 0xFFFF0000u) {
			clear = 1;
		} else if (child.parent == dir->id && word == (0xFFFF0000u | nm_hash(child.name.units, child.name.len))) {
			clear = !st_note_entry(vol, id);
		} else {
			uint32_t want = 0xFFFF0000u | nm_hash(child.name.units, child.name.len);
			/* Renamed: its entry goes where its header says, unless it is there already. */
			if (obj_hdr_read(vol, child.parent, &owner) || !is_dir(&owner))
				continue;
			has = has_entry(vol, &owner, child.id, want);
			if (has < 0)
				continue;
			if (!has) {
				n++;
				if (fix && (r = dir_add(vol, &owner, child.id, &child.name)))
					return r;
			}
			clear = 1;
		}
		if (clear) {
			n++;
			if (fix && (r = entry_write(vol, d, s, 0, NULL)))
				return r;
		}
	}
	return n;
}

/*
 * Marks what the root leads to, and counts the entries check_entries() mends in the directories
 * reached. A reached directory is read once, a file's header once: from its directory's entry.
 * Anything on the way that does not read makes the check unsure.
 */
static int mark_reached(sieffs_volume_t *vol, int *unsure) {
	sieffs_hdr_t hdr, child, owner;
	int n = 0, more;
	st_mark(vol, ROOT_ID, 0);
	do {
		more = 0;
		for (uint32_t k = 0; k < vol->nslots; k++) {
			uint32_t id = index_id(vol->keys[k]), d, s;
			dir_it_t it;
			if (id == ID_NONE || (id & 1) || (vol->vals[k] & (REACHED | EXPANDED)) != REACHED)
				continue;
			vol->vals[k] |= EXPANDED;
			more = 1;
			if (obj_hdr_read(vol, id, &hdr)) {
				/* An entry leads to a record the driver does not read as a header: what it leads
				 * to cannot be told, and nothing is deleted. */
				if (part_read(vol, id, &(part_t){0}))
					*unsure = 1;
				continue;
			}
			n += mark_chain(vol, &hdr, unsure);
			if (!is_dir(&hdr))
				continue;
			if (dir_start(vol, &hdr, &it)) {
				*unsure = 1;
				continue;
			}
			while (dir_next(&it, &d, &s)) {
				uint32_t cid = get32(it.rec + s * ENTRY_SIZE), word = get32(it.rec + s * ENTRY_SIZE + 4);
				rec_loc_t loc;
				if (entry_torn(&it, s))
					n++;
				if (!entry_taken(&it, s))
					continue;
				int lr = st_locate(vol, cid, &loc);
				if (lr) {
					if (lr == SIEFFS_ERR_NOENT)
						n++;   /* an entry of a header that is not there */
					else
						*unsure = 1;
					continue;
				}
				if (obj_hdr_read(vol, cid, &child)) {
					st_mark(vol, cid, 0);
					continue;
				}
				if (word == 0xFFFF0000u) {
					n++;   /* a clear that stopped half way */
				} else if (child.parent != hdr.id || word != (0xFFFF0000u | nm_hash(child.name.units, child.name.len))) {
					/* A rename that stopped: its entry goes where the header says. */
					if (!obj_hdr_read(vol, child.parent, &owner) && is_dir(&owner)) {
						n++;
						if (has_entry(vol, &owner, child.id, 0xFFFF0000u | nm_hash(child.name.units, child.name.len)) == 0)
							n++;
					}
				} else if (!st_note_entry(vol, cid)) {
					n++;
				}
				if (is_dir(&child))
					st_mark(vol, cid, 0);
				else if (st_mark(vol, cid, EXPANDED))
					n += mark_chain(vol, &child, unsure);
			}
			if (it.err)
				*unsure = 1;
		}
	} while (more);
	return n;
}

/*
 * What a cut of power left of an operation of more records than one: entries (check_entries),
 * then records nothing leads to from the root, which no one could reach again or reclaim: a file
 * whose create, delete or truncation stopped. Counts them, and mends them with FIX. The firmware
 * finds these from its journal (J1), which the driver does not write; while the journal has an
 * operation in progress the volume is left to the firmware's next boot. Marks live in the index,
 * which nothing moves until they are cleared.
 */
int obj_check(sieffs_volume_t *vol, int fix) {
	sieffs_hdr_t hdr;
	rec_loc_t loc;
	int n = 0, r, more, unsure = 0;
	uint32_t errors = vol->read_errors, list[25], nlist;
	vol->by_name = 1;
	if (journal_busy(vol) || obj_hdr_read(vol, ROOT_ID, &hdr))
		return 0;
	/* The files the firmware was writing take the size the firmware's next boot gives them, and
	 * keep the chain they have. */
	nlist = open_files(vol, list);
	for (uint32_t i = 0; i < nlist; i++) {
		if (list[i] < FIRST_ID || list[i] > ID_MAX || (list[i] & 1))
			continue;
		r = sync_size(vol, list[i], fix);
		if (r < 0)
			return r;
		n += r;
	}
	n += mark_reached(vol, &unsure);
	/* What did not read cannot be told dead: nothing is mended or deleted. */
	if (vol->read_errors != errors) {
		st_unmark_all(vol);
		return 0;
	}
	if (n && fix) {
		/* Mended id by id, as writes move the index's slots; then marked again. */
		st_unmark_all(vol);
		for (uint32_t id = ROOT_ID; id <= ID_MAX; id += 2) {
			int ignored = 0;
			r = SIEFFS_OK;
			if (vol->read_errors != errors)
				break;
			if (st_locate(vol, id, &loc) || obj_hdr_read(vol, id, &hdr))
				continue;
			if (mark_chain(vol, &hdr, &ignored)) {
				r = fix_link(vol, &hdr);
				if (!r)
					r = obj_hdr_read(vol, id, &hdr);
				if (!r && !is_dir(&hdr) && !listed(list, nlist, id) && mark_chain(vol, &hdr, &ignored))
					r = end_chain(vol, &hdr);
			}
			if (r >= 0 && is_dir(&hdr))
				r = check_entries(vol, &hdr, 1);
			if (r < 0) {
				st_unmark_all(vol);
				return r;
			}
		}
		st_unmark_all(vol);
		unsure = 0;
		(void)mark_reached(vol, &unsure);
		if (vol->read_errors != errors)
			unsure = 1;
	}
	r = SIEFFS_OK;
	more = 0;
	for (uint32_t k = 0; !unsure && k < vol->nslots; k++)
		if (vol->keys[k] != ID_NONE && index_id(vol->keys[k]) >= FIRST_ID && !(vol->vals[k] & REACHED))
			more++;
	n += more;
	/* Deleting moves no mark: the index shifts its values with their keys. */
	for (uint32_t id = FIRST_ID; more && fix && id <= ID_MAX && !r; id++)
		if (st_locate(vol, id, &loc) == SIEFFS_OK && !st_marked(vol, id))
			r = st_delete_record(vol, &loc);
	st_unmark_all(vol);
	/* Mended, or nothing to mend: names are found by their entries alone. */
	if (!r && (fix || (!n && !unsure)))
		vol->by_name = 0;
	return r ? r : n;
}
