/* SPDX-License-Identifier: GPL-2.0-only */
/* Native FRL setup for FLAVA3. */
#include "frl-native-msgs.h"

static DEFINE_MUTEX(frl_setup_lock);

static int frl_query(const u8 *body, size_t len, u8 *reply, size_t reply_len)
{
	struct icc_msg *msg;
	int ret;

	if (len > ICC_MSG_MAX_SIZE - sizeof(*msg) ||
	    reply_len > ICC_MSG_MAX_SIZE - sizeof(*msg))
		return -EINVAL;
	msg = kzalloc(ICC_MSG_MAX_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	msg->service_id = ICC_SERVICE_ID_HDMI;
	msg->length = sizeof(*msg) + len;
	memcpy(msg->data, body, len);
	ret = icc_query((u8 *)msg, (u8 *)msg);
	if (!ret && (msg->service_id != ICC_SERVICE_ID_HDMI || msg->msg_type != 0x4000 ||
		     msg->length < sizeof(*msg) + max_t(size_t, reply_len, 2) ||
		     msg->length > ICC_MSG_MAX_SIZE))
		ret = -EPROTO;
	if (!ret && (msg->data[0] || msg->data[1]))
		ret = -EIO;
	if (!ret && reply)
		memcpy(reply, msg->data, reply_len);
	kfree(msg);
	return ret;
}

#define FRL_SEND(name) frl_query(msg_##name, sizeof(msg_##name), NULL, 0)
#define FRL_STEP(expr) do { \
	if (generation != frl_get_sink_generation()) { \
		ret = -ENODEV; \
		goto fail; \
	} \
	ret = (expr); \
	if (ret) \
		goto fail; \
} while (0)

static int frl_stop_hdcp(void)
{
	struct icc_msg *msg;
	int ret;

	msg = kzalloc(ICC_MSG_MAX_SIZE, GFP_KERNEL);
	if (!msg)
		return -ENOMEM;
	msg->service_id = ICC_SERVICE_ID_GENERAL;
	msg->msg_type = 0x1f;
	msg->length = ICC_MSG_MIN_SIZE;
	ret = icc_query((u8 *)msg, (u8 *)msg);
	kfree(msg);
	return ret;
}

/* Read converter registers without taking the sink DDC bus. */
static int frl_reg_read(u16 reg, u8 count, u8 *out)
{
	const u8 body[] = {
		0x04, 0x0c, 0x00, 0x01,
		0x01, 0x08, 0x01, 0x01, count, reg >> 8, reg & 0xff, 0x00,
	};
	u8 reply[8 + 32];
	int ret;

	if (!count || count > 32)
		return -EINVAL;
	ret = frl_query(body, sizeof(body), reply, 8 + count);
	if (!ret)
		memcpy(out, reply + 8, count);
	return ret;
}

static int frl_read_tmds_config(u8 *value)
{
	return frl_reg_read(0x7c00, 1, value);
}

/* Write SCDC while the converter output is stopped. */
static int frl_scdc_write_stopped(u8 offset, u8 value)
{
	const u8 body[] = {
		0x04, 0x53, 0x00, 0x08,
		0x02, 0x0c, 0x02, 0x02, 0x01, 0x74, 0x19, 0x05, 0x01, 0x74, 0x0a, 0xff,
		0x03, 0x08, 0x03, 0x01, 0x00, 0x74, 0x0a, 0xff,
		0x02, 0x0c, 0x02, 0x02, 0x01, 0x74, 0x04, 0x00, 0x01, 0x7a, 0x88, 0xff,
		0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01,
		0x02, 0x08, 0x02, 0x01, 0x01, 0x7a, 0x8b, 0x05,
		0x03, 0x08, 0x01, 0x01, 0x00, 0x14, 0x00, 0x00,
		0x02, 0x0f, 0x02, 0x02, 0x01, 0x7c, 0x00, value,
		0x04, 0x7a, 0x80, 0xa8, offset, 0x00, 0x80,
		0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01,
	};

	BUILD_BUG_ON(sizeof(body) != 0x53);
	return frl_query(body, sizeof(body), NULL, 0);
}

/* 5/1 controls HDCP: bit 0 HDCP off, bit 1 HDCP 2.2. */
static int frl_send_hdcp_mode(u8 value)
{
	u8 body[sizeof(msg_hdcp_mode)];

	memcpy(body, msg_hdcp_mode, sizeof(body));
	/* msg_hdcp_mode is the 5/1 command with its value at byte 8. */
	if (memcmp(body + 4, (u8[]){0x05, 0x05, 0x01, 0x01}, 4))
		return -EINVAL;
	body[8] = value;
	return frl_query(body, sizeof(body), NULL, 0);
}

/* 5/3 = 02 lets the IC pick the FRL rate; a nonzero high nibble selects a rate. */
static int frl_send_start(u8 value)
{
	u8 body[sizeof(msg_frl_start)];
	size_t n = sizeof(body);

	memcpy(body, msg_frl_start, n);
	/* msg_frl_start ends with the 5/3 command. */
	if (memcmp(body + n - 5, (u8[]){0x05, 0x05, 0x03, 0x01}, 4))
		return -EINVAL;
	body[n - 1] = value;
	return frl_query(body, n, NULL, 0);
}

/*
 * 0x7019 bit 6 shows the requested FRL state, not training success.
 * Returns the ms waited, or -ETIMEDOUT.
 */
static int frl_wait_link(unsigned int timeout_ms, u8 *value)
{
	unsigned int waited = 0;
	int ret;

	for (;;) {
		ret = frl_reg_read(0x7019, 1, value);
		if (ret)
			return ret;
		if (*value & 0x40)
			return waited;
		if (waited >= timeout_ms)
			return -ETIMEDOUT;
		msleep(100);
		waited += 100;
	}
}

/* Stop and mute the output and clear the sink's FRL_Rate. */
static int frl_cleanup(void)
{
	int ret, first;

	allm_reset();
	first = frl_stop_hdcp();
	ret = FRL_SEND(disable_encode);
	if (!first)
		first = ret;
	if (!ret && READ_ONCE(frl_output_active)) {
		ret = frl_scdc_write_stopped(0x31, 0);
		if (!ret)
			WRITE_ONCE(frl_output_active, false);
		if (!first)
			first = ret;
	}
	WRITE_ONCE(hdcp_abort_until, jiffies);
	mutex_lock(&frl_state_lock);
	frl_cleanup_failed = first != 0;
	frl_drop.last_valid = false;
	mutex_unlock(&frl_state_lock);
	return first;
}

/* Passive IC status reads after startup. */
static int frl_verify_output(const struct ps5_hdmi_plan *plan)
{
	unsigned int i, good = 0, bad = 0;
	u8 link, mute;
	int ret;

	if (!frl_reported_rate_valid(READ_ONCE(frl_trained_rate), plan->rate_mask))
		return -EIO;
	for (i = 0; i < 5; i++) {
		if (plan->generation != frl_get_sink_generation())
			return -ENODEV;
		ret = frl_reg_read(0x7019, 1, &link);
		if (ret)
			return ret;
		ret = frl_reg_read(0x705f, 1, &mute);
		if (ret)
			return ret;
		if (plan->generation != frl_get_sink_generation())
			return -ENODEV;
		if (link & 0x40 && !(mute & 0x80)) {
			bad = 0;
			if (++good == 2)
				return 0;
		} else {
			good = 0;
			if (++bad == 2)
				return -EIO;
		}
		msleep(100);
	}
	return -ETIMEDOUT;
}

/* Register the video-latch sequence that firmware runs after FRL training. */
static int frl_set_video_sequence(const struct ps5_hdmi_frl_config *config, bool bt2020,
				  bool allm)
{
	u8 seq[128];
	size_t len;

	i2c_init(0);
	i2c_write(0x7011, 0x07);
	i2c_waitclear(0x7011, 0xff);
	/* With ALLM, latch and resend the HF-VSIF after training. */
	i2c_begin_block();
	i2c_write(0x7204, allm ? 0xe0 : 0x60);
	i2c_write(0x7011, allm ? 0x0f : 0x07);
	i2c_end_block();
	i2c_waitclear(0x7011, 0xff);
	i2c_begin_block();
	i2c_write(0x7204, allm ? 0xe0 : 0x60);
	i2c_write_data(0x7231, (u8[]){0, 0}, 2);
	i2c_write(0x7227, config->vic);
	i2c_end_block();
	i2c_mask(0x7226, 0x00, 0x80);
	i2c_mask(0x7228, 0x00, 0x30);
	i2c_mask(0x7225, bt2020 ? 0xc0 : config->format == PS5_HDMI_RGB ? 0x00 : 0x80,
		 0xc0);
	i2c_mask(0x7226, bt2020 ? 0x60 : 0x00, 0x70);
	if (config->format == PS5_HDMI_RGB) {
		i2c_mask(0x7226, config->limited ? 0x04 : 0x08, 0x0c);
		i2c_mask(0x7228, config->limited ? 0x00 : 0x40, 0xc0);
	}
	i2c_write(0x7204, allm ? 0xc1 : 0x41);
	i2c_waitclear(0x7204, 0x41);
	len = i2c_ctx.msg_cur - i2c_ctx.msg_buf;
	if (len > sizeof(seq)) {
		mutex_unlock(&i2c_lock);
		return -E2BIG;
	}
	/* A registered sequence has an 8-bit length and its own header layout. */
	seq[0] = 0x30;
	seq[1] = len;
	seq[2] = i2c_ctx.msg_hdr->count;
	seq[3] = 0;
	memcpy(seq + 4, i2c_ctx.msg_buf + 4, len - 4);
	i2c_ctx.msg_cur = i2c_ctx.msg_buf + sizeof(*i2c_ctx.msg_hdr);
	i2c_ctx.msg_hdr->count = 0;
	i2c_cmd_4_16(seq, len);
	return i2c_exec();
}

static int frl_upload_hdr(u8 data[], size_t len, unsigned int generation)
{
	i2c_init(1);
	i2c_write_data(0x7e40, data, len);
	if (generation != frl_get_sink_generation()) {
		mutex_unlock(&i2c_lock);
		return -ENODEV;
	}
	return i2c_exec();
}

int ps5_hdmi_apply_plan_result(const struct ps5_hdmi_plan *plan, bool source_vrr,
			       struct ps5_hdmi_setup_result *result)
{
	struct ps5_hdmi_setup_result unused;
	const struct drm_display_mode *mode = &plan->mode;
	struct ps5_hdmi_frl_config config = plan->config;
	const struct hdmi_drm_infoframe *frame = plan->hdr ? &plan->metadata : NULL;
	bool bt2020 = plan->bt2020;
	u8 tmds_config, link = 0, hdcp, start;
	u8 hdr_data[HDMI_INFOFRAME_SIZE(DRM)];
	struct hdmi_drm_infoframe sdr;
	unsigned int verify_ms = plan->verify_ms, generation = plan->generation;
	bool allm;
	unsigned long started;
	u32 start_count;
	int ret, cleanup;

	if (!result)
		result = &unused;
	*result = (struct ps5_hdmi_setup_result) { 0 };
	if (!plan->frl || !frl_plan_valid(plan) ||
	    plan->rate_mask != BIT(4) || plan->hdcp < 1 || plan->hdcp > 3 ||
	    (plan->start != 0x02 && plan->start != 0x42) || plan->verify_ms > 10000)
		return -EINVAL;
	if (hdmi_ic_type == HDMI_IC_TYPE_VERDE)
		return verde_apply_plan(plan, source_vrr, result);
	mutex_lock(&frl_setup_lock);
	WRITE_ONCE(vrr_setup_pending, ps5_hdmi_vrr_enabled() &&
		   (source_vrr || ps5_hdmi_vrr_allowed(mode)));
	if (!frl_output_safe()) {
		mutex_unlock(&frl_setup_lock);
		return -EIO;
	}
	if (generation != frl_get_sink_generation()) {
		mutex_unlock(&frl_setup_lock);
		return -ENODEV;
	}
	/* A hotplug recommit must not retrain a sink that already failed. */
	if (frl_sink_failed()) {
		pr_info("native FRL: not started, training failed earlier for this sink\n");
		mutex_unlock(&frl_setup_lock);
		return -EIO;
	}
	allm = allm_wanted();
	/* The basic setup rewrites 7203, which stops any ALLM packet. */
	allm_reset();
	hdcp = plan->hdcp;
	start = plan->start;
	pr_debug("native FRL: 5/1=%02x 5/3=%02x\n", hdcp, start);
	FRL_STEP(FRL_SEND(audio_mute));
	FRL_STEP(frl_send_hdcp_mode(hdcp));
	FRL_STEP(frl_stop_hdcp());
	FRL_STEP(FRL_SEND(disable_encode));
	/* Share the initialization that applies the firmware's lane configuration. */
	FRL_STEP(initIsrForFlava3());
	FRL_STEP(initDpForFlava3(10));
	FRL_STEP(FRL_SEND(vsync));
	FRL_STEP(FRL_SEND(audio_mute));
	FRL_STEP(FRL_SEND(scdc_read_prep));
	FRL_STEP(frl_read_tmds_config(&tmds_config));
	if (tmds_config)
		FRL_STEP(frl_scdc_write_stopped(0x20, 0x00));
	FRL_STEP(FRL_SEND(pre));
	FRL_STEP(FRL_SEND(link_training));
	FRL_STEP(setHdmiBasicVideoConfigFlava3(mode, config.bpc, config.format == PS5_HDMI_422, &config, bt2020));
	FRL_STEP(FRL_SEND(phy_1st));
	FRL_STEP(FRL_SEND(phy_2nd));
	/* Upload metadata before startup; latch waits require live output. */
	if (!frame) {
		hdmi_drm_infoframe_init(&sdr);
		ret = hdmi_drm_infoframe_pack_only(&sdr, hdr_data, sizeof(hdr_data));
	} else {
		ret = hdmi_drm_infoframe_pack_only(frame, hdr_data, sizeof(hdr_data));
	}
	if (ret != (int)sizeof(hdr_data)) {
		ret = -EINVAL;
		goto fail;
	}
	FRL_STEP(frl_upload_hdr(hdr_data, sizeof(hdr_data), generation));
	FRL_STEP(FRL_SEND(spd));
	FRL_STEP(frl_set_video_sequence(&config, bt2020, allm));
	FRL_STEP(allm ? setAllmFlava3(true) : FRL_SEND(mask_7203));
	/* Keep cleanup armed even if start partially succeeds. */
	WRITE_ONCE(frl_output_active, true);
	FRL_STEP(frl_send_start(start));
	started = jiffies;
	mutex_lock(&frl_state_lock);
	start_count = frl_drop_note_start(plan, frl_edid_crc, generation, started);
	mutex_unlock(&frl_state_lock);
	WRITE_ONCE(hdcp_abort_until, jiffies + msecs_to_jiffies(HDCP_ABORT_MS));
	FRL_STEP(FRL_SEND(spd));
	msleep(1000);
	if (verify_ms) {
		ret = frl_wait_link(verify_ms, &link);
		if (ret == -ETIMEDOUT) {
			pr_warn("native FRL: no FRL link, 7019 = %02x %u ms after the start; withholding FRL for this sink\n",
				link, 1000 + verify_ms);
			/* amdgpu then falls back to a mode that is still offered. */
			ret = -EIO;
			goto fail;
		}
		if (ret < 0)
			goto fail;
		pr_debug("native FRL: link up, 7019 = %02x %d ms after the start\n", link, 1000 + ret);
	}
	if (generation != frl_get_sink_generation()) {
		ret = -ENODEV;
		goto fail;
	}
	/* Set up VRR follow while still muted. */
	FRL_STEP(vrr_output_started(mode, source_vrr, generation, result));
	/* An unmute error must take the same recovery path as training errors. */
	FRL_STEP(sceHdmiDeviceSetVideoMute(0));
	if (READ_ONCE(frl_recovery))
		FRL_STEP(frl_verify_output(plan));
	if (generation != frl_get_sink_generation()) {
		ret = -ENODEV;
		goto fail;
	}
	hdr_enabled = frame != NULL;
	bt2020_enabled = bt2020;
	if (!allm_record(generation, allm, true)) {
		ret = -ENODEV;
		goto fail;
	}
	if (allm)
		pr_debug("native FRL: ALLM on\n");
	pr_info("native FRL: VIC %u, format %u, %u-bit, DP %u kbps, minimum FRL rate %u\n",
		config.vic, config.format, config.bpc, config.dp_kbps, config.min_rate);
	mutex_lock(&frl_state_lock);
	if (frl_edid_valid && generation == frl_sink_generation) {
		frl_drop.last = *plan;
		frl_drop.started = started;
		frl_drop.crc = frl_edid_crc;
		frl_drop.generation = generation;
		frl_drop.last_count = start_count;
		frl_drop.last_valid = true;
	}
	mutex_unlock(&frl_state_lock);
	mutex_unlock(&frl_setup_lock);
	return 0;

fail:
	pr_err("native FRL setup failed: %d; leaving video muted\n", ret);
	/* Always stop the encoder; a failed stop must not permit another FRL start. */
	cleanup = frl_cleanup();
	frl_finish_failure(plan, result, cleanup);
	mutex_unlock(&frl_setup_lock);
	return ret;
}
EXPORT_SYMBOL(ps5_hdmi_apply_plan_result);

int ps5_hdmi_apply_plan(const struct ps5_hdmi_plan *plan)
{
	return ps5_hdmi_apply_plan_result(plan, false, NULL);
}
EXPORT_SYMBOL(ps5_hdmi_apply_plan);

#undef FRL_STEP
#undef FRL_SEND
