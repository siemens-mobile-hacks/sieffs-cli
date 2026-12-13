/* SPDX-License-Identifier: MIT */
/* The driver's API: mounting, formatting, and the operations on paths. */
#include "sieffs_internal.h"

static uint32_t get32(const uint8_t *b) {
	return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

static void put32(uint8_t *b, uint32_t v) {
	b[0] = (uint8_t)v;
	b[1] = (uint8_t)(v >> 8);
	b[2] = (uint8_t)(v >> 16);
	b[3] = (uint8_t)(v >> 24);
}

static int power_of_two(uint32_t v) {
	return v && !(v & (v - 1));
}

size_t sieffs_scratch_size(void) {
	return SCRATCH_SIZE;
}

size_t sieffs_piece_size(uint32_t chunk_size) {
	return 2 * chunk_size;   /* a piece to compose in, and one for the bytes waiting (W3) */
}

uint32_t sieffs_fat_time(uint32_t year, uint8_t month, uint8_t day, uint8_t hour, uint8_t min, uint8_t sec) {
	if (year < 1980)
		return 0x00210000u;  /* 1980-01-01 00:00:00 */
	if (year > 2107)
		return 0xFF9FBF7Du;  /* 2107-12-31 23:59:58 */
	/* A field out of its range would spill into the one above it: each is held to its range. */
	month = month < 1 ? 1 : month > 12 ? 12 : month;
	day = day < 1 ? 1 : day > 31 ? 31 : day;
	hour = hour > 23 ? 23 : hour;
	min = min > 59 ? 59 : min;
	sec = sec > 59 ? 59 : sec;
	return (year - 1980) << 25 | (uint32_t)month << 21 | (uint32_t)day << 16 | (uint32_t)hour << 11 |
	       (uint32_t)min << 5 | (sec >> 1);
}

void sieffs_set_clock(sieffs_volume_t *vol, uint32_t fat_time) {
	vol->time = fat_time;
}

static int check_flash(const sieffs_flash_t *flash, sieffs_layout_t layout) {
	if (!flash || !flash->read || !flash->program || !flash->erase || !flash->nblocks || flash->nblocks > MAX_BLOCKS)
		return SIEFFS_ERR_INVAL;
	if (flash->block_size < 1024 || flash->block_size > (layout == SIEFFS_LAYOUT_ELKA ? 0x200000u : 0x100000u))
		return SIEFFS_ERR_INVAL;
	if (layout == SIEFFS_LAYOUT_ELKA && flash->block_size % ELKA_REGION)
		return SIEFFS_ERR_INVAL;
	return SIEFFS_OK;
}

static int check_config(const sieffs_config_t *cfg, const sieffs_flash_t *flash) {
	uint32_t name_len = 0;
	int r = cfg ? check_flash(flash, cfg->layout) : SIEFFS_ERR_INVAL;
	if (r)
		return r;
	if (cfg->layout != SIEFFS_LAYOUT_ELKA && cfg->layout != SIEFFS_LAYOUT_SGOLD2)
		return SIEFFS_ERR_INVAL;
	while (cfg->name && cfg->name[name_len])
		name_len++;
	if (!cfg->name || !name_len || name_len > 8 || !cfg->blocks || !cfg->scratch)
		return SIEFFS_ERR_INVAL;
	if (cfg->scratch_size < SCRATCH_SIZE)
		return SIEFFS_ERR_OVERFLOW;
	if (!cfg->index.keys || !cfg->index.vals || cfg->index.n < 2 || !power_of_two(cfg->index.n))
		return SIEFFS_ERR_INVAL;
	if (!power_of_two(cfg->chunk_size) || cfg->chunk_size < 256 || cfg->chunk_size > 4096)
		return SIEFFS_ERR_INVAL;
	if (cfg->id_limit && (cfg->id_limit < FIRST_ID + 2 || cfg->id_limit > ID_MAX + 1))
		return SIEFFS_ERR_INVAL;
	return SIEFFS_OK;
}

/* The volume's mounts and formats count in it, so that a handle of an earlier one is told from
 * the volume's. */
static void new_generation(sieffs_volume_t *vol) {
	if (!++vol->gen)
		vol->gen = 1;
	for (uint32_t i = 0; i < 4; i++)
		vol->hints[i].id = 0;
}

/* A mount that fails leaves the volume unmounted: no call takes it for one. */
static int mount_failed(sieffs_volume_t *vol, int r) {
	for (uint32_t i = 0; i < SIEFFS_WRITERS; i++)
		vol->writers[i] = NULL;
	vol->flash = NULL;
	vol->nformatted = 0;
	return r;
}

/* Whether the index holds a record of a file or a directory: an id the driver gives out. */
static int holds_objects(const sieffs_volume_t *vol) {
	for (uint32_t k = 0; k < vol->nslots; k++)
		if (vol->keys[k] != ID_NONE && index_id(vol->keys[k]) >= FIRST_ID)
			return 1;
	return 0;
}

int sieffs_mount(sieffs_volume_t *vol, const sieffs_flash_t *flash, const sieffs_config_t *cfg) {
	sieffs_hdr_t root;
	uint8_t b[8];
	rec_loc_t loc;
	uint32_t gen;
	int r, damaged = 0, scan_damaged, refused = 0;

	if (!vol)
		return SIEFFS_ERR_INVAL;
	r = check_config(cfg, flash);
	if (r)
		return mount_failed(vol, r);
	gen = vol->gen;
	for (uint32_t i = 0; i < sizeof(*vol); i++)
		((uint8_t *)vol)[i] = 0;
	for (uint32_t i = 0; i < sizeof(sieffs_block_t) * flash->nblocks; i++)
		((uint8_t *)cfg->blocks)[i] = 0;
	vol->gen = gen;
	vol->flash = flash;
	vol->cfg = *cfg;
	/* The name is read again at every block's format: the volume keeps its own copy. */
	for (uint32_t i = 0; i < 8 && cfg->name[i]; i++)
		vol->name[i] = cfg->name[i];
	vol->cfg.name = vol->name;
	vol->blocks = cfg->blocks;
	vol->keys = cfg->index.keys;
	vol->vals = cfg->index.vals;
	vol->nslots = cfg->index.n;
	vol->scratch = cfg->scratch;
	vol->layout = (uint8_t)cfg->layout;
	vol->chunk_size = cfg->chunk_size;
	vol->last_id = FIRST_ID;
	vol->spare = 0xFFFF;
	vol->by_name = 1;
	vol->read_errors = 0;
	new_generation(vol);
	for (uint32_t i = 0; i < vol->nslots; i++)
		vol->keys[i] = ID_NONE;

	if (cfg->scan_first >= flash->nblocks)
		return mount_failed(vol, SIEFFS_ERR_INVAL);
	/* Read first, written only when a cut of power left something to repair and the volume is
	 * whole: the repairs are what the firmware's boot writes (W2, W4). A repair the flash refuses
	 * (a read it refused is not one) leaves the volume read as it is, and read only: failing the
	 * mount would fail every boot. */
	r = st_scan(vol, 0);
	if (!r && vol->repairs && !cfg->readonly) {
		uint32_t errors = vol->read_errors;
		r = st_scan(vol, 1);
		if (r == SIEFFS_ERR_IO && vol->read_errors == errors) {
			refused = 1;
			r = st_scan(vol, 0);
		}
	}
	if (r == SIEFFS_ERR_OVERFLOW || r == SIEFFS_ERR_IO)
		return mount_failed(vol, r);
	scan_damaged = r != SIEFFS_OK;
	damaged = scan_damaged;
	if (!vol->nformatted) {
		/* No block of the volume: never formatted, empty until sieffs_format(). */
		vol->readonly = 1;
		return SIEFFS_OK;
	}
	vol->chunk_size = cfg->chunk_size;
	/* The size of the pieces files are cut in is the configuration record's (W3). The caller's
	 * piece buffers are sized for cfg->chunk_size: a volume of larger pieces would overrun them. */
	if (st_locate(vol, CONFIG_ID, &loc) == SIEFFS_OK && st_read_record(vol, &loc, 0, b, 8) == SIEFFS_OK) {
		uint32_t chunk = get32(b + 4);
		if (power_of_two(chunk) && chunk >= 256 && chunk <= 4096) {
			if (chunk > cfg->chunk_size)
				return mount_failed(vol, SIEFFS_ERR_OVERFLOW);
			vol->chunk_size = chunk;
		} else {
			damaged = 1;
		}
	} else {
		damaged = 1;
	}
	/* The root is the directory the firmware's root is (F5). Formatted blocks with no root and no
	 * record of a file, all read, are a format a cut of power stopped: not a volume, empty and
	 * read only until sieffs_format(). A root that did not read, or files without one, or a scan
	 * that stopped before the end of a block, may be a volume full of files: it mounts read only
	 * and formatted, so that no caller formats over it. */
	r = obj_hdr_read(vol, ROOT_ID, &root);
	if (r || !is_dir(&root)) {
		vol->readonly = 1;
		if (!scan_damaged && !vol->read_errors && !holds_objects(vol))
			vol->nformatted = 0;
		return SIEFFS_OK;
	}
	/* A new id follows the highest one the volume has (F10): the firmware gives out the first
	 * free even id after the last one it gave, and never goes back over old files' ids. */
	vol->last_id = FIRST_ID - 2;
	for (uint32_t k = 0; k < vol->nslots; k++) {
		uint32_t id = index_id(vol->keys[k]);
		if (id > vol->last_id && id <= ID_MAX)
			vol->last_id = id & ~1u;
	}
	vol->readonly = (uint8_t)(damaged || refused || cfg->readonly);
	/* A read that failed may have hidden what a repair needs: nothing more is written. */
	if (vol->read_errors)
		vol->readonly = 1;
	/* A repair the flash or the space refuses is left for later and the volume mounts: failing
	 * the mount would fail every boot, with nothing to delete to make room. A block that does not
	 * format stays out of the volume (its erase failed: it leaves no block being reclaimed);
	 * entries not mended are found by their headers' names (vol->by_name). A reclaim a cut left
	 * that does not finish met what no write leaves: the volume is read only, as damaged. */
	if (!vol->readonly) {
		(void)st_repair_blocks(vol);
		if (vol->resume != 0xFFFF)
			vol->readonly = 1;
	}
	/* What a cut of power left of an operation of more records than one (obj_check): counted on
	 * any volume, mended on one the mount may write to. */
	if (!damaged) {
		r = obj_check(vol, !vol->readonly);
		vol->mended = r > 0 ? (uint32_t)r : 0;
	}
	if (vol->read_errors)
		vol->readonly = 1;
	return SIEFFS_OK;
}

/* The files open for writing are flushed; every handle of the volume is closed from then on. */
int sieffs_unmount(sieffs_volume_t *vol) {
	int r = SIEFFS_OK;
	if (!vol)
		return SIEFFS_OK;
	for (int i = 0; i < SIEFFS_WRITERS; i++) {
		sieffs_file_t *w = vol->writers[i];
		if (!w)
			continue;
		if (vol->flash && !vol->readonly) {
			int rf = obj_close(w);
			r = r ? r : rf;
		} else if (vol->flash && (w->pend_len || w->dirty || w->trunc || w->unlisted)) {
			r = r ? r : SIEFFS_ERR_ROFS;   /* what the writer has and the flash not is lost */
		}
		vol->writers[i] = NULL;
	}
	/* The generation stays: the next mount counts on from it. */
	vol->flash = NULL;
	return r;
}

int sieffs_formatted(const sieffs_volume_t *vol) {
	return vol && vol->nformatted;
}

/*
 * Formats the volume as the firmware does: every block's header with the erase counter counted
 * (F1), then the configuration record, then the root directory, its record of entries and its
 * header.
 */
int sieffs_format(sieffs_volume_t *vol) {
	sieffs_hdr_t root;
	uint8_t *b;
	int r;
	if (!vol || !vol->flash)
		return SIEFFS_ERR_INVAL;
	if (vol->cfg.readonly)
		return SIEFFS_ERR_ROFS;
	b = vol->scratch;
	vol->readonly = 0;
	vol->by_name = 0;
	/* The handles open go with what they were open on. */
	for (int i = 0; i < SIEFFS_WRITERS; i++)
		vol->writers[i] = NULL;
	new_generation(vol);
	r = st_format_all(vol);
	if (r)
		return r;
	/* Record 0: what the firmware writes after a format (F11): the stock dumps' volumes all hold
	 * these words, the last two those of a volume of 2048 byte pieces, or of 4096 byte ones. */
	put32(b, 0x00000400u);
	put32(b + 4, vol->chunk_size);
	put32(b + 8, 0x001A0100u);
	put32(b + 12, 0x00A0000Cu);
	put32(b + 16, vol->chunk_size == 4096u ? 0x80003615u : 0x0D360080u);
	r = st_write_record(vol, CONFIG_ID, b, 20);
	if (r)
		return r;
	/* The firmware's own records after a format, in its order (M1): without them it takes a
	 * volume for not initialised and builds its root anew, dropping what is in it. Record 3
	 * holds a time and a 1; record 1 (the operation journal, J1) and record 4 (the files open for
	 * writing) are written with nothing in them, all FF. */
	put32(b, vol->time);
	put32(b + 4, 1);
	r = st_write_record(vol, 3, b, 8);
	if (r)
		return r;
	for (uint32_t i = 0; i < 160; i++)
		b[i] = 0xFF;
	r = st_write_record(vol, 1, b, 160);
	if (!r)
		r = st_write_record(vol, 4, b, 100);
	if (r)
		return r;
	root.id = ROOT_ID;
	root.next = ID_NONE;
	root.parent = ROOT_ID;
	root.size = 0;
	root.time = vol->time;
	root.attr = ATTR_DIR | 0x8000u;  /* the firmware's root: a directory with bit 15 */
	root.name.len = 1;
	root.name.units[0] = '\\';
	/* Its record of entries, then its header: a mount takes a volume whose root header is there
	 * for formatted, so a cut leaves a whole one or none. */
	for (uint32_t i = 0; i < DIR_RECORD; i++)
		b[i] = 0xFF;
	r = st_write_record(vol, ROOT_ID + 1, b, DIR_RECORD);
	if (r)
		return r;
	return obj_hdr_write(vol, &root);
}

/* ---------------------------------------------------------------- files */

/* The handle's place in the volume's table of handles open for writing: a file has one at most. */
static int writer_add(sieffs_volume_t *vol, sieffs_file_t *file, uint32_t id) {
	int free_at = -1;
	for (int i = 0; i < SIEFFS_WRITERS; i++) {
		if (!vol->writers[i])
			free_at = free_at < 0 ? i : free_at;
		else if (vol->writers[i]->id == id)
			return SIEFFS_ERR_BUSY;
	}
	if (free_at < 0)
		return SIEFFS_ERR_BUSY;
	vol->writers[free_at] = file;
	return SIEFFS_OK;
}

static void writer_remove(sieffs_file_t *file) {
	for (int i = 0; file->vol && i < SIEFFS_WRITERS; i++)
		if (file->vol->writers[i] == file)
			file->vol->writers[i] = NULL;
}

int sieffs_open(sieffs_volume_t *vol, const char *path, int flags, uint8_t *piece, sieffs_file_t *file) {
	path_t p;
	sieffs_hdr_t hdr;
	int r, found, writing, unlisted = 0;
	const int access = SIEFFS_O_RDONLY | SIEFFS_O_WRONLY | SIEFFS_O_RDWR;
	if (!vol || !vol->flash || !file)
		return SIEFFS_ERR_INVAL;
	if (flags & ~(access | SIEFFS_O_CREAT | SIEFFS_O_TRUNC | SIEFFS_O_EXCL) || (flags & access) == access)
		return SIEFFS_ERR_INVAL;
	/* A handle open for writing, opened again without a close, is closed first: what it has goes
	 * to the flash, and its file is free for another writer. */
	for (int i = 0; i < SIEFFS_WRITERS; i++) {
		if (vol->writers[i] == file) {
			r = sieffs_close(file);
			if (r)
				return r;
			break;
		}
	}
	writing = (flags & (SIEFFS_O_WRONLY | SIEFFS_O_RDWR)) != 0;
	if (writing && (r = st_writable(vol)))
		return r;
	if (writing && !piece)
		return SIEFFS_ERR_INVAL;
	r = resolve(vol, path, &p);
	if (r)
		return r;
	r = lookup(vol, &p, &hdr, NULL, NULL, NULL);
	found = r == SIEFFS_OK;
	if (found) {
		if (is_dir(&hdr))
			return SIEFFS_ERR_ISDIR;
		if (flags & SIEFFS_O_EXCL)
			return SIEFFS_ERR_EXIST;
	} else {
		if (r != SIEFFS_ERR_NOENT)
			return r;
		if (!(flags & SIEFFS_O_CREAT))
			return SIEFFS_ERR_NOENT;
		if (writing) {
			/* Written at the first flush or close: data, header, entry (sieffs_file_t). */
			/* The lookup found no entry of the name: only a file being created may have it. */
			if (pending_name(vol, p.dir, &p.name))
				return SIEFFS_ERR_BUSY;
			hdr.id = obj_new_id(vol);
			if (hdr.id == ID_NONE)
				return SIEFFS_ERR_NOSPC;
			hdr.size = 0;
			hdr.next = ID_NONE;
			hdr.attr = 0;
			unlisted = 1;
		} else {
			r = create(vol, &p, 0, &hdr);
			if (r)
				return r;
		}
	}
	if (writing && (r = writer_add(vol, file, hdr.id)))
		return r;
	file->vol = vol;
	file->id = hdr.id;
	file->size = hdr.size;
	file->pos = 0;
	file->next = hdr.next;
	file->attributes = hdr.attr;
	file->writing = (uint8_t)writing;
	file->piece = piece;
	file->open = 1;
	file->gen = vol->gen;
	file->incarnation = writing ? 0 : st_reader_tag(vol, hdr.id, 1);
	file->seen_ok = 0;
	file->seen_piece = ID_NONE;
	file->dirty = 0;
	file->pend_len = 0;
	obj_hint_get(file);
	file->unlisted = (uint8_t)unlisted;
	file->parent = p.dir;
	file->name_len = p.name.len;
	for (uint32_t i = 0; i < p.name.len; i++)
		file->name[i] = p.name.units[i];
	/* A file opened to be written from its start is truncated when its first piece is written,
	 * or at its close when nothing is written to it (W3). */
	file->trunc = (uint8_t)((flags & SIEFFS_O_TRUNC) && writing && hdr.size);
	if (file->trunc) {
		/* The file is empty from here; what it held is cut away with the first piece written. */
		file->size = 0;
		file->next = ID_NONE;
	}
	return SIEFFS_OK;
}

int sieffs_close(sieffs_file_t *file) {
	int r = SIEFFS_OK;
	if (!file || file->open != 1)
		return SIEFFS_ERR_INVAL;
	if (!handle_live(file->vol, file->gen)) {
		file->open = 0;
		return SIEFFS_ERR_INVAL;
	}
	if (file->writing) {
		r = obj_close(file);
		writer_remove(file);
	}
	file->open = 0;
	return r;
}

int sieffs_flush(sieffs_file_t *file) {
	if (!file || file->open != 1 || !handle_live(file->vol, file->gen))
		return SIEFFS_ERR_INVAL;
	return file->writing ? obj_flush(file) : SIEFFS_OK;
}

/* ---------------------------------------------------------------- directories and names */

int sieffs_unlink(sieffs_volume_t *vol, const char *path) {
	path_t p;
	sieffs_hdr_t hdr;
	uint32_t data_id, slot;
	int r = st_writable(vol);
	if (r)
		return r;
	if ((r = resolve(vol, path, &p)) || (r = lookup(vol, &p, &hdr, &data_id, &slot, NULL)))
		return r;
	if (is_dir(&hdr))
		return SIEFFS_ERR_ISDIR;
	return remove_object(vol, data_id, slot, &hdr);
}

int sieffs_mkdir(sieffs_volume_t *vol, const char *path) {
	path_t p;
	sieffs_hdr_t hdr;
	int r = st_writable(vol);
	if (r)
		return r;
	if ((r = resolve(vol, path, &p)))
		return r;
	return create(vol, &p, ATTR_DIR, &hdr);
}

int sieffs_rmdir(sieffs_volume_t *vol, const char *path) {
	path_t p;
	sieffs_hdr_t hdr;
	uint32_t data_id, slot;
	int r = st_writable(vol);
	if (r)
		return r;
	r = resolve(vol, path, &p);
	if (r == SIEFFS_ERR_ISDIR)
		return SIEFFS_ERR_INVAL;   /* the root stays */
	if (r || (r = lookup(vol, &p, &hdr, &data_id, &slot, NULL)))
		return r;
	if (!is_dir(&hdr))
		return SIEFFS_ERR_NOTDIR;
	if (hdr.id == ROOT_ID)
		return SIEFFS_ERR_INVAL;
	/* An entry that did not read may be a file's: the directory is not taken for empty. */
	r = dir_empty(vol, &hdr);
	if (r <= 0)
		return r ? r : SIEFFS_ERR_NOTEMPTY;
	for (uint32_t i = 0; i < SIEFFS_WRITERS; i++)
		if (vol->writers[i] && vol->writers[i]->unlisted && vol->writers[i]->parent == hdr.id)
			return SIEFFS_ERR_NOTEMPTY;
	return remove_object(vol, data_id, slot, &hdr);
}

int sieffs_rename(sieffs_volume_t *vol, const char *from, const char *to) {
	path_t pf, pt;
	sieffs_hdr_t hdr, old, target, dir;
	dir_spot_t spot;
	uint32_t ancestor, data_id, slot, depth = 0;
	int r = st_writable(vol);
	if (r)
		return r;
	if ((r = resolve(vol, from, &pf)) || (r = resolve(vol, to, &pt)))
		return r;
	/* Where the entry of the name is: the firmware remembers it too, to clear it at the end. */
	if ((r = lookup(vol, &pf, &hdr, &data_id, &slot, NULL)))
		return r;
	if (hdr.id == ROOT_ID)
		return SIEFFS_ERR_INVAL;
	/* Nothing moves into itself or into one of its own directories. */
	if (is_dir(&hdr)) {
		for (ancestor = pt.dir; ancestor != ROOT_ID;) {
			sieffs_hdr_t cur;
			if (ancestor == hdr.id)
				return SIEFFS_ERR_INVAL;
			/* Deeper than a path goes: directories that are each other's parents. */
			if (++depth > PATH_DEPTH)
				return SIEFFS_ERR_IO;
			r = obj_hdr_read(vol, ancestor, &cur);
			if (r)
				return r;
			if (!is_dir(&cur) || cur.parent == ancestor)
				return SIEFFS_ERR_IO;
			ancestor = cur.parent;
		}
	}
	/* A name that is taken is refused, as the firmware refuses it (D1): replacing it would remove
	 * the other file first, and a cut of power then would lose it. The same file or directory
	 * under another case of its name takes that case: its header alone is written anew, as its
	 * entry's hash folds case (F7). */
	r = lookup(vol, &pt, &target, NULL, NULL, &spot);
	if (r == SIEFFS_OK && target.id == hdr.id) {
		if (nm_identical(&hdr.name, &pt.name))
			return SIEFFS_OK;
		hdr.name = pt.name;
		return obj_hdr_write(vol, &hdr);
	}
	if (r == SIEFFS_OK) {
		if (is_dir(&hdr) != is_dir(&target))
			return is_dir(&target) ? SIEFFS_ERR_ISDIR : SIEFFS_ERR_NOTDIR;
		return SIEFFS_ERR_EXIST;
	} else if (r != SIEFFS_ERR_NOENT) {
		return r;
	} else if (pending_name(vol, pt.dir, &pt.name)) {
		return SIEFFS_ERR_EXIST;
	}
	/* A hash collision leaves the existing slot exactly right for the new name. */
	if (hdr.parent == pt.dir && nm_hash(hdr.name.units, hdr.name.len) == nm_hash(pt.name.units, pt.name.len)) {
		hdr.name = pt.name;
		return obj_hdr_write(vol, &hdr);
	}
	/* 1: the header as a new record, with the new name and directory. The firmware clears the
	 * source entry first (D1), which its journal makes safe; without one, a cut there would
	 * leave the file with no entry at all. */
	old = hdr;
	hdr.parent = pt.dir;
	hdr.name = pt.name;
	if ((r = obj_hdr_write(vol, &hdr)))
		return r;
	/* 2: the entry in the destination; 3: the entry in the source, where it was: the header has
	 * its new name by now. Stopped between them, the file is found by its header's name until
	 * a mount mends its entries. A destination entry that is refused puts the old header back:
	 * the file is where it was, under its old name. */
	r = obj_hdr_read(vol, pt.dir, &dir);
	if (!r)
		r = dir_add_at(vol, &dir, &spot, hdr.id, &pt.name);
	if (r) {
		if (obj_hdr_write(vol, &old))
			vol->by_name = 1;
		return r;
	}
	r = remove_entry(vol, data_id, slot);
	if (r)
		vol->by_name = 1;
	return r;
}

int sieffs_stat(sieffs_volume_t *vol, const char *path, sieffs_stat_t *st) {
	path_t p;
	sieffs_hdr_t hdr;
	int r;
	if (!vol || !vol->flash || !st)
		return SIEFFS_ERR_INVAL;
	r = resolve(vol, path, &p);
	if (r == SIEFFS_ERR_ISDIR) {
		/* The root. */
		r = obj_hdr_read(vol, ROOT_ID, &hdr);
	} else if (!r) {
		r = lookup(vol, &p, &hdr, NULL, NULL, NULL);
	}
	if (r)
		return r;
	st->size = hdr.size;
	st->time = hdr.time;
	st->attributes = hdr.attr;
	st->name[0] = 0;
	if (hdr.id != ROOT_ID)
		nm_to_utf8(hdr.name.units, hdr.name.len, st->name, sizeof st->name);
	return SIEFFS_OK;
}

static int change_header(sieffs_volume_t *vol, const char *path, uint32_t time, uint16_t attr, int what) {
	path_t p;
	sieffs_hdr_t hdr;
	int r = st_writable(vol);
	if (r)
		return r;
	if ((r = resolve(vol, path, &p)) || (r = lookup(vol, &p, &hdr, NULL, NULL, NULL)))
		return r;
	/* Whether it is a directory, and the root's mark, are what the header is, not attributes to set:
	 * a directory made a file leaves its entries to the next mount to delete. */
	if (what)
		hdr.attr = (uint16_t)((attr & ~(ATTR_DIR | 0x8000u)) | (hdr.attr & (ATTR_DIR | 0x8000u)));
	else
		hdr.time = time;
	return obj_hdr_write(vol, &hdr);
}

int sieffs_set_time(sieffs_volume_t *vol, const char *path, uint32_t fat_time) {
	return change_header(vol, path, fat_time, 0, 0);
}

int sieffs_set_attr(sieffs_volume_t *vol, const char *path, uint16_t attributes) {
	return change_header(vol, path, 0, attributes, 1);
}

int sieffs_opendir(sieffs_volume_t *vol, const char *path, sieffs_dir_t *dir) {
	path_t p;
	sieffs_hdr_t hdr;
	dir_it_t it;
	int r;
	if (!vol || !vol->flash || !dir)
		return SIEFFS_ERR_INVAL;
	r = resolve(vol, path, &p);
	if (r == SIEFFS_ERR_ISDIR) {
		hdr.id = ROOT_ID;
		r = obj_hdr_read(vol, ROOT_ID, &hdr);
	} else if (!r) {
		r = lookup(vol, &p, &hdr, NULL, NULL, NULL);
	}
	if (r)
		return r;
	if (!is_dir(&hdr))
		return SIEFFS_ERR_NOTDIR;
	if ((r = dir_start(vol, &hdr, &it)))
		return r;
	dir->vol = vol;
	dir->id = hdr.id;
	dir->data_id = it.data_id;
	dir->next_part = it.next_part;
	dir->entry = it.entry;
	dir->open = 1;
	dir->gen = vol->gen;
	dir->incarnation = st_reader_tag(vol, hdr.id, 1);
	return SIEFFS_OK;
}

/* The entries one by one, each read by itself: an entry costs a read, not its record's. */
int sieffs_readdir(sieffs_dir_t *dir, sieffs_dirent_t *entry) {
	sieffs_hdr_t hdr;
	rec_loc_t loc;
	uint32_t located = ID_NONE;
	int r;
	if (!dir || dir->open != 1 || !entry || !handle_live(dir->vol, dir->gen))
		return SIEFFS_ERR_INVAL;
	if (dir->incarnation != st_reader_tag(dir->vol, dir->id, 0))
		return SIEFFS_ERR_NOENT;
	for (uint32_t records = 0;;) {
		uint8_t e[ENTRY_SIZE];
		uint32_t id;
		if (dir->entry >= DIR_ENTRIES) {
			uint8_t part[PART_SIZE];
			if (dir->next_part == ID_NONE)
				return 0;
			if (dir->next_part > ID_MAX || ++records > 0x10000 || st_locate(dir->vol, dir->next_part, &loc) ||
			    loc.size != PART_SIZE || st_read_record(dir->vol, &loc, 0, part, PART_SIZE) ||
			    get32(part) != dir->next_part)
				return SIEFFS_ERR_IO;
			dir->data_id = dir->next_part + 1;
			dir->next_part = get32(part + 8);
			dir->entry = 0;
		}
		if (located != dir->data_id) {
			if (st_locate(dir->vol, dir->data_id, &loc) || loc.size != DIR_RECORD)
				return SIEFFS_ERR_IO;
			located = dir->data_id;
		}
		if (st_read_record(dir->vol, &loc, dir->entry * ENTRY_SIZE, e, ENTRY_SIZE))
			return SIEFFS_ERR_IO;
		dir->entry++;
		id = get32(e);
		/* A hash cleared to 0 is a free slot to the firmware (D3): a clear that stopped half way. */
		if (id > ID_MAX || id < FIRST_ID || get32(e + 4) == 0xFFFF0000u)
			continue;
		/* A header that is not there, or is no header, is no file; one that did not read may be. */
		r = obj_hdr_read(dir->vol, id, &hdr);
		if (r == SIEFFS_ERR_NOENT || r == SIEFFS_ERR_INVAL)
			continue;
		if (r)
			return r;
		/* A rename's old entry, beside the new one a cut left it with (D1). */
		if (entry_stale(dir->vol, dir->id, get32(e + 4), &hdr))
			continue;
		nm_to_utf8(hdr.name.units, hdr.name.len, entry->name, sizeof(entry->name));
		entry->size = hdr.size;
		entry->attributes = hdr.attr;
		entry->is_dir = is_dir(&hdr);
		return 1;
	}
}

int sieffs_closedir(sieffs_dir_t *dir) {
	if (!dir || dir->open != 1)
		return SIEFFS_ERR_INVAL;
	dir->open = 0;
	return SIEFFS_OK;
}

/* Budget a data record and a part per piece. Find the largest final piece that
 * fits the remainder, including the ELKA layout's stepped record costs. */
static uint32_t payload_bytes(const sieffs_volume_t *vol, uint32_t room) {
	uint32_t piece = vol->chunk_size, part = st_cost(vol, PART_SIZE);
	uint32_t cost = st_cost(vol, piece) + part;
	uint32_t whole = room / cost, lo = 0, hi = piece;
	room %= cost;
	while (lo + 1 < hi) {
		uint32_t mid = lo + (hi - lo) / 2;
		if (st_cost(vol, mid) + part <= room)
			lo = mid;
		else
			hi = mid;
	}
	return whole * piece + lo;
}

void sieffs_statvfs(const sieffs_volume_t *vol, uint32_t *total, uint32_t *free_bytes) {
	uint32_t limit = vol && vol->flash ? st_data_limit(vol) : 0;
	if (total)
		*total = limit ? payload_bytes(vol, limit) : 0;
	if (free_bytes)
		*free_bytes = limit && limit > vol->total_bytes ? payload_bytes(vol, limit - vol->total_bytes) : 0;
}

/*
 * What a number of bytes holds once its pieces' parts are taken off: a part, and the two index
 * entries of the part and of the piece, for every piece and one more.
 */
static uint32_t less_parts(uint32_t bytes, uint32_t piece, uint32_t part) {
	uint32_t unit = part + 2 * 16;
	uint32_t taken = (bytes / (piece + unit) + 1) * unit;
	return bytes > taken ? bytes - taken : 0;
}

/*
 * As the firmware reckons a volume over OBEX (F13): of the blocks but one, less 32 bytes each,
 * a reserve is taken, of 4 % or a piece for every block and two more, whichever is more but no
 * more than a block, and of a file of the largest record. What is left without the parts is the
 * capacity. The free space is the room the blocks but one leave for records, less what the valid
 * records take up, the reserve and the parts. Found on the EL71 and the S75, both of 2048 byte
 * pieces.
 */
void sieffs_obex_space(const sieffs_volume_t *vol, uint32_t *total, uint32_t *free_bytes) {
	uint32_t piece, part = 12, tail = 0x134, largest = 0x1FFFC, block, blocks, room, less_one, usable, share, pieces;
	uint32_t reserve, left, rest;
	if (!vol || !vol->flash) {
		/* Not mounted: nothing. */
		if (total)
			*total = 0;
		if (free_bytes)
			*free_bytes = 0;
		return;
	}
	piece = vol->chunk_size;
	block = vol->flash->block_size;
	blocks = vol->nformatted;
	room = block - (vol->layout == SIEFFS_LAYOUT_ELKA ? 2 * ELKA_UNIT : 32u);   /* as vol->capacity counts it */
	less_one = blocks > 1 ? blocks - 1 : 0;
	usable = (block - 32u) * less_one;
	share = usable / 25;
	pieces = piece * (blocks + 2);
	reserve = pieces > block || share < pieces ? pieces > share ? pieces : share : share > block ? block : share;
	left = room * less_one;
	reserve += (largest / piece + 2) * (piece + part) + tail;
	if (total)
		*total = usable > reserve ? less_parts(usable - reserve, piece, part) : 0;
	/* The valid records can take up more than the room, a volume filled past its reserve. */
	rest = left > vol->total_bytes ? left - vol->total_bytes : 0;
	if (free_bytes)
		*free_bytes = rest > reserve && less_parts(rest - reserve, piece, part) > tail ?
			              less_parts(rest - reserve, piece, part) - tail : 0;
}

int sieffs_gc(sieffs_volume_t *vol, uint32_t keep) {
	int r = st_writable(vol), reclaimed = 0;
	if (r)
		return r;
	for (;;) {
		uint32_t with_dead = 0;
		for (uint32_t bi = 0; bi < vol->flash->nblocks; bi++)
			with_dead += (vol->blocks[bi].flags & SIEFFS_BF_FORMATTED) && vol->blocks[bi].dead_bytes ? 1 : 0;
		if (with_dead <= keep)
			break;
		r = st_gc(vol);
		if (r)
			break;
		reclaimed++;
	}
	return r && r != SIEFFS_ERR_NOSPC ? r : reclaimed;
}
