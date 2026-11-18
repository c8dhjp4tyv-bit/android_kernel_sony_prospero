// SPDX-License-Identifier: GPL-2.0-only

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/completion.h>
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/hdmi.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/ps5.h>
#include <linux/sched.h>
#include <linux/workqueue.h>
#include <drm/drm_connector.h>
#include <drm/drm_edid.h>
#include <linux/unaligned.h>

#define HDMI_IC_TYPE_FLAVA3	2
#define HDMI_IC_TYPE_VERDE	3

/* Allow for HDCP failing after output startup: event 4, or an abort about 3.2 s later. */
#define HDCP_ABORT_MS		5000

static int extended_modes = 1;
module_param(extended_modes, int, 0444);
MODULE_PARM_DESC(extended_modes, "Extended modes (0 = disabled, 1 = enabled (default), 2 = enabled and preferred)");

static bool extended_tmds;
module_param(extended_tmds, bool, 0444);
MODULE_PARM_DESC(extended_tmds, "Offer manual TMDS timings above 297 MHz outside 1440p, e.g. 1080p144-180 (untested, default off)");

static bool frl_4k120 = true;
module_param(frl_4k120, bool, 0644);
MODULE_PARM_DESC(frl_4k120, "Native FRL on FLAVA3, including 4K100/120 (default on; 0 = disable)");

static unsigned int frl_yuv420 = 1;
module_param(frl_yuv420, uint, 0644);
MODULE_PARM_DESC(frl_yuv420, "Native FRL 4:2:0: 0 = disabled, 1 = fallback (default), 2 = prefer when the mode permits it");

static unsigned int frl_drop_ms;
module_param(frl_drop_ms, uint, 0644);
MODULE_PARM_DESC(frl_drop_ms, "Reject a native FRL plan after two consecutive early display drops (0 = off)");

static bool frl_recovery = true;
module_param(frl_recovery, bool, 0644);
MODULE_PARM_DESC(frl_recovery, "Bounded HDMI recovery after a native FRL failure (default on; 0 = disable candidate retries)");

static unsigned int vrr;
static u16 vrr_range;
static bool vrr_failed;
static unsigned int vrr_failed_generation;
static bool vrr_setup_pending;
module_param(vrr, uint, 0444);
MODULE_PARM_DESC(vrr, "FreeSync VRR on FLAVA3: 0 = off (default), 1 = on");

/* ALLM policy; the "allm" parameter is defined with its setter below. */
static unsigned int allm = 1;

/*
 * TMDS AVI content signalling. Clear IT content and content type when ALLM
 * controls game mode; native FRL already uses this policy.
 */
static unsigned int allm_avi = 1;
module_param(allm_avi, uint, 0644);
MODULE_PARM_DESC(allm_avi, "TMDS AVI content from the next modeset: 0 = IT content Game, 1 = clear IT content/type while ALLM is enabled (default), 2 = always clear IT content/type");

/*
 * VERDE: AVI, HDR and RGB range InfoFrames written the way the PS5 OS writes
 * them. Off by default; read at each modeset.
 */
static bool verde_infoframes;
module_param(verde_infoframes, bool, 0644);
MODULE_PARM_DESC(verde_infoframes, "VERDE: send AVI, HDR (DRM) and RGB range InfoFrames from the next modeset (default off)");
static bool verde_deep_colour;
module_param(verde_deep_colour, bool, 0444);
MODULE_PARM_DESC(verde_deep_colour, "VERDE: 10 and 12 bpc where the TMDS clock allows (default off)");
static bool verde_frl;
module_param(verde_frl, bool, 0444);
MODULE_PARM_DESC(verde_frl, "VERDE: FRL for 4K100/120 and 4K60 deep colour, and 4:2:2 output (default off)");
static bool verde_vrr;
module_param(verde_vrr, bool, 0444);
MODULE_PARM_DESC(verde_vrr, "VERDE: HDMI VRR for sinks with HDMI VRR and a FreeSync range (default off)");
static bool verde_allm;
module_param(verde_allm, bool, 0444);
MODULE_PARM_DESC(verde_allm, "VERDE: ALLM, following the allm parameter (default off)");
static int verde_hdcp = -1;
module_param(verde_hdcp, int, 0644);
MODULE_PARM_DESC(verde_hdcp, "VERDE: HDCP mode sent at the next HDMI init, values as hdcp_mode (default -1 = keep the existing setting)");
static bool verde_hotplug_guard;
module_param(verde_hotplug_guard, bool, 0644);
MODULE_PARM_DESC(verde_hotplug_guard, "VERDE: no hotplug for an unchanged EDID right after a start, and at most 4 in 120 s until a replug (default off)");
static bool verde_hide_hdr;
module_param(verde_hide_hdr, bool, 0644);
MODULE_PARM_DESC(verde_hide_hdr, "VERDE: remove the HDR block from the EDID while verde_infoframes is off, from the next EDID (default off)");
static bool verde_vrr_msa;
module_param(verde_vrr_msa, bool, 0444);
MODULE_PARM_DESC(verde_vrr_msa, "VERDE: let the DP receiver ignore MSA timing while VRR is active (default off)");

struct icc_i2c_msg {
	u8 code;
	u16 length;
	u8 count;
	u8 data[];
} __packed;

struct i2c_cmd_hdr {
	u8 major;
	u8 length;
	u8 minor;
	u8 count;
	u8 data[];
} __packed;

struct i2c_cmd_2_1 {
	u8 length;
	u8 reg_high;
	u8 reg_low;
	u8 data[];
} __packed;

struct i2c_cmd_write {
	u8 length;
	u8 reg_high;
	u8 reg_low;
	u8 data[];
} __packed;

struct i2c_cmd_mask {
	u8 length;
	u8 reg_high;
	u8 reg_low;
	u8 value;
	u8 mask[];
} __packed;

struct i2c_cmd_delay {
	u8 length;
	u8 time_low;
	u8 time_high;
	u8 unk_03;
} __packed;

struct i2c_cmd_waitset {
	u8 length;
	u8 reg_high;
	u8 reg_low;
	u8 value;
} __packed;

struct i2c_cmd_waitclear {
	u8 length;
	u8 reg_high;
	u8 reg_low;
	u8 value;
} __packed;

struct i2c_cmd_3_5 {
	u8 length;
	u8 reg_high;
	u8 reg_low;
	u8 value;
} __packed;

struct i2c_cmd_5_1 {
	u8 value;
} __packed;

struct i2c_cmd_5_3 {
	u8 value;
} __packed;

struct i2c_cmd_5_4 {
	u8 value;
} __packed;

struct i2c_cmd_5_5 {
	u8 value;
} __packed;

struct i2c_block {
	u8 length;
	u16 reg;
	u8 data[32];
};

struct i2c_context {
	struct i2c_block blocks[128];
	int block_index;
	u8 msg_buf[ICC_MSG_MAX_SIZE - sizeof(struct icc_msg)];
	u8 *msg_cur;
	struct icc_i2c_msg *msg_hdr;
};

static struct i2c_context i2c_ctx;
static DEFINE_MUTEX(i2c_lock);

static u8 hdmi_ic_type;
static u8 tmds_polarity;
static u8 tmds_ch_swap;
static u8 dp_polarity;
static u8 dp_ch_swap;
static bool scrambling;
static bool manual_timing;
static bool frl_output_active;
/* The FRL rate the IC trained with the sink, from its EDID notification */
static u8 frl_trained_rate;
module_param_named(frl_rate, frl_trained_rate, byte, 0444);
MODULE_PARM_DESC(frl_rate, "FRL rate in byte 0 of the last EDID notification (read only)");
static bool hdr_enabled;
static bool bt2020_enabled;
static unsigned long hdcp_abort_until;
/* VERDE sends event 3 once the output runs after a start. */
static DECLARE_COMPLETION(verde_link_up);

/* Track FRL failures for the current physical connection. */
static DEFINE_MUTEX(frl_state_lock);
static bool frl_edid_valid;
static u32 frl_edid_crc;
static unsigned int frl_sink_generation;
static bool frl_failed;
static bool frl_cleanup_failed;
static u8 frl_rate_max;
module_param_named(frl_rate_max, frl_rate_max, byte, 0444);
MODULE_PARM_DESC(frl_rate_max, "Highest FRL rate the IC reported for the current connection (read only)");
static bool sink_cta_422;
static bool sink_cta_444;
static u8 sink_y420_modes[256];
static bool sink_hf_vrr;
static bool sink_allm;
module_param_named(allm_sink, sink_allm, bool, 0444);
MODULE_PARM_DESC(allm_sink, "Y if the sink advertises ALLM in its HF-VSDB or HF-SCDB (read only)");
/* The connector content type is Game */
static bool allm_game;
/* Confirmed-on state; meaningful only while allm_valid is true. */
static bool allm_active;
/* A partial ICC failure makes the packet state unknown until a checked retry. */
static bool allm_valid;
module_param(allm_valid, bool, 0444);
MODULE_PARM_DESC(allm_valid, "Y if ALLM state is confirmed for the current output (read only)");
static bool allm_ready;
module_param(allm_active, bool, 0444);
MODULE_PARM_DESC(allm_active, "Y if ALLM is confirmed on; check allm_valid for unknown state (read only)");
/* The last logged 4K120 decision, reset by each EDID notification */
static int frl_decision_logged = -1;

/* Defined in frl-native.inc; also serializes TMDS setups and live ALLM updates. */
static struct mutex frl_setup_lock;
static int frl_send_hdcp_mode(u8 value);
static int frl_cleanup(void);
static bool frl_plan_valid(const struct ps5_hdmi_plan *plan);
static bool frl_mode_config(const struct drm_display_mode *mode, unsigned int max_bpc,
			    struct ps5_hdmi_frl_config *config);

#include "frl-detect.inc"
#include "frl-recovery.inc"

static struct frl_failure_cache frl_failures;

#include "frl-drop.inc"

static bool frl_sink_failed(void)
{
	bool failed;

	mutex_lock(&frl_state_lock);
	failed = frl_edid_valid && frl_failed;
	mutex_unlock(&frl_state_lock);
	return failed;
}

static unsigned int frl_get_sink_generation(void)
{
	unsigned int generation;

	mutex_lock(&frl_state_lock);
	generation = frl_sink_generation;
	mutex_unlock(&frl_state_lock);
	return generation;
}

u32 ps5_hdmi_connection_generation(void)
{
	return frl_get_sink_generation();
}
EXPORT_SYMBOL(ps5_hdmi_connection_generation);

static bool frl_output_safe(void)
{
	bool safe;

	mutex_lock(&frl_state_lock);
	safe = !frl_cleanup_failed;
	mutex_unlock(&frl_state_lock);
	return safe;
}

static struct ps5_hdmi_recovery_status recovery_status;
static atomic64_t recovery_request_id = ATOMIC64_INIT(0);

u64 ps5_hdmi_recovery_next_request(void)
{
	return atomic64_inc_return(&recovery_request_id);
}
EXPORT_SYMBOL(ps5_hdmi_recovery_next_request);

void ps5_hdmi_recovery_report(const struct ps5_hdmi_recovery_status *status)
{
	mutex_lock(&frl_state_lock);
	if (status->generation == frl_sink_generation &&
	    (status->request > recovery_status.request ||
	     (status->request == recovery_status.request &&
	      status->revision > recovery_status.revision)))
		recovery_status = *status;
	mutex_unlock(&frl_state_lock);
}
EXPORT_SYMBOL(ps5_hdmi_recovery_report);

static int recovery_status_get(char *buf, const struct kernel_param *kp)
{
	struct ps5_hdmi_recovery_status status;

	mutex_lock(&frl_state_lock);
	status = recovery_status;
	if (!frl_edid_valid || status.generation != frl_sink_generation)
		strscpy(status.state, "disconnected", sizeof(status.state));
	mutex_unlock(&frl_state_lock);
	return scnprintf(buf, PAGE_SIZE,
		"request=%llu state=%s attempts=%u error=%d requested=%ux%u@%u.%03u actual=%ux%u@%u.%03u transport=%s format=%u bpc=%u hdr=%u\n",
		status.request, status.state[0] ? status.state : "idle",
		status.attempts, status.error,
		status.requested_width, status.requested_height,
		status.requested_millihz / 1000, status.requested_millihz % 1000,
		status.actual_width, status.actual_height,
		status.actual_millihz / 1000, status.actual_millihz % 1000,
		status.actual_width ? status.frl ? "FRL" : "TMDS" : "none",
		status.format, status.bpc, status.hdr);
}

static const struct kernel_param_ops recovery_status_ops = {
	.get = recovery_status_get,
};
module_param_cb(recovery_status, &recovery_status_ops, NULL, 0444);
MODULE_PARM_DESC(recovery_status, "Last HDMI request, output and bounded recovery result (read only)");

static void frl_mark_failed(unsigned int generation)
{
	mutex_lock(&frl_state_lock);
	if (frl_edid_valid && generation == frl_sink_generation)
		frl_failed = true;
	mutex_unlock(&frl_state_lock);
}

static void frl_record_failure(const struct ps5_hdmi_plan *plan, bool fatal)
{
	mutex_lock(&frl_state_lock);
	if (frl_edid_valid && plan->generation == frl_sink_generation &&
	    (!READ_ONCE(frl_recovery) || fatal || !frl_failure_add(&frl_failures, plan)))
		frl_failed = true;
	mutex_unlock(&frl_state_lock);
}

/* A VRR setup failure keeps the fixed candidate. */
static void frl_finish_failure(const struct ps5_hdmi_plan *plan,
			       struct ps5_hdmi_setup_result *result, int cleanup)
{
	if (cleanup) {
		result->retry_fixed = false;
		pr_warn("output cleanup failed: %d; fixed retry withheld\n", cleanup);
	}
	if (plan && plan->generation == frl_get_sink_generation() && !result->retry_fixed)
		frl_record_failure(plan, cleanup != 0);
}

bool ps5_hdmi_recovery_enabled(void)
{
	return READ_ONCE(frl_recovery);
}
EXPORT_SYMBOL(ps5_hdmi_recovery_enabled);

static int frl_failed_set(const char *val, const struct kernel_param *kp)
{
	bool mark;
	int ret = kstrtobool(val, &mark);

	if (ret)
		return ret;
	/* Nothing to mark before HDMI init, e.g. from the command line. */
	if (!hdmi_ic_type)
		return 0;
	if (mark) {
		frl_mark_failed(frl_get_sink_generation());
	} else {
		mutex_lock(&frl_state_lock);
		frl_failed = false;
		memset(&frl_failures, 0, sizeof(frl_failures));
		frl_drop_reset();
		mutex_unlock(&frl_state_lock);
	}
	WRITE_ONCE(frl_decision_logged, -1);
	pr_info("native FRL %s for this display; replug or re-probe it to apply\n",
		mark ? "disabled" : "allowed again");
	return 0;
}

static int frl_failed_get(char *buf, const struct kernel_param *kp)
{
	return scnprintf(buf, PAGE_SIZE, "%c\n", frl_sink_failed() ? 'Y' : 'N');
}

static const struct kernel_param_ops frl_failed_ops = {
	.set = frl_failed_set,
	.get = frl_failed_get,
};
module_param_cb(frl_failed, &frl_failed_ops, NULL, 0644);
MODULE_PARM_DESC(frl_failed, "Y after native FRL failed on this display; write N or replug to try FRL again");

/* HDCP is off by default: authentication failures can leave the output muted. */
static int hdcp_mode = 3;

static int hdcp_mode_set(const char *val, const struct kernel_param *kp)
{
	int mode, ret = kstrtoint(val, 0, &mode);

	if (ret)
		return ret;
	if (mode < -1 || mode > 3)
		return -EINVAL;
	WRITE_ONCE(hdcp_mode, mode);
	/* Before HDMI init, hdmiSystemResume() sends it. */
	if (mode >= 0 && hdmi_ic_type == HDMI_IC_TYPE_FLAVA3)
		pr_info("HDCP mode %d sent: %d\n", mode, frl_send_hdcp_mode(mode));
	return 0;
}

static const struct kernel_param_ops hdcp_mode_ops = {
	.set = hdcp_mode_set,
	.get = param_get_int,
};
module_param_cb(hdcp_mode, &hdcp_mode_ops, &hdcp_mode, 0644);
MODULE_PARM_DESC(hdcp_mode, "HDCP mode for the HDMI output, applied at the next mode set: -1 = keep the existing setting, 0 = on, 1 = off, 2 = on with HDCP 2.2, 3 = off with the HDCP 2.2 bit set (default)");

static void i2c_init(u8 code)
{
	mutex_lock(&i2c_lock);
	i2c_ctx.msg_cur = i2c_ctx.msg_buf;
	i2c_ctx.msg_hdr = (struct icc_i2c_msg *)i2c_ctx.msg_cur;

	i2c_ctx.msg_hdr->code = code;
	i2c_ctx.msg_hdr->length = 0;
	i2c_ctx.msg_hdr->count = 0;
	i2c_ctx.block_index = -1;

	i2c_ctx.msg_cur += sizeof(*i2c_ctx.msg_hdr);
}

static int i2c_exec(void)
{
	u8 buf[ICC_MSG_MAX_SIZE] = {};
	struct icc_msg *msg = (struct icc_msg *)buf;
	int ret;

	i2c_ctx.msg_hdr->length = i2c_ctx.msg_cur - i2c_ctx.msg_buf;

	msg->service_id = ICC_SERVICE_ID_HDMI;
	msg->msg_type = 0;
	msg->length = sizeof(*msg) + i2c_ctx.msg_hdr->length;
	memcpy(msg->data, i2c_ctx.msg_hdr, i2c_ctx.msg_hdr->length);
	mutex_unlock(&i2c_lock);

	ret = icc_query(buf, buf);
	if (ret)
		return ret;
	if (msg->service_id != ICC_SERVICE_ID_HDMI || msg->msg_type != 0x4000 ||
	    msg->length < sizeof(*msg) + 2 || msg->length > ICC_MSG_MAX_SIZE)
		return -EPROTO;
	if (msg->data[0] || msg->data[1])
		return -EIO;

	return 0;
}

static void i2c_write_block(struct i2c_block *block, size_t count)
{
	struct i2c_cmd_hdr *hdr = (struct i2c_cmd_hdr *)i2c_ctx.msg_cur;
	int i;

	hdr->major = 2;
	hdr->minor = 2;
	hdr->count = count;
	hdr->length = sizeof(*hdr);
	i2c_ctx.msg_cur += sizeof(*hdr);

	for (i = 0; i < count; i++) {
		struct i2c_cmd_write *cmd = (struct i2c_cmd_write *)i2c_ctx.msg_cur;

		cmd->length = block[i].length;
		cmd->reg_low = block[i].reg & 0xff;
		cmd->reg_high = block[i].reg >> 8;
		memcpy(cmd->data, block[i].data, block[i].length);

		i2c_ctx.msg_cur += sizeof(*cmd) + cmd->length;
		hdr->length += sizeof(*cmd) + cmd->length;
	}

	i2c_ctx.msg_hdr->count++;
}

static void i2c_begin_block(void)
{
	i2c_ctx.block_index = 0;
}

static void i2c_end_block(void)
{
	if (i2c_ctx.block_index > 0)
		i2c_write_block(i2c_ctx.blocks, i2c_ctx.block_index);
	i2c_ctx.block_index = -1;
}

static void i2c_write_data(u16 reg, u8 value[], size_t count)
{
	struct i2c_block *block;
	bool new_block = i2c_ctx.block_index == -1;

	if (new_block)
		i2c_begin_block();

	block = &i2c_ctx.blocks[i2c_ctx.block_index++];
	block->reg = reg;
	block->length = count;
	memcpy(block->data, value, count);

	if (new_block)
		i2c_end_block();
}

static void i2c_write(u16 reg, u8 value)
{
	i2c_write_data(reg, &value, 1);
}

static void i2c_cmd_2_1(u16 reg, u8 unk)
{
	struct i2c_cmd_hdr *hdr = (struct i2c_cmd_hdr *)i2c_ctx.msg_cur;
	hdr->major = 2;
	hdr->minor = 1;
	hdr->count = 1;
	hdr->length = sizeof(*hdr);
	i2c_ctx.msg_cur += sizeof(*hdr);

	struct i2c_cmd_2_1 *cmd = (struct i2c_cmd_2_1 *)i2c_ctx.msg_cur;
	cmd->length = 1;
	cmd->reg_low = reg & 0xff;
	cmd->reg_high = reg >> 8;
	cmd->data[0] = unk;
	i2c_ctx.msg_cur += sizeof(*cmd) + cmd->length;
	hdr->length += sizeof(*cmd) + cmd->length;

	i2c_ctx.msg_hdr->count++;
}

static void i2c_delay(u16 time)
{
	struct i2c_cmd_hdr *hdr = (struct i2c_cmd_hdr *)i2c_ctx.msg_cur;
	hdr->major = 3;
	hdr->minor = 1;
	hdr->count = 1;
	hdr->length = sizeof(*hdr);
	i2c_ctx.msg_cur += sizeof(*hdr);

	struct i2c_cmd_delay *cmd = (struct i2c_cmd_delay *)i2c_ctx.msg_cur;
	cmd->length = 0;
	cmd->time_low = time & 0xff;
	cmd->time_high = time >> 8;
	cmd->unk_03 = 0;
	i2c_ctx.msg_cur += sizeof(*cmd) + cmd->length;
	hdr->length += sizeof(*cmd) + cmd->length;

	i2c_ctx.msg_hdr->count++;
}

static void i2c_mask(u16 reg, u8 value, u8 mask)
{
	struct i2c_cmd_hdr *hdr = (struct i2c_cmd_hdr *)i2c_ctx.msg_cur;
	hdr->major = 2;
	hdr->minor = 3;
	hdr->count = 1;
	hdr->length = sizeof(*hdr);
	i2c_ctx.msg_cur += sizeof(*hdr);

	struct i2c_cmd_mask *cmd = (struct i2c_cmd_mask *)i2c_ctx.msg_cur;
	cmd->length = 1;
	cmd->reg_low = reg & 0xff;
	cmd->reg_high = reg >> 8;
	cmd->value = value;
	cmd->mask[0] = mask;
	i2c_ctx.msg_cur += sizeof(*cmd) + cmd->length;
	hdr->length += sizeof(*cmd) + cmd->length;

	i2c_ctx.msg_hdr->count++;
}

static void i2c_waitset(u16 reg, u8 value)
{
	struct i2c_cmd_hdr *hdr = (struct i2c_cmd_hdr *)i2c_ctx.msg_cur;
	hdr->major = 3;
	hdr->minor = 2;
	hdr->count = 1;
	hdr->length = sizeof(*hdr);
	i2c_ctx.msg_cur += sizeof(*hdr);

	struct i2c_cmd_waitset *cmd = (struct i2c_cmd_waitset *)i2c_ctx.msg_cur;
	cmd->length = 0;
	cmd->reg_low = reg & 0xff;
	cmd->reg_high = reg >> 8;
	cmd->value = value;
	i2c_ctx.msg_cur += sizeof(*cmd) + cmd->length;
	hdr->length += sizeof(*cmd) + cmd->length;

	i2c_ctx.msg_hdr->count++;
}

static void i2c_waitclear(u16 reg, u8 value)
{
	struct i2c_cmd_hdr *hdr = (struct i2c_cmd_hdr *)i2c_ctx.msg_cur;
	hdr->major = 3;
	hdr->minor = 3;
	hdr->count = 1;
	hdr->length = sizeof(*hdr);
	i2c_ctx.msg_cur += sizeof(*hdr);

	struct i2c_cmd_waitclear *cmd = (struct i2c_cmd_waitclear *)i2c_ctx.msg_cur;
	cmd->length = 0;
	cmd->reg_low = reg & 0xff;
	cmd->reg_high = reg >> 8;
	cmd->value = value;
	i2c_ctx.msg_cur += sizeof(*cmd) + cmd->length;
	hdr->length += sizeof(*cmd) + cmd->length;

	i2c_ctx.msg_hdr->count++;
}

static void i2c_cmd_3_5(u16 reg, u8 value)
{
	struct i2c_cmd_hdr *hdr = (struct i2c_cmd_hdr *)i2c_ctx.msg_cur;
	hdr->major = 3;
	hdr->minor = 5;
	hdr->count = 1;
	hdr->length = sizeof(*hdr);
	i2c_ctx.msg_cur += sizeof(*hdr);

	struct i2c_cmd_3_5 *cmd = (struct i2c_cmd_3_5 *)i2c_ctx.msg_cur;
	cmd->length = 0;
	cmd->reg_low = reg & 0xff;
	cmd->reg_high = reg >> 8;
	cmd->value = value;
	i2c_ctx.msg_cur += sizeof(*cmd) + cmd->length;
	hdr->length += sizeof(*cmd) + cmd->length;

	i2c_ctx.msg_hdr->count++;
}

static void i2c_cmd_4_16(void *data, size_t size)
{
	struct i2c_cmd_hdr *hdr = (struct i2c_cmd_hdr *)i2c_ctx.msg_cur;
	hdr->major = 4;
	hdr->minor = 16;
	hdr->count = 1;
	hdr->length = sizeof(*hdr);
	i2c_ctx.msg_cur += sizeof(*hdr);

	memcpy(i2c_ctx.msg_cur, data, size);
	i2c_ctx.msg_cur += size;
	hdr->length += size;

	i2c_ctx.msg_hdr->count++;
}

static void i2c_cmd_5_3(u8 unk)
{
	struct i2c_cmd_hdr *hdr = (struct i2c_cmd_hdr *)i2c_ctx.msg_cur;
	hdr->major = 5;
	hdr->minor = 3;
	hdr->count = 1;
	hdr->length = sizeof(*hdr);
	i2c_ctx.msg_cur += sizeof(*hdr);

	struct i2c_cmd_5_3 *cmd = (struct i2c_cmd_5_3 *)i2c_ctx.msg_cur;
	cmd->value = unk;
	i2c_ctx.msg_cur += sizeof(*cmd);
	hdr->length += sizeof(*cmd);

	i2c_ctx.msg_hdr->count++;
}

static void i2c_cmd_5_4(u8 event)
{
	struct i2c_cmd_hdr *hdr = (struct i2c_cmd_hdr *)i2c_ctx.msg_cur;
	hdr->major = 5;
	hdr->minor = 4;
	hdr->count = 1;
	hdr->length = sizeof(*hdr);
	i2c_ctx.msg_cur += sizeof(*hdr);

	struct i2c_cmd_5_4 *cmd = (struct i2c_cmd_5_4 *)i2c_ctx.msg_cur;
	cmd->value = event;
	i2c_ctx.msg_cur += sizeof(*cmd);
	hdr->length += sizeof(*cmd);

	i2c_ctx.msg_hdr->count++;
}

static void i2c_cmd_5_5(u8 event)
{
	struct i2c_cmd_hdr *hdr = (struct i2c_cmd_hdr *)i2c_ctx.msg_cur;
	hdr->major = 5;
	hdr->minor = 5;
	hdr->count = 1;
	hdr->length = sizeof(*hdr);
	i2c_ctx.msg_cur += sizeof(*hdr);

	struct i2c_cmd_5_5 *cmd = (struct i2c_cmd_5_5 *)i2c_ctx.msg_cur;
	cmd->value = event;
	i2c_ctx.msg_cur += sizeof(*cmd);
	hdr->length += sizeof(*cmd);

	i2c_ctx.msg_hdr->count++;
}

static void i2c_cmd_5_1(u8 value)
{
	struct i2c_cmd_hdr *hdr = (struct i2c_cmd_hdr *)i2c_ctx.msg_cur;
	hdr->major = 5;
	hdr->minor = 1;
	hdr->count = 1;
	hdr->length = sizeof(*hdr);
	i2c_ctx.msg_cur += sizeof(*hdr);

	struct i2c_cmd_5_1 *cmd = (struct i2c_cmd_5_1 *)i2c_ctx.msg_cur;
	cmd->value = value;
	i2c_ctx.msg_cur += sizeof(*cmd);
	hdr->length += sizeof(*cmd);

	i2c_ctx.msg_hdr->count++;
}

/* The last verde_hdcp value the bridge accepted, or -1. */
static int verde_hdcp_sent = -1;

/* 5/1 alone, as the PS5 OS sends it on VERDE; it applies at the next start. */
static void verde_send_hdcp_mode(void)
{
	int mode = READ_ONCE(verde_hdcp);
	int ret;

	if (mode < 0 || mode > 3)
		return;
	i2c_init(0);
	i2c_cmd_5_1(mode);
	ret = i2c_exec();
	if (!ret)
		WRITE_ONCE(verde_hdcp_sent, mode);
	pr_info("verde: HDCP mode %d sent: %d\n", mode, ret);
}

static int stopHdcpHw(void)
{
	u8 buf[ICC_MSG_MAX_SIZE] = {};
	struct icc_msg *msg = (struct icc_msg *)buf;

	msg->service_id = ICC_SERVICE_ID_GENERAL;
	msg->msg_type = 0x1f;
	msg->length = ICC_MSG_MIN_SIZE;

	return icc_query(buf, buf);
}

static void sceSetBackToUnpluggedSequence(void)
{
	static u8 data[] = {0x11, 0x51, 0x09, 0x00, 0x02, 0x09, 0x03, 0x01, 0x01, 0x70, 0x5f, 0x80, 0x80, 0x03, 0x08, 0x01, 0x01, 0x00, 0x32, 0x00, 0x00, 0x02, 0x09, 0x03, 0x01, 0x01, 0x7a, 0x88, 0xff, 0xff, 0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01, 0x02, 0x09, 0x03, 0x01, 0x01, 0x74, 0x0a, 0xff, 0xff, 0x03, 0x08, 0x03, 0x01, 0x00, 0x74, 0x0a, 0xff, 0x02, 0x09, 0x03, 0x01, 0x01, 0x74, 0x19, 0x05, 0x07, 0x02, 0x09, 0x03, 0x01, 0x01, 0x7a, 0x8b, 0x00, 0x07, 0x03, 0x08, 0x01, 0x01, 0x00, 0x32, 0x00, 0x00};
	i2c_init(0);
	i2c_cmd_4_16(data, sizeof(data));
	i2c_exec();
}

static void sceSetBackToWaitResolutionSequence(void)
{
	static u8 data[] = {0x12, 0x47, 0x08, 0x00, 0x02, 0x09, 0x03, 0x01, 0x01, 0x70, 0x5f, 0x80, 0x80, 0x02, 0x08, 0x02, 0x01, 0x01, 0x7a, 0x88, 0xff, 0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01, 0x02, 0x08, 0x02, 0x01, 0x01, 0x74, 0x0a, 0xff, 0x03, 0x08, 0x03, 0x01, 0x00, 0x74, 0x0a, 0xff, 0x02, 0x09, 0x03, 0x01, 0x01, 0x74, 0x19, 0x05, 0x07, 0x02, 0x09, 0x03, 0x01, 0x01, 0x7a, 0x8b, 0x00, 0x07, 0x03, 0x08, 0x01, 0x01, 0x00, 0x64, 0x00, 0x00};
	i2c_init(0);
	i2c_cmd_4_16(data, sizeof(data));
	i2c_exec();
}

static void i2c_cmd_4_2(void)
{
	static u8 data[] = {0x31, 0x7a, 0xb8, 0x08, 0x32, 0x7a, 0xb0, 0x05, 0x33, 0x7a, 0xa0, 0x05, 0x34, 0x7a, 0xe1, 0x01, 0x35, 0x7a, 0xe2, 0x01, 0x36, 0x7a, 0xe0, 0x01, 0x37, 0x7c, 0x00, 0x05};

	i2c_init(0);

	struct i2c_cmd_hdr *hdr = (struct i2c_cmd_hdr *)i2c_ctx.msg_cur;
	hdr->major = 4;
	hdr->minor = 2;
	hdr->count = 7;
	hdr->length = sizeof(*hdr);
	i2c_ctx.msg_cur += sizeof(*hdr);

	memcpy(i2c_ctx.msg_cur, data, sizeof(data));
	i2c_ctx.msg_cur += sizeof(data);
	hdr->length += sizeof(data);

	i2c_ctx.msg_hdr->count++;

	i2c_exec();
}

static void sceSetHdcpSequence1st(void)
{
	static u8 data[] = {0x0b, 0x91, 0x0f, 0x00, 0x02, 0x0c, 0x02, 0x02, 0x01, 0x7a, 0x8b, 0x05, 0x01, 0x7a, 0x88, 0xff, 0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01, 0x02, 0x11, 0x02, 0x03, 0x02, 0x10, 0xe5, 0xff, 0xff, 0x01, 0x7a, 0x85, 0x00, 0x01, 0x7a, 0x83, 0x84, 0x03, 0x08, 0x02, 0x01, 0x00, 0x7a, 0x84, 0xa0, 0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01, 0x02, 0x08, 0x01, 0x01, 0x01, 0x7a, 0x83, 0x83, 0x03, 0x08, 0x02, 0x01, 0x00, 0x7a, 0x84, 0xa0, 0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01, 0x03, 0x08, 0x01, 0x01, 0x00, 0x0f, 0x00, 0x00, 0x02, 0x08, 0x01, 0x01, 0x01, 0x7a, 0x83, 0x84, 0x03, 0x08, 0x02, 0x01, 0x00, 0x7a, 0x84, 0xa0, 0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01, 0x02, 0x10, 0x02, 0x03, 0x01, 0x10, 0xe6, 0xff, 0x01, 0x7a, 0x85, 0x00, 0x01, 0x7a, 0x83, 0xe3, 0x03, 0x08, 0x02, 0x01, 0x00, 0x7a, 0x84, 0xa0, 0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01};

	i2c_init(0);
	i2c_cmd_4_16(data, sizeof(data));
	i2c_exec();
}

static void sceSetHdcpSequence2nd(void)
{
	static u8 data[] = {0x0c, 0x39, 0x06, 0x00, 0x02, 0x0d, 0x02, 0x02, 0x02, 0x10, 0xe5, 0xff, 0xff, 0x01, 0x7a, 0x83, 0xdc, 0x03, 0x08, 0x02, 0x01, 0x00, 0x7a, 0x84, 0xa0, 0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01, 0x02, 0x08, 0x01, 0x01, 0x01, 0x7a, 0x83, 0xc4, 0x03, 0x08, 0x02, 0x01, 0x00, 0x7a, 0x84, 0xa0, 0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01};
	i2c_init(0);
	i2c_cmd_4_16(data, sizeof(data));
	i2c_exec();
}

static void sceSetHdcpSequence3rd(void)
{
	static u8 data[] = {0x0d, 0x21, 0x01, 0x00, 0x02, 0x1d, 0x02, 0x06, 0x01, 0x10, 0xe7, 0xff, 0x01, 0x7a, 0x8b, 0x03, 0x02, 0x10, 0xe5, 0xff, 0xff, 0x01, 0x7a, 0x9d, 0x4f, 0x01, 0x7a, 0x83, 0x8e, 0x01, 0x7e, 0x03, 0x10};
	i2c_init(0);
	i2c_cmd_4_16(data, sizeof(data));
	i2c_exec();
}

static void sceSetEdidSequence(int sequence)
{
	static u8 seq_0[] = {0x04, 0x3f, 0x06, 0x00, 0x02, 0x0c, 0x02, 0x02, 0x01, 0x7a, 0x88, 0xff, 0x01, 0x7a, 0x83, 0x88, 0x03, 0x08, 0x02, 0x01, 0x00, 0x7a, 0x84, 0xa0, 0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01, 0x02, 0x0f, 0x02, 0x02, 0x01, 0x7a, 0x9c, 0x0e, 0x04, 0x7a, 0x80, 0x00, 0x00, 0x7f, 0x82, 0x03, 0x08, 0x02, 0x01, 0x00, 0x7a, 0x84, 0xa0, 0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01};
	static u8 seq_1[] = {0x05, 0x3f, 0x06, 0x00, 0x02, 0x0c, 0x02, 0x02, 0x01, 0x7a, 0x88, 0xff, 0x01, 0x7a, 0x83, 0x88, 0x03, 0x08, 0x02, 0x01, 0x00, 0x7a, 0x84, 0xa0, 0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01, 0x02, 0x0f, 0x02, 0x02, 0x01, 0x7a, 0x9c, 0x0e, 0x04, 0x7a, 0x80, 0x00, 0x80, 0x7f, 0x82, 0x03, 0x08, 0x02, 0x01, 0x00, 0x7a, 0x84, 0xa0, 0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01};
	static u8 seq_2[] = {0x06, 0x3f, 0x06, 0x00, 0x02, 0x0c, 0x02, 0x02, 0x01, 0x7a, 0x88, 0xff, 0x01, 0x7a, 0x83, 0x88, 0x03, 0x08, 0x02, 0x01, 0x00, 0x7a, 0x84, 0xa0, 0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01, 0x02, 0x0f, 0x02, 0x02, 0x01, 0x7a, 0x9c, 0x0e, 0x04, 0x7a, 0x80, 0x01, 0x00, 0x7f, 0x82, 0x03, 0x08, 0x02, 0x01, 0x00, 0x7a, 0x84, 0xa0, 0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01};
	static u8 seq_3[] = {0x07, 0x3f, 0x06, 0x00, 0x02, 0x0c, 0x02, 0x02, 0x01, 0x7a, 0x88, 0xff, 0x01, 0x7a, 0x83, 0x88, 0x03, 0x08, 0x02, 0x01, 0x00, 0x7a, 0x84, 0xa0, 0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01, 0x02, 0x0f, 0x02, 0x02, 0x01, 0x7a, 0x9c, 0x0e, 0x04, 0x7a, 0x80, 0x01, 0x80, 0x7f, 0x82, 0x03, 0x08, 0x02, 0x01, 0x00, 0x7a, 0x84, 0xa0, 0x03, 0x08, 0x03, 0x01, 0x00, 0x7a, 0x84, 0x01};

	i2c_init(0);
	if (sequence == 0) {
		i2c_cmd_4_16(seq_0, sizeof(seq_0));
	} else if (sequence == 1) {
		i2c_cmd_4_16(seq_1, sizeof(seq_1));
	} else if (sequence == 2) {
		i2c_cmd_4_16(seq_2, sizeof(seq_2));
	} else if (sequence == 3) {
		i2c_cmd_4_16(seq_3, sizeof(seq_3));
	}
	i2c_exec();
}

static void sceSetWaitPllSequence(void)
{
	static u8 data[] = {0x0a, 0x15, 0x02, 0x00, 0x02, 0x09, 0x03, 0x01, 0x01, 0x70, 0x21, 0xff, 0xff, 0x03, 0x08, 0x01, 0x01, 0x00, 0x64, 0x00, 0x00};
	i2c_init(0);
	i2c_cmd_4_16(data, sizeof(data));
	i2c_exec();
}

static void unk_akv(void)
{
	i2c_init(4);
	i2c_begin_block();
	i2c_write(0x7006, 0x12);
	i2c_write(0x7a88, 0xff);
	i2c_end_block();
	i2c_waitclear(0x7a84, 0x01);
	i2c_cmd_2_1(0x7a83, 0x88);
	i2c_waitset(0x7a84, 0xa0);
	i2c_waitclear(0x7a84, 0x01);
	i2c_begin_block();
	i2c_write(0x7a8b, 0x05);
	i2c_write(0x7a89, 0x01);
	i2c_end_block();
	i2c_delay(20);
	i2c_cmd_2_1(0x7a83, 0x0e);
	i2c_waitset(0x7a84, 0xa0);
	i2c_exec();
}

static void sceControlHdmiEvent(u8 enable)
{
	i2c_init(4);
	i2c_cmd_5_4(enable);
	i2c_exec();
}

void hdmiSystemResume(void)
{
	int mode = READ_ONCE(hdcp_mode);
	int ret;

	if (hdmi_ic_type == HDMI_IC_TYPE_FLAVA3) {
		/* Needed for audio to come back after a replug. */
		sceSetBackToUnpluggedSequence();
		sceSetBackToWaitResolutionSequence();
		i2c_cmd_4_2();
		// sceSetHdcpSequence1st();
		// sceSetHdcpSequence2nd();
		// sceSetHdcpSequence3rd();
		sceSetEdidSequence(0);
		sceSetEdidSequence(1);
		sceSetEdidSequence(2);
		sceSetEdidSequence(3);
		sceSetWaitPllSequence();
		unk_akv();
		/* Set the HDCP mode before enabling HDMI events. */
		if (mode >= 0) {
			ret = frl_send_hdcp_mode(mode);
			if (ret)
				pr_warn("HDCP mode %d failed at init: %d\n", mode, ret);
		}
	} else if (hdmi_ic_type == HDMI_IC_TYPE_VERDE) {
		verde_send_hdcp_mode();
	}
	sceControlHdmiEvent(1);
}
EXPORT_SYMBOL(hdmiSystemResume);

static int initIsrForFlava3(void)
{
	i2c_init(0);
	i2c_begin_block();
	i2c_write(0x705f, READ_ONCE(vrr_setup_pending) ? 0x92 : 0x12);
	i2c_write(0x6004, 0x80);
	i2c_write(0x6020, 0x00);
	i2c_write(0x7007, 0xff);
	i2c_write(0x100c, 0x01);
	i2c_write(0x6008, 0xc0);
	i2c_write(0x6207, 0x00);
	i2c_write(0x621b, 0x00);
	i2c_write_data(0x6080, (u8[]){0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, 6);
	i2c_write_data(0x6090, (u8[]){0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, 8);
	i2c_write_data(0x10e7, (u8[]){0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, 8);
	i2c_write_data(0x10e9, (u8[]){0xff, 0xff}, 2);
	i2c_write_data(0x10f0, (u8[]){0xff, 0x07, 0x00, 0x0f, 0x00, 0x56, 0x00, 0x00, 0xd0, 0x00}, 10);
	i2c_write(0x7018, (tmds_polarity == 1) << 1);
	i2c_end_block();
	if (tmds_ch_swap == 1) {
		i2c_mask(0x701a, 0xb1, 0xff);
	}
	return i2c_exec();
}

static int initDpForFlava3(unsigned int delay_ms)
{
	i2c_init(0);
	i2c_begin_block();
	i2c_write(0x6a03, 0x04);
	i2c_write(0x60a2, 0xf1);
	i2c_write(0x60bf, 0x03);
	i2c_write(0x60c0, 0xef);
	i2c_write(0x60c3, 0x4d);
	i2c_write(0x60c7, 0x85);
	i2c_write(0x60bf, 0x04);
	i2c_write(0x60c7, 0x84);
	if (dp_polarity != 0xff) {
		i2c_write(0x600e, dp_polarity << 4);
	}
	if (dp_ch_swap != 0xff) {
		i2c_write(0x600b, dp_ch_swap);
	}
	i2c_write_data(0x6220, (u8[]){0x40, 0x00, 0x80, 0x00, 0x00, 0x01, 0x02}, 7);
	i2c_write_data(0x6028, (u8[]){0x01, 0x02}, 2);
	i2c_write_data(0x6058, (u8[]){0x01, 0x02, 0x03, 0x04}, 4);
	i2c_write(0x62af, 0x01);
	i2c_write(0x6207, 0x00);
	i2c_write(0x621b, 0x00);
	i2c_write(0x60e0, 0x1e);
	i2c_write(0x603c, 0x04);
	i2c_write(0x100e, 0x10);
	i2c_end_block();
	i2c_delay(delay_ms);
	i2c_write(0x6005, 0x01);
	i2c_delay(delay_ms);
	i2c_write(0x6008, 0x00);
	return i2c_exec();
}

static int configVSyncSettingFlava3(void)
{
	i2c_init(1);
	i2c_begin_block();
	i2c_write(0x1047, 0x00);
	i2c_write(0x6064, 0x01);
	i2c_write_data(0x600c, (u8[]){0x01, 0x00}, 2);
	i2c_write(0x6c07, 0x00);
	i2c_write_data(0x7214, (u8[]){0x00, 0x00}, 2);
	i2c_end_block();
	return i2c_exec();
}

bool ps5_hdmi_vrr_failed(void)
{
	bool failed;

	mutex_lock(&frl_state_lock);
	failed = vrr_failed && vrr_failed_generation == frl_sink_generation;
	mutex_unlock(&frl_state_lock);
	return failed;
}
EXPORT_SYMBOL(ps5_hdmi_vrr_failed);

static bool vrr_fail_generation(unsigned int generation)
{
	bool same_generation;

	mutex_lock(&frl_state_lock);
	same_generation = generation == frl_sink_generation;
	if (same_generation) {
		if (!vrr_failed || vrr_failed_generation != generation)
			pr_warn("FreeSync failed; retrying this sink at fixed refresh\n");
		vrr_failed = true;
		vrr_failed_generation = generation;
	}
	mutex_unlock(&frl_state_lock);
	return same_generation;
}

bool ps5_hdmi_vrr_enabled(void)
{
	if (hdmi_ic_type == HDMI_IC_TYPE_VERDE)
		return READ_ONCE(verde_vrr);
	return vrr && hdmi_ic_type == HDMI_IC_TYPE_FLAVA3;
}
EXPORT_SYMBOL(ps5_hdmi_vrr_enabled);

/* FLAVA3 loses its input when told to ignore MSA timing; VERDE reports it can. */
bool ps5_hdmi_clear_ignore_msa(void)
{
	if (hdmi_ic_type == HDMI_IC_TYPE_VERDE && READ_ONCE(verde_vrr_msa))
		return false;
	return ps5_hdmi_vrr_enabled();
}
EXPORT_SYMBOL(ps5_hdmi_clear_ignore_msa);

/* One value, so readers never mix two EDIDs. */
void ps5_hdmi_vrr_set_caps(unsigned int min_hz, unsigned int max_hz)
{
	u16 range = 0;

	if (min_hz && min_hz < max_hz && max_hz <= 255)
		range = min_hz | max_hz << 8;
	WRITE_ONCE(vrr_range, range);
}
EXPORT_SYMBOL(ps5_hdmi_vrr_set_caps);

/* Sony's 1440p SDP fields exist for these modes only. */
static bool vrr_mode_ok(const struct drm_display_mode *mode)
{
	u8 vic;

	if (!mode || mode->flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN |
				    DRM_MODE_FLAG_3D_MASK) ||
	    mode->vscan > 1)
		return false;
	vic = drm_match_cea_mode(mode);
	if (vic == 16 || vic == 63 || vic == 97 || vic == 117 || vic == 118)
		return true;
	if (mode->hdisplay != 2560 || mode->hsync_start != 2608 ||
	    mode->hsync_end != 2640 || mode->htotal != 2720 ||
	    mode->vdisplay != 1440 || mode->vsync_start != 1443 ||
	    mode->vsync_end != 1448 ||
	    mode->flags != (DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC))
		return false;
	return (mode->vtotal == 1481 && (mode->clock == 241500 || mode->clock == 241700)) ||
	       (mode->vtotal == 1525 && (mode->clock == 497500 || mode->clock == 497750));
}

bool ps5_hdmi_vrr_allowed(const struct drm_display_mode *mode)
{
	u16 range = READ_ONCE(vrr_range);
	unsigned int refresh;

	if (!ps5_hdmi_vrr_enabled() || !range || !vrr_mode_ok(mode) || ps5_hdmi_vrr_failed())
		return false;
	if (hdmi_ic_type == HDMI_IC_TYPE_VERDE && !READ_ONCE(sink_hf_vrr))
		return false;
	refresh = drm_mode_vrefresh(mode);
	return refresh >= (range & 0xff) && refresh <= (range >> 8);
}
EXPORT_SYMBOL(ps5_hdmi_vrr_allowed);

static void vrr_queue_follow(const struct drm_display_mode *mode)
{
	i2c_write(0x6064, 0x03);
	i2c_write(0x1047, 0x30);
	i2c_write_data(0x600c, (u8[]){0x01, 0x00}, 2);
	/* Per-resolution value, as the PS5 OS sets it. */
	if (mode->vdisplay == 2160)
		i2c_write_data(0x6224, (u8[]){0x40, 0x0f}, 2);
	else if (mode->vdisplay == 1440)
		i2c_write_data(0x6224, (u8[]){0x90, 0x09}, 2);
	else if (mode->vdisplay == 1080)
		i2c_write_data(0x6224, (u8[]){0xbc, 0x07}, 2);
	else
		i2c_write_data(0x6224, (u8[]){0x00, 0x01}, 2);
	i2c_write(0x6c07, 0x80);
}

/* AMD FreeSync SPD: supported, enabled and active. */
static void vrr_queue_freesync(unsigned int refresh)
{
	u8 spd[30] = { 0x83, 0x01, 0x08, 0x00, 0x1a, 0x00, 0x00, 0x00, 0x00, 0x07,
		       READ_ONCE(vrr_range) & 0xff, refresh };
	u8 sum = 0;
	int i;

	for (i = 0; i < 12; i++)
		sum += spd[i];
	spd[3] = -sum;
	i2c_write_data(0x7240, spd, sizeof(spd));
	i2c_mask(0x7203, 0x20, 0x20);
	i2c_write(0x7204, 0x20);
	i2c_waitclear(0x7204, 0x20);
}

/*
 * Set up bridge follow mode and metadata while video is muted.
 * Caller holds frl_setup_lock; on failure video stays muted.
 */
static int vrr_output_started(const struct drm_display_mode *mode, bool source_vrr,
			      unsigned int generation,
			      struct ps5_hdmi_setup_result *result)
{
	unsigned int refresh;
	int ret;

	lockdep_assert_held(&frl_setup_lock);
	if (generation != frl_get_sink_generation())
		return -ENODEV;
	if (!ps5_hdmi_vrr_enabled()) {
		WRITE_ONCE(vrr_setup_pending, false);
		return 0;
	}
	if (!ps5_hdmi_vrr_allowed(mode)) {
		/* A queued commit may already use a variable stream. */
		if (source_vrr) {
			ret = -EAGAIN;
			goto fail;
		}
		WRITE_ONCE(vrr_setup_pending, false);
		return 0;
	}
	refresh = min(drm_mode_vrefresh(mode), 255);
	if (generation != frl_get_sink_generation())
		return -ENODEV;
	i2c_init(1);
	i2c_begin_block();
	vrr_queue_follow(mode);
	i2c_end_block();
	ret = i2c_exec();
	if (ret)
		goto fail;
	if (generation != frl_get_sink_generation())
		return -ENODEV;
	i2c_init(1);
	vrr_queue_freesync(refresh);
	ret = i2c_exec();
	if (ret)
		goto fail;
	if (generation != frl_get_sink_generation())
		return -ENODEV;
	WRITE_ONCE(vrr_setup_pending, false);
	pr_info("FreeSync configured before unmute, %u lines, up to %u Hz\n",
		mode->vdisplay, refresh);
	return 0;
fail:
	pr_warn("VRR preparation failed: %d; keeping video muted\n", ret);
	if (!vrr_fail_generation(generation))
		return -ENODEV;
	result->generation = generation;
	result->retry_fixed = true;
	return ret;
}

static int configParamFlava3Pre(void)
{
	i2c_init(1);
	i2c_begin_block();
	i2c_write_data(0x6224, (u8[]){0x00, 0x01}, 2);
	i2c_write_data(0x1047, (u8[]){0x00}, 1);
	i2c_write_data(0x1050, (u8[]){0x00, 0x00, 0x00, 0x00}, 4);
	i2c_write(0x7215, 0x00);
	i2c_write(0x7077, 0x00);
	i2c_write(0x7079, 0x80);
	i2c_end_block();
	return i2c_exec();
}

static int configLinkTrainingFlava3(void)
{
	i2c_init(1);
	i2c_begin_block();
	i2c_write_data(0x600c, (u8[]){0x01, 0x00}, 2);
	i2c_write_data(0x6c00, (u8[]){0x1e, 0x84, 0x00}, 3);
	i2c_end_block();
	i2c_mask(0x6005, 0x01, 0x01);
	i2c_delay(2);
	i2c_mask(0x6006, 0x04, 0x04);
	i2c_delay(2);
	i2c_write(0x6a03, 0x47);
	i2c_delay(10);
	i2c_waitset(0x60f8, 0xff);
	i2c_waitset(0x60f9, 0x01);
	i2c_write(0x6a01, 0x4d);
	i2c_waitset(0x60f9, 0x1a);
	i2c_waitset(0x6083, 0x02);
	return i2c_exec();
}

static int initHdmiPhyForFlava3_1st(void)
{
	i2c_init(0);
	i2c_begin_block();
	i2c_write(0x7022, 0x03);
	i2c_write(0x7030, 0x40);
	i2c_write_data(0x7024, (u8[]){0x04, 0x54}, 2);
	i2c_write(0x7030, 0x41);
	i2c_write_data(0x7024, (u8[]){0x04, 0x54}, 2);
	i2c_write(0x7030, 0x42);
	i2c_write_data(0x7024, (u8[]){0x04, 0x34}, 2);
	i2c_write(0x7030, 0x43);
	i2c_write_data(0x7024, (u8[]){0x04, 0x34}, 2);
	i2c_write(0x7030, 0x04);
	i2c_write_data(0x7024, (u8[]){0x04, 0x71}, 2);
	i2c_write(0x7030, 0x14);
	i2c_write(0x7025, 0x71);
	i2c_write(0x7030, 0x24);
	i2c_write(0x7025, 0x70);
	i2c_write(0x7030, 0x34);
	i2c_write(0x7025, 0x77);
	i2c_write(0x7030, 0x05);
	i2c_write_data(0x7024, (u8[]){0x04, 0x71}, 2);
	i2c_write(0x7030, 0x15);
	i2c_write(0x7025, 0x71);
	i2c_write(0x7030, 0x25);
	i2c_write(0x7025, 0x70);
	i2c_write(0x7030, 0x35);
	i2c_write(0x7025, 0x77);
	i2c_write(0x7030, 0x06);
	i2c_write_data(0x7024, (u8[]){0x04, 0x71}, 2);
	i2c_write(0x7030, 0x16);
	i2c_write(0x7025, 0x70);
	i2c_write(0x7030, 0x26);
	i2c_write(0x7025, 0x70);
	i2c_write(0x7030, 0x36);
	i2c_write(0x7025, 0x77);
	i2c_end_block();
	return i2c_exec();
}

static int initHdmiPhyForFlava3_2nd(void)
{
	i2c_init(0);
	i2c_begin_block();
	i2c_write(0x7030, 0x47);
	i2c_write(0x7024, 0x04);
	i2c_write(0x7025, 0x37);
	i2c_write(0x7027, 0x17);
	i2c_write(0x7030, 0x37);
	i2c_write(0x7025, 0x71);
	i2c_write(0x7027, 0x14);
	i2c_write(0x7030, 0x48);
	i2c_write(0x7024, 0x04);
	i2c_write(0x7025, 0x37);
	i2c_write(0x7027, 0x17);
	i2c_write(0x7030, 0x38);
	i2c_write(0x7025, 0x77);
	i2c_write(0x7027, 0x14);
	i2c_write(0x7030, 0x49);
	i2c_write(0x7024, 0x01);
	i2c_write(0x7030, 0x19);
	i2c_write(0x7026, 0xcc);
	i2c_write(0x7030, 0x29);
	i2c_write(0x7026, 0xdd);
	i2c_write(0x7030, 0x39);
	i2c_write(0x7026, 0xef);
	i2c_write(0x7030, 0x4a);
	i2c_write(0x7024, 0x01);
	i2c_write(0x7030, 0x1a);
	i2c_write(0x7026, 0xcc);
	i2c_write(0x7030, 0x2a);
	i2c_write(0x7026, 0xdd);
	i2c_write(0x7030, 0x3a);
	i2c_write(0x7026, 0xef);
	i2c_write(0x7030, 0x4b);
	i2c_write(0x7024, 0x01);
	i2c_write(0x7030, 0x1b);
	i2c_write(0x7026, 0xcc);
	i2c_write(0x7030, 0x2b);
	i2c_write(0x7026, 0xdd);
	i2c_write(0x7030, 0x3b);
	i2c_write(0x7026, 0xef);
	i2c_end_block();
	return i2c_exec();
}

/* Caller holds frl_state_lock; notification callbacks must never take setup_lock. */
static void allm_reset_locked(void)
{
	WRITE_ONCE(allm_ready, false);
	WRITE_ONCE(allm_valid, false);
	WRITE_ONCE(allm_active, false);
}

static void allm_reset(void)
{
	mutex_lock(&frl_state_lock);
	allm_reset_locked();
	mutex_unlock(&frl_state_lock);
}

/* Publish only against the connection that accepted the converter message. */
static bool allm_record(unsigned int generation, bool on, bool valid)
{
	bool matches;

	mutex_lock(&frl_state_lock);
	matches = generation == frl_sink_generation && frl_edid_valid;
	if (matches) {
		WRITE_ONCE(allm_ready, true);
		WRITE_ONCE(allm_valid, valid);
		WRITE_ONCE(allm_active, valid && on);
	}
	mutex_unlock(&frl_state_lock);
	return matches;
}

static bool allm_wanted(void)
{
	unsigned int policy = READ_ONCE(allm);

	return (hdmi_ic_type == HDMI_IC_TYPE_FLAVA3 ||
		(hdmi_ic_type == HDMI_IC_TYPE_VERDE && READ_ONCE(verde_allm))) &&
	       READ_ONCE(frl_edid_valid) &&
	       READ_ONCE(sink_allm) &&
	       (policy == 2 || (policy == 1 && READ_ONCE(allm_game)));
}

/* HF-VSIF with ALLM_Mode set; off clears 7203 bit 7 to stop the packet. */
static int setAllmFlava3(bool on)
{
	/* PB1-PB28: OUI C4-5D-D8, version 1, ALLM_Mode (PB5 bit 1) */
	u8 payload[28] = { 0xd8, 0x5d, 0xc4, 0x01, 0x02 };

	i2c_init(1);
	if (on) {
		i2c_mask(0x7206, 0x80, 0x80);
		i2c_mask(0x7203, 0x00, 0x04);
		i2c_mask(0x7203, 0x80, 0x80);
		i2c_mask(0x7214, 0x10, 0x10);
		i2c_begin_block();
		i2c_write_data(0x72c0, (u8[]){0x81, 0x01, 0x05}, 3);
		i2c_write_data(0x72c4, payload, sizeof(payload));
		i2c_end_block();
		i2c_mask(0x7204, 0x80, 0x80);
		i2c_waitclear(0x7204, 0x80);
	} else {
		i2c_mask(0x7203, 0x00, 0x80);
	}
	return i2c_exec();
}

static bool isTimingValid(const struct drm_display_mode *mode)
{
	if (mode->flags & ~(DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NHSYNC |
			    DRM_MODE_FLAG_PVSYNC | DRM_MODE_FLAG_NVSYNC))
		return false;

	if (mode->hdisplay < 640 || mode->hdisplay > 3840 ||
	    mode->vdisplay < 480 || mode->vdisplay > 2160 ||
	    mode->clock < 25000 || mode->clock > 600000)
		return false;

	if (mode->hsync_start < mode->hdisplay ||
	    mode->hsync_end <= mode->hsync_start ||
	    mode->htotal < mode->hsync_end || mode->htotal > 65535 ||
	    mode->htotal - mode->hsync_start < 2 ||
	    mode->vsync_start < mode->vdisplay ||
	    mode->vsync_end <= mode->vsync_start ||
	    mode->vtotal < mode->vsync_end || mode->vtotal > 65535)
		return false;

	return (u64)mode->htotal * mode->vtotal <= 0x100000000ULL &&
	       (u64)mode->htotal * (mode->vsync_end - mode->vsync_start) <= 0x1000000ULL;
}

static bool isManualTiming(const struct drm_display_mode *mode)
{
	return mode->flags == (DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC) &&
	       isTimingValid(mode);
}

static bool isManualMode(const struct drm_display_mode *mode)
{
	if (!isManualTiming(mode))
		return false;

	/* 1440p */
	if (mode->hdisplay == 2560 && mode->vdisplay == 1440)
		return mode->clock > 340000;

	/* Above 297 MHz is untested outside 1440p: opt-in only. */
	return (mode->clock <= 297000 || READ_ONCE(extended_tmds)) &&
	       !drm_match_cea_mode(mode);
}

static void setManualTimingFlava3(const struct drm_display_mode *mode)
{
	u16 hstart = mode->htotal - mode->hsync_start - 2;
	u16 vstart = mode->vtotal - mode->vsync_start + 1;
	u16 width = mode->hdisplay - 1;
	u16 height = mode->vdisplay - 1;
	u16 htotal = mode->htotal - 1;
	u16 hsync = mode->hsync_end - mode->hsync_start - 1;
	u32 frame = (u32)mode->htotal * mode->vtotal - 1;
	u32 vsync = (u32)mode->htotal * (mode->vsync_end - mode->vsync_start) - 1;
	u16 clock = mode->clock / 1000;

	i2c_write_data(0x7042, (u8[]){hstart, hstart >> 8, vstart, vstart >> 8,
		       width, width >> 8, height, height >> 8}, 8);
	i2c_write(0x704f, 0x12);
	i2c_write_data(0x7063, (u8[]){htotal, htotal >> 8, hsync, hsync >> 8,
		       frame, frame >> 8, frame >> 16, frame >> 24,
		       vsync, vsync >> 8, vsync >> 16}, 11);
	i2c_write_data(0x7078, (u8[]){clock, 0x80 | ((clock >> 8) & 0x07)}, 2);
}

static int setHdmiBasicVideoConfigFlava3(const struct drm_display_mode *mode,
					 unsigned int bpc, bool yuv422,
					 const struct ps5_hdmi_frl_config *config, bool bt2020)
{
	u8 vic = drm_match_cea_mode(mode);
	bool manual = isManualMode(mode);
	bool frl = config;
	int ret;

	if (frl && (config->bpc != bpc || config->format > PS5_HDMI_420 ||
		    yuv422 != (bool)(config->format == PS5_HDMI_422)))
		return -EINVAL;

	i2c_init(1);
	i2c_mask(0x7021, 0x00, 0xf0);
	i2c_delay(frl ? 300 : 500);
	i2c_begin_block();
	i2c_write(0x100c, 0x01);
	i2c_write_data(0x68a0, (u8[]){0x96, 0x04}, 2);
	i2c_write(0x7005, 0x80);
	i2c_write(0x7019, 0x00);
	i2c_write(0x100c, 0x01);
	i2c_write(0x7005, 0x80);
	i2c_write(0x7009, frl && !yuv422 && bpc > 8 ? 0xc0 | (bpc - 8) / 2 : 0x00);
	i2c_write(0x7040, 0x42);
	i2c_write(0x7225, 0x28);
	if (frl) {
		i2c_write_data(0x7227, (u8[]){config->selector, 0x00}, 2);
		i2c_write_data(0x7070, (u8[]){0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, 6);
	} else if (manual) {
		/* Set manual timing */
		i2c_write_data(0x7227, (u8[]){0x05, 0x00}, 2);
		i2c_write_data(0x7070, (u8[]){0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, 6);
	} else if (vic == 16 || vic == 63 || vic == 64) {
		/* Set VIC and content type */
		i2c_write_data(0x7227, (u8[]){vic, 0x00}, 2);
		i2c_write_data(0x7070, (u8[]){vic, vic, 0x00, 0x00, 0x00, 0x00}, 6);
	} else if (mode->hdisplay == 2560 && mode->vdisplay == 1440) {
		/* Set VIC and content type */
		i2c_write_data(0x7227, (u8[]){0x04, 0x00}, 2);
		i2c_write_data(0x7070, (u8[]){0x00, 0x00, 0x00, 0x00, 0x00, 0xfb}, 6);
	} else if (vic == 97) {
		/* Set VIC and content type */
		i2c_write_data(0x7227, (u8[]){0x06, 0x00}, 2);
		i2c_write_data(0x7070, (u8[]){0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, 6);
	} else {
		pr_warn("unsupported mode " DRM_MODE_FMT "\n", DRM_MODE_ARG(mode));
	}
	i2c_write(0x70c0, frl && config->format == PS5_HDMI_420 ? 0xc0 : 0xdc);
	i2c_write(0x621b, frl && config->format == PS5_HDMI_420 ? 0x01 : 0x00);
	i2c_write(0x629a, frl && config->format == PS5_HDMI_420 ? 0x08 : 0x00);
	/* Set color format */
	/* Formats 32/33 unpack native DP 4:2:0 at the receiver. */
	if (frl && config->format == PS5_HDMI_420) {
		u8 code = bt2020 ? 0x0e : 0x04;

		i2c_write_data(0x70c4, (u8[]){code, code}, 2);
	} else if (frl && config->format == PS5_HDMI_444) {
		i2c_write_data(0x70c4, (u8[]){0x06, 0x06}, 2);
	} else if (frl && config->format == PS5_HDMI_RGB && config->limited) {
		i2c_write_data(0x70c4, (u8[]){0x0a, 0x0a}, 2);
	} else if (yuv422) {
		i2c_write_data(0x70c4, (u8[]){0x04, 0x04}, 2);
	} else {
		i2c_write_data(0x70c4, (u8[]){0x08, 0x08}, 2);
	}
	i2c_write(0x70c2, frl && config->format == PS5_HDMI_420 ? 0x03 : 0x00);
	i2c_write(0x70fe, 0x02);
	/* Set color depth */
	i2c_write(0x70c3, (frl || yuv422 ? (bpc - 8) / 2 : 0x00) |
		  (frl && config->format == PS5_HDMI_RGB && config->limited ? 0x10 : 0));
	i2c_write(0x7018, (tmds_polarity == 1) << 1);
	if (tmds_ch_swap == 1) {
		i2c_end_block();
		i2c_mask(0x701a, 0xb1, 0xff);
		i2c_begin_block();
	}
	i2c_write(0x10e7, 0xff);
	i2c_write(0x7202, 0x20);
	/* Refresh the 1440p counters after a manual timing has been used. */
	if (manual || (manual_timing && mode->hdisplay == 2560 &&
		       mode->vdisplay == 1440 && isTimingValid(mode)))
		setManualTimingFlava3(mode);
	if (frl) {
		i2c_write_data(0x7070, (u8[]){vic, vic}, 2);
		i2c_write(0x7072, 0x00);
		i2c_write(0x7074, 0x00);
		i2c_write(0x7206, 0x80);
		i2c_write(0x7203, 0x61);
		i2c_write(0x7011, 0xff);
	} else if (vic == 97) {
		i2c_write(0x7072, 0x01);
		i2c_write(0x7074, 0x07);
		i2c_write(0x7206, 0x80);
		i2c_write(0x7203, 0x60);
		i2c_write(0x7011, 0xff);
	} else {
		i2c_write(0x7203, 0x60);
		i2c_write(0x7011, 0xd5);
	}
	i2c_end_block();
	i2c_waitclear(0x7011, 0xff);
	ret = i2c_exec();

	if (manual)
		manual_timing = true;
	return ret;
}

/* Clear IT content and content type; ALLM carries game mode. */
static bool avi_stock_content(void)
{
	unsigned int mode = READ_ONCE(allm_avi);
	unsigned int policy = READ_ONCE(allm);

	return mode == 2 || (mode == 1 && READ_ONCE(sink_allm) &&
			     (policy == 1 || policy == 2));
}

static int setVideoAdditionalConfigFlava3(const struct drm_display_mode *mode)
{
	u8 vic = drm_match_cea_mode(mode);
	bool manual = isManualMode(mode);
	bool scramble = mode->clock > 340000;
	int ret;

	i2c_init(1);
	i2c_waitset(0x10e7, 0x80);
	if (vic == 97) {
		/* Set VIC */
		i2c_mask(0x7227, vic, 0xff);
	}
	if (manual) {
		i2c_cmd_2_1(0x7231, 0x00);
		i2c_cmd_2_1(0x7232, 0x00);
		i2c_mask(0x7226, 0x00, 0x80);
		i2c_mask(0x7228, 0x00, 0x30);
		i2c_write(0x7204, 0x41);
		i2c_waitclear(0x7204, 0x41);
	} else if (avi_stock_content()) {
		/* Clear IT content and content type for TMDS. */
		i2c_cmd_2_1(0x7231, 0x00);
		i2c_cmd_2_1(0x7232, 0x00);
		i2c_mask(0x7226, 0x00, 0x80);
		i2c_mask(0x7228, 0x00, 0x30);
		i2c_write(0x7204, 0x40);
		i2c_waitclear(0x7204, 0x40);
		pr_debug("AVI IT content/type cleared, ALLM policy %u\n", READ_ONCE(allm));
	} else {
		/* Enable IT content */
		i2c_mask(0x7226, 1 << 7, 0x80);
		/* Set content type (game) */
		i2c_mask(0x7228, 3 << 4, 0x30);
		i2c_write(0x7204, 0x40);
		i2c_waitclear(0x7204, 0x40);
	}
	i2c_delay(10);
	i2c_begin_block();
	if (scramble) {
		i2c_write(0x7019, 0x01);
	} else {
		i2c_write(0x7019, 0x00);
	}
	i2c_write(0x7419, 0x05);
	i2c_write(0x740a, 0xff);
	i2c_end_block();
	i2c_waitclear(0x740a, 0xff);
	i2c_begin_block();
	i2c_write(0x7404, 0x00);
	i2c_write(0x7a88, 0xff);
	i2c_end_block();
	i2c_waitclear(0x7a84, 0x01);
	i2c_begin_block();
	i2c_write(0x7a8b, 0x05);
	if (scramble || scrambling) {
		i2c_write(0x7c00, scramble ? 0x03 : 0x00);
		i2c_write_data(0x7a80, (u8[]){0xa8, 0x20, 0x00, 0x80}, 4);
	}
	i2c_end_block();
	if (scramble || scrambling)
		i2c_waitclear(0x7a84, 0x01);
	scrambling = scramble;
	i2c_begin_block();
	i2c_write(0x7021, 0xff);
	i2c_write(0x700a, 0x02);
	i2c_write(0x705f, 0x80);
	i2c_end_block();
	i2c_delay(700);
	i2c_write(0x7a8b, 0x00);
	/* Start TMDS output, and HDCP unless 5/1 turned it off */
	i2c_cmd_5_3(0x01);
	ret = i2c_exec();

	WRITE_ONCE(hdcp_abort_until, jiffies + msecs_to_jiffies(HDCP_ABORT_MS));
	return ret;
}

static int setHdmiVideoConfigFlava3(const struct drm_display_mode *mode,
				    unsigned int bpc, bool yuv422, bool source_vrr,
				    unsigned int generation,
				    struct ps5_hdmi_setup_result *result)
{
	bool allm;
	int ret, packet_ret;

	mutex_lock(&frl_setup_lock);
	if (generation != frl_get_sink_generation()) {
		mutex_unlock(&frl_setup_lock);
		return -ENODEV;
	}
	WRITE_ONCE(vrr_setup_pending, ps5_hdmi_vrr_enabled() &&
		   (source_vrr || ps5_hdmi_vrr_allowed(mode)));
	allm = allm_wanted();
	allm_reset();
	ret = configParamFlava3Pre();
	if (ret)
		goto out;
	ret = configLinkTrainingFlava3();
	if (ret)
		goto out;
	ret = setHdmiBasicVideoConfigFlava3(mode, bpc, yuv422, NULL, false);
	if (ret)
		goto out;
	ret = initHdmiPhyForFlava3_1st();
	if (ret)
		goto out;
	ret = initHdmiPhyForFlava3_2nd();
	if (ret)
		goto out;
	packet_ret = setAllmFlava3(allm);
	ret = setVideoAdditionalConfigFlava3(mode);
	if (ret)
		goto out;
	if (!allm_record(generation, allm, !packet_ret))
		ret = -ENODEV;
	if (packet_ret)
		pr_warn("ALLM setup failed: %d\n", packet_ret);
	if (!ret)
		ret = vrr_output_started(mode, source_vrr, generation, result);
out:
	if (ret) {
		allm_reset();
		if (result->retry_fixed)
			frl_finish_failure(NULL, result, frl_cleanup());
	}
	mutex_unlock(&frl_setup_lock);
	return ret;
}

static void setHdrConfigFlava3(const struct hdmi_drm_infoframe *frame, bool bt2020)
{
	struct hdmi_drm_infoframe sdr;
	u8 data[HDMI_INFOFRAME_SIZE(DRM)];
	bool hdr = frame != NULL;
	int ret;

	/* Sinks keep the last InfoFrame, send EOTF 0 when leaving HDR. */
	if (!frame && hdr_enabled) {
		hdmi_drm_infoframe_init(&sdr);
		frame = &sdr;
	}
	if (!frame && bt2020 == bt2020_enabled)
		return;
	if (frame && hdmi_drm_infoframe_pack_only(frame, data, sizeof(data)) != sizeof(data))
		return;

	i2c_init(1);
	if (frame) {
		/* Send DRM InfoFrame */
		i2c_write_data(0x7e40, data, sizeof(data));
		i2c_mask(0x7203, 0x01, 0x01);
		i2c_write(0x7204, 0x01);
		i2c_waitclear(0x7204, 0x01);
	}
	if (bt2020 || bt2020_enabled) {
		/* Set colorimetry */
		i2c_mask(0x7225, bt2020 ? 0xc0 : 0x00, 0xc0);
		i2c_mask(0x7226, bt2020 ? 0x60 : 0x00, 0x70);
		i2c_write(0x7204, 0x40);
		i2c_waitclear(0x7204, 0x40);
	}
	ret = i2c_exec();
	if (ret) {
		pr_err("failed to set HDR configuration: %d\n", ret);
		return;
	}
	hdr_enabled = hdr;
	bt2020_enabled = bt2020;
}

static void setRgbRangeFlava3(bool limited)
{
	i2c_init(1);
	/* Set RGB and YCC quantization range */
	i2c_mask(0x7226, limited ? 0x04 : 0x08, 0x0c);
	i2c_mask(0x7228, limited ? 0x00 : 0x40, 0xc0);
	i2c_write(0x7204, 0x40);
	i2c_waitclear(0x7204, 0x40);
	i2c_exec();
}

static void setHdmiAudioConfigBasic(int channels)
{
	i2c_init(2);
	i2c_begin_block();
	i2c_write(0x62a0, 0x06);
	i2c_write(0x62a7, 0x13);
	i2c_write(0x62ac, 0x82);
	i2c_write(0x62cb, 0x02);
	i2c_write(0x62cb, 0x03);
	i2c_write(0x62cb, 0x00);
	i2c_write(0x70ad, 0x00);
	i2c_write(0x70af, 0x07);
	i2c_write(0x70a9, 0x5e);
	i2c_end_block();
	i2c_mask(0x70af, 0x06, 0x06);
	i2c_mask(0x70b3, 0x02, 0x0f);
	i2c_mask(0x70ae, 0x80, 0xe0);
	i2c_mask(0x70ae, max(1, channels - 1), 0x07);
	i2c_mask(0x70ac, 0x01, 0x21);
	i2c_mask(0x70ab, 0x81, 0x89);
	i2c_mask(0x70a9, 0x08, 0x08);
	i2c_exec();
}

static void setAudioConfigAdditional(int channels)
{
	u8 val = 0x00;
	switch (channels) {
	case 3: val = 0x02; break;
	case 4: val = 0x03; break;
	case 5: val = 0x09; break;
	case 6: val = 0x0b; break;
	case 7: val = 0x11; break;
	case 8: val = 0x13; break;
	}
	i2c_init(2);
	i2c_mask(0x70b0, 0x00, 0xff);
	i2c_mask(0x70b1, 0x79, 0xff);
	i2c_mask(0x70b2, 0x00, 0xff);
	i2c_mask(0x70b3, 0x02, 0xff);
	i2c_mask(0x70b4, 0x0b, 0x0f);
	i2c_mask(0x70b5, 0x00, 0xff);
	i2c_mask(0x70b6, 0x00, 0xff);
	i2c_begin_block();
	i2c_write(0x10e7, 0xff);
	i2c_write(0x7011, 0xa2);
	i2c_end_block();
	i2c_waitset(0x10e7, 0xa2);
	i2c_mask(0x7267, val, 0xff);
	i2c_write(0x7204, 0x10);
	i2c_waitclear(0x7204, 0x10);
	i2c_write(0x10e7, 0xff);
	i2c_mask(0x7203, 0x10, 0x10);
	i2c_delay(30);
	i2c_write(0x70a8, 0xc0);
	i2c_exec();
}

static void sceHdmiSetAudioConfigFlava3(int channels)
{
	setHdmiAudioConfigBasic(channels);
	setAudioConfigAdditional(channels);
}

/* Status bits 4 and 6 of 0x00f3 each ask for a reset, as the PS5 OS does it. */
static void initVerdeStatus(u8 status)
{
	i2c_init(0);
	i2c_mask(0x105, 0x00, 0x03);
	i2c_mask(0x104, 0x00, 0x02);
	i2c_cmd_2_1(0x400, 0x00);
	if (status & 0x10) {
		i2c_cmd_2_1(0xf1, 0x10);
		i2c_waitset(0xf2, 0x10);
		i2c_waitset(0x16, 0x08);
		i2c_cmd_2_1(0x16, 0x08);
	}
	if (status & 0x40) {
		i2c_cmd_2_1(0xf1, 0x40);
		i2c_waitset(0xf2, 0x40);
		i2c_waitset(0x16, 0x08);
		i2c_cmd_2_1(0x16, 0x08);
	}
	i2c_cmd_2_1(0x3261, 0x02);
	i2c_begin_block();
	i2c_write(0x11, 0x03);
	i2c_write(0x13, 0xff);
	i2c_write_data(0x8000, (u8[]){0x00, 0x01, 0x07, 0x00}, 4);
	i2c_write(0x108, 0x80);
	i2c_write(0x9000, 0x01);
	i2c_end_block();
	i2c_cmd_5_3(0x00);
	i2c_exec();
}

static void initVerde(void)
{
	initVerdeStatus(0);
}

static void linkConfigVerde(const struct drm_display_mode *mode)
{
	i2c_init(0);
	i2c_mask(0x105, 0x00, 0x40);
	if (mode->hdisplay == 2560 && mode->vdisplay == 1440) {
		i2c_cmd_2_1(0x400, 0x03);
	}
	i2c_begin_block();
	i2c_write_data(0x9003, (u8[]){0x1e, 0x04, 0x01, 0x01, 0x00, 0x00, 0x00}, 7);
	i2c_write(0x4002, 0x03);
	i2c_end_block();
	i2c_exec();
}

/* VRR sets bit 7 of 0x8003 for the DP input. */
static int configDpLinkTrainingVerde(bool vrr)
{
	i2c_init(0);
	i2c_cmd_2_1(0x9002, 0x01);
	if (vrr)
		i2c_write_data(0x8000, (u8[]){0x00, 0x01, 0x07, 0x80}, 4);
	i2c_waitset(0x4001, 0x02);
	i2c_cmd_2_1(0x11, 0x01);
	return i2c_exec();
}

static void queueVerdeAudio(void)
{
	i2c_begin_block();
	i2c_write(0x9800, 0x00);
	i2c_write(0x33b3, 0x1a);
	i2c_write(0x9831, 0x80);
	i2c_write_data(0x9810, (u8[]){0x00, 0x79, 0x00, 0x02, 0x0b, 0x00, 0x00}, 7);
	i2c_end_block();
	i2c_waitclear(0x9830, 0x80);
	i2c_cmd_2_1(0x9830, 0x80);
	i2c_waitclear(0x9830, 0x80);
	i2c_cmd_2_1(0x9830, 0x81);
	i2c_waitclear(0x9830, 0x80);
}

static void setTmdsConfigVerde(bool vrr)
{
	i2c_init(0);
	i2c_cmd_2_1(0x9200, vrr);
	queueVerdeAudio();
	i2c_waitclear(0x108, 0x10);
	i2c_mask(0x108, 0x11, 0x17);
	i2c_waitset(0x13, 0x40);
	i2c_cmd_2_1(0x13, 0x40);
	i2c_cmd_3_5(0x4001, 0x03);
	i2c_cmd_2_1(0x11, 0x01);
	i2c_exec();
}

/*
 * verde_infoframes state: what amdgpu asked for since the last video setup,
 * and what was written. valid is false when that setup wrote no AVI.
 */
static DEFINE_MUTEX(verde_if_lock);
static struct {
	bool valid;
	u8 vic;
	u8 format;
	bool limited;
	bool bt2020;
	bool hdr;
	struct hdmi_drm_infoframe frame;
	u8 avi[18];
	bool drm_sent;
	u8 drm[HDMI_INFOFRAME_SIZE(DRM)];
} verde_if;

/*
 * The AVI InfoFrame at 0x3058 without its type byte: version, length,
 * checksum, PB1-PB13 and two zero bytes, as in the PS5 OS captures.
 */
static void verde_avi(u8 avi[18], u8 vic, u8 format, bool bt2020, bool limited)
{
	bool rgb = format == PS5_HDMI_RGB;
	u8 sum = HDMI_INFOFRAME_TYPE_AVI;
	unsigned int i;

	memset(avi, 0, 18);
	avi[0] = 0x02;
	avi[1] = HDMI_AVI_INFOFRAME_SIZE;
	avi[3] = format == PS5_HDMI_422 ? 0x20 : format == PS5_HDMI_444 ? 0x40 : 0x00;
	avi[4] = bt2020 ? 0xe8 : 0x28;
	avi[5] = (bt2020 ? 0x60 : 0x00) | (rgb ? (limited ? 0x04 : 0x08) : 0x00);
	avi[6] = vic;
	avi[7] = limited ? 0x00 : 0x40;
	for (i = 0; i < 3 + HDMI_AVI_INFOFRAME_SIZE; i++)
		sum += avi[i];
	avi[2] = -sum;
}

/* Packet enables at 0x3000: ALLM (HF-VSIF), DRM and 8 bpc. */
static void verde_packets(u8 out[10], bool allm, bool drm, bool deep)
{
	static const u8 base[10] = { 0x56, 0xaa, 0x00, 0x24, 0x00, 0xa8, 0x00, 0x00, 0x08, 0x80 };

	memcpy(out, base, sizeof(base));
	if (allm) {
		out[1] = (out[1] & ~0x30) | 0x10;
		out[6] |= 0x20;
	}
	if (drm) {
		out[1] = (out[1] & ~0xc0) | 0x40;
		out[6] |= 0x80;
	}
	if (deep)
		out[9] = 0x00;
}

/* 0x3033 byte 3 is the RGB/4:4:4 depth, byte 4 is set over FRL. */
static void verde_depth(u8 out[9], unsigned int bpc, u8 format, bool frl)
{
	memset(out, 0, 9);
	if (format == PS5_HDMI_422 || bpc <= 8)
		return;
	out[3] = bpc >= 12 ? 0x06 : 0x05;
	out[4] = frl;
}

/*
 * Rewrite the AVI and DRM InfoFrames on a running output when they change,
 * in the order the PS5 OS uses for its VERDE audio InfoFrame update: blocks,
 * the enable bits in 0x3000, the trigger 0x300a and the done flag in 0x0013.
 */
static void verde_if_update(void)
{
	const struct hdmi_drm_infoframe *frame = NULL;
	struct hdmi_drm_infoframe sdr;
	u8 drm[HDMI_INFOFRAME_SIZE(DRM)];
	bool send_drm;
	u8 avi[18];
	int ret;

	lockdep_assert_held(&verde_if_lock);
	if (!verde_if.valid)
		return;
	/* Sinks keep the last DRM InfoFrame: send EOTF 0 when leaving HDR. */
	if (verde_if.hdr) {
		frame = &verde_if.frame;
	} else if (verde_if.drm_sent) {
		hdmi_drm_infoframe_init(&sdr);
		frame = &sdr;
	}
	send_drm = frame && hdmi_drm_infoframe_pack_only(frame, drm, sizeof(drm)) == sizeof(drm);
	if (frame && !send_drm)
		return;
	verde_avi(avi, verde_if.vic, verde_if.format, verde_if.bt2020, verde_if.limited);
	if (!memcmp(avi, verde_if.avi, sizeof(avi)) && send_drm == verde_if.drm_sent &&
	    (!send_drm || !memcmp(drm, verde_if.drm, sizeof(drm))))
		return;

	i2c_init(2);
	i2c_begin_block();
	i2c_write_data(0x3058, avi, sizeof(avi));
	if (send_drm)
		i2c_write_data(0x3102, drm + 1, sizeof(drm) - 1);
	i2c_end_block();
	i2c_mask(0x3001, send_drm ? 0x40 : 0x80, 0xc0);
	i2c_mask(0x3006, send_drm ? 0x80 : 0x00, 0xc0);
	i2c_cmd_2_1(0x300a, 0x01);
	i2c_waitset(0x13, 0x80);
	i2c_cmd_2_1(0x13, 0x80);
	ret = i2c_exec();

	memcpy(verde_if.avi, avi, sizeof(avi));
	verde_if.drm_sent = send_drm;
	if (send_drm)
		memcpy(verde_if.drm, drm, sizeof(drm));
	pr_info("verde: InfoFrames vic %u, %s range, %s, DRM %s (%d)\n", verde_if.vic,
		verde_if.limited ? "limited" : "full",
		verde_if.bt2020 ? "BT.2020" : "default colorimetry",
		!send_drm ? "off" : verde_if.hdr ? "HDR" : "EOTF 0", ret);
}

static const u8 verde_spd[28] = {
	0x01, 0x19, 0x5f, 0x53, 0x43, 0x45, 0x49, 0x00, 0x00, 0x00, 0x00, 0x50, 0x53, 0x35,
	[27] = 0x08,
};

/* HF-VSIF with ALLM_Mode set, version, length and checksum first. */
static const u8 verde_hf_vsif[8] = { 0x01, 0x05, 0x7d, 0xd8, 0x5d, 0xc4, 0x01, 0x02 };

static void queueVerdeVrr(unsigned int refresh, bool frl)
{
	i2c_write(0x326a, 0x84);
	if (frl)
		i2c_write_data(0x3271, (u8[]){0x01, 0x00, 0x00, 0x00}, 4);
	else
		i2c_write_data(0x3271, (u8[]){0x01, 0x03, 0x00, refresh}, 4);
}

/* The bridge announces the same EDID again after a start. */
static void verde_arm_hotplug_guard(void)
{
	if (READ_ONCE(verde_hotplug_guard))
		WRITE_ONCE(hdcp_abort_until, jiffies + msecs_to_jiffies(HDCP_ABORT_MS));
}

static bool verde_deep(unsigned int bpc, u8 format)
{
	return READ_ONCE(verde_deep_colour) && format != PS5_HDMI_422 && bpc > 8;
}

static void setHdmiBasicVideoConfigVerde(const struct drm_display_mode *mode, unsigned int bpc,
					 u8 format, bool vrr, bool allm)
{
	u8 vic = drm_match_cea_mode(mode);
	bool infoframes = READ_ONCE(verde_infoframes) || format != PS5_HDMI_RGB;
	bool deep = verde_deep(bpc, format);
	u8 avi[18], packets[10], depth[9];

	verde_avi(avi, vic, format, false, false);
	verde_packets(packets, allm, false, deep);
	verde_depth(depth, deep ? bpc : 8, format, false);
	mutex_lock(&verde_if_lock);
	verde_if.valid = infoframes;
	verde_if.vic = vic;
	verde_if.format = format;
	verde_if.limited = false;
	verde_if.bt2020 = false;
	verde_if.hdr = false;
	memcpy(verde_if.avi, avi, sizeof(avi));
	verde_if.drm_sent = false;
	mutex_unlock(&verde_if_lock);

	i2c_init(0);
	i2c_begin_block();
	if (infoframes) {
		i2c_write_data(0x3058, avi, sizeof(avi));
	} else if (vic == 16) {
		i2c_write_data(0x3058, (u8[]){0x02, 0x0d, 0xef, 0x00, 0x28, 0x08, 0x10, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, 18);
	} else if (mode->hdisplay == 2560 && mode->vdisplay == 1440) {
		i2c_write_data(0x3058, (u8[]){0x02, 0x0d, 0xff, 0x00, 0x28, 0x08, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, 18);
	} else if (vic == 97) {
		i2c_write_data(0x3058, (u8[]){0x02, 0x0d, 0x9e, 0x00, 0x28, 0x08, 0x61, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, 18);
	}
	i2c_write_data(0x31d0, (u8 *)verde_spd, sizeof(verde_spd));
	i2c_end_block();
	i2c_begin_block();
	if (allm)
		i2c_write_data(0x30e0, (u8 *)verde_hf_vsif, sizeof(verde_hf_vsif));
	i2c_write_data(0x3033, depth, sizeof(depth));
	i2c_write_data(0x307a, (u8[]){0x01, 0x0a, 0x70, 0x01, 0x00, 0x00, 0x00, 0x00}, 8);
	if (vrr)
		queueVerdeVrr(min(drm_mode_vrefresh(mode), 255), false);
	i2c_write_data(0x3000, packets, sizeof(packets));
	if (vrr) {
		i2c_write(0x3261, 0x01);
		i2c_write(0x3262, 0x02);
	}
	i2c_end_block();
	i2c_cmd_2_1(0x300a, 0x01);
	i2c_waitclear(0x300c, 0xf3);
	i2c_waitclear(0x300d, 0xff);
	i2c_waitclear(0x300e, 0xff);
	i2c_waitclear(0x300f, 0xff);
	i2c_waitclear(0x3010, 0xff);
	i2c_waitclear(0x3011, 0xff);
	i2c_waitset(0x13, 0x80);
	i2c_cmd_2_1(0x13, 0x80);
	i2c_mask(0x105, 0x01, 0x03);
	i2c_delay(700);
	i2c_cmd_5_3(0x01);
	i2c_exec();
	verde_arm_hotplug_guard();
}

static int setHdmiVideoConfigVerde(const struct drm_display_mode *mode, unsigned int bpc,
				   bool yuv422, bool source_vrr, unsigned int generation,
				   struct ps5_hdmi_setup_result *result)
{
	u8 format = yuv422 && READ_ONCE(verde_frl) ? PS5_HDMI_422 : PS5_HDMI_RGB;
	bool vrr, allm;

	mutex_lock(&frl_setup_lock);
	vrr = ps5_hdmi_vrr_allowed(mode);
	if (source_vrr && !vrr) {
		WRITE_ONCE(vrr_setup_pending, false);
		mutex_unlock(&frl_setup_lock);
		if (!vrr_fail_generation(generation))
			return -ENODEV;
		result->generation = generation;
		result->retry_fixed = true;
		return -EAGAIN;
	}
	allm = allm_wanted();
	linkConfigVerde(mode);
	configDpLinkTrainingVerde(vrr);
	setTmdsConfigVerde(vrr);
	setHdmiBasicVideoConfigVerde(mode, bpc, format, vrr, allm);
	if (READ_ONCE(verde_allm))
		allm_record(generation, allm, true);
	WRITE_ONCE(vrr_setup_pending, false);
	if (vrr)
		pr_info("verde: VRR on, up to %d Hz\n", drm_mode_vrefresh(mode));
	mutex_unlock(&frl_setup_lock);
	return 0;
}

/* ALLM on a running output, as the PS5 OS changes it without a mode set. */
static int setAllmVerde(bool on)
{
	i2c_init(2);
	if (on) {
		i2c_write_data(0x30e0, (u8 *)verde_hf_vsif, sizeof(verde_hf_vsif));
		i2c_mask(0x3001, 0x10, 0x30);
		i2c_mask(0x3006, 0x20, 0x30);
	} else {
		i2c_mask(0x3001, 0x20, 0x30);
	}
	i2c_cmd_2_1(0x300a, 0x01);
	return i2c_exec();
}

static void setAudioConfigForVerde(int channels)
{
	i2c_init(2);
	i2c_waitclear(0x102, 0x80);
	i2c_cmd_2_1(0xf1, 0x01);
	i2c_waitset(0xf2, 0x01);
	i2c_waitset(0x16, 0x08);
	i2c_cmd_2_1(0x16, 0x08);
	i2c_begin_block();
	i2c_write(0x9800, 0x00);
	i2c_write(0x33b3, 0x1a);
	i2c_write(0x9831, 0x80);
	i2c_write_data(0x9810, (u8[]){0x00, 0x79, 0x00, 0x02, 0x0b, 0x00, 0x00}, 7);
	i2c_end_block();
	i2c_waitclear(0x9830, 0x80);
	i2c_cmd_2_1(0x9830, 0x80);
	i2c_waitclear(0x9830, 0x80);
	i2c_cmd_2_1(0x9830, 0x81);
	i2c_waitclear(0x9830, 0x80);
	i2c_waitclear(0x108, 0x10);
	i2c_mask(0x108, 0x10, 0x10);
	i2c_waitclear(0x108, 0x10);
	i2c_write_data(0x307a, (u8[]){0x01, 0x0a, 0x70, 0x01, 0x00, 0x00, 0x00, 0x00}, 8);
	i2c_mask(0x3000, 0x40, 0xc0);
	i2c_mask(0x3005, 0x80, 0xc0);
	i2c_cmd_2_1(0x300a, 0x01);
	i2c_waitset(0x13, 0x80);
	i2c_cmd_2_1(0x13, 0x80);
	i2c_exec();
}

static void sceHdmiSetAudioConfigVerde(int channels)
{
	setAudioConfigForVerde(channels);
}

static int verde_apply_plan(const struct ps5_hdmi_plan *plan, bool source_vrr,
			    struct ps5_hdmi_setup_result *result);

#include "frl-native.inc"
#include "frl-verde.inc"

/* amdgpu: whether the connector content type is Game, for the next ALLM decision */
void ps5_hdmi_allm_request(bool game)
{
	WRITE_ONCE(allm_game, game);
}
EXPORT_SYMBOL(ps5_hdmi_allm_request);

/* Apply a changed ALLM decision to the running output without a modeset. */
int ps5_hdmi_allm_update(void)
{
	unsigned int generation;
	bool on, ready, valid, active;
	int ret = 0;

	if (hdmi_ic_type != HDMI_IC_TYPE_FLAVA3 &&
	    !(hdmi_ic_type == HDMI_IC_TYPE_VERDE && READ_ONCE(verde_allm)))
		return 0;
	mutex_lock(&frl_setup_lock);
	mutex_lock(&frl_state_lock);
	generation = frl_sink_generation;
	ready = allm_ready && frl_edid_valid;
	valid = allm_valid;
	active = allm_active;
	on = allm_wanted();
	mutex_unlock(&frl_state_lock);
	if (ready && (!valid || on != active)) {
		ret = hdmi_ic_type == HDMI_IC_TYPE_VERDE ? setAllmVerde(on) : setAllmFlava3(on);
		if (!allm_record(generation, on, !ret))
			ret = -ENODEV;
		if (ret)
			pr_warn("ALLM %s failed: %d\n", on ? "on" : "off", ret);
		else
			pr_debug("ALLM %s\n", on ? "on" : "off");
	}
	mutex_unlock(&frl_setup_lock);
	return ret;
}
EXPORT_SYMBOL(ps5_hdmi_allm_update);

static void allm_update_work_func(struct work_struct *work)
{
	ps5_hdmi_allm_update();
}
static DECLARE_WORK(allm_update_work, allm_update_work_func);

/* amdgpu: the HF-VSIF write waits on the IC, so keep it out of the commit. */
void ps5_hdmi_allm_queue_update(void)
{
	queue_work(system_dfl_wq, &allm_update_work);
}
EXPORT_SYMBOL(ps5_hdmi_allm_queue_update);

static int allm_set(const char *val, const struct kernel_param *kp)
{
	unsigned int policy;
	int ret = kstrtouint(val, 0, &policy);

	if (ret)
		return ret;
	if (policy > 2)
		return -EINVAL;
	WRITE_ONCE(allm, policy);
	/* Before HDMI init the IC type is unknown, and the first setup applies it. */
	return ps5_hdmi_allm_update();
}

static const struct kernel_param_ops allm_ops = {
	.set = allm_set,
	.get = param_get_uint,
};
module_param_cb(allm, &allm_ops, &allm, 0644);
MODULE_PARM_DESC(allm, "ALLM on FLAVA3 for supporting sinks: 0 = off, 1 = while the content type is Game (default), 2 = always; applies to the running output");

int sceHdmiInitVideoConfig(void)
{
	int mode = READ_ONCE(hdcp_mode);
	int ret = 0;

	mutex_lock(&frl_setup_lock);
	WRITE_ONCE(vrr_setup_pending, ps5_hdmi_vrr_enabled() && READ_ONCE(vrr_range));
	allm_reset();
	if (hdmi_ic_type == HDMI_IC_TYPE_FLAVA3) {
		/* As in the FRL setup, 5/1 comes first and applies at the next start. */
		if (mode >= 0 && mode <= 3 && frl_send_hdcp_mode(mode))
			pr_warn("5/1=%02x failed\n", mode);
		/* A failed cleanup only blocks FRL; TMDS setup continues as before. */
		if (frl_cleanup())
			pr_warn("encoder cleanup failed; native FRL withheld\n");
		ret = initIsrForFlava3();
		ret = initDpForFlava3(2) ?: ret;
		ret = configVSyncSettingFlava3() ?: ret;
		if (ret)
			pr_warn("video init failed: %d\n", ret);
	} else {
		verde_send_hdcp_mode();
		stopHdcpHw();
		initVerde();
	}
	mutex_unlock(&frl_setup_lock);
	return ret;
}
EXPORT_SYMBOL(sceHdmiInitVideoConfig);

/* Accept a four-lane polarity mask and a permutation, or firmware defaults. */
static bool frl_wiring_valid(void)
{
	u8 seen = 0;
	unsigned int lane;

	if (dp_polarity != 0xff && dp_polarity > 0x0f)
		return false;
	if (dp_ch_swap == 0xff)
		return true;
	for (lane = 0; lane < 4; lane++) {
		u8 bit = 1 << ((dp_ch_swap >> (lane * 2)) & 3);

		if (seen & bit)
			return false;
		seen |= bit;
	}
	return true;
}

/* Converter timing selectors are shared across displays, not EDID IDs. */
static bool frl_mode_config(const struct drm_display_mode *mode, unsigned int max_bpc,
			    struct ps5_hdmi_frl_config *config)
{
	struct ps5_hdmi_frl_config candidate = {
		.vic = drm_match_cea_mode(mode),
		.bpc = max_bpc >= 10 ? 10 : 8,
		.min_rate = 4,
		.format = PS5_HDMI_422,
		.limited = true,
	};
	u64 kbps;

	if (max_bpc < 8 || mode->clock <= 0)
		return false;
	switch (candidate.vic) {
	case 117: /* 2160p100, 16:9 */
	case 119: /* 2160p100, 64:27 */
		candidate.selector = 10;
		break;
	case 118: /* 2160p120, 16:9 */
	case 120: /* 2160p120, 64:27 */
		candidate.selector = 11;
		break;
	default:
		return false;
	}
	/* The uncompressed DP input is four HBR3 lanes with 8b/10b coding. */
	for (; candidate.bpc >= 8; candidate.bpc -= 2) {
		kbps = (u64)mode->clock * candidate.bpc * 2;
		if (kbps > 25920000)
			continue;
		candidate.dp_kbps = kbps;
		*config = candidate;
		return true;
	}
	return false;
}

static bool frl_backend_enabled(void)
{
	if (hdmi_ic_type == HDMI_IC_TYPE_VERDE)
		return READ_ONCE(verde_frl);
	return READ_ONCE(frl_4k120) && hdmi_ic_type == HDMI_IC_TYPE_FLAVA3 &&
	       frl_wiring_valid();
}

bool getHdmiFrlConfig(const struct drm_display_mode *mode, unsigned int max_bpc,
		      struct ps5_hdmi_frl_config *config)
{
	return frl_backend_enabled() && frl_mode_config(mode, max_bpc, config);
}
EXPORT_SYMBOL(getHdmiFrlConfig);

bool isHdmiFrlTiming(const struct drm_display_mode *mode)
{
	struct ps5_hdmi_frl_config config;

	return frl_mode_config(mode, 10, &config);
}
EXPORT_SYMBOL(isHdmiFrlTiming);

bool isHdmiModeFrl(const struct drm_display_mode *mode)
{
	struct ps5_hdmi_frl_config config;

	return getHdmiFrlConfig(mode, 10, &config);
}
EXPORT_SYMBOL(isHdmiModeFrl);

#include "frl-plan.inc"

const char *ps5_hdmi_plan_reason(enum ps5_hdmi_plan_status status)
{
	static const char * const reasons[] = {
		[PS5_HDMI_PLAN_OK] = "accepted",
		[PS5_HDMI_PLAN_BACKEND] = "FRL disabled or unsupported converter/wiring",
		[PS5_HDMI_PLAN_TIMING] = "unsupported converter timing",
		[PS5_HDMI_PLAN_FORMAT] = "unsupported sink or converter format",
		[PS5_HDMI_PLAN_DEPTH] = "depth ceiling or HDR metadata conflict",
		[PS5_HDMI_PLAN_DP] = "internal DP capacity exceeded",
		[PS5_HDMI_PLAN_HDMI] = "HDMI capacity or FRL rate unavailable",
		[PS5_HDMI_PLAN_SINK] = "sink capability, policy or failed connection",
		[PS5_HDMI_PLAN_STALE] = "connection changed during planning",
	};

	return status < ARRAY_SIZE(reasons) ? reasons[status] : "invalid plan status";
}
EXPORT_SYMBOL(ps5_hdmi_plan_reason);

bool ps5_hdmi_plan_connection_failed(const struct ps5_hdmi_plan *plan)
{
	bool failed;

	mutex_lock(&frl_state_lock);
	failed = frl_edid_valid && plan->generation == frl_sink_generation &&
		 (frl_failed || (READ_ONCE(frl_recovery) &&
		  frl_failure_mask(&frl_failures, &plan->mode, plan->hdr, plan->bt2020,
				   plan->config.limited) &
		  frl_failure_bit(plan->config.format, plan->config.bpc)));
	mutex_unlock(&frl_state_lock);
	return failed;
}
EXPORT_SYMBOL(ps5_hdmi_plan_connection_failed);

int sceHdmiSetVideoConfigResult(const struct drm_display_mode *mode,
				unsigned int bpc, bool yuv422, bool source_vrr,
				unsigned int generation,
				struct ps5_hdmi_setup_result *result)
{
	struct ps5_hdmi_setup_result unused;

	if (!result)
		result = &unused;
	*result = (struct ps5_hdmi_setup_result) { 0 };
	if (isHdmiFrlTiming(mode)) {
		pr_warn("FRL timing requires sceHdmiSetFrlVideoConfig()\n");
		return -EINVAL;
	}
	if (hdmi_ic_type == HDMI_IC_TYPE_FLAVA3)
		return setHdmiVideoConfigFlava3(mode, bpc, yuv422, source_vrr,
					      generation, result);
	return setHdmiVideoConfigVerde(mode, bpc, yuv422, source_vrr, generation, result);
}
EXPORT_SYMBOL(sceHdmiSetVideoConfigResult);

int sceHdmiSetVideoConfig(const struct drm_display_mode *mode, unsigned int bpc, bool yuv422)
{
	return sceHdmiSetVideoConfigResult(mode, bpc, yuv422, false,
					   frl_get_sink_generation(), NULL);
}
EXPORT_SYMBOL(sceHdmiSetVideoConfig);

void sceHdmiSetHdrConfig(const struct hdmi_drm_infoframe *frame, bool bt2020)
{
	if (hdmi_ic_type == HDMI_IC_TYPE_FLAVA3) {
		setHdrConfigFlava3(frame, bt2020);
		return;
	}
	guard(mutex)(&verde_if_lock);
	verde_if.bt2020 = bt2020;
	verde_if.hdr = frame && frame->eotf != HDMI_EOTF_TRADITIONAL_GAMMA_SDR;
	if (verde_if.hdr)
		verde_if.frame = *frame;
	verde_if_update();
}
EXPORT_SYMBOL(sceHdmiSetHdrConfig);

/* The converter resets RGB range signaling to full on each modeset. */
void sceHdmiSetRgbRange(bool limited)
{
	if (hdmi_ic_type == HDMI_IC_TYPE_FLAVA3) {
		setRgbRangeFlava3(limited);
		return;
	}
	guard(mutex)(&verde_if_lock);
	verde_if.limited = limited;
	verde_if_update();
}
EXPORT_SYMBOL(sceHdmiSetRgbRange);

int sceHdmiDeviceSetVideoMute(int mute)
{
	int ret;

	/* Stay muted until VRR setup completes. */
	if (mute != 1 && READ_ONCE(vrr_setup_pending))
		return -EAGAIN;

	i2c_init(4);
	if (hdmi_ic_type == HDMI_IC_TYPE_FLAVA3) {
		i2c_write(0x705f, (mute == 1) << 7);
	} else {
		i2c_mask(0x105, mute != 1, 0x03);
	}
	ret = i2c_exec();
	/* The reply format is only known on FLAVA3. */
	if (hdmi_ic_type != HDMI_IC_TYPE_FLAVA3)
		return 0;
	if (ret)
		allm_reset();
	return ret;
}
EXPORT_SYMBOL(sceHdmiDeviceSetVideoMute);

void sceHdmiSetAudioConfig(int channels)
{
	if (hdmi_ic_type == HDMI_IC_TYPE_FLAVA3) {
		sceHdmiSetAudioConfigFlava3(channels);
	} else {
		sceHdmiSetAudioConfigVerde(channels);
	}
}
EXPORT_SYMBOL(sceHdmiSetAudioConfig);

void sceHdmiSetAudioMute(int mute)
{
	i2c_init(4);
	if (hdmi_ic_type == HDMI_IC_TYPE_FLAVA3) {
		i2c_mask(0x70a8, (mute == 1) << 2, 0x04);
	} else {
		i2c_cmd_5_5(mute == 1);
	}
	i2c_exec();
}
EXPORT_SYMBOL(sceHdmiSetAudioMute);

void sceHdmiOutputMode(void)
{
	i2c_init(4);
	if (hdmi_ic_type == HDMI_IC_TYPE_FLAVA3) {
		i2c_write(0x7005, 0x80);
	}
	i2c_exec();
}
EXPORT_SYMBOL(sceHdmiOutputMode);

int getHdmiConfiguration(void)
{
	u8 buf[ICC_MSG_MAX_SIZE] = {};
	struct icc_msg *msg = (struct icc_msg *)buf;
	int ret;

	msg->service_id = ICC_SERVICE_ID_GENERAL;
	msg->msg_type = 0x16;
	msg->length = ICC_MSG_MIN_SIZE;
	msg->data[0] = 0x10;

	ret = icc_query(buf, buf);
	if (ret)
		return ret;

	hdmi_ic_type = (msg->data[0x3] == 1) | 2;
	tmds_polarity = msg->data[0x4] == 1;
	tmds_ch_swap = msg->data[0x5] == 1;
	dp_polarity = msg->data[0x6];
	dp_ch_swap = msg->data[0x7];

	pr_info("HDMI IC Type [%s]\n", hdmi_ic_type == HDMI_IC_TYPE_FLAVA3 ? "FLAVA3" : "VERDE");
	pr_info("TMDS Polarity [%s]\n", tmds_polarity ? "Reverse" : "Normal");
	pr_info("TMDS Ch Swap [%s]\n", tmds_ch_swap ? "Swap" : "Normal");
	pr_info("DP Polarity [0x%x]\n", dp_polarity);
	pr_info("DP Ch Swap [0x%x]\n", dp_ch_swap);

	return 0;
}
EXPORT_SYMBOL(getHdmiConfiguration);

/* FLAVA3 audio is choppy with the default Naud, Maud is too coarse. */
u32 getHdmiDpAudioN(u32 default_n)
{
	if (hdmi_ic_type == HDMI_IC_TYPE_FLAVA3)
		return 0x80000;

	return default_n;
}
EXPORT_SYMBOL(getHdmiDpAudioN);

bool isHdmiModeStock(const struct drm_display_mode *mode)
{
	u8 vic = drm_match_cea_mode(mode);

	/* 1440p */
	if (mode->hdisplay == 2560 && mode->vdisplay == 1440)
		return mode->clock == 241500 || mode->clock == 241700;

	switch (vic) {
	case 16: /* 1080p60 */
	case 63: /* 1080p120 */
	case 97: /* 2160p60 */
		return true;
	}

	return false;
}
EXPORT_SYMBOL(isHdmiModeStock);

/* Include 4:2:2 capability from every CTA block. */
bool isHdmiSink422(const struct drm_display_info *info)
{
	return info->color_formats & BIT(DRM_OUTPUT_COLOR_FORMAT_YCBCR422) ||
	       READ_ONCE(sink_cta_422);
}
EXPORT_SYMBOL(isHdmiSink422);

static bool frl_config_allowed(const struct ps5_hdmi_frl_config *config,
			       const struct drm_display_info *info)
{
	struct frl_inputs in = {
		.lanes = info->hdmi.max_lanes,
		.rate_per_lane = info->hdmi.max_frl_rate_per_lane,
		.ycbcr422 = isHdmiSink422(info),
		.failed = frl_sink_failed(),
		.rate = READ_ONCE(frl_trained_rate),
		.rate_max = READ_ONCE(frl_rate_max),
		.min_rate = config->min_rate,
	};
	enum frl_reason reason = frl_4k120_reason(&in);

	/* Mode validation runs per mode and per probe; log each change once. */
	if (xchg(&frl_decision_logged, reason) != reason)
		pr_info("FRL %s (FRL rate %u, %u on this connection, EDID %u lanes x %u Gbps, 4:2:2 %s)\n",
			frl_reasons[reason], in.rate, in.rate_max, in.lanes,
			in.rate_per_lane, in.ycbcr422 ? "yes" : "no");
	return reason == FRL_OK;
}

enum ps5_hdmi_plan_status
ps5_hdmi_select_plan_filtered(const struct drm_display_mode *mode,
			      const struct drm_display_info *info, unsigned int max_bpc,
			      const struct hdmi_drm_infoframe *metadata, bool bt2020,
			      u32 dp_capacity_kbps, u32 edid_crc, u8 preferred_format,
			      bool limited, bool y420_allowed, u16 rejected,
			      struct ps5_hdmi_plan *plan)
{
	unsigned int yuv420 = READ_ONCE(frl_yuv420);
	struct ps5_hdmi_plan candidate;
	struct frl_caps caps = {
		.dp_kbps = min(dp_capacity_kbps, 25920000U),
		.converter_rate = 4,
		.tmds_khz = info->max_tmds_clock ?: 165000,
		.scrambling = info->hdmi.scdc.supported && info->hdmi.scdc.scrambling.supported,
		.preferred_format = preferred_format,
		.limited = limited,
		.rgb_depths = BIT(8) |
			(info->edid_hdmi_rgb444_dc_modes & DRM_EDID_HDMI_DC_30 ? BIT(10) : 0) |
			(info->edid_hdmi_rgb444_dc_modes & DRM_EDID_HDMI_DC_36 ? BIT(12) : 0),
		.y420_depths = BIT(8) |
			(info->hdmi.y420_dc_modes & DRM_EDID_YCBCR420_DC_30 ? BIT(10) : 0) |
			(info->hdmi.y420_dc_modes & DRM_EDID_YCBCR420_DC_36 ? BIT(12) : 0),
		.prefer420 = yuv420 == 2,
		.y444_depths = BIT(8) |
			(info->edid_hdmi_ycbcr444_dc_modes & DRM_EDID_HDMI_DC_30 ? BIT(10) : 0) |
			(info->edid_hdmi_ycbcr444_dc_modes & DRM_EDID_HDMI_DC_36 ? BIT(12) : 0),
		.enabled = frl_backend_enabled(),
	};
	enum ps5_hdmi_plan_status status;
	u8 rate, y420_mode, vic = drm_match_cea_mode(mode);
	enum frl_reason policy_reason;
	struct frl_inputs in = {
		.lanes = info->hdmi.max_lanes,
		.rate_per_lane = info->hdmi.max_frl_rate_per_lane,
		.min_rate = 4,
	};

	/* Plan an EOTF 0 InfoFrame as SDR. */
	if (metadata && metadata->eotf == HDMI_EOTF_TRADITIONAL_GAMMA_SDR)
		metadata = NULL;
	if (!caps.enabled)
		return PS5_HDMI_PLAN_BACKEND;
	if (drm_mode_is_420_only(info, mode) && !yuv420)
		return PS5_HDMI_PLAN_FORMAT;
	if (metadata && metadata->eotf != HDMI_EOTF_SMPTE_ST2084)
		return PS5_HDMI_PLAN_DEPTH;
	if (metadata && !(info->hdr_sink_metadata.hdmi_type1.eotf & BIT(metadata->eotf)))
		return PS5_HDMI_PLAN_SINK;
	/* Pair the connection generation with its admission state. */
	mutex_lock(&frl_state_lock);
	if (edid_crc != frl_edid_crc) {
		mutex_unlock(&frl_state_lock);
		return PS5_HDMI_PLAN_STALE;
	}
	caps.generation = frl_sink_generation;
	if (READ_ONCE(frl_recovery))
		caps.failed_candidates = frl_failure_mask(&frl_failures, mode,
							  metadata, bt2020, limited);
	caps.failed_candidates |= rejected;
	in.failed = frl_failed || frl_cleanup_failed;
	in.rate = frl_trained_rate;
	in.rate_max = frl_rate_max;
	caps.formats = BIT(PS5_HDMI_RGB);
	if (info->color_formats & BIT(DRM_OUTPUT_COLOR_FORMAT_YCBCR422) || sink_cta_422)
		caps.formats |= BIT(PS5_HDMI_422);
	if (info->color_formats & BIT(DRM_OUTPUT_COLOR_FORMAT_YCBCR444) || sink_cta_444)
		caps.formats |= BIT(PS5_HDMI_444);
	y420_mode = sink_y420_modes[vic];
	/* The extension-local map and DRM's must both permit 4:2:0 here. */
	if (y420_allowed && (yuv420 == 1 || yuv420 == 2) &&
	    (y420_mode & (Y420_ONLY | Y420_ALSO)) &&
	    (drm_mode_is_420_only(info, mode) || drm_mode_is_420_also(info, mode)))
		caps.formats |= BIT(PS5_HDMI_420);
	if (drm_mode_is_420_only(info, mode) || y420_mode & Y420_ONLY)
		caps.formats &= BIT(PS5_HDMI_420);
	/* The VERDE path sends RGB and 4:2:2 only. */
	if (hdmi_ic_type == HDMI_IC_TYPE_VERDE)
		caps.formats &= BIT(PS5_HDMI_RGB) | BIT(PS5_HDMI_422);
	in.ycbcr422 = true;
	policy_reason = frl_4k120_reason(&in);
	if (!frl_edid_valid) {
		mutex_unlock(&frl_state_lock);
		return PS5_HDMI_PLAN_SINK;
	}
	mutex_unlock(&frl_state_lock);
	if (policy_reason != FRL_OK)
		caps.converter_rate = 0;
	for (rate = 1; rate <= 6; rate++) {
		static const u8 lanes[] = { 0, 3, 3, 4, 4, 4, 4 };
		static const u8 gbps[] = { 0, 3, 6, 6, 8, 10, 12 };

		if (in.lanes >= lanes[rate] && in.rate_per_lane >= gbps[rate])
			caps.sink_rate = rate;
	}
	status = frl_select_plan(mode, &caps, max_bpc, metadata, bt2020, &candidate);
	if (status != PS5_HDMI_PLAN_OK)
		return status;
	/* HDCP off with the HDCP 2.2 bit set; the IC picks the FRL rate. */
	candidate.hdcp = 3;
	candidate.start = 0x02;
	candidate.verify_ms = 2000;
	if (candidate.generation != frl_get_sink_generation())
		return PS5_HDMI_PLAN_STALE;
	*plan = candidate;
	return PS5_HDMI_PLAN_OK;
}
EXPORT_SYMBOL(ps5_hdmi_select_plan_filtered);

enum ps5_hdmi_plan_status
ps5_hdmi_select_plan(const struct drm_display_mode *mode,
		     const struct drm_display_info *info, unsigned int max_bpc,
		     const struct hdmi_drm_infoframe *metadata, bool bt2020,
		     u32 dp_capacity_kbps, u32 edid_crc, u8 preferred_format,
		     bool limited, bool y420_allowed, struct ps5_hdmi_plan *plan)
{
	return ps5_hdmi_select_plan_filtered(mode, info, max_bpc, metadata, bt2020,
					     dp_capacity_kbps, edid_crc, preferred_format, limited,
					     y420_allowed, 0, plan);
}
EXPORT_SYMBOL(ps5_hdmi_select_plan);

int getHdmiExtendedModes(void)
{
	return hdmi_ic_type == HDMI_IC_TYPE_FLAVA3 ? extended_modes : 0;
}
EXPORT_SYMBOL(getHdmiExtendedModes);

bool isHdmiModeValid(const struct drm_display_mode *mode,
		     const struct drm_display_info *info, int force_1080p)
{
	struct ps5_hdmi_frl_config config;
	struct ps5_hdmi_plan plan;

	if (force_1080p)
		return drm_match_cea_mode(mode) == 16; /* 1080p60 */

	/* Native 4:2:0 needs FRL, VERDE keeps the stock check. */
	if (drm_mode_is_420_only(info, mode) && hdmi_ic_type == HDMI_IC_TYPE_FLAVA3)
		return ps5_hdmi_select_plan(mode, info, 10, NULL, false, 25920000,
				    READ_ONCE(frl_edid_crc), PS5_HDMI_RGB, false, true,
				    &plan) == PS5_HDMI_PLAN_OK;

	if (isHdmiModeStock(mode))
		return true;

	/* The plan supplies the required FRL rate for this converter timing. */
	if (getHdmiFrlConfig(mode, 10, &config))
		return (READ_ONCE(frl_yuv420) || frl_config_allowed(&config, info)) &&
		       ps5_hdmi_select_plan(mode, info, 10, NULL, false, 25920000,
					    READ_ONCE(frl_edid_crc), PS5_HDMI_RGB, false, true,
					    &plan) == PS5_HDMI_PLAN_OK;

	if (!getHdmiExtendedModes())
		return false;

	/* 1080p100 is in the converter's VIC table. */
	if (drm_match_cea_mode(mode) == 64)
		return true;

	/* Use the stock 1440p setup up to 297 MHz. */
	if (mode->hdisplay == 2560 && mode->vdisplay == 1440 &&
	    mode->clock <= 297000) {
		if (!isManualTiming(mode))
			return false;
	} else if (!isManualMode(mode)) {
		return false;
	}

	/* Default to 165 MHz when the EDID has no HDMI VSDB. */
	if (mode->clock > (info->max_tmds_clock ?: 165000))
		return false;

	return mode->clock <= 340000 ||
	       (info->hdmi.scdc.supported && info->hdmi.scdc.scrambling.supported);
}
EXPORT_SYMBOL(isHdmiModeValid);

bool isHdmiHdrSupported(void)
{
	return hdmi_ic_type == HDMI_IC_TYPE_FLAVA3;
}
EXPORT_SYMBOL(isHdmiHdrSupported);

bool isHdmiNative420Supported(void)
{
	return hdmi_ic_type == HDMI_IC_TYPE_FLAVA3;
}
EXPORT_SYMBOL(isHdmiNative420Supported);

/*
 * VERDE always programs the HDMI side for 8 bpc: setHdmiVideoConfigVerde()
 * ignores the stream depth. A deeper DP input (picked for sinks that advertise
 * deep color) leaves the sink without a usable signal.
 */
bool isHdmiDeepColorSupported(void)
{
	return hdmi_ic_type == HDMI_IC_TYPE_FLAVA3 || READ_ONCE(verde_deep_colour);
}
EXPORT_SYMBOL(isHdmiDeepColorSupported);

/* Highest bpc amdgpu may try for @mode; FLAVA3 keeps the requested value. */
unsigned int ps5_hdmi_bpc_limit(const struct drm_display_mode *mode,
				const struct drm_display_info *info, unsigned int requested)
{
	unsigned int bpc, khz;

	if (hdmi_ic_type == HDMI_IC_TYPE_FLAVA3)
		return requested;
	/* The FRL plan picks the depth for these modes. */
	if (READ_ONCE(verde_frl) && (isHdmiFrlTiming(mode) || drm_match_cea_mode(mode) == 97))
		return requested;
	requested = requested ?: 16;
	if (!READ_ONCE(verde_deep_colour))
		return min(requested, 8U);
	khz = min(info->max_tmds_clock ?: 165000, 600000);
	if (!info->hdmi.scdc.supported || !info->hdmi.scdc.scrambling.supported)
		khz = min(khz, 340000U);
	for (bpc = 12; bpc > 8; bpc -= 2)
		if (bpc <= requested && (u64)mode->clock * bpc <= (u64)khz * 8)
			return bpc;
	return 8;
}
EXPORT_SYMBOL(ps5_hdmi_bpc_limit);

static DEFINE_MUTEX(hdmi_edid_lock);
static const struct drm_edid *real_edid;
static struct drm_connector *hdmi_connector;

void ps5_hdmi_set_connector(struct drm_connector *connector)
{
	guard(mutex)(&hdmi_edid_lock);
	hdmi_connector = connector;
}
EXPORT_SYMBOL_GPL(ps5_hdmi_set_connector);

void ps5_hdmi_clear_connector(struct drm_connector *connector)
{
	guard(mutex)(&hdmi_edid_lock);
	if (connector == hdmi_connector)
		hdmi_connector = NULL;
}
EXPORT_SYMBOL_GPL(ps5_hdmi_clear_connector);

const struct drm_edid *ps5_hdmi_get_edid(struct drm_connector *connector)
{
	guard(mutex)(&hdmi_edid_lock);
	if (hdmi_connector && connector == hdmi_connector && real_edid)
		return drm_edid_dup(real_edid);
	return NULL;
}
EXPORT_SYMBOL_GPL(ps5_hdmi_get_edid);
static u8 last_edid[ICC_MSG_MAX_SIZE - sizeof(struct icc_msg) - 4];
static u16 last_edid_size;

static void fix_edid(u8 *edid)
{
	int i;
	u32 sum = 0;

	/* For some reason, PS5 sets 0x01. */
	edid[0] = 0x00;
	for (i = 0; i < 0x7f; i++)
		sum += edid[i];
	edid[0x7f] = -sum & 0xff;
}

static DEFINE_MUTEX(hotplug_lock);
static void (*hotplug_handler)(void *data);
static void *hotplug_data;

void hdmi_set_hotplug_handler(void (*handler)(void *data), void *data)
{
	mutex_lock(&hotplug_lock);
	hotplug_handler = handler;
	hotplug_data = data;
	mutex_unlock(&hotplug_lock);
}
EXPORT_SYMBOL(hdmi_set_hotplug_handler);

/* amdgpu detects the sink again and userspace re-probes its modes. */
static void hdmi_request_hotplug(void)
{
	mutex_lock(&hotplug_lock);
	if (hotplug_handler)
		hotplug_handler(hotplug_data);
	mutex_unlock(&hotplug_lock);
}

static void (*unplug_handler)(void *data);
static void *unplug_data;

void hdmi_set_unplug_handler(void (*handler)(void *data), void *data)
{
	mutex_lock(&hotplug_lock);
	unplug_handler = handler;
	unplug_data = data;
	mutex_unlock(&hotplug_lock);
}
EXPORT_SYMBOL(hdmi_set_unplug_handler);

/* Track the display behind the bridge. */
bool ps5_hdmi_sink_present(void)
{
	return READ_ONCE(frl_edid_valid);
}
EXPORT_SYMBOL(ps5_hdmi_sink_present);

static void hdmi_request_unplug(void)
{
	mutex_lock(&hotplug_lock);
	if (unplug_handler)
		unplug_handler(unplug_data);
	mutex_unlock(&hotplug_lock);
}

static DEFINE_MUTEX(cec_lock);
static void (*cec_handler)(void *data, const struct icc_msg *msg);
static void *cec_data;

void hdmi_set_cec_handler(void (*handler)(void *data, const struct icc_msg *msg),
			  void *data)
{
	mutex_lock(&cec_lock);
	cec_handler = handler;
	cec_data = data;
	mutex_unlock(&cec_lock);
}
EXPORT_SYMBOL(hdmi_set_cec_handler);

/* Log the notification header and a bounded payload. */
static void hdmi_log_notification(const struct icc_msg *msg)
{
	unsigned int len = 4 + (msg->data[2] | msg->data[3] << 8);

	len = min_t(unsigned int, len, msg->length - sizeof(*msg));
	if (msg->data[1] != 0x02)
		pr_debug("notification %*ph\n", min(len, 48U), msg->data);
}

/* Hotplugs for an unchanged EDID; only the notification handler uses these. */
static unsigned int verde_same_edids;
static unsigned long verde_same_since;

/* At most 4 hotplugs for an unchanged EDID in 120 s, then none until a replug. */
static bool verde_hotplug_limited(bool same)
{
	if (hdmi_ic_type != HDMI_IC_TYPE_VERDE || !READ_ONCE(verde_hotplug_guard) || !same) {
		verde_same_edids = 0;
		return false;
	}
	if (verde_same_edids > 4)
		return true;
	if (!verde_same_edids || time_after(jiffies, verde_same_since + 120 * HZ)) {
		verde_same_since = jiffies;
		verde_same_edids = 0;
	}
	if (++verde_same_edids <= 4)
		return false;
	pr_info("verde: same EDID 5 times in 120 s; no hotplug until a replug\n");
	return true;
}

/*
 * VERDE without verde_infoframes cannot signal HDR. Return a copy of @raw
 * without the CTA HDR static metadata block, or NULL if it has none.
 */
static const struct drm_edid *verde_edid_without_hdr(const u8 *raw, size_t size)
{
	const struct drm_edid *edid = NULL;
	bool found = false;
	size_t ext;
	u8 *buf;

	buf = kmemdup(raw, size, GFP_KERNEL);
	if (!buf)
		return NULL;
	for (ext = EDID_LENGTH; ext + EDID_LENGTH <= size; ext += EDID_LENGTH) {
		u8 *b = buf + ext;
		u8 dtd = b[2], i = 4, len, sum = 0;
		bool strip = false;

		if (b[0] != 0x02 || dtd < 4 || dtd > EDID_LENGTH - 1)
			continue;
		while (i < dtd) {
			len = (b[i] & 0x1f) + 1;
			if (i + len > dtd)
				break;
			if (b[i] >> 5 == 7 && len > 1 && b[i + 1] == 6) {
				memmove(b + i, b + i + len, EDID_LENGTH - 1 - i - len);
				memset(b + EDID_LENGTH - 1 - len, 0, len);
				dtd -= len;
				strip = true;
				continue;
			}
			i += len;
		}
		if (!strip)
			continue;
		b[2] = dtd;
		for (i = 0; i < EDID_LENGTH - 1; i++)
			sum += b[i];
		b[EDID_LENGTH - 1] = -sum;
		found = true;
	}
	if (found)
		edid = drm_edid_alloc(buf, size);
	kfree(buf);
	return edid;
}

void hdmi_notification_handler(struct icc_msg *msg)
{
	if (msg->length < sizeof(*msg) + 4 || msg->length > ICC_MSG_MAX_SIZE) {
		pr_warn_ratelimited("short or oversized HDMI notification\n");
		return;
	}
	hdmi_log_notification(msg);
	if (msg->data[1] == 0x01) {
		unsigned int since = 0, strike;

		mutex_lock(&frl_state_lock);
		strike = frl_drop_note_unplug(READ_ONCE(frl_drop_ms), &since);
		frl_sink_generation++;
		memset(&frl_failures, 0, sizeof(frl_failures));
		frl_failed = false;
		frl_edid_valid = false;
		WRITE_ONCE(sink_allm, false);
		WRITE_ONCE(sink_hf_vrr, false);
		allm_reset_locked();
		mutex_unlock(&frl_state_lock);
		if (strike)
			pr_info("native FRL: display dropped %u ms after start, %s\n",
				since, strike == 1 ? "retrying once" : "second strike");
		last_edid_size = 0;
		WRITE_ONCE(hdcp_abort_until, jiffies);
		verde_same_edids = 0;
		if (hdmi_ic_type == HDMI_IC_TYPE_VERDE)
			complete(&verde_link_up);
		hdmi_request_unplug();
	}

	if (msg->data[1] == 0x03 && hdmi_ic_type == HDMI_IC_TYPE_VERDE)
		complete(&verde_link_up);

	/* Event 4: HDCP failed after the start and the IC muted the video. */
	if (msg->data[1] == 0x04 && hdmi_ic_type == HDMI_IC_TYPE_FLAVA3 &&
	    time_before(jiffies, READ_ONCE(hdcp_abort_until))) {
		int ret = stopHdcpHw();

		if (!READ_ONCE(vrr_setup_pending)) {
			sceHdmiDeviceSetVideoMute(0);
			sceHdmiSetAudioMute(0);
			pr_info("HDCP failed (event 4): stopped HDCP (%d) and unmuted\n", ret);
		} else {
			pr_info("HDCP stopped (%d); unmute deferred until VRR setup completes\n",
				ret);
		}
	}

	if (msg->data[1] == 0x02) {
		u16 size = get_unaligned_le16(msg->data + 2);
		const struct drm_edid *edid = NULL;
		u8 byte0 = 0, frl_rate = 0, rate_max, max_frl = 0, dsc_frl = 0;
		bool same, ycbcr422 = false, ycbcr444 = false, allm_cap = false, hf_vrr = false;
		char vendor[4] = "";
		u16 product = 0;
		u32 crc = 0;
		u8 y420_modes[256] = {};
		struct drm_display_mode dropped_mode;
		bool dropped;

		if (size < EDID_LENGTH || size > msg->length - sizeof(*msg) - 4) {
			pr_warn("bad EDID size %u\n", size);
		} else {
			/* Byte 0: HDCP 2.2 in bit 0, trained FRL rate in bits 3:1. */
			byte0 = msg->data[4];
			frl_rate = (byte0 >> 1) & 7;
			fix_edid(&msg->data[4]);
			if (hdmi_ic_type == HDMI_IC_TYPE_VERDE && READ_ONCE(verde_hide_hdr) &&
			    !READ_ONCE(verde_infoframes))
				edid = verde_edid_without_hdr(&msg->data[4], size);
			if (!edid)
				edid = drm_edid_alloc(&msg->data[4], size);
			crc = crc32_le(~0, &msg->data[4], size);
			ycbcr422 = edid_cta_ycbcr422(&msg->data[4], size);
			ycbcr444 = edid_cta_ycbcr444(&msg->data[4], size);
			edid_cta_y420(&msg->data[4], size, y420_modes);
			allm_cap = edid_hf_allm(&msg->data[4], size);
			hf_vrr = edid_hf_vrr(&msg->data[4], size);
			edid_hf_frl(&msg->data[4], size, &max_frl, &dsc_frl);
			edid_vendor(&msg->data[4], vendor, &product);
		}
		/* A new rate changes the modes, so it needs the hotplug path. */
		same = edid && size == last_edid_size &&
		       frl_rate == READ_ONCE(frl_trained_rate) &&
		       !memcmp(last_edid, &msg->data[4], size);

		/* The IC checks the sink again on every plug; keep its best rate. */
		if (!edid) {
			frl_rate = 0;
			ycbcr422 = false;
			ycbcr444 = false;
			allm_cap = false;
			hf_vrr = false;
		}
		mutex_lock(&frl_state_lock);
		if (!edid || !frl_edid_valid || crc != frl_edid_crc) {
			frl_sink_generation++;
			memset(&frl_failures, 0, sizeof(frl_failures));
			allm_reset_locked();
			frl_failed = false;
			WRITE_ONCE(frl_rate_max, frl_rate);
		} else if (frl_rate > frl_rate_max) {
			WRITE_ONCE(frl_rate_max, frl_rate);
		}
		frl_edid_valid = edid;
		frl_edid_crc = crc;
		dropped = frl_drop_note_edid(edid, crc);
		if (dropped)
			dropped_mode = frl_drop.pending.mode;
		rate_max = frl_rate_max;
		memcpy(sink_y420_modes, y420_modes, sizeof(sink_y420_modes));
		WRITE_ONCE(sink_cta_422, ycbcr422);
		WRITE_ONCE(sink_cta_444, ycbcr444);
		WRITE_ONCE(sink_allm, allm_cap);
		WRITE_ONCE(sink_hf_vrr, hf_vrr);
		WRITE_ONCE(frl_trained_rate, frl_rate);
		mutex_unlock(&frl_state_lock);
		WRITE_ONCE(frl_decision_logged, -1);
		if (dropped)
			pr_info("native FRL: %ux%u@%d marked failed after two early drops\n",
				dropped_mode.hdisplay, dropped_mode.vdisplay,
				drm_mode_vrefresh(&dropped_mode));

		last_edid_size = edid && size <= sizeof(last_edid) ? size : 0;
		memcpy(last_edid, &msg->data[4], last_edid_size);
		mutex_lock(&hdmi_edid_lock);
		swap(real_edid, edid);
		mutex_unlock(&hdmi_edid_lock);
		if (real_edid) {
			pr_info("got real HDMI EDID, FRL rate %u\n", frl_rate);
			pr_debug("EDID notification: %u bytes, byte0 %02x (HDCP 2.2 %u, FRL rate %u, %u on this connection), %s %04x crc %08x, EDID FRL rate %u DSC %u, 4:2:2 %s\n",
				 size, byte0, byte0 & 1, frl_rate, rate_max, vendor, product,
				 crc, max_frl, dsc_frl, ycbcr422 ? "yes" : "no");
		}
		drm_edid_free(edid);
		sceHdmiOutputMode();

		/* An HDCP abort mutes video without changing the sink. */
		if (same && time_before(jiffies, READ_ONCE(hdcp_abort_until))) {
			WRITE_ONCE(hdcp_abort_until, jiffies);
			if (hdmi_ic_type == HDMI_IC_TYPE_VERDE) {
				pr_info("verde: same EDID after the start, no hotplug\n");
			} else if (!READ_ONCE(vrr_setup_pending)) {
				pr_info("HDCP failed, unmuting video\n");
				sceHdmiDeviceSetVideoMute(0);
			} else {
				pr_info("HDCP abort: unmute deferred until VRR setup completes\n");
			}
		} else if (!verde_hotplug_limited(same)) {
			hdmi_request_hotplug();
		}
	}

	mutex_lock(&cec_lock);
	if (cec_handler)
		cec_handler(cec_data, msg);
	mutex_unlock(&cec_lock);
}
EXPORT_SYMBOL(hdmi_notification_handler);
