/* SPDX-License-Identifier: MIT */
#ifndef AMDGPU_DM_PS5_HDMI_RECOVERY_H
#define AMDGPU_DM_PS5_HDMI_RECOVERY_H

#include <linux/hdmi.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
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
	bool fixed_retry_used;
	bool fixed_retry_pending;
	enum dm_ps5_recovery_state state;
};

/* EOTF 0 is SDR, not an HDR request. */
static inline bool dm_ps5_hdr_requested(const struct drm_connector_state *state)
{
	const struct drm_property_blob *blob = state->hdr_output_metadata;
	const struct hdr_output_metadata *metadata;

	if (!blob)
		return false;
	if (blob->length != sizeof(*metadata))
		return true;
	metadata = blob->data;
	return metadata->hdmi_metadata_type1.eotf != HDMI_EOTF_TRADITIONAL_GAMMA_SDR;
}

#define PS5_HDMI_RESETUP_WINDOW_MS	10000
#define PS5_HDMI_RESETUP_DELAY_MS	500
#define PS5_HOTPLUG_RETRIES		3
#define PS5_HOTPLUG_BACKOFF_MS		5000
#define PS5_HOTPLUG_BACKOFF_MAX_MS	60000

struct amdgpu_display_manager;
struct dc_crtc_timing;
struct dc_stream_state;
struct dm_connector_state;
struct drm_device;
struct work_struct;

extern struct delayed_work ps5_frl_fallback_work;
extern struct drm_device *ps5_frl_fallback_dev;
extern unsigned long ps5_frl_fallback_crtcs;

void amdgpu_dm_ps5_usbc_init(struct amdgpu_display_manager *dm);
void amdgpu_dm_ps5_usbc_fini(struct amdgpu_display_manager *dm);
void amdgpu_dm_ps5_usbc_start(struct amdgpu_display_manager *dm);
void amdgpu_dm_ps5_usbc_stop(struct amdgpu_display_manager *dm);
int amdgpu_dm_ps5_usbc_configure(struct amdgpu_display_manager *dm);
void dm_ps5_hotplug_handler(void *data);
void dm_ps5_unplug_handler(void *data);
void dm_ps5_hotplug_work_func(struct work_struct *work);

bool dm_ps5_is_hdmi_connector(struct drm_connector *connector);
bool dm_ps5_hdmi_phantom(struct amdgpu_display_manager *dm);
void dm_ps5_set_hdr_config(const struct drm_connector_state *state);
bool dm_ps5_recovery_start(struct dm_connector_state *conn);
void dm_ps5_recovery_complete(struct dm_connector_state *conn,
			      const struct dc_stream_state *stream, int error,
			      const struct ps5_hdmi_setup_result *result);
void dm_ps5_hdmi_resetup_work_func(struct work_struct *work);
void dm_ps5_frl_fallback_work_func(struct work_struct *work);

void dm_ps5_mode_from_timing(const struct dc_crtc_timing *timing,
			     struct drm_display_mode *mode);

#endif
