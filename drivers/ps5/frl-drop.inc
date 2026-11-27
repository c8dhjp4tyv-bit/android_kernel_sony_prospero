/* SPDX-License-Identifier: GPL-2.0-only */
/* Callers hold frl_state_lock. */
struct frl_drop_state {
	struct ps5_hdmi_plan last, pending, strike;
	struct frl_failure_cache saved;
	unsigned long started, retry_started;
	u32 crc, pending_crc, strike_crc, generation;
	u32 starts, last_count, strike_count;
	bool last_valid, pending_valid, second, strike_valid, retry_valid;
};

static struct frl_drop_state frl_drop;

static void frl_drop_reset(void)
{
	lockdep_assert_held(&frl_state_lock);
	memset(&frl_drop, 0, sizeof(frl_drop));
}

static bool frl_drop_same_plan(const struct ps5_hdmi_plan *a,
			       const struct ps5_hdmi_plan *b)
{
	return frl_recovery_same_mode(&a->mode, &b->mode) &&
	       a->config.format == b->config.format && a->config.bpc == b->config.bpc &&
	       a->config.limited == b->config.limited &&
	       a->hdr == b->hdr && a->bt2020 == b->bt2020;
}

/* Repeated starts in one reconnect count once. */
static u32 frl_drop_note_start(const struct ps5_hdmi_plan *plan, u32 crc,
			       u32 generation, unsigned long started)
{
	u32 count;

	lockdep_assert_held(&frl_state_lock);
	if (frl_drop.strike_valid && frl_drop.retry_valid && frl_drop.last_count == frl_drop.starts &&
	    frl_drop.last_count == frl_drop.strike_count + 1 &&
	    frl_drop.generation == generation && frl_drop.crc == crc &&
	    frl_drop.strike_crc == crc &&
	    frl_drop_same_plan(plan, &frl_drop.last) &&
	    frl_drop_same_plan(plan, &frl_drop.strike) &&
	    jiffies_to_msecs(started - frl_drop.retry_started) <= READ_ONCE(frl_drop_ms))
		frl_drop.strike_count = frl_drop.last_count;
	frl_drop.last_valid = false;
	count = ++frl_drop.starts;
	if (frl_drop.strike_valid && !frl_drop.retry_valid &&
	    count == frl_drop.strike_count + 1) {
		frl_drop.retry_started = started;
		frl_drop.retry_valid = true;
	}
	return count;
}

/* Called before unplug clears the failure cache. */
static unsigned int frl_drop_note_unplug(unsigned int window, unsigned int *since)
{
	lockdep_assert_held(&frl_state_lock);
	if (!window) {
		frl_drop_reset();
		return 0;
	}
	if (!frl_drop.last_valid) {
		if (!frl_drop.pending_valid)
			frl_drop.strike_valid = false;
		return 0;
	}
	frl_drop.last_valid = false;
	*since = jiffies_to_msecs(jiffies - frl_drop.started);
	if (!frl_edid_valid || !READ_ONCE(frl_output_active) || *since > window) {
		frl_drop.pending_valid = false;
		frl_drop.strike_valid = false;
		return 0;
	}
	frl_drop.pending = frl_drop.last;
	frl_drop.pending_crc = frl_drop.crc;
	frl_drop.saved = frl_failures;
	frl_drop.pending_valid = true;
	frl_drop.second = frl_drop.strike_valid &&
		frl_drop.strike_crc == frl_drop.crc &&
		frl_drop.last_count == frl_drop.strike_count + 1 &&
		frl_drop_same_plan(&frl_drop.last, &frl_drop.strike);
	if (!frl_drop.second) {
		frl_drop.strike = frl_drop.last;
		frl_drop.strike_crc = frl_drop.crc;
		frl_drop.strike_count = frl_drop.last_count;
		frl_drop.strike_valid = true;
		frl_drop.retry_valid = false;
	}
	return frl_drop.second ? 2 : 1;
}

/* Only when the same EDID returns. */
static bool frl_drop_note_edid(bool valid, u32 crc)
{
	lockdep_assert_held(&frl_state_lock);
	if (!READ_ONCE(frl_drop_ms) || !valid ||
	    (frl_drop.pending_valid && crc != frl_drop.pending_crc) ||
	    (frl_drop.strike_valid && crc != frl_drop.strike_crc)) {
		frl_drop_reset();
		return false;
	}
	if (!frl_drop.pending_valid)
		return false;
	frl_drop.pending_valid = false;
	frl_failures = frl_drop.saved;
	if (!frl_drop.second)
		return false;
	frl_drop.strike_valid = false;
	if (!READ_ONCE(frl_recovery) || !frl_failure_add(&frl_failures, &frl_drop.pending))
		frl_failed = true;
	return true;
}
