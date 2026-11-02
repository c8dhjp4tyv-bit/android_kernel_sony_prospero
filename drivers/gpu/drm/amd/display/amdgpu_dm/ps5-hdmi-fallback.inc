/* SPDX-License-Identifier: MIT */

/* All modeset locks are held; the duplicate retains the request's DRM blobs. */
static int dm_ps5_commit_mode(struct drm_connector *connector,
			      const struct drm_display_mode *mode,
			      struct dm_ps5_recovery *recovery, bool *candidate_rejected)
{
	struct drm_device *dev = connector->dev;
	struct drm_crtc *crtc = connector->state->crtc;
	struct drm_atomic_commit *state;
	struct drm_connector_state *conn_state;
	struct dm_connector_state *conn;
	struct drm_crtc_state *crtc_state;
	struct drm_plane_state *plane_state;
	int ret;

	*candidate_rejected = false;
	state = drm_atomic_commit_alloc(dev);
	if (!state)
		return -ENOMEM;
	state->acquire_ctx = dev->mode_config.acquire_ctx;
	conn_state = drm_atomic_get_connector_state(state, connector);
	ret = PTR_ERR_OR_ZERO(conn_state);
	if (ret)
		goto out;
	conn = to_dm_connector_state(conn_state);
	conn->ps5_hdmi_recovery_commit = true;
	conn->ps5_hdmi_attempt = dm_ps5_recovery_reserve(recovery, mode);
	if (!conn->ps5_hdmi_attempt) {
		ret = -ECANCELED;
		goto out;
	}
	crtc_state = drm_atomic_get_crtc_state(state, crtc);
	ret = PTR_ERR_OR_ZERO(crtc_state);
	if (ret)
		goto out;
	ret = drm_atomic_set_mode_for_crtc(crtc_state, mode);
	if (ret)
		goto out;
	crtc_state->mode_changed = true;
	plane_state = drm_atomic_get_plane_state(state, crtc->primary);
	ret = PTR_ERR_OR_ZERO(plane_state);
	if (ret)
		goto out;
	/* DRM validates the whole request before calling the setup path. */
	ret = drm_atomic_commit(state);
	if (ret == -EINVAL || ret == -ERANGE || ret == -ENOSPC || ret == -EOPNOTSUPP) {
		dm_ps5_recovery_reject(recovery, mode,
			conn->ps5_hdmi_plan_valid &&
			drm_mode_equal(mode, &conn->ps5_hdmi_plan.mode) ?
			&conn->ps5_hdmi_plan : NULL);
		*candidate_rejected = true;
	}
out:
	drm_atomic_commit_put(state);
	return ret;
}

static void dm_ps5_frl_fallback_work_func(struct work_struct *work)
{
	struct drm_device *dev = READ_ONCE(ps5_frl_fallback_dev);
	struct drm_connector_list_iter iter;
	struct drm_connector *connector;
	unsigned long pending;
	bool changed = false, retry = false;

	if (!dev)
		return;
	drm_modeset_lock_all(dev);
	pending = xchg(&ps5_frl_fallback_crtcs, 0);
	drm_connector_list_iter_begin(dev, &iter);
	drm_for_each_connector_iter(connector, &iter) {
		struct dm_ps5_recovery *recovery;
		struct dm_connector_state *conn;
		struct drm_crtc *crtc;
		struct ps5_hdmi_recovery_status status;
		enum dm_ps5_recovery_state result;
		unsigned long flags;
		unsigned int checked;
		u32 generation;

		if (!dm_ps5_is_hdmi_connector(connector) || !connector->state ||
		    !connector->state->crtc)
			continue;
		crtc = connector->state->crtc;
		if (!(pending & BIT(drm_crtc_index(crtc))))
			continue;
		conn = to_dm_connector_state(connector->state);
		recovery = conn->ps5_hdmi_recovery;
		if (!recovery)
			continue;
		dm_ps5_recovery_get(recovery);
		generation = ps5_hdmi_connection_generation();
		spin_lock_irqsave(&recovery->lock, flags);
		if (connector->status != connector_status_connected || !crtc->state->active ||
		    recovery->status.generation != generation)
			recovery->state = PS5_HDMI_CANCELLED;
		spin_unlock_irqrestore(&recovery->lock, flags);
		/* Each permanent rejection advances without a delayed work round trip. */
		for (checked = 0; checked < PS5_HDMI_RECOVERY_ATTEMPTS; checked++) {
			const struct drm_display_mode *mode, *best = NULL;
			bool rejected;
			int ret;

			spin_lock_irqsave(&recovery->lock, flags);
			ret = recovery->state == PS5_HDMI_FAILED;
			spin_unlock_irqrestore(&recovery->lock, flags);
			if (!ret || connector->state->crtc != crtc ||
			    to_dm_connector_state(connector->state)->ps5_hdmi_recovery != recovery)
				break;
			/* After a failed cleanup the plan withholds FRL, so retries use TMDS. */
			mode = &crtc->state->mode;
			if (ps5_hdmi_recovery_enabled() &&
			    !dm_ps5_recovery_mode_rejected(recovery, mode))
				best = mode;
			if (!best) {
				list_for_each_entry(mode, &connector->modes, head) {
					if (mode->hdisplay != recovery->requested.hdisplay ||
					    mode->vdisplay != recovery->requested.vdisplay ||
					    mode->flags & DRM_MODE_FLAG_INTERLACE ||
					    dm_ps5_mode_millihz(mode) > recovery->status.requested_millihz ||
					    dm_ps5_recovery_mode_rejected(recovery, mode) ||
					    (!ps5_hdmi_recovery_enabled() && isHdmiFrlTiming(mode)) ||
					    !isHdmiModeValid(mode, &connector->display_info, amdgpu_force_1080p))
						continue;
					if (!best || dm_ps5_mode_millihz(mode) > dm_ps5_mode_millihz(best))
						best = mode;
				}
			}
			if (!best) {
				spin_lock_irqsave(&recovery->lock, flags);
				recovery->state = PS5_HDMI_EXHAUSTED;
				spin_unlock_irqrestore(&recovery->lock, flags);
				break;
			}
			ret = dm_ps5_commit_mode(connector, best, recovery, &rejected);
			changed = true;
			spin_lock_irqsave(&recovery->lock, flags);
			if (ret && (recovery->state == PS5_HDMI_RUNNING ||
				    recovery->state == PS5_HDMI_FAILED)) {
				recovery->status.error = ret;
				if (recovery->state == PS5_HDMI_RUNNING)
					recovery->state = PS5_HDMI_FAILED;
			}
			if (ret == -EAGAIN || ret == -ENOMEM || ret == -EBUSY || ret == -EDEADLK) {
				if (++recovery->transient_retries <= PS5_HDMI_TRANSIENT_RETRIES) {
					set_bit(drm_crtc_index(crtc), &ps5_frl_fallback_crtcs);
					retry = true;
				} else {
					recovery->state = PS5_HDMI_EXHAUSTED;
				}
			} else {
				recovery->transient_retries = 0;
				if (ret && !rejected && recovery->state == PS5_HDMI_FAILED)
					recovery->state = PS5_HDMI_EXHAUSTED;
			}
			spin_unlock_irqrestore(&recovery->lock, flags);
			if (ret && !rejected)
				break;
		}
		dm_ps5_recovery_report(recovery);
		spin_lock_irqsave(&recovery->lock, flags);
		status = recovery->status;
		result = recovery->state;
		spin_unlock_irqrestore(&recovery->lock, flags);
		if (result == PS5_HDMI_EXHAUSTED)
			drm_warn(dev, "PS5: HDMI recovery stopped after %u attempts, error %d\n",
				 status.attempts, status.error);
		else if (result == PS5_HDMI_READY)
			drm_info(dev, "PS5: HDMI recovered at %ux%u@%u.%03u after %u attempts\n",
				 status.actual_width, status.actual_height,
				 status.actual_millihz / 1000, status.actual_millihz % 1000,
				 status.attempts);
		if (result != PS5_HDMI_FAILED && result != PS5_HDMI_RUNNING &&
		    to_dm_connector_state(connector->state)->ps5_hdmi_recovery == recovery)
			clear_bit(drm_crtc_index(crtc), &ps5_frl_fallback_crtcs);
		dm_ps5_recovery_put(recovery);
	}
	drm_connector_list_iter_end(&iter);
	drm_modeset_unlock_all(dev);
	if (retry)
		mod_delayed_work(system_dfl_wq, &ps5_frl_fallback_work, msecs_to_jiffies(100));
	if (changed)
		drm_kms_helper_hotplug_event(dev);
}
