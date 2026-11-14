/* SPDX-License-Identifier: MIT */

static void dm_ps5_recovery_release(struct kref *ref)
{
	kfree(container_of(ref, struct dm_ps5_recovery, ref));
}

static void dm_ps5_recovery_get(struct dm_ps5_recovery *recovery)
{
	if (recovery)
		kref_get(&recovery->ref);
}

static void dm_ps5_recovery_put(struct dm_ps5_recovery *recovery)
{
	if (recovery)
		kref_put(&recovery->ref, dm_ps5_recovery_release);
}

static u32 dm_ps5_mode_millihz(const struct drm_display_mode *mode)
{
	if (mode->clock <= 0 || mode->htotal <= 0 || mode->vtotal <= 0)
		return 0;
	return div64_u64((u64)mode->clock * 1000000,
			 (u64)mode->htotal * mode->vtotal);
}

static u16 dm_ps5_recovery_bit(const struct ps5_hdmi_plan *plan)
{
	if (plan->config.format > PS5_HDMI_420 ||
	    (plan->config.bpc != 8 && plan->config.bpc != 10 && plan->config.bpc != 12))
		return 0;
	return BIT(plan->config.format * 3 + (plan->config.bpc - 8) / 2);
}

static u16 dm_ps5_recovery_mask(const struct drm_connector_state *state,
			       const struct drm_display_mode *mode)
{
	const struct dm_connector_state *conn = to_dm_connector_state(state);
	struct dm_ps5_recovery *recovery = conn->ps5_hdmi_recovery;
	unsigned long flags;
	unsigned int i;
	u16 mask = 0;

	if (!recovery || !conn->ps5_hdmi_recovery_commit)
		return 0;
	spin_lock_irqsave(&recovery->lock, flags);
	for (i = 0; i < recovery->rejected_count; i++) {
		if (drm_mode_equal(mode, &recovery->rejected[i].mode))
			mask |= recovery->rejected[i].formats;
	}
	spin_unlock_irqrestore(&recovery->lock, flags);
	return mask;
}

static bool dm_ps5_recovery_mode_rejected(struct dm_ps5_recovery *recovery,
					const struct drm_display_mode *mode)
{
	unsigned long flags;
	unsigned int i;
	bool rejected = false;

	spin_lock_irqsave(&recovery->lock, flags);
	for (i = 0; i < recovery->rejected_count; i++) {
		if (recovery->rejected[i].all &&
		    drm_mode_equal(mode, &recovery->rejected[i].mode))
			rejected = true;
	}
	spin_unlock_irqrestore(&recovery->lock, flags);
	return rejected;
}

/* VRR failures get one same-mode retry, even with recovery off. */
static bool dm_ps5_recovery_keep_mode(struct dm_ps5_recovery *recovery,
				     const struct drm_display_mode *mode)
{
	unsigned long flags;
	bool fixed;

	spin_lock_irqsave(&recovery->lock, flags);
	fixed = recovery->fixed_retry_pending;
	spin_unlock_irqrestore(&recovery->lock, flags);
	return (fixed || ps5_hdmi_recovery_enabled()) &&
	       !dm_ps5_recovery_mode_rejected(recovery, mode);
}

static void dm_ps5_recovery_reject(struct dm_ps5_recovery *recovery,
				 const struct drm_display_mode *mode,
				 const struct ps5_hdmi_plan *plan)
{
	struct dm_ps5_rejected_mode *rejected;
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&recovery->lock, flags);
	for (i = 0; i < recovery->rejected_count; i++) {
		if (drm_mode_equal(mode, &recovery->rejected[i].mode))
			break;
	}
	if (i == PS5_HDMI_RECOVERY_ATTEMPTS) {
		recovery->state = PS5_HDMI_EXHAUSTED;
		goto out;
	}
	if (i == recovery->rejected_count) {
		recovery->rejected_count++;
		recovery->rejected[i] = (struct dm_ps5_rejected_mode) { .mode = *mode };
	}
	rejected = &recovery->rejected[i];
	if (plan && dm_ps5_recovery_bit(plan))
		rejected->formats |= dm_ps5_recovery_bit(plan);
	else
		rejected->all = true;
out:
	spin_unlock_irqrestore(&recovery->lock, flags);
}

static void dm_ps5_recovery_report(struct dm_ps5_recovery *recovery)
{
	static const char * const names[] = {
		[PS5_HDMI_PENDING] = "pending",
		[PS5_HDMI_RUNNING] = "starting",
		[PS5_HDMI_FAILED] = "retrying",
		[PS5_HDMI_READY] = "ready",
		[PS5_HDMI_EXHAUSTED] = "exhausted",
		[PS5_HDMI_CANCELLED] = "cancelled",
	};
	struct ps5_hdmi_recovery_status status;
	unsigned long flags;

	spin_lock_irqsave(&recovery->lock, flags);
	recovery->status.attempts = recovery->attempts;
	recovery->status.revision++;
	strscpy(recovery->status.state, names[recovery->state],
		sizeof(recovery->status.state));
	status = recovery->status;
	spin_unlock_irqrestore(&recovery->lock, flags);
	ps5_hdmi_recovery_report(&status);
}

static int dm_ps5_recovery_prepare(struct drm_connector_state *state,
				   struct drm_crtc_state *crtc_state)
{
	struct dm_connector_state *conn = to_dm_connector_state(state);
	struct dm_ps5_recovery *recovery = conn->ps5_hdmi_recovery;
	struct drm_property_blob *blob = state->hdr_output_metadata;
	bool hdr = blob && blob->length == sizeof(recovery->metadata);

	if (conn->ps5_hdmi_recovery_commit || !crtc_state->active)
		return 0;
	/* Compare metadata by content; a new blob with the same values is not a new request. */
	if (recovery && (recovery->hdr != hdr ||
	    (hdr && memcmp(&recovery->metadata, blob->data, sizeof(recovery->metadata))) ||
	    recovery->max_bpc != state->max_requested_bpc ||
	    recovery->colorspace != state->colorspace ||
	    recovery->broadcast_rgb != state->hdmi.broadcast_rgb))
		crtc_state->mode_changed = true;
	if (!drm_atomic_crtc_needs_modeset(crtc_state))
		return 0;
	recovery = kzalloc(sizeof(*recovery), GFP_KERNEL);
	if (!recovery)
		return -ENOMEM;
	kref_init(&recovery->ref);
	spin_lock_init(&recovery->lock);
	recovery->requested = crtc_state->mode;
	recovery->candidate = crtc_state->mode;
	recovery->hdr = hdr;
	if (hdr)
		memcpy(&recovery->metadata, blob->data, sizeof(recovery->metadata));
	recovery->max_bpc = state->max_requested_bpc;
	recovery->colorspace = state->colorspace;
	recovery->broadcast_rgb = state->hdmi.broadcast_rgb;
	recovery->status.generation = conn->ps5_hdmi_plan_valid ?
		conn->ps5_hdmi_plan.generation : ps5_hdmi_connection_generation();
	recovery->status.requested_width = crtc_state->mode.hdisplay;
	recovery->status.requested_height = crtc_state->mode.vdisplay;
	recovery->status.requested_millihz = dm_ps5_mode_millihz(&crtc_state->mode);
	recovery->status.hdr = dm_ps5_hdr_requested(state);
	dm_ps5_recovery_put(conn->ps5_hdmi_recovery);
	conn->ps5_hdmi_recovery = recovery;
	conn->ps5_hdmi_attempt = 0;
	return 0;
}

/* A deadline stops new attempts; an in-flight firmware request must finish. */
static u32 dm_ps5_recovery_reserve(struct dm_ps5_recovery *recovery,
				  const struct drm_display_mode *mode)
{
	unsigned long flags;
	u32 attempt = 0;

	spin_lock_irqsave(&recovery->lock, flags);
	if (recovery->state != PS5_HDMI_PENDING && recovery->state != PS5_HDMI_FAILED)
		goto out;
	if (!recovery->attempts) {
		/* Numbered at the first real attempt, so check-only commits are not counted. */
		recovery->status.request = ps5_hdmi_recovery_next_request();
		recovery->deadline = jiffies + msecs_to_jiffies(PS5_HDMI_RECOVERY_MS);
	}
	if (recovery->attempts >= PS5_HDMI_RECOVERY_ATTEMPTS ||
	    time_after_eq(jiffies, recovery->deadline)) {
		recovery->state = PS5_HDMI_EXHAUSTED;
	} else {
		attempt = ++recovery->attempts;
		recovery->state = PS5_HDMI_RUNNING;
		recovery->candidate = *mode;
	}
out:
	spin_unlock_irqrestore(&recovery->lock, flags);
	return attempt;
}

bool dm_ps5_recovery_start(struct dm_connector_state *conn)
{
	struct dm_ps5_recovery *recovery = conn->ps5_hdmi_recovery;
	unsigned long flags;
	bool start;

	if (!recovery)
		return true;
	if (recovery->status.generation != ps5_hdmi_connection_generation())
		return false;
	if (!conn->ps5_hdmi_attempt)
		conn->ps5_hdmi_attempt = dm_ps5_recovery_reserve(recovery, &recovery->requested);
	spin_lock_irqsave(&recovery->lock, flags);
	start = conn->ps5_hdmi_attempt && conn->ps5_hdmi_attempt == recovery->attempts &&
		recovery->state == PS5_HDMI_RUNNING;
	if (start)
		recovery->fixed_retry_pending = false;
	spin_unlock_irqrestore(&recovery->lock, flags);
	dm_ps5_recovery_report(recovery);
	return start;
}

void dm_ps5_recovery_complete(struct dm_connector_state *conn,
			      const struct dc_stream_state *stream, int error,
			      const struct ps5_hdmi_setup_result *result)
{
	struct dm_ps5_recovery *recovery = conn->ps5_hdmi_recovery;
	struct drm_display_mode mode, candidate;
	unsigned long flags;
	bool same_connection, frl, vrr_error;

	if (!recovery)
		return;
	same_connection = recovery->status.generation == ps5_hdmi_connection_generation();
	frl = conn->ps5_hdmi_plan_valid && conn->ps5_hdmi_plan.frl;
	vrr_error = error && result && result->retry_fixed && same_connection &&
		result->generation == recovery->status.generation;
	spin_lock_irqsave(&recovery->lock, flags);
	if (!conn->ps5_hdmi_attempt || conn->ps5_hdmi_attempt != recovery->attempts) {
		spin_unlock_irqrestore(&recovery->lock, flags);
		return;
	}
	recovery->status.error = error;
	if (!same_connection) {
		recovery->state = PS5_HDMI_CANCELLED;
	} else if (recovery->state != PS5_HDMI_EXHAUSTED) {
		/* A TMDS error retries the same mode; it never lowers the refresh rate. */
		if (!error)
			recovery->state = PS5_HDMI_READY;
		else if (vrr_error) {
			recovery->state = recovery->fixed_retry_used ?
				PS5_HDMI_EXHAUSTED : PS5_HDMI_FAILED;
			recovery->fixed_retry_pending = !recovery->fixed_retry_used;
			recovery->fixed_retry_used = true;
		} else if (frl || (ps5_hdmi_recovery_enabled() &&
				 ++recovery->tmds_retries <= PS5_HDMI_TRANSIENT_RETRIES))
			recovery->state = PS5_HDMI_FAILED;
		else
			recovery->state = PS5_HDMI_EXHAUSTED;
	}
	candidate = recovery->candidate;
	if (!error && same_connection) {
		dm_ps5_mode_from_timing(&stream->timing, &mode);
		recovery->status.actual_width = mode.hdisplay;
		recovery->status.actual_height = mode.vdisplay;
		recovery->status.actual_millihz = dm_ps5_mode_millihz(&mode);
		recovery->status.bpc = amdgpu_dm_convert_dc_color_depth_into_bpc(stream->timing.display_color_depth);
		recovery->status.format = stream->timing.pixel_encoding == PIXEL_ENCODING_RGB ?
			PS5_HDMI_RGB : stream->timing.pixel_encoding == PIXEL_ENCODING_YCBCR444 ?
			PS5_HDMI_444 : stream->timing.pixel_encoding == PIXEL_ENCODING_YCBCR420 ?
			PS5_HDMI_420 : PS5_HDMI_422;
		recovery->status.frl = frl;
	}
	spin_unlock_irqrestore(&recovery->lock, flags);
	if (error && same_connection && frl && !vrr_error)
		dm_ps5_recovery_reject(recovery, &candidate, &conn->ps5_hdmi_plan);
	dm_ps5_recovery_report(recovery);
}
