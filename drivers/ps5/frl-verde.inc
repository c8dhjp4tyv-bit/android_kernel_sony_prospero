/* SPDX-License-Identifier: GPL-2.0-only */
/* FRL setup for VERDE, in the order the PS5 OS uses. */

/* Turn the commands queued since i2c_init() into registered sequence @id. */
static int verde_register_sequence(u8 id)
{
	u8 seq[255];
	size_t len = i2c_ctx.msg_cur - i2c_ctx.msg_buf;

	if (len > sizeof(seq)) {
		mutex_unlock(&i2c_lock);
		return -E2BIG;
	}
	seq[0] = id;
	seq[1] = len;
	seq[2] = i2c_ctx.msg_hdr->count;
	seq[3] = 0;
	memcpy(seq + 4, i2c_ctx.msg_buf + 4, len - 4);
	i2c_ctx.msg_cur = i2c_ctx.msg_buf + sizeof(*i2c_ctx.msg_hdr);
	i2c_ctx.msg_hdr->count = 0;
	i2c_cmd_4_16(seq, len);
	return i2c_exec();
}

/* Sequence 0x84: the HDMI side, run by the firmware after training. */
static int verde_frl_output_sequence(bool vrr)
{
	i2c_init(0);
	i2c_waitset(0x102, 0x01);
	i2c_cmd_2_1(0x13, 0x10);
	queueVerdeAudio();
	i2c_cmd_2_1(0x9200, vrr);
	i2c_cmd_2_1(0x109, 0x04);
	i2c_waitclear(0x108, 0x10);
	i2c_mask(0x108, 0x11, 0x17);
	i2c_waitset(0x13, 0x40);
	i2c_cmd_2_1(0x13, 0x40);
	i2c_cmd_3_5(0x4001, 0x03);
	i2c_cmd_2_1(0x11, 0x01);
	return verde_register_sequence(0x84);
}

/* Sequence 0x8a: InfoFrames and packet enables, then unmute. */
static int verde_frl_packet_sequence(const struct ps5_hdmi_plan *plan, bool vrr, bool allm)
{
	const struct ps5_hdmi_frl_config *config = &plan->config;
	u8 avi[18], packets[10], depth[9], drm[HDMI_INFOFRAME_SIZE(DRM)];
	bool rgb = config->format == PS5_HDMI_RGB;

	if (plan->hdr && hdmi_drm_infoframe_pack_only(&plan->metadata, drm, sizeof(drm)) !=
	    sizeof(drm))
		return -EINVAL;
	verde_avi(avi, config->vic, config->format, plan->bt2020, config->limited);
	verde_packets(packets, allm, plan->hdr, rgb && config->bpc > 8);
	verde_depth(depth, config->bpc, config->format, true);

	i2c_init(0);
	i2c_begin_block();
	i2c_write_data(0x3058, avi, sizeof(avi));
	i2c_write_data(0x31d0, (u8 *)verde_spd, sizeof(verde_spd));
	if (plan->hdr)
		i2c_write_data(0x3102, drm + 1, sizeof(drm) - 1);
	i2c_end_block();
	i2c_begin_block();
	if (allm)
		i2c_write_data(0x30e0, (u8 *)verde_hf_vsif, sizeof(verde_hf_vsif));
	i2c_write_data(0x3033, depth, sizeof(depth));
	i2c_write_data(0x307a, (u8[]){0x01, 0x0a, 0x70, 0x01, 0x00, 0x00, 0x00, 0x00}, 8);
	if (vrr)
		queueVerdeVrr(0, true);
	i2c_write_data(0x3000, packets, sizeof(packets));
	i2c_end_block();
	i2c_cmd_2_1(0x300a, 0x01);
	i2c_waitset(0x13, 0x80);
	i2c_cmd_2_1(0x13, 0x80);
	if (vrr) {
		i2c_cmd_2_1(0x3261, 0x01);
		i2c_cmd_2_1(0x3262, 0x02);
		i2c_cmd_2_1(0x300a, 0x01);
		i2c_waitset(0x13, 0x80);
		i2c_cmd_2_1(0x13, 0x80);
	}
	i2c_mask(0x105, 0x01, 0x03);
	return verde_register_sequence(0x8a);
}

/*
 * Event 3 carries the sink's BKSV, so it may not come with HDCP off. A
 * timeout is a failure only after verde_hdcp turned HDCP on.
 */
static int verde_wait_link(const struct ps5_hdmi_plan *plan)
{
	unsigned long start = jiffies;
	int mode = READ_ONCE(verde_hdcp_sent);
	bool up;

	up = wait_for_completion_timeout(&verde_link_up,
					 msecs_to_jiffies(plan->verify_ms + 1500));
	if (plan->generation != frl_get_sink_generation())
		return -ENODEV;
	if (up) {
		pr_info("verde FRL: link up (event 3) after %u ms\n",
			jiffies_to_msecs(jiffies - start));
		return 0;
	}
	if (mode == 0 || mode == 2) {
		pr_warn("verde FRL: no event 3 %u ms after the start\n", plan->verify_ms + 1500);
		return -EIO;
	}
	pr_info("verde FRL: no event 3 %u ms after the start; HDCP may be off\n",
		plan->verify_ms + 1500);
	return 0;
}

static int verde_apply_plan(const struct ps5_hdmi_plan *plan, bool source_vrr,
			    struct ps5_hdmi_setup_result *result)
{
	const struct drm_display_mode *mode = &plan->mode;
	const struct ps5_hdmi_frl_config *config = &plan->config;
	unsigned int generation = plan->generation;
	u8 status = 0;
	bool vrr, allm;
	int ret;

	mutex_lock(&frl_setup_lock);
	if (generation != frl_get_sink_generation()) {
		ret = -ENODEV;
		goto out;
	}
	if (frl_sink_failed()) {
		pr_info("verde FRL: not started, it failed earlier for this sink\n");
		ret = -EIO;
		goto out;
	}
	vrr = ps5_hdmi_vrr_allowed(mode);
	if (source_vrr && !vrr) {
		ret = -ENODEV;
		if (vrr_fail_generation(generation)) {
			result->generation = generation;
			result->retry_fixed = true;
			ret = -EAGAIN;
		}
		goto out;
	}
	allm = allm_wanted();
	ret = frl_reg_read(0xf3, 1, &status);
	if (ret)
		goto fail;
	initVerdeStatus(status);
	sceHdmiSetAudioMute(1);
	linkConfigVerde(mode);
	ret = verde_frl_output_sequence(vrr);
	if (ret)
		goto fail;
	ret = verde_frl_packet_sequence(plan, vrr, allm);
	if (ret)
		goto fail;
	ret = configDpLinkTrainingVerde(vrr);
	if (ret)
		goto fail;
	if (generation != frl_get_sink_generation()) {
		ret = -ENODEV;
		goto out;
	}
	reinit_completion(&verde_link_up);
	i2c_init(0);
	i2c_mask(0x104, 0x02, 0x02);
	i2c_cmd_5_3(0x02);
	ret = i2c_exec();
	if (ret)
		goto fail;
	verde_arm_hotplug_guard();
	ret = verde_wait_link(plan);
	if (ret == -ENODEV)
		goto out;
	if (ret)
		goto fail;

	mutex_lock(&verde_if_lock);
	verde_if.valid = READ_ONCE(verde_infoframes);
	verde_if.vic = config->vic;
	verde_if.format = config->format;
	verde_if.limited = config->limited;
	verde_if.bt2020 = plan->bt2020;
	verde_if.hdr = plan->hdr;
	if (plan->hdr)
		verde_if.frame = plan->metadata;
	verde_avi(verde_if.avi, verde_if.vic, verde_if.format, verde_if.bt2020, verde_if.limited);
	verde_if.drm_sent = plan->hdr &&
		hdmi_drm_infoframe_pack_only(&plan->metadata, verde_if.drm,
					     sizeof(verde_if.drm)) == sizeof(verde_if.drm);
	mutex_unlock(&verde_if_lock);
	allm_record(generation, allm, true);
	WRITE_ONCE(vrr_setup_pending, false);
	pr_info("verde FRL: VIC %u, format %u, %u-bit%s%s%s\n", config->vic, config->format,
		config->bpc, plan->hdr ? ", HDR" : "", vrr ? ", VRR" : "", allm ? ", ALLM" : "");
	mutex_unlock(&frl_setup_lock);
	return 0;

fail:
	pr_err("verde FRL setup failed: %d\n", ret);
	initVerde();
	frl_finish_failure(plan, result, 0);
out:
	mutex_unlock(&frl_setup_lock);
	return ret;
}
