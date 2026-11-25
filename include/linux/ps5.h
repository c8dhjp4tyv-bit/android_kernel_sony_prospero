/* SPDX-License-Identifier: GPL-2.0-only */

#ifndef _LINUX_PS5_H
#define _LINUX_PS5_H

#include <linux/types.h>
#include <linux/hdmi.h>
#include <drm/drm_modes.h>
#include <linux/notifier.h>

struct device;
struct drm_connector;
struct platform_device;
struct drm_edid;

struct drm_display_info;
struct drm_edid;
struct hdmi_drm_infoframe;

#define ICC_MSG_MIN_SIZE	0x20
#define ICC_MSG_MAX_SIZE 	0x7f0

struct icc_msg {
	u8 magic;
	u8 service_id;
	u16 msg_type;
	u16 unk_04;
	u16 id;
	u16 length;
	u16 checksum;
	u8 data[];
};

enum icc_service_id {
	ICC_SERVICE_ID_CONFIGURATION	= 0x01,
	ICC_SERVICE_ID_GENERAL		= 0x02,
	ICC_SERVICE_ID_NVS		= 0x03,
	ICC_SERVICE_ID_POWER		= 0x04,
	ICC_SERVICE_ID_DEVICE		= 0x05,
	ICC_SERVICE_ID_UNKNOWN_07	= 0x07,
	ICC_SERVICE_ID_BUTTON		= 0x08,
	ICC_SERVICE_ID_INDICATOR	= 0x09,
	ICC_SERVICE_ID_FAN		= 0x0a,
	ICC_SERVICE_ID_THERMAL		= 0x0b,
	ICC_SERVICE_ID_HDMI		= 0x10,
	ICC_SERVICE_ID_USBC		= 0x12,
	ICC_SERVICE_ID_UNKNOWN_13	= 0x13,
	ICC_SERVICE_ID_CRASH_REPORT	= 0x14,
	ICC_SERVICE_ID_BDDRIVE		= 0x15,
	ICC_SERVICE_ID_UNKNOWN_8C	= 0x8c,
	ICC_SERVICE_ID_UNKNOWN_8D	= 0x8d,
	ICC_SERVICE_ID_SC_CONFIG	= 0x8e,
	ICC_SERVICE_ID_FLOYD		= 0x9a,
};

bool spcie_is_initialized(void);

u32 spcie_get_chip_id(void);
u32 spcie_get_revision_id(void);
u32 spcie_bar2_180000_read(u32 reg);
void spcie_bar2_180000_write(u32 reg, u32 val);
u32 spcie_pervasive0_4000_read(u32 reg);

int icc_query(u8 *query, u8 *reply);

struct pci_dev;
int ps5_rtc_register(struct pci_dev *pdev);
void ps5_rtc_unregister(struct pci_dev *pdev);

void hdmiSystemResume(void);
int sceHdmiInitVideoConfig(void);
int sceHdmiSetVideoConfig(const struct drm_display_mode *mode, unsigned int bpc, bool yuv422);
struct ps5_hdmi_frl_config {
	u8 vic;
	u8 selector;
	u8 bpc;
	u8 min_rate;
	u8 format;
	bool limited;
	u32 dp_kbps;
};

enum ps5_hdmi_format {
	PS5_HDMI_RGB,
	PS5_HDMI_444,
	PS5_HDMI_422,
	PS5_HDMI_420,
};

enum ps5_hdmi_plan_status {
	PS5_HDMI_PLAN_OK,
	PS5_HDMI_PLAN_BACKEND,
	PS5_HDMI_PLAN_TIMING,
	PS5_HDMI_PLAN_FORMAT,
	PS5_HDMI_PLAN_DEPTH,
	PS5_HDMI_PLAN_DP,
	PS5_HDMI_PLAN_HDMI,
	PS5_HDMI_PLAN_SINK,
	PS5_HDMI_PLAN_STALE,
};

/* Value-owned by the atomic connector state; no pointers into EDID or blobs. */
struct ps5_hdmi_plan {
	struct drm_display_mode mode;
	struct ps5_hdmi_frl_config config;
	struct hdmi_drm_infoframe metadata;
	u32 generation;
	u32 hdmi_kbps;
	u32 hdmi_capacity_kbps;
	u32 verify_ms;
	u8 input_format;
	u8 output_format;
	u8 rate_mask;
	u8 hdcp;
	u8 start;
	bool hdr;
	bool bt2020;
	bool frl;
};

enum ps5_hdmi_plan_status
ps5_hdmi_select_plan(const struct drm_display_mode *mode,
		     const struct drm_display_info *info, unsigned int max_bpc,
		     const struct hdmi_drm_infoframe *metadata, bool bt2020,
		     u32 dp_capacity_kbps, u32 edid_crc, u8 preferred_format,
		     bool limited, bool y420_allowed, struct ps5_hdmi_plan *plan);
enum ps5_hdmi_plan_status
ps5_hdmi_select_plan_filtered(const struct drm_display_mode *mode,
			      const struct drm_display_info *info, unsigned int max_bpc,
			      const struct hdmi_drm_infoframe *metadata, bool bt2020,
			      u32 dp_capacity_kbps, u32 edid_crc, u8 preferred_format,
			      bool limited, bool y420_allowed, u16 rejected,
			      struct ps5_hdmi_plan *plan);
u32 ps5_hdmi_connection_generation(void);
u64 ps5_hdmi_recovery_next_request(void);

struct ps5_hdmi_recovery_status {
	u64 request;
	u32 generation;
	u32 requested_width, requested_height, requested_millihz;
	u32 actual_width, actual_height, actual_millihz;
	u32 attempts;
	u32 revision;
	int error;
	u8 format, bpc;
	bool frl, hdr;
	char state[16];
};

void ps5_hdmi_recovery_report(const struct ps5_hdmi_recovery_status *status);
int ps5_hdmi_apply_plan(const struct ps5_hdmi_plan *plan);
struct ps5_hdmi_setup_result {
	u32 generation;
	bool retry_fixed;
};

int ps5_hdmi_apply_plan_result(const struct ps5_hdmi_plan *plan, bool source_vrr,
			       struct ps5_hdmi_setup_result *result);
int sceHdmiSetVideoConfigResult(const struct drm_display_mode *mode,
				unsigned int bpc, bool yuv422, bool source_vrr,
				unsigned int generation,
				struct ps5_hdmi_setup_result *result);
bool ps5_hdmi_recovery_enabled(void);
void ps5_hdmi_allm_request(bool game);
int ps5_hdmi_allm_update(void);
void ps5_hdmi_allm_queue_update(void);
bool ps5_hdmi_vrr_enabled(void);
bool ps5_hdmi_clear_ignore_msa(void);
void ps5_hdmi_vrr_set_caps(unsigned int min_hz, unsigned int max_hz);
bool ps5_hdmi_vrr_allowed(const struct drm_display_mode *mode);
bool ps5_hdmi_vrr_failed(void);
bool ps5_hdmi_plan_connection_failed(const struct ps5_hdmi_plan *plan);
const char *ps5_hdmi_plan_reason(enum ps5_hdmi_plan_status status);

bool getHdmiFrlConfig(const struct drm_display_mode *mode, unsigned int max_bpc,
		      struct ps5_hdmi_frl_config *config);
bool isHdmiFrlTiming(const struct drm_display_mode *mode);
void sceHdmiSetHdrConfig(const struct hdmi_drm_infoframe *frame, bool bt2020);
void sceHdmiSetRgbRange(bool limited);
void sceHdmiSetAudioConfig(int channels);
int sceHdmiDeviceSetVideoMute(int mute);
void sceHdmiSetAudioMute(int mute);
void sceHdmiOutputMode(void);
int getHdmiConfiguration(void);
u32 getHdmiDpAudioN(u32 default_n);
bool isHdmiModeStock(const struct drm_display_mode *mode);
bool isHdmiModeFrl(const struct drm_display_mode *mode);
bool isHdmiSink422(const struct drm_display_info *info);
bool isHdmiModeValid(const struct drm_display_mode *mode,
		     const struct drm_display_info *info, int force_1080p);
int getHdmiExtendedModes(void);
bool isHdmiHdrSupported(void);
bool isHdmiNative420Supported(void);
bool isHdmiDeepColorSupported(void);
unsigned int ps5_hdmi_bpc_limit(const struct drm_display_mode *mode,
				const struct drm_display_info *info, unsigned int requested);

int icc_nvs_write(u32 partition, u16 offset, u16 length, const void *data);
int icc_nvs_read(u32 partition, u16 offset, u16 length, void *data);

int icc_usbc_set_pdcon_op_mode(u8 PortId, u8 OpMode);

/* Candidate rmux GET_DEV_CONN_STATE byte layout, after the two-byte result.
 * Field enum meanings are unverified. These bytes never override native HPD.
 */
struct ps5_usbc_state {
	u8 connected;
	u8 device_type;
	u8 vconn;
	u8 power;
	u8 mux;
	u8 orientation;
	u8 dp_alt;
	u8 pin_assignment;
	u8 hpd;
};

bool ps5_usbc_dp_matches_link(unsigned int aux_index, unsigned int hpd_index,
			      bool bios_usbc);
bool ps5_usbc_dp_enabled(void);
bool ps5_usbc_dp_probe_without_hpd(void);
bool ps5_usbc_dp_receiver_present(const u8 *dpcd, size_t length);
int ps5_usbc_dp_get_mode(u8 *mode);
int ps5_usbc_dp_enable(void);
void ps5_usbc_dp_disable(void);
int ps5_usbc_dp_get_state(struct ps5_usbc_state *state);
unsigned int ps5_usbc_dp_lane_count(void);
int ps5_usbc_register_notifier(struct notifier_block *nb);
void ps5_usbc_unregister_notifier(struct notifier_block *nb);
void ps5_usbc_notification_handler(struct icc_msg *msg);
void ps5_hdmi_set_connector(struct drm_connector *connector);
void ps5_hdmi_clear_connector(struct drm_connector *connector);
const struct drm_edid *ps5_hdmi_get_edid(struct drm_connector *connector);
int icc_configuration_set_cpu_info_bit(u8 *bit);
int icc_configuration_clear_cpu_info_bit(void);

__noreturn void icc_power_suspend(int keep);
void __noreturn icc_power_shutdown(void);
void __noreturn icc_power_reboot(void);

int icc_button_enable_notification(u8 type, u8 enable);
int icc_button_enable_all_notifications(u8 enable);
int icc_thermal_enable_notification(u8 enable);

int icc_device_power_control(u8 device, u8 state);
int icc_device_power_get(u8 device, u8 *state);

int icc_indicator_set_led(const u8 setting[], size_t setting_size);
int icc_indicator_set_led_white(u8 level);

int icc_fan_change_servo_pattern(u8 pattern);
int icc_fan_update_param(const u8 *param);
int icc_fan_update_autoservo_param(void);

void hdmi_notification_handler(struct icc_msg *msg);
void hdmi_set_hotplug_handler(void (*handler)(void *data), void *data);
void hdmi_set_unplug_handler(void (*handler)(void *data), void *data);
bool ps5_hdmi_sink_present(void);
void hdmi_set_cec_handler(void (*handler)(void *data, const struct icc_msg *msg),
			  void *data);

void mp1_set_pm1_addr(u64 addr);
int mp1_set_sleep_entry(void);
void ps5_mp1_viola_init(void);
void mp1_viola_enable_wgps(void);
int ps5_mp1_query_gfxclk(u32 *mhz);
int ps5_mp1_request_gfxclk(u32 mhz);
int ps5_mp1_request_core_pstate(u8 core_mask, u8 pstate);
int ps5_mp1_query_core_pstate(u8 core, u32 *pstate);
int ps5_mp1_set_boost(bool on);
bool ps5_mp1_boost_enabled(void);
unsigned int ps5_mp1_gfxclk_seq(void);

/* PS5 Pro GPU (Viola); Sony's kernel matches both IDs. */
static inline bool ps5_is_viola(u16 device)
{
	return device == 0x13da || device == 0x13dc;
}

int ps5_soc_temp(int *millidegrees);

/* GPU busy time so far, ns. */
typedef u64 (*ps5_gpu_busy_ns_t)(struct device *gpu);
struct platform_device *ps5_gpufreq_register(struct device *gpu,
					     ps5_gpu_busy_ns_t busy_ns);

u64 svm_execute_guest(void *guest_func, u64 a0, u64 a1, u64 a2, u64 a3);

#endif /* _LINUX_PS5_H */
