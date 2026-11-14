/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * EDID inputs for the 4K120 decision, and the decision itself. No IC access.
 */

/* YCbCr 4:2:2 in any CTA block. DRM keeps only the last block's flags. */
static bool edid_cta_ycbcr422(const u8 *edid, size_t size)
{
	size_t off;

	for (off = EDID_LENGTH; off + EDID_LENGTH <= size; off += EDID_LENGTH)
		if (edid[off] == 0x02 && edid[off + 3] & 0x10)
			return true;
	return false;
}

static bool edid_cta_ycbcr444(const u8 *edid, size_t size)
{
	size_t off;

	for (off = EDID_LENGTH; off + EDID_LENGTH <= size; off += EDID_LENGTH)
		if (edid[off] == 0x02 && edid[off + 3] & 0x20)
			return true;
	return false;
}

#define Y420_ONLY BIT(0)
#define Y420_ALSO BIT(1)
#define Y420_NORMAL BIT(2)

static u8 edid_svd_vic(u8 svd)
{
	return (svd <= 64 || (svd >= 129 && svd <= 192)) ? svd & 127 : svd;
}

/* A capability map indexes the VDBs in its own CTA extension. */
static void edid_cta_y420(const u8 *edid, size_t size, u8 modes[256])
{
	size_t off, i, j;

	memset(modes, 0, 256);
	if (size < EDID_LENGTH)
		return;
	size = min(size, (size_t)(edid[126] + 1) * EDID_LENGTH);
	for (off = EDID_LENGTH; off + EDID_LENGTH <= size; off += EDID_LENGTH) {
		const u8 *blk = edid + off;
		u8 vics[123], count = 0, sum = 0, end = blk[2];

		if (blk[0] != 2 || blk[1] < 3 || end < 4 || end > 127)
			continue;
		for (i = 0; i < EDID_LENGTH; i++)
			sum += blk[i];
		if (sum)
			continue;
		/* Validate the complete collection before granting any capabilities. */
		for (i = 4; i < end; i += 1 + (blk[i] & 31))
			if (i + 1 + (blk[i] & 31) > end)
				break;
		if (i != end)
			continue;
		for (i = 4; i < end; i += 1 + (blk[i] & 31)) {
			u8 tag = blk[i] >> 5, len = blk[i] & 31;

			if (tag == 2)
				for (j = 1; j <= len; j++) {
					u8 vic = edid_svd_vic(blk[i + j]);

					vics[count++] = vic;
					modes[vic] |= Y420_NORMAL;
				}
			if (tag == 7 && len >= 1 && blk[i + 1] == 0x0e)
				for (j = 2; j <= len; j++)
					modes[edid_svd_vic(blk[i + j])] |= Y420_ONLY;
		}
		for (i = 4; i < end; i += 1 + (blk[i] & 31)) {
			u8 len = blk[i] & 31;

			if (blk[i] >> 5 != 7 || len < 1 || blk[i + 1] != 0x0f)
				continue;
			for (j = 0; j < count; j++)
				if (len == 1 || (j / 8 < len - 1 &&
						blk[i + 2 + j / 8] & BIT(j % 8)))
					modes[vics[j]] |= Y420_ALSO;
		}
	}
	for (i = 0; i < 256; i++) {
		if (modes[i] & Y420_ONLY && modes[i] & Y420_NORMAL)
			modes[i] |= Y420_ALSO;
		modes[i] &= modes[i] & Y420_NORMAL ? Y420_ALSO : Y420_ONLY | Y420_ALSO;
	}
	modes[0] = 0;
}

/* Max_FRL_Rate and DSC_Max_FRL_Rate of the HF-VSDB or HF-SCDB, for the log. */
static void edid_hf_frl(const u8 *edid, size_t size, u8 *max_frl, u8 *dsc_frl)
{
	size_t off, i;

	*max_frl = *dsc_frl = 0;
	for (off = EDID_LENGTH; off + EDID_LENGTH <= size; off += EDID_LENGTH) {
		const u8 *blk = edid + off;
		u8 end = blk[2];

		if (blk[0] != 0x02 || end > EDID_LENGTH - 1)
			continue;
		for (i = 4; i < end; i += 1 + (blk[i] & 0x1f)) {
			u8 tag = blk[i] >> 5, len = blk[i] & 0x1f;
			bool vsdb, scdb;

			if (i + 1 + len > end)
				break;
			if (len < 7)
				continue;
			vsdb = tag == 3 && blk[i + 1] == 0xd8 && blk[i + 2] == 0x5d && blk[i + 3] == 0xc4;
			scdb = tag == 7 && blk[i + 1] == 0x79;
			if (!vsdb && !scdb)
				continue;
			/* Version is at +4 and Max_FRL_Rate at +7 in either block. */
			*max_frl = blk[i + 7] >> 4;
			if (len >= 12)
				*dsc_frl = blk[i + 12] >> 4;
			return;
		}
	}
}

/* ALLM in the HF-VSDB or HF-SCDB: bit 1 of the byte at +8 in either block. */
static bool edid_hf_allm(const u8 *edid, size_t size)
{
	size_t off, i;
	bool found = false;

	if (size < EDID_LENGTH)
		return false;
	size = min(size, (size_t)(edid[126] + 1) * EDID_LENGTH);
	for (off = EDID_LENGTH; off + EDID_LENGTH <= size; off += EDID_LENGTH) {
		const u8 *blk = edid + off;
		u8 end = blk[2], sum = 0;

		if (blk[0] != 2 || blk[1] < 3 || end < 4 || end > 127)
			continue;
		for (i = 0; i < EDID_LENGTH; i++)
			sum += blk[i];
		if (sum)
			continue;
		/* Validate the whole collection before trusting any capability in it. */
		for (i = 4; i < end; i += 1 + (blk[i] & 31))
			if (i + 1 + (blk[i] & 31) > end)
				break;
		if (i != end)
			continue;
		for (i = 4; i < end; i += 1 + (blk[i] & 31)) {
			u8 tag = blk[i] >> 5, len = blk[i] & 31;

			if ((tag == 3 && len >= 3 && blk[i + 1] == 0xd8 &&
			     blk[i + 2] == 0x5d && blk[i + 3] == 0xc4) ||
			    (tag == 7 && len >= 1 && blk[i + 1] == 0x79)) {
				if (len < 8 || !(blk[i + 8] & BIT(1)))
					return false;
				found = true;
			}
		}
	}
	return found;
}

/* HDMI VRR in the HF-VSDB or HF-SCDB: a nonzero VRRmax at +9 and +10. */
static bool edid_hf_vrr(const u8 *edid, size_t size)
{
	size_t off, i;

	if (size < EDID_LENGTH)
		return false;
	size = min(size, (size_t)(edid[126] + 1) * EDID_LENGTH);
	for (off = EDID_LENGTH; off + EDID_LENGTH <= size; off += EDID_LENGTH) {
		const u8 *blk = edid + off;
		u8 end = blk[2], sum = 0;

		if (blk[0] != 2 || blk[1] < 3 || end < 4 || end > 127)
			continue;
		for (i = 0; i < EDID_LENGTH; i++)
			sum += blk[i];
		if (sum)
			continue;
		for (i = 4; i < end; i += 1 + (blk[i] & 31))
			if (i + 1 + (blk[i] & 31) > end)
				break;
		if (i != end)
			continue;
		for (i = 4; i < end; i += 1 + (blk[i] & 31)) {
			u8 tag = blk[i] >> 5, len = blk[i] & 31;

			if (((tag == 3 && len >= 3 && blk[i + 1] == 0xd8 &&
			      blk[i + 2] == 0x5d && blk[i + 3] == 0xc4) ||
			     (tag == 7 && len >= 1 && blk[i + 1] == 0x79)) &&
			    len >= 10 && ((blk[i + 9] & 0xc0) || blk[i + 10]))
				return true;
		}
	}
	return false;
}

/* Manufacturer ID and product code, for the log. */
static void edid_vendor(const u8 *edid, char id[4], u16 *product)
{
	u16 v = edid[8] << 8 | edid[9];

	id[0] = '@' + (v >> 10 & 0x1f);
	id[1] = '@' + (v >> 5 & 0x1f);
	id[2] = '@' + (v & 0x1f);
	id[3] = '\0';
	*product = edid[10] | edid[11] << 8;
}

enum frl_reason {
	FRL_OK,
	FRL_NO_LANES,
	FRL_NO_422,
	FRL_FAILED,
	FRL_LOW_RATE,
};

static const char *const frl_reasons[] = {
	[FRL_OK] = "offered",
	[FRL_NO_LANES] = "withheld: the EDID has no FRL at 4 lanes x 8 Gbps",
	[FRL_NO_422] = "withheld: the EDID has no YCbCr 4:2:2",
	[FRL_FAILED] = "withheld: FRL setup failed on this connection (frl_failed)",
	[FRL_LOW_RATE] = "withheld: the IC reports an FRL rate below 4",
};

struct frl_inputs {
	u8 lanes, rate_per_lane;	/* from the EDID, as DRM parses it */
	bool ycbcr422, failed;
	u8 rate, rate_max;		/* EDID notification byte 0 bits 3:1, now and on this connection */
	u8 min_rate;		/* Zero keeps the original uncompressed rate-4 requirement. */
};

/*
 * The IC's reported FRL rate for this sink must be 4 or
 * more. Failed connections are withheld until unplug or an explicit reset
 * through frl_failed.
 */
static enum frl_reason frl_4k120_reason(const struct frl_inputs *in)
{
	static const u8 lanes[] = {0, 3, 3, 4, 4, 4, 4};
	static const u8 gbps[] = {0, 3, 6, 6, 8, 10, 12};
	u8 minimum = in->min_rate ?: 4;

	/* FLAVA3's uncompressed path is currently limited to FRL rate 4. */
	if (minimum > 4 || in->lanes > 4 || in->lanes < lanes[minimum] ||
	    in->rate_per_lane < gbps[minimum])
		return FRL_NO_LANES;
	if (!in->ycbcr422)
		return FRL_NO_422;
	if (in->failed)
		return FRL_FAILED;
	if (in->rate < minimum)
		return FRL_LOW_RATE;
	return FRL_OK;
}
