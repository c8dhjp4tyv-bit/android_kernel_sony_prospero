/* SPDX-License-Identifier: MIT */
#ifndef AMDGPU_DM_PS5_HDMI_RECOVERY_H
#define AMDGPU_DM_PS5_HDMI_RECOVERY_H

#include <linux/spinlock.h>
#include <drm/drm_connector.h>

#define PS5_HDMI_RECOVERY_ATTEMPTS 16
#define PS5_HDMI_RECOVERY_MS 12000
#define PS5_HDMI_TRANSIENT_RETRIES 2

enum dm_ps5_recovery_state {
	PS5_HDMI_PENDING,
	PS5_HDMI_RUNNING,
	PS5_HDMI_FAILED,
	PS5_HDMI_READY,
	PS5_HDMI_EXHAUSTED,
	PS5_HDMI_CANCELLED,
};

struct dm_ps5_rejected_mode {
	struct drm_display_mode mode;
	u16 formats;
	bool all;
};

/* Shared only by atomic states belonging to the same display request. */
struct dm_ps5_recovery {
	struct kref ref;
	/* Protects attempt results, exclusions and diagnostic snapshots. */
	spinlock_t lock;
	struct drm_display_mode requested;
	struct drm_display_mode candidate;
	struct dm_ps5_rejected_mode rejected[PS5_HDMI_RECOVERY_ATTEMPTS];
	struct ps5_hdmi_recovery_status status;
	unsigned long deadline;
	struct hdr_output_metadata metadata;
	bool hdr;
	u32 colorspace;
	u32 broadcast_rgb;
	unsigned int max_bpc;
	unsigned int attempts;
	unsigned int transient_retries;
	unsigned int tmds_retries;
	unsigned int rejected_count;
	enum dm_ps5_recovery_state state;
};

static void dm_ps5_recovery_get(struct dm_ps5_recovery *recovery);
static void dm_ps5_recovery_put(struct dm_ps5_recovery *recovery);
static void dm_ps5_mode_from_timing(const struct dc_crtc_timing *timing,
				    struct drm_display_mode *mode);
static u16 dm_ps5_recovery_mask(const struct drm_connector_state *state,
				const struct drm_display_mode *mode);

#endif
