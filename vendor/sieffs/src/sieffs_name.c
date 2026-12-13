/* SPDX-License-Identifier: MIT */
/*
 * Names: UTF-16 as the firmware keeps them, found by their hash and compared after the case
 * folding the firmware applies (doc/stock-ffs.md, F8, D2). The driver's API takes UTF-8.
 */
#include "sieffs_internal.h"

static int forbidden(uint16_t c) {
	static const uint16_t bad[] = {'\\', '/', ':', '*', '?', '"', '<', '>', '|'};
	for (uint32_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
		if (c == bad[i])
			return 1;
	return 0;
}

/* Whether a name is one the firmware takes: not empty, not too long (F5), no control character
 * and none of the characters the firmware refuses (D2). */
int obj_valid_name(const sieffs_name_t *name) {
	if (!name->len || name->len > SIEFFS_NAME_MAX)
		return 0;
	for (uint32_t i = 0; i < name->len; i++) {
		uint16_t c = name->units[i];
		if (c < 0x20 || c == 0x7F || forbidden(c))
			return 0;
	}
	return 1;
}

/* UTF-8 to UTF-16: a unit per code point below 0x10000, a surrogate pair above. */
int nm_from_utf8_n(const char *utf8, uint32_t len, sieffs_name_t *name) {
	const uint8_t *s = (const uint8_t *)utf8;
	uint32_t n = 0, size = len;
	for (uint32_t i = 0; i < size;) {
		uint32_t c, rest, min;
		if (s[i] < 0x80) {
			c = s[i++];
			rest = 0;
			min = 0;
		} else if ((s[i] & 0xE0) == 0xC0) {
			c = s[i] & 0x1F;
			rest = 1;
			min = 0x80;
			i++;
		} else if ((s[i] & 0xF0) == 0xE0) {
			c = s[i] & 0x0F;
			rest = 2;
			min = 0x800;
			i++;
		} else if ((s[i] & 0xF8) == 0xF0) {
			c = s[i] & 0x07;
			rest = 3;
			min = 0x10000;
			i++;
		} else {
			return SIEFFS_ERR_INVAL;
		}
		while (rest--) {
			if (i >= size || (s[i] & 0xC0) != 0x80)
				return SIEFFS_ERR_INVAL;
			c = c << 6 | (s[i] & 0x3F);
			i++;
		}
		if (c < min)
			return SIEFFS_ERR_INVAL;   /* overlong */
		if ((c >= 0xD800 && c < 0xE000) || c > 0x10FFFF)
			return SIEFFS_ERR_INVAL;
		if (c >= 0x10000) {
			if (n + 2 > SIEFFS_NAME_MAX)
				return SIEFFS_ERR_NAMETOOLONG;
			c -= 0x10000;
			name->units[n++] = (uint16_t)(0xD800 | c >> 10);
			name->units[n++] = (uint16_t)(0xDC00 | (c & 0x3FF));
		} else {
			if (n + 1 > SIEFFS_NAME_MAX)
				return SIEFFS_ERR_NAMETOOLONG;
			name->units[n++] = (uint16_t)c;
		}
	}
	name->len = (uint16_t)n;
	return SIEFFS_OK;
}

int nm_from_utf8(const char *utf8, sieffs_name_t *name) {
	const uint8_t *s = (const uint8_t *)utf8;
	uint32_t len = 0;
	while (s[len])
		len++;
	return nm_from_utf8_n(utf8, len, name);
}

/* UTF-16 to UTF-8 into cap bytes, always closed; a unit that stands alone, a lone surrogate,
 * becomes U+FFFD as it would not be valid UTF-8. Writes nothing past the cap but the closing 0. */
void nm_to_utf8(const uint16_t *units, uint32_t len, char *utf8, uint32_t cap) {
	uint32_t o = 0;
	for (uint32_t i = 0; i < len; i++) {
		uint32_t c = units[i], need;
		if (c >= 0xD800 && c < 0xDC00 && i + 1 < len && units[i + 1] >= 0xDC00 && units[i + 1] < 0xE000)
			c = 0x10000 + ((c - 0xD800) << 10 | (units[++i] - 0xDC00));
		else if (c >= 0xD800 && c < 0xE000)
			c = 0xFFFD;
		need = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
		if (o + need + 1 > cap)
			break;
		if (need == 1) {
			utf8[o++] = (char)c;
		} else {
			for (uint32_t k = need - 1; k > 0; k--) {
				utf8[o + k] = (char)(0x80 | (c & 0x3F));
				c >>= 6;
			}
			utf8[o] = (char)((need == 2 ? 0xC0 : need == 3 ? 0xE0 : 0xF0) | c);
			o += need;
		}
	}
	utf8[o] = 0;
}

/* The last run from or below c: binary search over the runs, which are in order. */
uint16_t nm_fold(uint16_t c) {
	uint32_t low = 0, high = sieffs_case_folding_n;
	const int16_t *run;
	while (low < high) {
		uint32_t middle = (low + high) >> 1;
		if (c < (uint16_t)sieffs_case_folding[middle][0])
			high = middle;
		else
			low = middle + 1;
	}
	if (!low)
		return c;
	run = sieffs_case_folding[low - 1];
	/* The bounds are code units: the table keeps them in its signed type, beside the deltas. */
	if (c > (uint16_t)run[1] || (c - (uint16_t)run[0]) % run[2])
		return c;
	return (uint16_t)(c + run[3]);
}

/* The firmware's hash of a name: of its units, case folded (F8). */
uint16_t nm_hash(const uint16_t *units, uint32_t len) {
	uint32_t sum = 0, previous = 0;
	for (uint32_t i = 0; i < len; i++) {
		uint32_t c = nm_fold(units[i]);
		sum += sieffs_hash_table[c & 0x3F] ^ (c << (previous & 7));
		previous = c;
	}
	sum %= 64567;
	return (uint16_t)(sum ? sum : 1);
}

/* Whether two names are the same, case included. */
int nm_identical(const sieffs_name_t *a, const sieffs_name_t *b) {
	if (a->len != b->len)
		return 0;
	for (uint32_t i = 0; i < a->len; i++)
		if (a->units[i] != b->units[i])
			return 0;
	return 1;
}

/* Whether two names are the same name to the firmware. */
int nm_equal(const uint16_t *a, uint32_t alen, const uint16_t *b, uint32_t blen) {
	if (alen != blen)
		return 0;
	for (uint32_t i = 0; i < alen; i++)
		if (nm_fold(a[i]) != nm_fold(b[i]))
			return 0;
	return 1;
}
