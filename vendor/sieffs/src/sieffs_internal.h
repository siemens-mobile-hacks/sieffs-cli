/* SPDX-License-Identifier: MIT */
/* What the driver's sources share. The numbers in comments are doc/stock-ffs.md's. */
#ifndef SIEFFS_INTERNAL_H
#define SIEFFS_INTERNAL_H

#include "sieffs.h"

#ifndef NULL
#define NULL ((void *)0)
#endif

/* The states of a FIT entry and of a block's header (F2, W1). */
#define F_FREE     0xFFFFFFFFu
#define F_VALID    0xFFFFFFC0u
#define F_DELETED  0xFFFFFF00u
#define F_WRITING  0xFFFFFFFCu
#define F_MID      0xFFFFFFF0u

#define REC_MAX      4096u  /* the largest record the driver writes or moves */
#define HDR_SIZE     28u
#define PART_SIZE    12u
#define ENTRY_SIZE   8u
#define DIR_RECORD   256u
#define DIR_ENTRIES  32u
#define ID_NONE      0xFFFFFFFFu
#define ID_MAX       0xFFFEu
#define PATH_DEPTH   64u    /* the directories a path goes through, at most */

#define REACHED   0x80000000u  /* in an index value: reached from the root (obj_check) */
#define EXPANDED  0x40000000u  /* and what it leads to marked */
#define MAX_BLOCKS 1024u

/* The tests' count of the driver's work that reads no flash: blocks looked at to place or reclaim
 * a record, slots of the index probed (tests/test_sieffs.c, "perf"). Nothing in other builds. */
#ifdef SIEFFS_COUNT_WORK
extern unsigned long sieffs_work;
#define WORK(n) (sieffs_work += (n))
#else
#define WORK(n) ((void)0)
#endif

#define ROOT_ID   10u
#define CONFIG_ID 0u
#define FIRST_ID  12u  /* the first id the driver gives out: 0 to 11 are the firmware's own */

#define ATTR_READONLY 0x0001
#define ATTR_HIDDEN   0x0002
#define ATTR_SYSTEM   0x0004
#define ATTR_DIR      0x0010
#define ATTR_ARCHIVE  0x0020

/* ELKA (F3). */
#define ELKA_UNIT        32u
#define ELKA_DATA        16u
#define ELKA_INLINE_MAX  0x200u
#define ELKA_REGION      0x400u
#define ELKA_FIT_FIRST(bs) ((bs) - 2u * ELKA_UNIT)

/* SGOLD2: a 16 byte header, the data after it, 16 byte FIT entries from the end. */
#define SG2_FIT_FIRST(bs) ((bs) - 16u)

/* Offsets in the scratch (sieffs_scratch_size()). */
#define SCRATCH_REC     0u          /* REC_MAX bytes: the record being composed or moved */
#define SCRATCH_IMAGE   REC_MAX     /* 2048 bytes: an inline image, a header, bytes being patched */
#define SCRATCH_IN      (2u * REC_MAX)   /* the bytes a write was given, while a reclaim uses the rest */
#define SCRATCH_SIZE    (3u * REC_MAX + 64u)

/* Whether a handle opened at generation gen is of the volume as it is mounted now: a format or an
 * unmount since closes it. */
static inline int handle_live(const sieffs_volume_t *vol, uint32_t gen) {
	return vol && vol->flash && vol->gen == gen;
}

/* Where a record is. */
typedef struct rec_loc {
	uint32_t block;
	uint32_t fit;    /* the offset of its FIT entry in the block */
	uint32_t size;
	uint32_t data;   /* the offset of its data area part in the block */
	uint32_t id;     /* set by st_locate() */
} rec_loc_t;

/* A name as the firmware keeps it: UTF-16, without a terminator (F5). */
typedef struct sieffs_name {
	uint16_t len;
	uint16_t units[SIEFFS_NAME_MAX];
} sieffs_name_t;

/* The header of a file or a directory (F5). */
typedef struct sieffs_hdr {
	uint32_t id;
	uint32_t next;    /* the first part's id, ID_NONE when the chain is one record */
	uint32_t parent;
	uint32_t size;
	uint32_t time;
	uint16_t attr;
	sieffs_name_t name;
} sieffs_hdr_t;

/* A directory's records of entries being read. */
typedef struct dir_it {
	const sieffs_volume_t *vol;
	uint8_t rec[DIR_RECORD];
	uint32_t data_id;   /* the record whose entries are in rec */
	uint32_t part;      /* the record whose next leads to the record after it: the header or a part */
	uint32_t next_part; /* the part after it, ID_NONE at the chain's end */
	uint32_t entry;     /* the next entry of rec */
	uint32_t records;   /* read so far: a chain that loops ends */
	int err;            /* the chain ended in a record that could not be read */
} dir_it_t;

/* Where a new entry can go in a directory, as a walk of its entries finds it (dir_add_at()). */
typedef struct dir_spot {
	uint32_t free_data, free_slot; /* the first entry never written; free_data ID_NONE for none */
	uint32_t reuse_data;           /* else the first record with cleared entries to free (D3) */
	uint32_t last;                 /* else the chain's last record, which a new part hangs from */
	int whole;                     /* the walk read the chain to its end */
} dir_spot_t;

/* The last name of a path, and the directory it is in. */
typedef struct path {
	uint32_t dir;
	sieffs_name_t name;
} path_t;

/* sieffs_store.c */
int st_read(const sieffs_volume_t *vol, uint32_t off, void *buf, uint32_t len);
int st_program(sieffs_volume_t *vol, uint32_t off, const void *buf, uint32_t len);
int st_locate(const sieffs_volume_t *vol, uint32_t id, rec_loc_t *loc);
uint32_t st_cost(const sieffs_volume_t *vol, uint32_t size);
uint32_t st_data_limit(const sieffs_volume_t *vol);
uint32_t st_fit_size(const sieffs_volume_t *vol, uint32_t size);
int st_scan(sieffs_volume_t *vol, int fix);
/* The upper half of an occupied key is available for a reader tag. */
static inline uint32_t index_id(uint32_t key) {
	return key == ID_NONE ? ID_NONE : key & 0xFFFFu;
}

uint32_t st_reader_tag(sieffs_volume_t *vol, uint32_t id, int assign);
int st_note_entry(sieffs_volume_t *vol, uint32_t id);
int st_index_get(const sieffs_volume_t *vol, uint32_t id, rec_loc_t *loc);
int st_index_put(sieffs_volume_t *vol, uint32_t id, const rec_loc_t *loc);
void st_index_remove(sieffs_volume_t *vol, uint32_t id);
int st_repair_blocks(sieffs_volume_t *vol);
int st_read_record(const sieffs_volume_t *vol, const rec_loc_t *loc, uint32_t off, void *buf, uint32_t len);
int st_write_record(sieffs_volume_t *vol, uint32_t id, const void *data, uint32_t len);
int st_delete_record(sieffs_volume_t *vol, const rec_loc_t *loc);
int st_patch_record(sieffs_volume_t *vol, const rec_loc_t *loc, uint32_t off, const void *data, uint32_t len);
int st_format_block(sieffs_volume_t *vol, uint32_t block, int count_up);
int st_format_all(sieffs_volume_t *vol);
int st_gc(sieffs_volume_t *vol);
int st_writable(const sieffs_volume_t *vol);
int st_mark(sieffs_volume_t *vol, uint32_t id, uint32_t bits);
int st_marked(const sieffs_volume_t *vol, uint32_t id);
void st_unmark_all(sieffs_volume_t *vol);
int obj_check(sieffs_volume_t *vol, int fix);

/* sieffs_name.c */
int nm_from_utf8(const char *utf8, sieffs_name_t *name);
int nm_from_utf8_n(const char *utf8, uint32_t len, sieffs_name_t *name);
void nm_to_utf8(const uint16_t *units, uint32_t len, char *utf8, uint32_t cap);
uint16_t nm_fold(uint16_t c);
uint16_t nm_hash(const uint16_t *units, uint32_t len);
int nm_equal(const uint16_t *a, uint32_t alen, const uint16_t *b, uint32_t blen);
int nm_identical(const sieffs_name_t *a, const sieffs_name_t *b);
int obj_valid_name(const sieffs_name_t *name);

/* sieffs_object.c */
int obj_hdr_read(const sieffs_volume_t *vol, uint32_t id, sieffs_hdr_t *hdr);
int obj_hdr_write(sieffs_volume_t *vol, const sieffs_hdr_t *hdr);
uint32_t obj_new_id(sieffs_volume_t *vol);
/* The data record of a chain's piece (from 0): follows the parts. ID_NONE past the end. */
uint32_t obj_piece_record(const sieffs_volume_t *vol, const sieffs_hdr_t *hdr, uint32_t piece, uint32_t *part_id);
int obj_records_delete(sieffs_volume_t *vol, const sieffs_hdr_t *hdr);
int is_dir(const sieffs_hdr_t *hdr);
int dir_load(dir_it_t *it, uint32_t data_id);
int dir_start(const sieffs_volume_t *vol, const sieffs_hdr_t *dir, dir_it_t *it);
int dir_next(dir_it_t *it, uint32_t *data_id, uint32_t *slot);
int entry_taken(const dir_it_t *it, uint32_t slot);
int entry_stale(const sieffs_volume_t *vol, uint32_t dir_id, uint32_t word, const sieffs_hdr_t *hdr);
int dir_find(const sieffs_volume_t *vol, const sieffs_hdr_t *dir, const sieffs_name_t *name, uint32_t *data_id,
             uint32_t *slot, uint32_t *child, dir_spot_t *spot);
int dir_empty(const sieffs_volume_t *vol, const sieffs_hdr_t *dir);
int dir_add(sieffs_volume_t *vol, sieffs_hdr_t *dir, uint32_t child, const sieffs_name_t *name);
int dir_add_at(sieffs_volume_t *vol, sieffs_hdr_t *dir, const dir_spot_t *spot, uint32_t child, const sieffs_name_t *name);
int entry_write(sieffs_volume_t *vol, uint32_t data_id, uint32_t slot, uint32_t id, const sieffs_name_t *name);
int remove_entry(sieffs_volume_t *vol, uint32_t data_id, uint32_t slot);
int resolve(sieffs_volume_t *vol, const char *path, path_t *p);
int lookup(sieffs_volume_t *vol, const path_t *p, sieffs_hdr_t *hdr, uint32_t *data_id, uint32_t *slot, dir_spot_t *spot);
int create(sieffs_volume_t *vol, const path_t *p, uint16_t attr, sieffs_hdr_t *hdr);
int pending_name(const sieffs_volume_t *vol, uint32_t dir, const sieffs_name_t *name);
int remove_object(sieffs_volume_t *vol, uint32_t data_id, uint32_t slot, const sieffs_hdr_t *hdr);
/* sieffs_flush() */
int obj_flush(sieffs_file_t *file);
int obj_close(sieffs_file_t *file);
void obj_hint_get(sieffs_file_t *file);

extern const uint16_t sieffs_hash_table[64];
extern const int16_t sieffs_case_folding[][4];
extern const uint16_t sieffs_case_folding_n;

#endif
