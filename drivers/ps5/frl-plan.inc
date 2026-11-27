/* SPDX-License-Identifier: GPL-2.0-only */

struct frl_caps {
	u32 dp_kbps;
	u32 generation;
	u32 tmds_khz;
	u8 sink_rate;
	u8 converter_rate;
	u8 formats;
	u16 rgb_depths;
	u16 y444_depths;
	u16 y420_depths;
	u16 failed_candidates;
	bool prefer420;
	u8 preferred_format;
	bool limited;
	bool scrambling;
	bool enabled;
};

/* Character/line accounting follows AMD's uncompressed FRL capacity model. */
static bool frl_capacity(const struct drm_display_mode *mode, u8 format, u8 bpc,
			 u8 rate, u32 *required_kbps, u32 *capacity_kbps)
{
	static const u8 lanes[] = { 0, 3, 3, 4, 4, 4, 4 };
	static const u8 gbps[] = { 0, 3, 6, 6, 8, 10, 12 };
	u64 clock, chars, available, overhead, audio, blank, active, free, savings;
	u64 capacity, active_ps, blank_ps, reference_ps, borrowed, average;
	u32 numerator, denominator;

	if (!rate || rate > 6 || mode->clock <= 0 || mode->clock > 2000000 ||
	    mode->hdisplay <= 0 || mode->htotal <= mode->hdisplay ||
	    mode->htotal > 65535 || (bpc != 8 && bpc != 10 && bpc != 12))
		return false;
	switch (format) {
	case PS5_HDMI_RGB:
	case PS5_HDMI_444:
		numerator = bpc;
		denominator = 8;
		break;
	case PS5_HDMI_422:
		/* HDMI packs 4:2:2 in 12-bit containers even at 8/10 bpc. */
		numerator = denominator = 1;
		break;
	case PS5_HDMI_420:
		numerator = bpc;
		denominator = 16;
		break;
	default:
		return false;
	}
	/* Pixel +0.5%, link -300 ppm, superblock/FEC/map overhead +0.3%. */
	clock = DIV_ROUND_UP_ULL((u64)mode->clock * 1005, 1000);
	overhead = DIV_ROUND_UP_ULL((u64)(lanes[rate] * 10 + 345) * 1000000,
				   10 * (2040 + lanes[rate])) + 3000;
	chars = (u64)gbps[rate] * 1000000 * lanes[rate] * 9997;
	capacity = div64_u64(chars * (1000000 - overhead), 180000000000ULL);
	chars = div64_u64(chars * mode->htotal, clock * 180000);
	available = div64_u64(chars * (1000000 - overhead), 1000000);
	/* Reserve eight-channel 192 kHz LPCM plus ACR and audio tolerance. */
	audio = DIV_ROUND_UP_ULL(195195ULL * mode->htotal, clock * 1000);
	blank = DIV_ROUND_UP_ULL((u64)(mode->htotal - mode->hdisplay) * numerator,
				 denominator);
	active = DIV_ROUND_UP_ULL((u64)mode->hdisplay * numerator, denominator);
	if (blank < 32 * (1 + audio))
		return false;
	free = blank > 32 * (1 + audio) + 7 ? blank - 32 * (1 + audio) - 7 : 0;
	savings = free * 7 / 8;
	savings = savings > 4 ? savings - 4 : 0;
	chars = DIV_ROUND_UP_ULL(active * 3, 2) + blank - savings;
	if (!capacity || chars > available)
		return false;
	/* Check scheduling against the 400-tribyte borrowing limit. */
	active_ps = DIV_ROUND_UP_ULL(DIV_ROUND_UP_ULL(active * 3, 2) * 1000000000,
				    capacity);
	blank_ps = DIV_ROUND_UP_ULL(blank * 1000000000, capacity);
	reference_ps = div64_u64((u64)(mode->htotal - mode->hdisplay) * 1000000000, clock);
	if (blank_ps > reference_ps)
		return false;
	reference_ps = div64_u64((u64)mode->hdisplay * 1000000000, clock);
	average = DIV_ROUND_UP_ULL(clock * (active + blank), mode->htotal);
	borrowed = active_ps > reference_ps ? active_ps - reference_ps : 0;
	if (DIV_ROUND_UP_ULL(borrowed * average, 1000000000) > 400)
		return false;
	*required_kbps = DIV_ROUND_UP_ULL(chars * 16 * clock, mode->htotal);
	*capacity_kbps = capacity * 16;
	return true;
}

static bool frl_profile_config(const struct drm_display_mode *mode,
			       struct ps5_hdmi_frl_config *config)
{
	if (drm_match_cea_mode(mode) == 97) {
		*config = (struct ps5_hdmi_frl_config) {
			.vic = 97, .selector = 6, .min_rate = 4,
		};
		return true;
	}
	return frl_mode_config(mode, 10, config);
}

/* 4:2:0 carries one chroma pair for each 2x2 pixel block. */
static bool frl_420_aligned(const struct drm_display_mode *mode)
{
	return !(mode->hdisplay & 1) && !(mode->hsync_start & 1) &&
	       !(mode->hsync_end & 1) && !(mode->htotal & 1) &&
	       !(mode->vdisplay & 1);
}

static u64 frl_dp_kbps(const struct drm_display_mode *mode, u8 format, u8 bpc)
{
	u64 bits = (u64)mode->clock * bpc;

	if (format == PS5_HDMI_420)
		return DIV_ROUND_UP_ULL(bits * 3, 2);
	return bits * (format == PS5_HDMI_422 ? 2 : 3);
}

static bool frl_plan_valid(const struct ps5_hdmi_plan *plan)
{
	struct ps5_hdmi_frl_config profile;
	const struct ps5_hdmi_frl_config *config = &plan->config;
	u64 dp;

	if (plan->mode.clock <= 0 || !frl_profile_config(&plan->mode, &profile) ||
	    config->vic != profile.vic || config->selector != profile.selector ||
	    config->min_rate != profile.min_rate || config->format > PS5_HDMI_420 ||
	    plan->input_format != config->format || plan->output_format != config->format ||
	    (config->bpc != 8 && config->bpc != 10 && config->bpc != 12) ||
	    (plan->hdr && (config->bpc < 10 ||
			   plan->metadata.eotf != HDMI_EOTF_SMPTE_ST2084)) ||
	    (config->format != PS5_HDMI_RGB && !config->limited))
		return false;
	if (config->format == PS5_HDMI_420 && !frl_420_aligned(&plan->mode))
		return false;
	if (config->vic != 97 && config->format != PS5_HDMI_420 &&
	    (config->format != PS5_HDMI_422 || config->bpc > 10))
		return false;
	dp = frl_dp_kbps(&plan->mode, config->format, config->bpc);
	return dp <= 25920000 && dp == config->dp_kbps;
}

/* Prefer full chroma and depth, retaining the existing legal TMDS paths. */
static enum ps5_hdmi_plan_status
frl_select_plan(const struct drm_display_mode *mode, const struct frl_caps *caps,
		unsigned int max_bpc, const struct hdmi_drm_infoframe *metadata,
		bool bt2020, struct ps5_hdmi_plan *plan)
{
	struct ps5_hdmi_plan candidate = { .mode = *mode };
	enum ps5_hdmi_plan_status reason = PS5_HDMI_PLAN_FORMAT;
	u64 dp;
	u8 rate, bpc, format, index, minimum = metadata ? 10 : 8;
	u8 order[4] = { PS5_HDMI_RGB, PS5_HDMI_444, PS5_HDMI_422, PS5_HDMI_420 };

	if (!caps->enabled)
		return PS5_HDMI_PLAN_BACKEND;
	if (caps->sink_rate > 6 || caps->converter_rate > 4)
		return PS5_HDMI_PLAN_HDMI;
	if (mode->clock <= 0 || !frl_profile_config(mode, &candidate.config))
		return PS5_HDMI_PLAN_TIMING;
	if (max_bpc < minimum || (metadata && metadata->eotf != HDMI_EOTF_SMPTE_ST2084))
		return PS5_HDMI_PLAN_DEPTH;
	if (caps->preferred_format == PS5_HDMI_444) {
		order[0] = PS5_HDMI_444;
		order[1] = PS5_HDMI_422;
		order[2] = PS5_HDMI_RGB;
	}
	if (caps->prefer420) {
		memmove(order + 1, order, 3);
		order[0] = PS5_HDMI_420;
	}
	for (index = 0; index < ARRAY_SIZE(order); index++) {
		format = order[index];
		if (candidate.config.vic != 97 && format != PS5_HDMI_422 && format != PS5_HDMI_420)
			continue;
		if (format == PS5_HDMI_420 && !frl_420_aligned(mode))
			continue;
		if (!(caps->formats & BIT(format)))
			continue;
		reason = PS5_HDMI_PLAN_DEPTH;
		for (bpc = max_bpc >= 12 ? 12 : max_bpc >= 10 ? 10 : 8;
		     bpc >= minimum; bpc -= 2) {
			if (caps->failed_candidates & frl_failure_bit(format, bpc))
				continue;
			if (candidate.config.vic != 97 && format != PS5_HDMI_420 && bpc > 10)
				continue;
			if (format == PS5_HDMI_RGB && !(caps->rgb_depths & BIT(bpc)))
				continue;
			if (format == PS5_HDMI_444 && !(caps->y444_depths & BIT(bpc)))
				continue;
			if (format == PS5_HDMI_420 && !(caps->y420_depths & BIT(bpc)))
				continue;
			dp = frl_dp_kbps(mode, format, bpc);
			if (dp > caps->dp_kbps) {
				reason = PS5_HDMI_PLAN_DP;
				continue;
			}
			candidate.rate_mask = 0;
			candidate.frl = format == PS5_HDMI_420 || candidate.config.vic != 97 ||
					(format != PS5_HDMI_422 && (format != PS5_HDMI_RGB || bpc > 8));
			if ((u32)mode->clock > caps->tmds_khz || (mode->clock > 340000 && !caps->scrambling))
				candidate.frl = true;
			if (!candidate.frl)
				goto selected;
			for (rate = candidate.config.min_rate;
			     rate <= min(caps->sink_rate, caps->converter_rate); rate++) {
				u32 required, capacity;

				if (!frl_capacity(mode, format, bpc, rate, &required, &capacity))
					continue;
				if (!candidate.rate_mask) {
					candidate.hdmi_kbps = required;
					candidate.hdmi_capacity_kbps = capacity;
				}
				candidate.rate_mask |= BIT(rate);
			}
			if (!candidate.rate_mask) {
				reason = PS5_HDMI_PLAN_HDMI;
				continue;
			}
selected:
			candidate.config.bpc = bpc;
			candidate.config.format = format;
			candidate.config.limited = format == PS5_HDMI_RGB ? caps->limited : true;
			candidate.config.dp_kbps = dp;
			candidate.input_format = format;
			candidate.output_format = format;
			candidate.generation = caps->generation;
			candidate.hdr = metadata != NULL;
			candidate.bt2020 = bt2020;
			if (metadata)
				candidate.metadata = *metadata;
			*plan = candidate;
			return PS5_HDMI_PLAN_OK;
		}
	}
	return reason;
}
